#pragma once

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <vector>

#include "KeyTree.hpp"
#include "Settings.hpp"

namespace Zest {

    /// Hard limit on key length; `MaxKeySize` can only lower it. It also bounds the key length read back from the INDEX file.
    static constexpr size_t MAX_KEY_SIZE = 256;
    /// Segment id of an entry that does not exist (lookup miss, failed write).
    static constexpr uint32_t INVALID_SEGMENT_ID = UINT32_MAX;
    static constexpr uint64_t INVALID_OFFSET = UINT64_MAX;

    /// Current time in milliseconds since the Unix epoch, the unit of every expiry date.
    inline uint64_t nowMs() {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
    }

    /// Where a key's value is stored, and when it expires. IndexManager.cpp turns it into an INDEX record and back.
    struct IndexEntry {
        std::string key;
        uint64_t offset;
        uint32_t segmentId;
        uint32_t size;
        bool isTombstone;       // a delete record: the key no longer exists
        uint64_t expiresAt = 0; // absolute date in ms, 0 for no expiry
        uint32_t valueCrc = 0;  // CRC-32 of the bytes stored in the segment

        /// True if the entry has an expiry date that is already past.
        bool isExpired(uint64_t now = nowMs()) const {
            return expiresAt != 0 && expiresAt <= now;
        }
    };

    /// The key index of one shard: every live key and its location, kept in memory, backed by the INDEX file.
    ///
    /// The INDEX file is an append-only log: a write appends the new location, a delete appends a tombstone, and loading
    /// replays the log in order, so the last record of a key wins. compact() rewrites it without the dead records.
    /// The file starts with `ZIDX` and a version byte, and each record carries a CRC-32 of its content.
    /// Lookups and scans only read memory. Expired keys stay in memory until the next compaction, but every read skips them.
    class IndexManager {
    public:
        /// Opens (or creates) the INDEX file, loads it into memory, then compacts it.
        IndexManager(Settings& set);
        ~IndexManager();

        /// Location of `key`, or an entry with `INVALID_SEGMENT_ID` if the key does not exist or has expired.
        IndexEntry search(const std::string& key);

        /// Records a new location for a key that exists (or a tombstone when `entry.isTombstone`); does nothing for an unknown key.
        void update(const std::string& key, const IndexEntry& entry);

        /// Records the location of `entry.key`, whether the key exists or not.
        void insert(const IndexEntry& entry);

        /// The first `limit` live entries, in key order.
        std::vector<IndexEntry> getAll(unsigned int limit = UINT_MAX);

        /// The first `rule.limit` live entries that match `rule`, in key order.
        std::vector<IndexEntry> findMatching(const ValidationRule& rule);

        /// Number of live keys that match `rule`, whatever its limit.
        size_t count(const ValidationRule& rule = {});

        /// The first `rule.limit` live keys that match `rule`, in order.
        std::vector<std::string> keys(const ValidationRule& rule = {});

        /// Rewrites the INDEX file with one record per live key, through `INDEX.tmp` and a rename, and drops expired keys from memory.
        /// If the new file cannot be written, the current one is kept.
        /// @return the live entries, which tell the shard which segments are still used.
        std::vector<IndexEntry> compact();

        /// fsyncs the INDEX file if records were appended since the last flush. @return false if the sync failed.
        bool flush();

        /// Bytes of segment data the index points to. Expired keys count until the next compaction drops them.
        uint64_t liveBytes() const {
            return this->liveSize.load();
        }

        /// Memory the keys take, in bytes.
        uint64_t memory() const {
            return this->treeMemory.load();
        }

        /// True if `key` can be inserted within `IndexMemory`: always for a key that exists. Near the limit, it may first
        /// rebuild the tree to take back the memory of the deleted keys.
        bool hasRoom(const std::string& key);

        /// Number of keys in memory, without scanning them: expired keys count until the next compaction drops them.
        size_t size();

    private:
        std::filesystem::path indexPath;
        std::fstream index;
        std::mutex mtx;
        Settings& settings;

        KeyTree memoryTree;

        bool canFlush;                        // records were appended since the last fsync
        std::atomic<uint64_t> liveSize = 0;   // sum of the sizes in memoryTree, changed under `mtx`
        std::atomic<uint64_t> treeMemory = 0; // memoryTree.memory(), changed under `mtx`

        /// Replays the INDEX file into memory. A record whose checksum fails is skipped up to the next valid one,
        /// and an unreadable tail (a record cut by a crash) is truncated.
        void loadIndexIntoMemory();

        /// Sets `liveSize` and `treeMemory` from memoryTree; the caller holds `mtx`.
        void recomputeSizes();

        /// Appends a record to the INDEX file; the caller holds `mtx`.
        void append(const IndexEntry& entry);

        /// Calls `visit(key, location)` in order for each live key that matches `rule`, until it returns false; the caller holds `mtx`.
        template <typename Visitor>
        void forEachMatching(const ValidationRule& rule, Visitor&& visit) const;

        static IndexEntry toEntry(std::string_view key, const Location& loc);
        static Location toLocation(const IndexEntry& entry);
    };

} // namespace Zest
