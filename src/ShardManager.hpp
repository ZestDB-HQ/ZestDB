#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <vector>

#include "KeyHash.hpp"
#include "Settings.hpp"
#include "Shard.hpp"
#include "ThreadPool.hpp"

namespace Zest {

    /// `check` or one write of a transaction (`multi`), already parsed.
    struct TransactionOp {
        enum class Kind {
            Check,
            CheckAbsent,
            Set,
            GetSet,
            Del,
            GetDel
        };
        Kind kind = Kind::Check;
        std::string key;
        std::string value;      // the new one, or the expected one for Check
        uint64_t expiresAt = 0; // in ms, 0 for none
        std::string record;     // the WAL record of a write
    };

    /// Owns the shards, sends each key to its shard, and runs the pattern commands on every shard in parallel.
    /// Single-key methods return their shard's result unchanged; see Shard for what each one does.
    class ShardManager {
    public:
        /// Opens `numShardsCount` shards under `<DbPath>/shards/` and a thread pool with one thread per hardware thread. Throws
        /// if a file of a shard is missing (see Shard) or cannot be opened.
        ShardManager(Settings& baseSettings, int numShardsCount);
        /// Flushes and stops every shard.
        ~ShardManager();

        ResultType get(const std::string& key);
        /// Like get(), but without caching the value.
        ResultType peek(const std::string& key, IndexEntry* readAt = nullptr);
        ResultType set(const std::string& key, const std::string& value, uint64_t expiresAt = 0, bool returnOld = false);
        ResultType del(const std::string& key, const std::string* expected = nullptr, bool returnOld = false);

        ResultType setTTL(const std::string& key, uint64_t expiresAt);
        ResultType getTTL(const std::string& key);

        /// Runs getBy on every shard in parallel and merges their JSON arrays, in no particular order.
        /// With a limit, the `limit` smallest matching keys, sorted. PayloadTooLarge past MAX_REPLY_SIZE.
        /// ReadFailed, with the other entries, if a value cannot be read.
        ResultType getBy(const ValidationRule& valid);
        /// Without a limit, runs setBy on every shard in parallel. With a limit, writes the `limit` smallest matching keys,
        /// so replaying the same command from the WAL of an earlier version picks the same keys.
        ResultType setBy(ValidationRule& valid, const std::string& value);
        /// Like setBy: parallel without a limit, the `limit` smallest matching keys with one.
        ResultType delBy(ValidationRule& valid);

        ResultType incr(const std::string& key, int64_t delta, uint64_t& expiresAt);
        ResultType setnx(const std::string& key, const std::string& value, uint64_t expiresAt = 0);
        ResultType replace(const std::string& key, const std::string& value, uint64_t& expiresAt);
        ResultType cas(const std::string& key, const std::string& expected, const std::string& value, uint64_t& expiresAt, const IndexEntry* readAt = nullptr);

        ResultType exists(const std::string& key);
        /// False if `key` is new and its shard has reached its part of `IndexMemory`.
        bool hasRoom(const std::string& key);
        /// Sum of every shard's count, as the response and `affectedRows`.
        ResultType count(const ValidationRule& valid);
        /// Sorted matching keys of every shard as a JSON array (the `limit` smallest ones with a limit). PayloadTooLarge past
        /// MAX_REPLY_SIZE.
        ResultType keys(const ValidationRule& valid);

        /// Moves the WALs to `<DbPath>/shards/flushing/`, flushes every shard in parallel, then deletes the moved WALs. The
        /// requests go on meanwhile: the writes only wait while the WALs are moved. If a step fails, all the moved WALs are kept
        /// until the next flush that succeeds, since the replay needs every shard's records to keep their global order.
        /// @return false if the WALs were kept.
        bool flush();
        /// flush(), then stops every shard and writes `shards/CLEAN`.
        void stop();
        /// Blocks the compaction of every shard for as long as the returned locks live (used while an archive copies the files).
        std::vector<std::shared_lock<std::shared_mutex>> pauseCompaction();
        /// Reads the WAL of every shard, with those that an unfinished flush left, replays all the records through `execCmdFunc` in sequence order, then flushes.
        /// If `execCmdFunc` throws or a WAL cannot be opened, this throws and the WALs stay as they are, for the next start.
        void replayAllWAL(const std::function<std::string(const std::string&)>& execCmdFunc);
        /// `stored` is the result of a read: Success if its value equals `expected`, KeyNotFound or ValueMismatch
        /// otherwise. With a null `expected`, Success if the key does not exist, KeyExists otherwise.
        static ResultType compare(ResultType stored, const std::string* expected);
        /// Runs `ops` in order as one change: nothing is applied unless every check passes and the reply fits in MAX_REPLY_SIZE.
        /// `log` gets the WAL record before anything is applied: WriteFailed cancels the transaction, any other code lets
        /// it go on and is returned. `results` receives one result per op, up to the one that stopped the transaction.
        ResultType::Code transact(const std::vector<TransactionOp>& ops, const std::function<ResultType::Code(const std::string& key, const std::string& record)>& log, std::vector<ResultType>& results);
        /// Appends `command` to the WAL of `key`'s shard (buffered, see syncWAL()).
        bool appendToWAL(const std::string& key, const std::string& command, uint64_t* seq = nullptr);
        /// The write order lock of `key`'s shard (see Shard::writeOrderMutex()).
        std::unique_lock<std::mutex> lockWrites(const std::string& key);
        /// The write order locks of every shard, taken in shard order, for a setby / delby logged as one record.
        std::vector<std::unique_lock<std::mutex>> lockAllWrites();
        /// Syncs the WAL of every shard. @return false if one of them failed.
        bool syncWAL();
        /// Syncs the WAL of `key`'s shard only.
        bool syncWAL(const std::string& key);

        /// The sorted matching keys of every shard, at most `valid.limit` of them (the smallest ones).
        std::vector<std::string> firstMatchingKeys(const ValidationRule& valid, Shard::AddStats addStats = nullptr);
        /// Applies new settings to every shard.
        void reloadSettings(Settings& set);

        const std::vector<std::unique_ptr<Shard>>& getShards() const {
            return this->shards;
        }

    private:
        /// Index of the shard that owns `key`.
        int getShardId(const std::string& key) const;
        /// Copies the file `wal` to `<DbPath>/damaged/` if it holds writes that the replay leaves out, before a flush deletes it.
        /// `wasRead`: see WAL::holdsLostRecords(). Throws if it cannot.
        void keepLostRecords(const std::filesystem::path& wal, int shardId, bool wasRead) const;
        /// Sets `hashKey` to the hash that finds the keys already in the shards.
        void chooseHash();

        Settings settings;
        bool keepWAL = false;               // the replay has not ended: the WALs still hold writes that no shard has
        std::filesystem::path flushingPath; // where flush() moves the WALs, in a folder named after the next sequence number
        std::filesystem::path cleanPath;    // `shards/CLEAN`, there from a stop that left everything on disk to the next start
        std::mutex flushMtx;                // held by a whole flush()
        int numShards;
        std::vector<std::unique_ptr<Shard>> shards;
        std::unique_ptr<ThreadPool> threadPool;
        ThreadPool syncPool; // for syncWAL(): the pattern commands of `threadPool` must not wait for the disk, nor make it wait
        KeyHash hashKey = KEY_HASHES.front();
    };

} // namespace Zest
