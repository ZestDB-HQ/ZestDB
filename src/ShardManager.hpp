#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <vector>

#include "KeyHash.hpp"
#include "Settings.hpp"
#include "Shard.hpp"
#include "ThreadPool.hpp"

namespace Zest {

    /// `check` or a write of one key, already parsed: a command, or a part of a transaction (`multi`).
    struct TransactionOp {
        // Ordered: the predicates below use ranges
        enum class Kind {
            Check,
            CheckAbsent,
            Set,
            GetSet,
            SetNx,
            Cas,
            Incr,
            JsonSet,
            JsonDel,
            JsonIncr,
            Expire, // `persist` too, without a date
            GetEx,
            Del,
            GetDel,
            DelIf
        };
        Kind kind = Kind::Check;
        std::string key = "";
        std::string value = "";               // the new one; transact() computes it for Incr and the Json kinds
        std::string expected = "";            // for Check, Cas and DelIf
        uint64_t expiresAt = 0;               // in ms, 0 for none; Cas, Incr and the Json kinds keep the one of the key
        int64_t delta = 1;                    // for Incr and JsonIncr
        std::vector<std::string> path = {};   // for the Json kinds
        std::string part = "";                // the JSON to put at `path`: given for JsonSet, computed for JsonIncr
        std::optional<std::string> base = {}; // the document that `value` was computed from
        bool isNew = false;                   // `value` was just computed: the `before` triggers have not seen it

        bool writesValue() const {
            return this->kind >= Kind::Set && this->kind <= Kind::JsonIncr;
        }

        bool editsJson() const {
            return this->kind >= Kind::JsonSet && this->kind <= Kind::JsonIncr;
        }

        bool changesTTL() const {
            return this->kind == Kind::Expire || this->kind == Kind::GetEx;
        }

        bool deletes() const {
            return this->kind >= Kind::Del;
        }

        /// True if the key must be in the state it expects: another client that changed it is a conflict.
        bool isConditional() const {
            return this->kind <= Kind::CheckAbsent || this->kind == Kind::SetNx || this->kind == Kind::Cas || this->kind == Kind::DelIf;
        }
    };

    /// Reads `pointer` into the path of `op`, one of the Json kinds, and checks the JSON of a JsonSet.
    ResultType::Code setPointer(TransactionOp& op, std::string_view pointer);
    /// Sets the value of `op`, one of the Json kinds, to `document` once changed.
    ResultType editJson(const std::string& document, TransactionOp& op);
    /// The WAL record of a write: `s key "value"`, or `setexat key <ms> "value"` when it has an expiry date.
    std::string setCommand(const std::string& key, const std::string& value, uint64_t expiresAt);
    /// The WAL record of a TTL change: `expireat key <ms>`, or `persist key` without a date.
    std::string ttlCommand(const std::string& key, uint64_t expiresAt);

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

        ResultType setTTL(const std::string& key, uint64_t expiresAt, bool returnValue = false);
        ResultType getTTL(const std::string& key);

        /// Runs getBy on every shard in parallel and merges their JSON arrays, in no particular order.
        /// With a limit, the `limit` smallest matching keys, sorted; with `reverse`, sorted too, the largest first. PayloadTooLarge past MAX_REPLY_SIZE.
        /// ReadFailed, with the other entries, if a value cannot be read.
        ResultType getBy(const ValidationRule& valid);
        /// Like getBy() with a limit, for the keys of a JSON index whose field holds `value` (see JsonIndex::normalize()).
        ResultType findJson(const JsonIndexSettings& index, const std::string& value, const ValidationRule& valid);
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
        /// `check` accepts or refuses each document computed for a Json op. With `review`, nothing is applied and the code is
        /// ValueMismatch when there are such documents (`isNew`): call it again once the triggers have seen them.
        ResultType::Code transact(std::vector<TransactionOp>& ops, const std::function<ResultType::Code(const std::string& key, const std::string& record)>& log, std::vector<ResultType>& results,
                                  const std::function<ResultType(const TransactionOp&)>& check = {}, bool review = false);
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

        /// The sorted matching keys of every shard, at most `valid.limit` of them (the smallest ones, or the largest first with `reverse`).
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
        /// Runs `list` on every shard in parallel. @return the first `rule.limit` keys of all, in the order of `rule`.
        std::vector<std::string> mergeKeys(const ValidationRule& rule, const std::function<std::vector<std::string>(Shard&)>& list);
        /// The entries of the keys that `list` gives for a rule, but those whose value `accept` refuses, as a sorted JSON array. It
        /// goes on after these keys if none is left.
        ResultType readFirst(const ValidationRule& valid, const std::function<std::vector<std::string>(const ValidationRule&)>& list, const std::function<bool(const std::string&)>& accept = {});
        /// Shard::setJsonIndexes() on every shard in parallel.
        void setJsonIndexes();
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
