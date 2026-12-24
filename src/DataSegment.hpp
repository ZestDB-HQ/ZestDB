#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>

#include "Settings.hpp"

namespace Zest {

    /// One append-only value file, `<DbPath>/seg/<id>.seg`.
    /// Values are written one after the other and never modified; the index records where each one starts and how long it is.
    /// Small writes wait in `pending` and go to the file together. Reads take no lock, except for a value still in `pending`.
    /// A segment is full once its size reaches `SegSize`, and the StorageManager then opens the next one.
    class DataSegment {
    public:
        /// Opens (or creates) the segment file and positions the write offset at its end.
        DataSegment(Settings& set, uint32_t segmentId);
        /// Writes what is still in memory and closes the file.
        ~DataSegment();
        DataSegment(const DataSegment&) = delete;
        DataSegment& operator=(const DataSegment&) = delete;

        /// Appends `value` at the end of the segment.
        /// @return the offset where it starts, or `SegSize + 1` when it does not fit or the write failed.
        unsigned long write(const std::string& value);

        /// Reads `size` bytes at `offset`.
        /// @return the bytes, or an empty string when the read fails or comes back short.
        std::string read(unsigned long offset, unsigned int size);

        /// True once the segment holds `SegSize` bytes or more.
        bool isFull() const;

        uint32_t getSegmentId() const;

        /// Current size of the segment, which is where the next value will be written.
        unsigned long getWritePosition() const;

        /// Writes what is still in memory and fsyncs the file if something was written since the last flush. The reads and the
        /// writes go on during the fsync. @return false if the data could not be synced.
        bool flush();

    private:
        /// Writes `pending` to the file; the caller holds `mtx`. On a failure `pending` is kept, to be written again later.
        bool writePending();

        uint32_t segmentId;
        std::atomic<unsigned long> currentOffset;
        Settings& settings;
        std::filesystem::path path;
        std::intptr_t file = -1; // the file descriptor, or the HANDLE on Windows; -1 (INVALID_HANDLE_VALUE) if it could not be opened

        std::mutex syncMtx;                       // held for a whole flush(): a second one waits until the data is on disk
        std::mutex mtx;                           // guards the writes and `pending`
        std::string pending;                      // the last bytes of the segment, not in the file yet
        std::atomic<unsigned long> pendingOffset; // where `pending` starts: everything before it is in the file

        bool canFlush = false; // something was written since the last fsync
    };

} // namespace Zest
