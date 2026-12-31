#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <vector>

#include "Settings.hpp"

namespace Zest {

    /// One WAL record: the command to replay and its global sequence number.
    struct WalEntry {
        std::string cmd;
        uint64_t seq;
    };

    /// Write-ahead log of one shard.
    ///
    /// Each write appends the command that reproduces its effect (`s k "v"`, `setexat ...`, `d k`, or a `multi` of them) before it is
    /// acknowledged; on startup the records of every shard are merged by sequence number and replayed. A flush
    /// moves the file away, syncs the index and segments, then deletes it (see ShardManager::flush()).
    ///
    /// The file starts with `ZWAL` and a version byte. Record format: `uint32 length`, `uint32 crc`, the command,
    /// `uint64 sequence`; the CRC-32 covers the length, the command and the sequence.
    class WAL {
    public:
        /// Size of a WAL without any record: `ZWAL` and the version byte.
        static constexpr size_t HEADER_SIZE = 5;

        /// Opens (or creates) the WAL file in append mode.
        WAL(Settings& set, std::filesystem::path walPath);
        /// Writes the records left, without an fsync.
        ~WAL();

        /// Moves the file to `target` and goes on with an empty one, if it holds records. The moved records are as safe as after
        /// a sync(). @return false if they could not be synced or moved: they are then still in the current file.
        bool moveTo(const std::filesystem::path& target);

        /// Appends one record. It is buffered: call sync() before acknowledging the write.
        /// @param seq  receives the record's sequence number, if not null.
        /// @return false if the file is not open or the write failed.
        bool append(const std::string& cmd, uint64_t* seq = nullptr);

        /// Pushes the records appended before the call to the file, with an fsync when `fsyncOnWrite` is set. The appends go on
        /// during the fsync, and the calls made meanwhile share the next one (group commit). @return false if the write failed.
        bool sync();

        /// True if records are not synced yet, even if a sync() is running for them.
        bool needsSync() const {
            return this->synced < this->appended;
        }

        /// Reads every record of the file up to the first one that is cut by a crash or fails its checksum. What follows is cut
        /// from the file by the next append(), sync() or moveTo().
        /// @param whole  receives whether it read the whole file, if not null.
        std::vector<WalEntry> getCmds(bool* whole = nullptr);
        /// Adds the records of the file at `path` to `entries`, as getCmds() does. A missing file has none. Throws if it cannot
        /// be opened: going on without its records would lose them.
        /// @return false if the reading stopped before the end of the file.
        static bool read(const std::filesystem::path& path, std::vector<WalEntry>& entries);

        /// True if whole records follow the first damaged one in the file at `path`: a crash leaves none after the record it cut.
        /// Any record counts if the file was not read at all (`wasRead` is false).
        static bool holdsLostRecords(const std::filesystem::path& path, bool wasRead);

        /// Makes the next sequence numbers start at `next` or above, so new records come after the replayed ones.
        static void advanceSequence(uint64_t next);
        /// The sequence number the next record will get.
        static uint64_t nextSequence();
        /// Takes the next sequence number for an event that is not in the WAL.
        static uint64_t takeSequence();

    private:
        Settings& settings;
        std::fstream wal;
        std::filesystem::path WalPath;
        std::mutex mtx;
        bool hasRecords = false;            // the file holds records
        std::atomic<uint64_t> appended = 0; // records appended so far
        std::atomic<uint64_t> synced = 0;   // how many of them are synced
        uint64_t failed = 0;                // how many the last failed sync() was for
        bool syncing = false;               // a sync() runs its fsync, without `mtx`: the file must not be moved
        std::condition_variable syncDone;
        std::string pending;            // the records not in the file yet, kept there until a write succeeds
        std::uintmax_t writtenSize = 0; // size of the file up to its last whole record
        bool torn = false;              // the file may go on after `writtenSize`, with a part of a record (full disk, crash)

        /// Opens the file, emptied if it has no whole header. If it cannot, `wal` stays closed.
        void open();
        /// Moves `pending` to the file, after a cut to `writtenSize` if it is torn.
        bool writePending();
    };

} // namespace Zest
