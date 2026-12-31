#include "WAL.hpp"

#include <atomic>
#include <cstring>
#include <format>
#include <iostream>
#include <sstream>
#include <string_view>
#include <utility>

#include "Checksum.hpp"
#include "File.hpp"
#include "Logger.hpp"

namespace Zest {

    namespace {
        constexpr std::string_view WAL_MAGIC("ZWAL\x01", WAL::HEADER_SIZE); // file header: format name and version
        constexpr size_t MAX_PENDING = 262144;                              // more records are written before the sync
        constexpr size_t MAX_KEPT_BUFFER = 65536;                           // a larger buffer is freed: there is one per shard
        constexpr size_t RECORD_OVERHEAD = 16;                              // the length, the checksum and the sequence number
        constexpr size_t MAX_CHECKED = size_t{ 1 } << 30;                   // bytes read to find a record after a damaged one

        uint32_t recordCrc(uint32_t size, std::string_view cmd, uint64_t seq) {
            uint32_t crc = crc32Of(std::string_view(reinterpret_cast<const char*>(&size), sizeof(size)));
            crc = crc32Of(cmd, crc);
            return crc32Of(std::string_view(reinterpret_cast<const char*>(&seq), sizeof(seq)), crc);
        }
    } // namespace

    // Shared by every shard: the sequence numbers order the records of all the WALs, so the replay can merge them
    static std::atomic<uint64_t> nextSeq{ 0 };

    WAL::WAL(Settings& set, std::filesystem::path walPath)
        : settings(set),
          WalPath(std::move(walPath)) {
        ZestLog(LogLevel::Info, "Opening WAL file...");
        this->open();
    }

    WAL::~WAL() {
        if (!this->pending.empty()) { // or the start may have failed: leave the file as it is
            this->writePending();
        }
    }

    void WAL::open() {
        std::string head(WAL_MAGIC.size(), '\0');
        std::ifstream in(this->WalPath, std::ios::binary);
        in.read(head.data(), static_cast<std::streamsize>(head.size()));
        in.close();
        std::error_code ec;
        const std::uintmax_t size = std::filesystem::file_size(this->WalPath, ec);
        // A header cut by a crash is written again, or the records after it would be unreadable. By the size of the file: one
        // that cannot be read now may hold records
        const bool isNew = ec || size < head.size();
        this->hasRecords = !isNew && size > head.size();

        if (isNew) {
            std::ofstream(this->WalPath, std::ios::binary | std::ios::trunc) << WAL_MAGIC;
        } else if (in && head != WAL_MAGIC) {
            ZestLog(LogLevel::Warning, std::format("WAL - {} has a damaged file header, reading its records anyway", this->WalPath.string()));
        }
        this->writtenSize = std::filesystem::file_size(this->WalPath, ec);
        this->wal.open(this->WalPath, std::ios::in | std::ios::out | std::ios::binary | std::ios::app);
        if (ec || !this->wal.is_open() || this->writtenSize < WAL_MAGIC.size()) {
            this->wal.close(); // append() and moveTo() try again
            ZestLog(LogLevel::Error, std::format("WAL - cannot open {}", this->WalPath.string()));
        }
    }

    bool WAL::writePending() {
        if (this->torn) {
            // A record cut in the middle of the file would hide those after it from the replay
            std::error_code ec;
            std::filesystem::resize_file(this->WalPath, this->writtenSize, ec);
            if (!ec) {
                this->wal.open(this->WalPath, std::ios::in | std::ios::out | std::ios::binary | std::ios::app);
            }
            if (ec || !this->wal.is_open()) {
                return false;
            }
            this->torn = false;
        }
        if (this->pending.empty()) {
            return true;
        }
        this->wal.write(this->pending.data(), static_cast<std::streamsize>(this->pending.size()));
        if (!this->wal.flush().good()) {
            this->wal.clear();
            this->wal.close();
            this->torn = true;
            return false;
        }
        this->writtenSize += this->pending.size();
        this->pending.clear();
        if (this->pending.capacity() > MAX_KEPT_BUFFER) {
            this->pending = std::string();
        }
        return true;
    }

