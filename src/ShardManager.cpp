#include "ShardManager.hpp"

#include <algorithm>
#include <chrono>
#include <format>
#include <future>
#include <map>
#include <regex>
#include <set>
#include <thread>

#include "Logger.hpp"
#include "lib/json.hpp"

namespace Zest {

    namespace fs = std::filesystem;

    // Few, so that the commands still get their share of the disk
    static constexpr size_t FLUSH_THREADS = 4;

    ShardManager::ShardManager(Settings& baseSettings, int numShardsCount)
        : settings(baseSettings),
          flushingPath(baseSettings.DbPath / "shards" / "flushing"),
          numShards(numShardsCount),
          threadPool(std::make_unique<ThreadPool>(std::thread::hardware_concurrency() > 0 ? std::thread::hardware_concurrency() : 8)),
          syncPool(static_cast<size_t>(numShardsCount)) {
        for (int i = 0; i < this->numShards; ++i) {
            this->shards.push_back(std::make_unique<Shard>(baseSettings, i));
        }
    }

    ShardManager::~ShardManager() {
        this->stop();
    }

    int ShardManager::getShardId(const std::string& key) const {
        auto hash = this->hashFunction(key);
        return static_cast<int>(hash % static_cast<unsigned int>(this->numShards));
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

    ResultType ShardManager::getBy(ValidationRule& valid) {
        if (valid.limit != UINT_MAX) {
            nlohmann::json rows = nlohmann::json::array();
            ValidationRule page = valid;
            // An empty page means the end to the client: go on if every key of this one was deleted before it was read
            while (rows.empty()) {
                std::vector<std::string> keys = this->firstMatchingKeys(page, &PerfMonitoring::addGetByStats);
                if (keys.empty()) {
                    break;
                }
                for (const auto& key : keys) {
                    ResultType r = this->peek(key);
                    if (r.code == ResultType::Code::Success) {
                        rows.push_back(nlohmann::json::object({ { key, std::move(r.response) } }));
                    }
                }
                page.startAfter(keys.back());
            }
            return { ResultType::Code::Success, rows.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), static_cast<long long>(rows.size()) };
        }

        // The shards share this counter to respect the limit together; it lives on this stack frame, which outlives
        // every task since the futures are all waited for below
        std::atomic<unsigned int> globalCount(0);
        valid.globalMatchCount = &globalCount;

        std::vector<std::future<ResultType>> futures;

        for (auto& shard : this->shards) {
            Shard* rawShard = shard.get();

            futures.push_back(threadPool->enqueue([rawShard, &valid]() { return rawShard->getBy(valid); }));
        }

        // Each shard returns a JSON array: concatenate their contents rather than parsing and re-serialising them
        std::string merged = "[";
        long long totalMatches = 0;
        for (auto& f : futures) {
            ResultType r = f.get();
            if (r.code == ResultType::Code::Success && r.response.size() > 2) {
                if (merged.size() > 1) {
                    merged += ',';
                }
                merged.append(r.response, 1, r.response.size() - 2);
                totalMatches += r.affectedRows;
            }
        }
        merged += ']';
        valid.globalMatchCount = nullptr;
        return { ResultType::Code::Success, std::move(merged), totalMatches };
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

        std::atomic<unsigned int> globalCount(0);
        valid.globalMatchCount = &globalCount;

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
        valid.globalMatchCount = nullptr;
        if (valid.limit != UINT_MAX && totalUpdated > static_cast<long long>(valid.limit)) {
            totalUpdated = static_cast<long long>(valid.limit);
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

        std::atomic<unsigned int> globalCount(0);
        valid.globalMatchCount = &globalCount;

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
        valid.globalMatchCount = nullptr;
        if (valid.limit != UINT_MAX && totalDeleted > static_cast<long long>(valid.limit)) {
            totalDeleted = static_cast<long long>(valid.limit);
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
        const std::vector<std::string> keys = this->firstMatchingKeys(valid, &PerfMonitoring::addKeysStats);
        return { ResultType::Code::Success, nlohmann::json(keys).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), static_cast<long long>(keys.size()) };
    }

    void ShardManager::flush() {
        if (this->keepWAL) {
            return;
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
                ok = shard->getWAL().moveTo(target / std::to_string(shard->getShardId()) / "WAL") && ok;
                ok = shard->pushIndex() && ok;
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
            return;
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
    }

    void ShardManager::stop() {
        this->flush();
        for (auto& shard : this->shards) {
            shard->stop();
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

    void ShardManager::replayAllWAL(const std::function<std::string(const std::string&)>& execCmdFunc) {
        std::vector<fs::path> unfinished; // the oldest flush first
        std::error_code ec;
        for (auto it = fs::directory_iterator(this->flushingPath, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
            unfinished.push_back(it->path());
        }
        std::sort(unfinished.begin(), unfinished.end());

        std::vector<WalEntry> allWalEntries;

        for (auto& shard : this->shards) {
            std::vector<WalEntry> cmds;
            bool whole = true; // as in a single file, nothing is replayed after a damaged record
            for (const fs::path& flush : unfinished) {
                whole = whole && WAL::read(flush / std::to_string(shard->getShardId()) / "WAL", cmds);
            }
            if (whole) {
                std::vector<WalEntry> current = shard->getWAL().getCmds();
                cmds.insert(cmds.end(), std::make_move_iterator(current.begin()), std::make_move_iterator(current.end()));
            }

            allWalEntries.insert(allWalEntries.end(), std::make_move_iterator(cmds.begin()), std::make_move_iterator(cmds.end()));
        }

        // The sequence numbers are global: sorting merges the shards back into the order the writes happened
        std::stable_sort(allWalEntries.begin(), allWalEntries.end(), [](const WalEntry& a, const WalEntry& b) { return a.seq < b.seq; });
        if (!allWalEntries.empty()) {
            WAL::advanceSequence(allWalEntries.back().seq + 1);
        }

        this->keepWAL = true;
        for (const auto& entry : allWalEntries) {
            ZestLog(LogLevel::Debug, std::format("WAL replay command: {}", entry.cmd));
            std::string result = execCmdFunc(entry.cmd);
            ZestLog(LogLevel::Debug, std::format("WAL replay result: {}", result));
        }
        this->keepWAL = false;

        this->flush();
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
