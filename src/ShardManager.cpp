#include "ShardManager.hpp"

#include <algorithm>
#include <format>
#include <future>
#include <regex>
#include <thread>

#include "Logger.hpp"
#include "lib/json.hpp"

namespace Zest {

    ShardManager::ShardManager(Settings& baseSettings, int numShardsCount)
        : settings(baseSettings),
          numShards(numShardsCount),
          threadPool(std::make_unique<ThreadPool>(std::thread::hardware_concurrency() > 0 ? std::thread::hardware_concurrency() : 8)) {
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

    ResultType ShardManager::peek(const std::string& key) {
        return this->shards[static_cast<size_t>(this->getShardId(key))]->peek(key);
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

    ResultType ShardManager::cas(const std::string& key, const std::string& expected, const std::string& value, uint64_t& expiresAt) {
        int shardId = this->getShardId(key);
        return this->shards[static_cast<size_t>(shardId)]->cas(key, expected, value, expiresAt);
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
                page.startAfter(std::move(keys.back()));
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
        // With a limit, the parallel path would pick whichever keys each shard scans first, which differs from run to run.
        // The WAL logs this command as is, so the replay must touch the same keys: take the `limit` smallest ones.
        if (valid.limit != UINT_MAX) {
            long long updated = 0;
            for (const auto& key : this->firstMatchingKeys(valid)) {
                uint64_t expiresAt = 0;
                updated += this->replace(key, value, expiresAt).code == ResultType::Code::Success;
            }
            return { ResultType::Code::Success, "", updated };
        }

        std::atomic<unsigned int> globalCount(0);
        valid.globalMatchCount = &globalCount;

        std::vector<std::future<ResultType>> futures;

        for (auto& shard : this->shards) {
            Shard* rawShard = shard.get();

            futures.push_back(threadPool->enqueue([rawShard, &valid, &value]() { return rawShard->setBy(valid, value); }));
        }

        long long totalUpdated = 0;
        for (auto& f : futures) {
            ResultType r = f.get();
            if (r.code == ResultType::Code::Success) {
                totalUpdated += r.affectedRows;
            }
        }
        valid.globalMatchCount = nullptr;
        if (valid.limit != UINT_MAX && totalUpdated > static_cast<long long>(valid.limit)) {
            totalUpdated = static_cast<long long>(valid.limit);
        }
        return { ResultType::Code::Success, "", totalUpdated };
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
        std::vector<std::future<bool>> results;
        for (auto& shard : this->shards) {
            Shard* rawShard = shard.get();
            results.push_back(this->threadPool->enqueue([rawShard]() { return rawShard->flushData(); }));
        }
        bool ok = true;
        for (auto& result : results) {
            ok = result.get() && ok;
        }
        if (!ok) {
            ZestLog(LogLevel::Error, "ShardManager - a shard failed to flush, keeping every WAL");
            return;
        }
        this->clearAllWAL();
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

    void ShardManager::clearAllWAL() {
        for (auto& shard : this->shards) {
            shard->getWAL().clear();
        }
    }

    void ShardManager::replayAllWAL(const std::function<std::string(const std::string&)>& execCmdFunc) {

        std::vector<WalEntry> allWalEntries;

        for (auto& shard : this->shards) {
            std::vector<WalEntry> cmds = shard->getWAL().getCmds();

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

        this->flush();
    }

    bool ShardManager::syncWAL() {
        bool ok = true;
        for (auto& shard : this->shards) {
            ok = shard->getWAL().sync() && ok;
        }
        return ok;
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
