#pragma once

#include <condition_variable>
#include <functional>
#include <memory>
#include <shared_mutex>
#include <thread>

#include "IndexManager.hpp"
#include "JsonIndex.hpp"
#include "LRUCache.hpp"
#include "PerfMonitoring.hpp"
#include "Settings.hpp"
#include "StorageManager.hpp"
#include "WAL.hpp"

namespace Zest {

    /// Appends `text` to `out` as a JSON string. False, without a change, if it is not UTF-8.
    bool appendIfUtf8(std::string& out, std::string_view text);
    /// Same, with the bytes that are not UTF-8 replaced.
    void appendJsonString(std::string& out, std::string_view text);
    /// Appends a value to `out`: a JSON string, or `{"base64":"..."}` if it is not UTF-8.
    void appendJsonValue(std::string& out, std::string_view value);
    std::string toBase64(std::string_view bytes);
    /// The bytes behind `text`, written by toBase64().
    std::string fromBase64(std::string_view text);

    /// `text`, an integer, plus `delta` as the response; NotAnInteger or IntegerOverflow otherwise.
    ResultType addInteger(std::string_view text, int64_t delta);

    /// One partition of the keyspace: a self-contained storage engine with its own index, value segments, cache, WAL,
    /// statistics and compactor thread, under `<DbPath>/shards/<id>/`.
    ///
    /// `readMtx` is shared by reads and taken exclusively by writes, so a read-modify-write (incr, setnx, cas) is atomic
    /// on its shard. The shard does not write its WAL: ZestDB logs each write once it succeeded.
    class Shard {
    public:
        /// Opens or creates the shard's files, checks the index against the segments, warms the cache and starts the compactor.
        /// Throws if the INDEX is missing but not the values. With `cleanStop` (the last stop left everything on disk, so no crash
        /// can explain it), also throws if the INDEX or a segment is missing or cut.
        Shard(Settings& baseSettings, int shardIdNum, bool cleanStop = false);
        /// Stops the compactor and flushes the data.
        ~Shard();

        /// Value of `key` from the cache, or from disk (then cached). KeyNotFound for a missing or expired key.
        ResultType get(const std::string& key);
        /// Stores `value`; `expiresAt` is an absolute date in ms, 0 for no expiry.
        /// With `returnOld`, `response` holds the value it replaced, empty if there was none.
        ResultType set(const std::string& key, const std::string& value, uint64_t expiresAt = 0, bool returnOld = false);
        /// Value of `key` without adding it to the cache, for the bulk reads, which would evict the keys read often.
        /// `readAt` receives where the value is stored, unless it came from the cache.
        ResultType peek(const std::string& key, IndexEntry* readAt = nullptr);
        /// Appends a tombstone for `key`. KeyNotFound if it does not exist.
        /// With `expected`, deletes it only if its value equals it; ValueMismatch otherwise.
        /// With `returnOld`, `response` holds the deleted value.
        ResultType del(const std::string& key, const std::string* expected = nullptr, bool returnOld = false);

        /// Sets or (with 0) removes the expiry date of an existing key, without rewriting its value.
        /// With `returnValue`, `response` holds its value.
        ResultType setTTL(const std::string& key, uint64_t expiresAt, bool returnValue = false);
        /// Seconds before `key` expires, rounded up, as the response: `-1` without expiry, `-2` if it does not exist.
        ResultType getTTL(const std::string& key);

        /// The matching keys and their values, whatever `valid.limit`, as a JSON array of `{key: value}` objects.
        /// PayloadTooLarge once the reply that `valid` counts is too large.
        ResultType getBy(const ValidationRule& valid);
        /// Adds `{key: value}` to `reply`, a JSON array without its end. False if the reply that `rule` counts is then too large.
        static bool addRow(ResultType& reply, const std::string& key, const std::string& value, const ValidationRule& rule);
        /// Writes `value` to the first `valid.limit` matching keys. `affectedRows` is the number of keys written.
        ResultType setBy(ValidationRule& valid, const std::string& value);
        /// Deletes the first `valid.limit` matching keys. `affectedRows` is the number of keys deleted.
        ResultType delBy(ValidationRule& valid);

