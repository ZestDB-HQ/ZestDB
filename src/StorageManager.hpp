#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "DataSegment.hpp"
#include "IndexManager.hpp"
#include "Settings.hpp"

namespace Zest {

    /// The value files of one shard: a set of DataSegment, only the latest of which receives writes.
    /// It knows nothing about keys; the IndexManager maps each key to the location this class returns.
    class StorageManager {
    public:
        /// Opens every `<DbPath>/seg/<id>.seg` file, or creates segment 1 in an empty folder. Throws if one cannot be opened:
        /// its keys would be dropped from the index, as if their values had been lost.
        StorageManager(Settings& set);

        /// Writes `value` to the current segment, zstd-compressed when that makes it smaller, opening a new segment when it is full.
        /// @return the location (segment, offset, stored size, CRC-32 of the stored bytes) with an empty key, or
        /// `INVALID_SEGMENT_ID` if the write failed.
        IndexEntry append(const std::string& value);

        /// Reads, checks and decompresses the value at `entry`'s location, or returns nothing if the segment does
        /// not exist, the read fails, the bytes do not match `entry.valueCrc` or the decompression fails.
        std::optional<std::string> read(const IndexEntry& entry);

        /// Appends the stored bytes of `entry` again, as they are, to the current segment. It only opens a new segment if
        /// `mayOpen`: that changes the list of segments, which the reads use without `mtx`.
        /// @return the location like append(), or `INVALID_SEGMENT_ID` if the value cannot be read or does not fit.
        IndexEntry copy(const IndexEntry& entry, bool mayOpen);

        /// True if `entry` points inside the written part of an existing segment (used to drop index entries left by a crash).
        bool contains(const IndexEntry& entry) const;

        /// Closes and deletes every segment before `end` whose id is not in `used` (called by compaction). One that cannot be
        /// deleted stays open, for the next call: on Windows, another program may be reading it.
        void removeUnusedSegments(const std::unordered_set<uint32_t>& used, uint32_t end = INVALID_SEGMENT_ID);

        /// fsyncs every segment that was written to, or only those of `ids`. @return false if one of them failed.
        bool flush(const std::unordered_set<uint32_t>* ids = nullptr);

        /// Bytes written to all the segments, live or dead.
        uint64_t totalBytes();

        /// Id of the segment that receives the writes.
        uint32_t currentSegmentId() const;

    private:
        /// Loads the existing segments and finds the latest one.
        void boot();

        /// Writes the already compressed bytes to the current segment, opening a new one when they do not fit, if `mayOpen`.
        IndexEntry appendStored(const std::string& value, bool mayOpen);

        /// Makes a new segment the current one; the caller holds `mtx`. Null if its file cannot be created (too many open
        /// files...): the write is then refused, and the next one tries again.
        DataSegment* openNextSegment();

        /// The bytes at `entry`'s location, or an empty string if they cannot be read or do not match `entry.valueCrc`.
        std::string readStored(const IndexEntry& entry);

        /// Writes to `seg` and turns the offset it returns into a location.
        IndexEntry appendToSegment(DataSegment* seg, const std::string& value);

        std::unordered_map<uint32_t, std::shared_ptr<DataSegment>> segments; // shared with a flush, which goes on if one is removed
        std::atomic<uint32_t> latestSegmentId;
        std::mutex mtx; // guards the segment map against append and compaction
        Settings& settings;
    };

} // namespace Zest