    bool WAL::moveTo(const std::filesystem::path& target) {
        std::unique_lock<std::mutex> lock(this->mtx);
        this->syncDone.wait(lock, [this] { return !this->syncing; });
        if (!this->wal.is_open() && !this->torn) {
            this->open();
        }
        if (!this->hasRecords) {
            return this->wal.is_open();
        }
        if (this->needsSync()) {
            if (!this->writePending() || (this->settings.fsyncOnWrite && !sync_to_disk(this->WalPath))) {
                ZestLog(LogLevel::Error, "WAL::moveTo - Write failed");
                return false;
            }
            this->synced = this->appended.load();
        }
        this->wal.close();
        std::error_code ec;
        std::filesystem::create_directories(target.parent_path(), ec);
        std::filesystem::rename(this->WalPath, target, ec);
        this->open();
        if (ec) {
            ZestLog(LogLevel::Error, std::format("WAL - cannot move {}: {}", this->WalPath.string(), ec.message()));
        }
        return !ec && this->wal.is_open();
    }

    bool WAL::append(const std::string& cmd, uint64_t* seqOut) {
        std::lock_guard<std::mutex> lock(this->mtx);
        if (!this->wal.is_open() && !this->torn) {
            this->open();
        }
        if (this->torn ? !this->writePending() : !this->wal.is_open()) {
            ZestLog(LogLevel::Error, "WAL::append - the WAL cannot be written");
            return false;
        }
        this->hasRecords = true;

        uint32_t size = static_cast<uint32_t>(cmd.size());
        uint64_t seq = nextSeq.fetch_add(1);
        if (seqOut) {
            *seqOut = seq;
        }

        const uint32_t crc = recordCrc(size, cmd, seq);
        const size_t before = this->pending.size();
        this->pending.append(reinterpret_cast<const char*>(&size), sizeof(size));
        this->pending.append(reinterpret_cast<const char*>(&crc), sizeof(crc));
        this->pending += cmd;
        this->pending.append(reinterpret_cast<const char*>(&seq), sizeof(seq));
        this->appended++;

        if (this->pending.size() >= MAX_PENDING && !this->writePending()) {
            this->pending.resize(before); // this write is refused: it must not come back at the replay
            ZestLog(LogLevel::Error, "WAL::append - Write failed");
            return false;
        }
        return true;
    }

    bool WAL::sync() {
        std::unique_lock<std::mutex> lock(this->mtx);
        const uint64_t mine = this->appended;
        while (this->synced < mine) {
            if (this->syncing) {
                this->syncDone.wait(lock, [&] { return !this->syncing || this->synced >= mine || this->failed >= mine; });
                if (this->synced < mine && this->failed >= mine) {
                    return false; // not tried again: the system may have dropped the data, and a second fsync would then succeed
                }
                continue;
            }
            const uint64_t all = this->appended;
            bool ok = this->writePending();
            if (ok && this->settings.fsyncOnWrite) {
                this->syncing = true;
                lock.unlock();
                ok = sync_to_disk(this->WalPath);
                lock.lock();
                this->syncing = false;
            }
            if (ok) {
                this->synced = all;
            } else {
                this->failed = all;
            }
            this->syncDone.notify_all();
            if (!ok) {
                ZestLog(LogLevel::Error, "WAL::sync - Write failed");
                return false;
            }
        }
        return true;
    }

    void WAL::advanceSequence(uint64_t next) {
        // Atomic max: never move the counter backwards, even if another thread advanced it in the meantime
        uint64_t current = nextSeq.load();
        while (current < next && !nextSeq.compare_exchange_weak(current, next)) {
        }
    }

    uint64_t WAL::takeSequence() {
        return nextSeq.fetch_add(1);
    }

    uint64_t WAL::nextSequence() {
        return nextSeq.load();
    }