        /// Adds `delta` to the integer stored at `key` (a missing key counts as 0) and returns the new value as the response.
        /// `expiresAt` receives the key's expiry date, which is kept, so the caller can log it.
        ResultType incr(const std::string& key, int64_t delta, uint64_t& expiresAt);
        /// Stores `value` only if `key` does not exist (an expired key counts as absent); KeyExists otherwise.
        ResultType setnx(const std::string& key, const std::string& value, uint64_t expiresAt = 0);
        /// Writes `value` to an existing key and keeps its expiry date, returned in `expiresAt` so the caller can log it.
        /// KeyNotFound if the key does not exist (it is never created). Used by setby, which must not touch the TTL.
        ResultType replace(const std::string& key, const std::string& value, uint64_t& expiresAt);
        /// Replaces the value of `key` only if it equals `expected`; ValueMismatch otherwise. The expiry date is kept and returned in `expiresAt`.
        /// `readAt`: where peek() read `expected`; if the value is still there, it is not read again.
        ResultType cas(const std::string& key, const std::string& expected, const std::string& value, uint64_t& expiresAt, const IndexEntry* readAt = nullptr);

        /// `"true"` or `"false"` as the response, from the index only (no value is read).
        ResultType exists(const std::string& key);
        /// Calls `visit(key, date)` with the live keys that have an expiry date, under the write order lock. The writes go on
        /// between two pages of keys: the caller follows them on its own.
        void forEachExpiry(const std::function<void(const std::string& key, uint64_t expiresAt)>& visit);
        /// Number of live keys matching `valid` from the index only.
        size_t count(const ValidationRule& valid);

        /// Live keys matching `valid`; with `valid.limit`, the `limit` smallest ones, unsorted.
        /// `addStats` is the command to count the call as, null for none (setby / delby with a limit).
        using AddStats = void (PerfMonitoring::*)(bool isCacheMiss, double latency);
        std::vector<std::string> matchingKeys(const ValidationRule& valid, AddStats addStats = nullptr);

        /// Keeps one JSON index for each entry of `wanted`: builds the new ones, which reads the values of their prefix, and drops
        /// the others. No write may run meanwhile.
        void setJsonIndexes(const std::vector<JsonIndexSettings>& wanted);
        /// JsonIndex::find() in the index of `wanted`. Some of the keys may no longer exist.
        std::vector<std::string> findJson(const JsonIndexSettings& wanted, std::string_view value, const ValidationRule& rule);

        /// fsyncs the segments and the index. The requests go on meanwhile: only the writes made before the call are sure to be
        /// on disk. @return false if either failed.
        bool flushData();
        /// flushData() in two steps, the first one without waiting for the disk (see IndexManager::push()).
        bool pushIndex();
        bool syncData();
        /// Moves the live values out of the mostly dead segments, rewrites the index, then deletes the segments nothing points to.
        /// The requests go on meanwhile: `readMtx` is only taken to update the index and to delete the files, and never during an
        /// fsync unless the new INDEX could not be written.
        void compact();
        /// Bytes written to the segments that no live key points to any more (overwritten, deleted or expired values).
        uint64_t deadBytes();
        /// Number of keys, expired ones included until the next compaction (see IndexManager::size()).
        size_t keyCount();
        /// Number of live keys for which `matches` returns true.
        size_t countKeys(const std::function<bool(const std::string& key)>& matches);
        /// Bytes of segment data the live keys point to.
        uint64_t liveBytes();
        /// Bytes written to the segments, live or dead.
        uint64_t storedBytes();
        /// Memory the index takes, in bytes.
        uint64_t indexMemory();
        /// See IndexManager::hasRoom().
        bool hasRoom(const std::string& key);
        /// Number of keys in the LRU cache, and its capacity.
        size_t cacheEntries();
        unsigned int cacheCapacity();

        /// Number of compactions run since startup.
        uint64_t compactions() const {
            return this->compactionCount.load();
        }

        /// Stops the compactor thread and flushes the data. Safe to call twice.
        void stop();

