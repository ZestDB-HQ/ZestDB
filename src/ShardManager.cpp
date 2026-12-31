#include "ShardManager.hpp"

#include <algorithm>
#include <chrono>
#include <format>
#include <fstream>
#include <future>
#include <map>
#include <regex>
#include <set>
#include <stdexcept>
#include <thread>

#include "File.hpp"
#include "Logger.hpp"

namespace Zest {

    namespace fs = std::filesystem;

    // Few, so that the commands still get their share of the disk
    static constexpr size_t FLUSH_THREADS = 4;

    ShardManager::ShardManager(Settings& baseSettings, int numShardsCount)
        : settings(baseSettings),
          flushingPath(baseSettings.DbPath / "shards" / "flushing"),
          cleanPath(baseSettings.DbPath / "shards" / "CLEAN"),
          numShards(numShardsCount),
          threadPool(std::make_unique<ThreadPool>(std::thread::hardware_concurrency() > 0 ? std::thread::hardware_concurrency() : 8)),
          syncPool(static_cast<size_t>(numShardsCount)) {
        // `CLEAN` can be out of date, as the older versions leave it there. If the server has crashed since, there is something to replay
        std::error_code ec;
        bool cleanStop = fs::exists(this->cleanPath) && !fs::exists(this->flushingPath);
        for (int i = 0; i < this->numShards; ++i) {
            const std::uintmax_t walSize = fs::file_size(baseSettings.DbPath / "shards" / std::to_string(i) / "WAL", ec);
            cleanStop = cleanStop && (ec || walSize <= WAL::HEADER_SIZE);
        }
        for (int i = 0; i < this->numShards; ++i) {
            this->shards.push_back(std::make_unique<Shard>(baseSettings, i, cleanStop));
        }
        fs::remove(this->cleanPath, ec); // only now, so that a start that failed fails again
        this->chooseHash();
    }

    ShardManager::~ShardManager() {
        this->stop();
    }

    int ShardManager::getShardId(const std::string& key) const {
        return static_cast<int>(this->hashKey(key) % static_cast<unsigned int>(this->numShards));
    }

    void ShardManager::chooseHash() {
        size_t fewest = SIZE_MAX;
        for (const KeyHash hash : KEY_HASHES) {
            std::vector<std::future<size_t>> futures;
            for (auto& shard : this->shards) {
                const auto isMisplaced = [this, hash, id = shard->getShardId()](const std::string& key) { return static_cast<int>(hash(key) % static_cast<unsigned int>(this->numShards)) != id; };
                futures.push_back(this->threadPool->enqueue([isMisplaced, rawShard = shard.get()]() { return rawShard->countKeys(isMisplaced); }));
            }
            size_t misplaced = 0;
            for (auto& future : futures) {
                misplaced += future.get();
            }
            if (misplaced < fewest) {
                fewest = misplaced;
                this->hashKey = hash;
            }
            if (misplaced == 0) {
                return;
            }
        }
        ZestLog(LogLevel::Error, std::format("{} keys are in a shard where get, set and del do not look for them: an older version has probably written to this "
                                             "database on another system than the one that created it, or NUM_SHARDS has changed",
                                             fewest));
    }

    ResultType ShardManager::get(const std::string& key) {
        int shardId = this->getShardId(key);
        return this->shards[static_cast<size_t>(shardId)]->get(key);
    }

    ResultType ShardManager::peek(const std::string& key, IndexEntry* readAt) {
        return this->shards[static_cast<size_t>(this->getShardId(key))]->peek(key, readAt);
    }

    ResultType ShardManager::set(const std::string& key, const std::string& value, uint64_t expiresAt, bool returnOld) {
        int shardId = this->getShardId(key);
        return this->shards[static_cast<size_t>(shardId)]->set(key, value, expiresAt, returnOld);
    }

    ResultType ShardManager::setnx(const std::string& key, const std::string& value, uint64_t expiresAt) {
        int shardId = this->getShardId(key);
        return this->shards[static_cast<size_t>(shardId)]->setnx(key, value, expiresAt);
    }

    ResultType ShardManager::replace(const std::string& key, const std::string& value, uint64_t& expiresAt) {
        int shardId = this->getShardId(key);
        return this->shards[static_cast<size_t>(shardId)]->replace(key, value, expiresAt);
    }

