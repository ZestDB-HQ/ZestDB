#pragma once

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_set>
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
        /// @param isStored  tells whether the value of an entry is in its segment: the records that point to a missing one are ignored.
        IndexManager(Settings& set, const std::function<bool(const IndexEntry&)>& isStored = {});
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

        /// Calls `visit` with the live entries in key order, a page at a time. The index is only locked while a page is read,
        /// so a key that changes meanwhile comes with its old location or the new one.
        void forEachPage(const std::function<void(std::vector<IndexEntry>&)>& visit);

        /// Rewrites the INDEX file with one record per live key, through `INDEX.tmp` and a rename, and drops expired keys from memory.
        /// The other calls go on meanwhile: what they change is added to the new file before the rename.
        /// @param syncValues  called before the new file is synced, with the segments it points to: their values must be on disk first.
        /// @return these segments, or nothing if the new file could not be written: the current one is then kept.
        std::optional<std::unordered_set<uint32_t>> compact(const std::function<bool(const std::unordered_set<uint32_t>&)>& syncValues = {});

        /// push(), then sync(). @return false if either failed.
        bool flush();
        /// Writes the buffered records to the INDEX file, without waiting for the disk. @return false if the write failed.
        bool push();
        /// fsyncs the INDEX file, for the records pushed since the last sync. The other calls go on meanwhile.
        /// @return false if the sync failed.
        bool sync();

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
        std::mutex fileMtx; // taken before `mtx`: held by a whole sync(), and by compact() while it replaces the file
        Settings& settings;

        KeyTree memoryTree;

        bool canPush = false;                 // records were appended since the last push()
        bool canSync = false;                 // records were pushed since the last fsync
        std::atomic<uint64_t> liveSize = 0;   // sum of the sizes in memoryTree, changed under `mtx`
        std::atomic<uint64_t> treeMemory = 0; // memoryTree.memory(), changed under `mtx`

        /// What append() wrote since compact() started to write the new file.
        struct Changes {
            std::string records;
            size_t pushed = 0; // how many of these bytes push() has written
            size_t synced = 0; // how many of these bytes sync() has synced: the WAL may have forgotten them
        };

        std::optional<Changes> changes; // set while compact() writes the new file

        /// Replays the INDEX file into memory. A record whose checksum fails is skipped up to the next valid one,
        /// and an unreadable tail (a record cut by a crash) is truncated. A crash can also keep a record but not its value:
        /// the key then keeps its previous record.
        void loadIndexIntoMemory(const std::function<bool(const IndexEntry&)>& isStored);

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
