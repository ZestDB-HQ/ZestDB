#include "WAL.hpp"

#include <atomic>
#include <format>
#include <iostream>
#include <string_view>
#include <utility>

#include "Checksum.hpp"
#include "File.hpp"
#include "Logger.hpp"

namespace Zest {

    namespace {
        constexpr std::string_view WAL_MAGIC("ZWAL\x01", 5); // file header: format name and version
        constexpr size_t MAX_KEPT_RECORD = 65536;            // a larger buffer is freed: there is one per shard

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

    void WAL::open() {
        std::string head(WAL_MAGIC.size(), '\0');
        std::ifstream in(this->WalPath, std::ios::binary);
        in.read(head.data(), static_cast<std::streamsize>(head.size()));
        // A header cut by a crash is written again, or the records after it would be unreadable
        const bool isNew = in.gcount() < static_cast<std::streamsize>(head.size());
        this->hasRecords = !isNew && in.peek() != std::ifstream::traits_type::eof();
        in.close();

        if (isNew) {
            std::ofstream(this->WalPath, std::ios::binary | std::ios::trunc) << WAL_MAGIC;
        } else if (head != WAL_MAGIC) {
            ZestLog(LogLevel::Warning, std::format("WAL - {} has a damaged file header, reading its records anyway", this->WalPath.string()));
        }
        this->wal.open(this->WalPath, std::ios::in | std::ios::out | std::ios::binary | std::ios::app);
        if (!this->wal.is_open()) {
            ZestLog(LogLevel::Error, std::format("WAL - cannot open {}", this->WalPath.string()));
        }
    }

    bool WAL::moveTo(const std::filesystem::path& target) {
        std::lock_guard<std::mutex> lock(this->mtx);
        if (!this->wal.is_open()) {
            this->open();
        }
        if (!this->hasRecords) {
            return this->wal.is_open();
        }
        this->wal.clear();
        if (!this->syncLocked()) {
            return false;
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
        if (!this->wal.is_open()) {
            ZestLog(LogLevel::Error, "WAL::append - WAL not open");
            return false;
        }
        this->wal.clear();
        this->hasRecords = true;

        uint32_t size = static_cast<uint32_t>(cmd.size());
        uint64_t seq = nextSeq.fetch_add(1);
        if (seqOut) {
            *seqOut = seq;
        }

        const uint32_t crc = recordCrc(size, cmd, seq);
        this->record.assign(reinterpret_cast<const char*>(&size), sizeof(size));
        this->record.append(reinterpret_cast<const char*>(&crc), sizeof(crc));
        this->record += cmd;
        this->record.append(reinterpret_cast<const char*>(&seq), sizeof(seq));
        this->wal.write(this->record.data(), static_cast<std::streamsize>(this->record.size()));
        if (this->record.capacity() > MAX_KEPT_RECORD) {
            this->record = std::string();
        }
        this->dirty = true;

        if (!this->wal.good()) {
            ZestLog(LogLevel::Error, "WAL::append - Write failed");
            return false;
        }
        return true;
    }

    bool WAL::sync() {
        std::lock_guard<std::mutex> lock(this->mtx);
        return this->syncLocked();
    }

    bool WAL::syncLocked() {
        if (!this->dirty) {
            return true;
        }
        bool ok = this->settings.fsyncOnWrite ? flush_and_fsync(this->wal, this->WalPath) : this->wal.flush().good();
        if (!ok) {
            ZestLog(LogLevel::Error, "WAL::sync - Write failed");
            return false;
        }
        this->dirty = false;
        return true;
    }

    void WAL::advanceSequence(uint64_t next) {
        // Atomic max: never move the counter backwards, even if another thread advanced it in the meantime
        uint64_t current = nextSeq.load();
        while (current < next && !nextSeq.compare_exchange_weak(current, next)) {
        }
    }

    uint64_t WAL::nextSequence() {
        return nextSeq.load();
    }

    std::vector<WalEntry> WAL::getCmds() {
        std::lock_guard<std::mutex> lock(this->mtx);
        std::vector<WalEntry> res;
        this->wal.flush();
        read(this->WalPath, res);
        return res;
    }

    bool WAL::read(const std::filesystem::path& path, std::vector<WalEntry>& entries) {
        std::ifstream in(path, std::ios::binary | std::ios::ate);
        if (!in) {
            return !std::filesystem::exists(path);
        }
        std::streamoff left = in.tellg() - static_cast<std::streamoff>(WAL_MAGIC.size());

        in.seekg(static_cast<std::streamoff>(WAL_MAGIC.size()), std::ios::beg);
        uint32_t size;
        uint32_t crc;
        uint64_t seq;
        constexpr std::streamoff FIXED_SIZE = sizeof(size) + sizeof(crc) + sizeof(seq);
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