    ResultType ShardManager::cas(const std::string& key, const std::string& expected, const std::string& value, uint64_t& expiresAt, const IndexEntry* readAt) {
        int shardId = this->getShardId(key);
        return this->shards[static_cast<size_t>(shardId)]->cas(key, expected, value, expiresAt, readAt);
    }

    ResultType ShardManager::setTTL(const std::string& key, uint64_t expiresAt) {
        int shardId = this->getShardId(key);
        return this->shards[static_cast<size_t>(shardId)]->setTTL(key, expiresAt);
    }

    ResultType ShardManager::getTTL(const std::string& key) {
        int shardId = this->getShardId(key);
        return this->shards[static_cast<size_t>(shardId)]->getTTL(key);
    }

    ResultType ShardManager::del(const std::string& key, const std::string* expected, bool returnOld) {
        int shardId = this->getShardId(key);
        return this->shards[static_cast<size_t>(shardId)]->del(key, expected, returnOld);
    }

    ResultType ShardManager::getBy(const ValidationRule& valid) {
        // The shards share this counter to stop together once the reply is too large; it lives on this stack frame, which
        // outlives every task since the futures are all waited for below
        std::atomic<size_t> replySize = 0;
        ValidationRule rule = valid;
        rule.replySize = &replySize;
        ResultType reply = { ResultType::Code::Success, "[" };

        if (valid.limit != UINT_MAX) {
            ValidationRule page = valid;
            // An empty page means the end to the client: go on if every key of this one was deleted before it was read
            while (reply.affectedRows == 0) {
                std::vector<std::string> keys = this->firstMatchingKeys(page, &PerfMonitoring::addGetByStats);
                if (keys.empty()) {
                    break;
                }
                for (const auto& key : keys) {
                    const ResultType r = this->peek(key);
                    if (r.code == ResultType::Code::ReadFailed) {
                        reply.code = r.code;
                    } else if (r.code == ResultType::Code::Success && !Shard::addRow(reply, key, r.response, rule)) {
                        return { ResultType::Code::PayloadTooLarge };
                    }
                }
                page.startAfter(keys.back());
            }
            reply.response += ']';
            return reply;
        }

        std::vector<std::future<ResultType>> futures;

        for (auto& shard : this->shards) {
            Shard* rawShard = shard.get();

            futures.push_back(threadPool->enqueue([rawShard, &rule]() { return rawShard->getBy(rule); }));
        }

        // Each shard returns a JSON array: concatenate their contents rather than parsing and re-serialising them
        for (auto& f : futures) {
            const ResultType r = f.get();
            if (r.code == ResultType::Code::PayloadTooLarge || (r.code == ResultType::Code::ReadFailed && reply.code == ResultType::Code::Success)) {
                reply.code = r.code;
            }
            if (r.affectedRows > 0 && reply.code != ResultType::Code::PayloadTooLarge) {
                reply.response += reply.affectedRows > 0 ? "," : "";
                reply.response.append(r.response, 1, r.response.size() - 2);
                reply.affectedRows += r.affectedRows;
            }
        }
        if (reply.code == ResultType::Code::PayloadTooLarge) {
            return { reply.code };
        }
        reply.response += ']';
        return reply;
    }

    std::vector<std::string> ShardManager::firstMatchingKeys(const ValidationRule& valid, Shard::AddStats addStats) {
        std::vector<std::future<std::vector<std::string>>> perShard;
        for (auto& shard : this->shards) {
            Shard* rawShard = shard.get();
            perShard.push_back(this->threadPool->enqueue([rawShard, &valid, addStats]() { return rawShard->matchingKeys(valid, addStats); }));
        }
        std::vector<std::string> keys;
        for (auto& f : perShard) {
            std::vector<std::string> shardKeys = f.get();
            keys.insert(keys.end(), std::make_move_iterator(shardKeys.begin()), std::make_move_iterator(shardKeys.end()));
        }
        if (keys.size() > valid.limit) {
            std::nth_element(keys.begin(), keys.begin() + valid.limit, keys.end());
            keys.resize(valid.limit);
        }
        std::sort(keys.begin(), keys.end());
        return keys;
    }