    std::vector<WalEntry> WAL::getCmds(bool* whole) {
        std::lock_guard<std::mutex> lock(this->mtx);
        std::vector<WalEntry> res;
        this->writePending();
        const bool ended = read(this->WalPath, res);
        if (whole) {
            *whole = ended;
        }
        if (!ended) {
            // Cut before the next record is written, or before the file is moved
            this->wal.close();
            this->torn = true;
            this->appended++; // for the next sync() to cut it
            this->writtenSize = WAL_MAGIC.size();
            for (const WalEntry& entry : res) {
                this->writtenSize += RECORD_OVERHEAD + entry.cmd.size();
            }
        }
        return res;
    }

    bool WAL::holdsLostRecords(const std::filesystem::path& path, bool wasRead) {
        std::ifstream in(path, std::ios::binary);
        std::ostringstream content;
        content << in.rdbuf();
        const std::string data = std::move(content).str();
        size_t checked = 0;
        // Size of the whole record at `pos`, 0 if there is none
        const auto recordAt = [&](size_t pos) -> size_t {
            uint32_t size = 0;
            uint32_t crc = 0;
            uint64_t seq = 0;
            if (pos + RECORD_OVERHEAD > data.size()) {
                return 0;
            }
            std::memcpy(&size, &data[pos], sizeof(size));
            if (size > data.size() - pos - RECORD_OVERHEAD) {
                return 0;
            }
            std::memcpy(&crc, &data[pos + sizeof(size)], sizeof(crc));
            const std::string_view cmd = std::string_view(data).substr(pos + sizeof(size) + sizeof(crc), size);
            std::memcpy(&seq, cmd.data() + size, sizeof(seq));
            checked += size;
            return recordCrc(size, cmd, seq) == crc ? RECORD_OVERHEAD + size : 0;
        };
        size_t pos = HEADER_SIZE;
        if (wasRead) {
            while (const size_t size = recordAt(pos)) {
                pos += size;
            }
            pos++;
        }
        checked = 0;
        for (; pos < data.size(); pos++) {
            if (recordAt(pos) > 0 || checked > MAX_CHECKED) { // rather keep a file for nothing than search for minutes
                return true;
            }
        }
        return false;
    }

    bool WAL::read(const std::filesystem::path& path, std::vector<WalEntry>& entries) {
        if (!std::filesystem::exists(path)) {
            return true;
        }
        std::streamoff left = static_cast<std::streamoff>(std::filesystem::file_size(path)) - static_cast<std::streamoff>(WAL_MAGIC.size());
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            throw open_error(path);
        }

        in.seekg(static_cast<std::streamoff>(WAL_MAGIC.size()), std::ios::beg);
        uint32_t size;
        uint32_t crc;
        uint64_t seq;
        constexpr std::streamoff FIXED_SIZE = RECORD_OVERHEAD;
        while (left > 0) {
            // A length past the end of the file is a record cut by a crash (or garbage): do not allocate it
            if (!in.read(reinterpret_cast<char*>(&size), sizeof(size)) || !in.read(reinterpret_cast<char*>(&crc), sizeof(crc)) || static_cast<std::streamoff>(size) > left - FIXED_SIZE) {
                ZestLog(LogLevel::Warning, std::format("WAL - Truncated record in {}, stopping", path.string()));
                return false;
            }
            std::string cmd(size, '\0');
            if (!in.read(cmd.data(), static_cast<std::streamsize>(size)) || !in.read(reinterpret_cast<char*>(&seq), sizeof(seq))) {
                ZestLog(LogLevel::Warning, std::format("WAL - Truncated record in {}, stopping", path.string()));
                return false;
            }
            // The records after a damaged one may depend on it: the replay stops there instead of skipping it
            if (recordCrc(size, cmd, seq) != crc) {
                ZestLog(LogLevel::Error, std::format("WAL - Record {} of {} fails its checksum, stopping the replay of this WAL there", entries.size() + 1, path.string()));
                return false;
            }
            entries.push_back({ std::move(cmd), seq });
            left -= FIXED_SIZE + static_cast<std::streamoff>(size);
        }
        return true;
    }

} // namespace Zest