        /// Held in shared mode by archiving, so no compaction deletes the files before they are linked (or zipped, without links).
        std::shared_mutex& compactionMutex() {
            return this->compactionMtx;
        }

        int getShardId() const {
            return this->shardId;
        }

        PerfMonitoring& getPerfMonitoring() {
            return this->perfMonitor;
        }

        WAL& getWAL() {
            return *this->wal;
        };

        /// For ShardManager::transact(), which holds it on every shard of the transaction while it uses the methods below.
        std::unique_lock<std::shared_mutex> lockData() {
            return std::unique_lock<std::shared_mutex>(this->readMtx);
        }

        /// Reads a value from the cache or the disk, and its expiry date; the caller holds `readMtx`.
        ResultType readLocked(const std::string& key, uint64_t& expiresAt, IndexEntry* readAt = nullptr);
        /// Where the value of `key` is, from the index only, with INVALID_SEGMENT_ID if it does not exist; the caller holds `readMtx`.
        IndexEntry findLocked(const std::string& key);
        /// Writes a value to the segments, where nothing points to it until applyLocked(). The segment id of the entry is
        /// INVALID_SEGMENT_ID if the write failed. The caller holds `readMtx` exclusively.
        IndexEntry storeLocked(const std::string& key, const std::string& value, uint64_t expiresAt);
        /// Makes a stored value the one of its key; the caller holds `readMtx` exclusively.
        void applyLocked(const IndexEntry& entry, const std::string& value);
        /// Deletes `key`. @return false if it does not exist. The caller holds `readMtx` exclusively.
        bool removeLocked(const std::string& key);

        /// Held by ZestDB from a write to its WAL record, so the records of this shard are numbered in the order the
        /// writes were applied. Never held while a trigger runs.
        std::mutex& writeOrderMutex() {
            return this->writeOrderMtx;
        }

        StorageManager& getStorageManager() {
            return *this->storageManager;
        }

        /// Applies new settings (cache size, intervals...); the shard's own paths are kept.
        void reloadSettings(Settings& set);

        Settings settings; // a copy whose DbPath is the shard's folder, not the database's
        int shardId;
        PerfMonitoring perfMonitor;

    private:
        /// Creates the folder and files if needed, opens the components and starts the compactor thread.
        void boot(bool cleanStop);
        /// Warms the cache with up to `CacheSize` values on startup.
        void fillCache();
        /// First half of compact(): copies the live values of the segments before `current` that are less than half live to the
        /// segment being written, then points the index to the copies. @return the segments before `current` that had live values.
        std::unordered_set<uint32_t> moveLiveValues(uint32_t current, unsigned long segSize);
        /// Syncs the WAL and stops the writes as long as the returned lock lives: every change is then in the WAL on disk. An
        /// empty lock if the sync failed.
        std::unique_lock<std::mutex> settleWAL();
        /// pushIndex() once the WAL is settled, if at least `size` bytes wait for it.
        void pushSettled(size_t size);
        /// Drops the expired keys from the JSON indexes.
        void pruneJsonIndexes();
        /// Writes a value; the caller holds `readMtx` exclusively.
        ResultType writeLocked(const std::string& key, const std::string& value, uint64_t expiresAt);

        std::unique_ptr<WAL> wal;
        std::unique_ptr<IndexManager> indexManager;
        std::unique_ptr<StorageManager> storageManager;
        std::unique_ptr<LRUCache> cache;
        std::vector<JsonIndex> jsonIndexes; // guarded by `readMtx`

        std::shared_mutex readMtx;       // shared by reads, exclusive for writes and the short steps of a compaction
        std::shared_mutex compactionMtx; // exclusive during compaction, shared while an archive needs the files
        std::mutex writeOrderMtx;        // taken before `readMtx`, by everything that changes the index

        std::atomic<bool> isStopped = false;
        std::atomic<uint64_t> compactionCount = 0;
        std::mutex compactorThreadMtx;
        std::condition_variable_any threadCV;
        std::jthread compactorThread;
    };

} // namespace Zest