    ResultType ShardManager::setBy(ValidationRule& valid, const std::string& value) {
        // With a limit, the parallel path would pick whichever keys each shard scans first, which differs from run to run:
        // take the `limit` smallest ones
        if (valid.limit != UINT_MAX) {
            ResultType result = { ResultType::Code::Success };
            for (const auto& key : this->firstMatchingKeys(valid)) {
                uint64_t expiresAt = 0;
                const ResultType::Code row = this->replace(key, value, expiresAt).code;
                result.affectedRows += row == ResultType::Code::Success;
                if (row == ResultType::Code::WriteFailed) {
                    result.code = row;
                }
            }
            return result;
        }

        std::vector<std::future<ResultType>> futures;

        for (auto& shard : this->shards) {
            Shard* rawShard = shard.get();

            futures.push_back(threadPool->enqueue([rawShard, &valid, &value]() { return rawShard->setBy(valid, value); }));
        }

        long long totalUpdated = 0;
        ResultType::Code code = ResultType::Code::Success;
        for (auto& f : futures) {
            const ResultType r = f.get();
            totalUpdated += r.affectedRows;
            if (r.code != ResultType::Code::Success) {
                code = r.code;
            }
        }
        return { code, "", totalUpdated };
    }

    ResultType ShardManager::delBy(ValidationRule& valid) {
        if (valid.limit != UINT_MAX) {
            long long deleted = 0;
            for (const auto& key : this->firstMatchingKeys(valid)) {
                deleted += this->del(key).code == ResultType::Code::Success;
            }
            return { ResultType::Code::Success, "", deleted };
        }

        std::vector<std::future<ResultType>> futures;

        for (auto& shard : this->shards) {
            Shard* rawShard = shard.get();

            futures.push_back(threadPool->enqueue([rawShard, &valid]() { return rawShard->delBy(valid); }));
        }

        long long totalDeleted = 0;
        for (auto& f : futures) {
            ResultType r = f.get();
            if (r.code == ResultType::Code::Success) {
                totalDeleted += r.affectedRows;
            }
        }
        return { ResultType::Code::Success, "", totalDeleted };
    }

    ResultType ShardManager::incr(const std::string& key, int64_t delta, uint64_t& expiresAt) {
        int shardId = this->getShardId(key);
        return this->shards[static_cast<size_t>(shardId)]->incr(key, delta, expiresAt);
    }

    ResultType ShardManager::exists(const std::string& key) {
        int shardId = this->getShardId(key);
        return this->shards[static_cast<size_t>(shardId)]->exists(key);
    }

    bool ShardManager::hasRoom(const std::string& key) {
        return this->shards[static_cast<size_t>(this->getShardId(key))]->hasRoom(key);
    }

    ResultType ShardManager::count(const ValidationRule& valid) {
        std::vector<std::future<size_t>> futures;
        for (auto& shard : this->shards) {
            Shard* rawShard = shard.get();
            futures.push_back(threadPool->enqueue([rawShard, &valid]() { return rawShard->count(valid); }));
        }

        size_t total = 0;
        for (auto& f : futures) {
            total += f.get();
        }
        return { ResultType::Code::Success, std::to_string(total), static_cast<long long>(total) };
    }

    ResultType ShardManager::keys(const ValidationRule& valid) {
        std::atomic<size_t> replySize = 0;
        ValidationRule rule = valid;
        if (valid.limit == UINT_MAX) { // with a limit, the shards list more keys than the reply holds
            rule.replySize = &replySize;
        }
        const std::vector<std::string> keys = this->firstMatchingKeys(rule, &PerfMonitoring::addKeysStats);
        ResultType reply = { ResultType::Code::Success, "[", static_cast<long long>(keys.size()) };
        for (const std::string& key : keys) {
            reply.response += reply.response.size() > 1 ? "," : "";
            appendJsonString(reply.response, key);
            if (reply.response.size() > MAX_REPLY_SIZE) {
                return { ResultType::Code::PayloadTooLarge };
            }
        }
        reply.response += ']';
        return reply;
    }

    bool ShardManager::flush() {
        if (this->keepWAL) {
            return false;
        }
        std::lock_guard<std::mutex> turn(this->flushMtx);
        this->syncWAL(); // so that little is left to sync under the locks
        bool ok = true;
        {
            // All at once: every record that stays is newer than those that go. A `multi` is logged in one shard only, so a
            // record left behind could bring back an older value of another shard's key.
            const auto order = this->lockAllWrites();
            const fs::path target = this->flushingPath / std::format("{:020}", WAL::nextSequence());
            for (auto& shard : this->shards) {
                ok = shard->getWAL().moveTo(target / std::to_string(shard->getShardId()) / "WAL") && shard->pushIndex() && ok;
            }
        }

        // Not the pool of the pattern commands, which would wait for the disk
        ThreadPool pool(FLUSH_THREADS);
        std::vector<std::future<bool>> results;
        for (auto& shard : this->shards) {
            Shard* rawShard = shard.get();
            results.push_back(pool.enqueue([rawShard]() { return rawShard->syncData(); }));
        }
        for (auto& result : results) {
            ok = result.get() && ok;
        }
        if (!ok) {
            ZestLog(LogLevel::Error, "ShardManager - a shard failed to flush, keeping every WAL");
            return false;
        }
        // Renamed first: a crash during the deletion must not leave a part of the records
        const fs::path flushed = this->flushingPath.parent_path() / "flushed";
        std::error_code ec;
        fs::remove_all(flushed, ec);
        if (fs::exists(this->flushingPath, ec)) {
            fs::rename(this->flushingPath, flushed, ec);
            if (ec) {
                ZestLog(LogLevel::Error, std::format("ShardManager - cannot delete the flushed WALs: {}", ec.message()));
            }
            fs::remove_all(flushed, ec);
        }
        return true;
    }

    void ShardManager::stop() {
        const bool flushed = this->flush();
        for (auto& shard : this->shards) {
            shard->stop();
        }
        if (flushed) {
            std::ofstream(this->cleanPath) << "The last stop was clean, so no file may be missing at the next start.\n";
        }
    }

    std::vector<std::shared_lock<std::shared_mutex>> ShardManager::pauseCompaction() {
        std::vector<std::shared_lock<std::shared_mutex>> locks;
        locks.reserve(this->shards.size());
        for (auto& shard : this->shards) {
            locks.emplace_back(shard->compactionMutex());
        }
        return locks;
    }

    ResultType ShardManager::compare(ResultType stored, const std::string* expected) {
        if (!expected) {
            if (stored.code == ResultType::Code::KeyNotFound) {
                return { ResultType::Code::Success };
            }
            return { stored.code == ResultType::Code::Success ? ResultType::Code::KeyExists : stored.code };
        }
        if (stored.code != ResultType::Code::Success) {
            return stored;
        }
        if (stored.response != *expected) {
            return { ResultType::Code::ValueMismatch };
        }
        return { ResultType::Code::Success, "", 1 };
    }

    ResultType::Code ShardManager::transact(const std::vector<TransactionOp>& ops, const std::function<ResultType::Code(const std::string&, const std::string&)>& log, std::vector<ResultType>& results) {
        using Kind = TransactionOp::Kind;
        const auto start = std::chrono::high_resolution_clock::now();

        // Always taken in shard order, like lockAllWrites(), so two transactions cannot wait for each other
        std::set<int> ids;
        for (const TransactionOp& op : ops) {
            ids.insert(this->getShardId(op.key));
        }
        std::vector<std::unique_lock<std::mutex>> order;
        std::vector<std::unique_lock<std::shared_mutex>> data;
        order.reserve(ids.size());
        data.reserve(ids.size());
        for (const int id : ids) {
            order.emplace_back(this->shards[static_cast<size_t>(id)]->writeOrderMutex());
        }
        for (const int id : ids) {
            data.push_back(this->shards[static_cast<size_t>(id)]->lockData());
        }

        // What each written key becomes: the next ops see it, the shards do not yet
        struct Pending {
            const TransactionOp* op = nullptr; // null once deleted
            IndexEntry entry;
        };

        std::map<std::string, Pending> pending;
        const auto shardOf = [this](const std::string& key) -> Shard& { return *this->shards[static_cast<size_t>(this->getShardId(key))]; };
        const auto read = [&](const std::string& key, bool withValue) -> ResultType {
            if (const auto it = pending.find(key); it != pending.end()) {
                const TransactionOp* op = it->second.op;
                if (!op || (op->expiresAt != 0 && op->expiresAt <= nowMs())) {
                    return { ResultType::Code::KeyNotFound };
                }
                return { ResultType::Code::Success, withValue ? op->value : "", 1 };
            }
            if (!withValue) {
                return shardOf(key).existsLocked(key) ? ResultType{ ResultType::Code::Success, "", 1 } : ResultType{ ResultType::Code::KeyNotFound };
            }
            uint64_t unused = 0;
            return shardOf(key).readLocked(key, unused);
        };

        std::string record = "multi";
        size_t replySize = 0;
        for (const TransactionOp& op : ops) {
            ResultType result = { ResultType::Code::Success, "", 1 };
            if (op.kind == Kind::Check || op.kind == Kind::CheckAbsent) {
                result = compare(read(op.key, true), op.kind == Kind::Check ? &op.value : nullptr);
            } else if (op.kind != Kind::Set) {
                result = read(op.key, op.kind != Kind::Del);
            }
            results.push_back(result);
            if (result.code == ResultType::Code::ReadFailed) {
                return result.code;
            }
            replySize += result.response.size(); // the old value of a getset or getdel
            if (replySize > MAX_REPLY_SIZE) {
                results.back() = { ResultType::Code::PayloadTooLarge };
                return ResultType::Code::PayloadTooLarge;
            }

            switch (op.kind) {
            case Kind::Check:
            case Kind::CheckAbsent:
                if (result.code != ResultType::Code::Success) {
                    return ResultType::Code::TransactionConflict;
                }
                break;
            case Kind::Set:
            case Kind::GetSet:
                results.back().code = ResultType::Code::Success; // getset: there may be no previous value
                results.back().affectedRows = 1;
                pending[op.key].op = &op;
                record += '\n' + op.record;
                break;
            case Kind::Del:
            case Kind::GetDel:
                if (result.code == ResultType::Code::Success) {
                    pending[op.key].op = nullptr;
                    record += '\n' + op.record;
                }
                break;
            }
        }
        if (pending.empty()) {
            return ResultType::Code::Success;
        }

        for (auto& [key, change] : pending) {
            if (change.op) {
                change.entry = shardOf(key).storeLocked(key, change.op->value, change.op->expiresAt);
                if (change.entry.segmentId == INVALID_SEGMENT_ID) {
                    return ResultType::Code::WriteFailed;
                }
            }
        }
        const ResultType::Code logged = log(pending.begin()->first, record);
        if (logged == ResultType::Code::WriteFailed) {
            return logged;
        }
        for (const auto& [key, change] : pending) {
            Shard& shard = shardOf(key);
            if (change.op) {
                shard.applyLocked(change.entry, change.op->value);
            } else {
                shard.removeLocked(key);
            }
            const double latency = std::chrono::duration<double, std::milli>(std::chrono::high_resolution_clock::now() - start).count();
            if (change.op) {
                shard.getPerfMonitoring().addSetStats(false, latency);
            } else {
                shard.getPerfMonitoring().addDelStats(false, latency);
            }
        }
        return logged;
    }

    void ShardManager::keepLostRecords(const fs::path& wal, int shardId, bool wasRead) const {
        if (!WAL::holdsLostRecords(wal, wasRead)) {
            return;
        }
        const fs::path folder = this->settings.DbPath / "damaged";
        std::error_code ec;
        fs::create_directories(folder, ec);
        // The same name at each start: a server that restarts in a loop must not fill the disk
        const fs::path copy = folder / std::format("WAL-{}-{}-{}", shardId, fs::last_write_time(wal).time_since_epoch().count(), wal.parent_path().parent_path().filename().string());
        if (!fs::copy_file(wal, copy, fs::copy_options::overwrite_existing, ec) || !sync_to_disk(copy)) {
            throw std::runtime_error(std::format("the WAL of shard {} is damaged and could not be copied to {} (disk full?). Free some space, then start again", shardId, folder.string()));
        }
        ZestLog(LogLevel::Error, std::format("The WAL of shard {} is damaged: the writes after the damage are not replayed. They are kept in {}", shardId, copy.string()));
    }

    void ShardManager::replayAllWAL(const std::function<std::string(const std::string&)>& execCmdFunc) {
        this->keepWAL = true;             // until the end: anything below may throw
        std::vector<fs::path> unfinished; // the oldest flush first
        if (fs::exists(this->flushingPath)) {
            for (const auto& entry : fs::directory_iterator(this->flushingPath)) {
                unfinished.push_back(entry.path());
            }
        }
        std::sort(unfinished.begin(), unfinished.end());

        std::vector<WalEntry> allWalEntries;
        bool damaged = false; // one of `unfinished`

        for (auto& shard : this->shards) {
            std::vector<WalEntry> cmds;
            bool whole = true; // as in a single file, nothing is replayed after a damaged record
            const std::string id = std::to_string(shard->getShardId());
            for (const fs::path& flush : unfinished) {
                const bool wasRead = whole;
                whole = whole && WAL::read(flush / id / "WAL", cmds);
                if (!whole) {
                    this->keepLostRecords(flush / id / "WAL", shard->getShardId(), wasRead);
                }
            }
            bool wholeCurrent = false;
            if (whole) {
                std::vector<WalEntry> current = shard->getWAL().getCmds(&wholeCurrent);
                cmds.insert(cmds.end(), std::make_move_iterator(current.begin()), std::make_move_iterator(current.end()));
            }
            if (!wholeCurrent) {
                this->keepLostRecords(this->flushingPath.parent_path() / id / "WAL", shard->getShardId(), whole);
            }
            damaged = damaged || !whole;

            allWalEntries.insert(allWalEntries.end(), std::make_move_iterator(cmds.begin()), std::make_move_iterator(cmds.end()));
        }

        // The sequence numbers are global: sorting merges the shards back into the order the writes happened
        std::stable_sort(allWalEntries.begin(), allWalEntries.end(), [](const WalEntry& a, const WalEntry& b) { return a.seq < b.seq; });
        if (!allWalEntries.empty()) {
            WAL::advanceSequence(allWalEntries.back().seq + 1);
        }

        for (const auto& entry : allWalEntries) {
            ZestLog(LogLevel::Debug, std::format("WAL replay command: {}", entry.cmd));
            std::string result = execCmdFunc(entry.cmd);
            ZestLog(LogLevel::Debug, std::format("WAL replay result: {}", result));
        }
        this->keepWAL = false;

        if (!this->flush() && damaged) { // the damaged file is still there: another replay would stop at it, before the next writes
            this->keepWAL = true;
            throw std::runtime_error("a file of shards/flushing is damaged and could not be deleted (disk full?), so a crash would lose the next writes. Free some space, then start again");
        }
    }

    bool ShardManager::syncWAL() {
        std::vector<std::future<bool>> others;
        WAL* first = nullptr;
        bool ok = true;
        for (auto& shard : this->shards) {
            WAL* wal = &shard->getWAL();
            if (!wal->needsSync()) {
                continue;
            }
            if (!this->settings.fsyncOnWrite) {
                ok = wal->sync() && ok;
            } else if (!first) {
                first = wal;
            } else {
                others.push_back(this->syncPool.enqueue([wal]() { return wal->sync(); }));
            }
        }
        ok = (!first || first->sync()) && ok; // here, so that a write to one shard needs no other thread
        for (auto& other : others) {
            ok = other.get() && ok;
        }
        return ok;
    }

    bool ShardManager::syncWAL(const std::string& key) {
        return this->shards[static_cast<size_t>(this->getShardId(key))]->getWAL().sync();
    }

    bool ShardManager::appendToWAL(const std::string& key, const std::string& command, uint64_t* seq) {
        int shardId = this->getShardId(key);
        auto& shard = this->getShards()[static_cast<size_t>(shardId)];
        return shard->getWAL().append(command, seq);
    }

    std::unique_lock<std::mutex> ShardManager::lockWrites(const std::string& key) {
        return std::unique_lock<std::mutex>(this->shards[static_cast<size_t>(this->getShardId(key))]->writeOrderMutex());
    }

    std::vector<std::unique_lock<std::mutex>> ShardManager::lockAllWrites() {
        std::vector<std::unique_lock<std::mutex>> locks;
        locks.reserve(this->shards.size());
        for (auto& shard : this->shards) {
            locks.emplace_back(shard->writeOrderMutex());
        }
        return locks;
    }

    void ShardManager::reloadSettings(Settings& set) {
        this->settings = set;

        for (auto& shard : this->shards) {
            shard->reloadSettings(set);
        }
    }

} // namespace Zest
