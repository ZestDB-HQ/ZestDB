#include "DataSegment.hpp"

#include <algorithm>
#include <format>
#include <system_error>

#include "File.hpp"
#include "Logger.hpp"

namespace Zest {

    namespace {
        constexpr size_t WRITE_BUFFER_SIZE = 8192;

        // Reads and writes at an explicit offset, so that several threads can use the same file at once

#ifdef _WIN32
        std::intptr_t openFile(const std::filesystem::path& path) {
            return reinterpret_cast<std::intptr_t>(CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
        }

        void closeFile(std::intptr_t file) {
            CloseHandle(reinterpret_cast<HANDLE>(file));
        }

        OVERLAPPED at(uint64_t offset) {
            OVERLAPPED position{};
            position.Offset = static_cast<DWORD>(offset);
            position.OffsetHigh = static_cast<DWORD>(offset >> 32);
            return position;
        }

        /// Bytes read, 0 at the end of the file, -1 on an error.
        int64_t readSome(std::intptr_t file, char* data, size_t size, uint64_t offset) {
            OVERLAPPED position = at(offset);
            DWORD done = 0;
            if (!ReadFile(reinterpret_cast<HANDLE>(file), data, static_cast<DWORD>(std::min<size_t>(size, 1U << 30)), &done, &position)) {
                return GetLastError() == ERROR_HANDLE_EOF ? 0 : -1;
            }
            return done;
        }

        /// Bytes written, -1 on an error.
        int64_t writeSome(std::intptr_t file, const char* data, size_t size, uint64_t offset) {
            OVERLAPPED position = at(offset);
            DWORD done = 0;
            return WriteFile(reinterpret_cast<HANDLE>(file), data, static_cast<DWORD>(std::min<size_t>(size, 1U << 30)), &done, &position) ? static_cast<int64_t>(done) : -1;
        }
#else
        std::intptr_t openFile(const std::filesystem::path& path) {
            return ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0666);
        }

        void closeFile(std::intptr_t file) {
            ::close(static_cast<int>(file));
        }

        /// Bytes read, 0 at the end of the file, -1 on an error.
        int64_t readSome(std::intptr_t file, char* data, size_t size, uint64_t offset) {
            ssize_t done = 0;
            do {
                done = ::pread(static_cast<int>(file), data, size, static_cast<off_t>(offset));
            } while (done == -1 && errno == EINTR);
            return done;
        }

        /// Bytes written, -1 on an error.
        int64_t writeSome(std::intptr_t file, const char* data, size_t size, uint64_t offset) {
            ssize_t done = 0;
            do {
                done = ::pwrite(static_cast<int>(file), data, size, static_cast<off_t>(offset));
            } while (done == -1 && errno == EINTR);
            return done;
        }
#endif
    } // namespace

    DataSegment::DataSegment(Settings& set, uint32_t id)
        : segmentId(id),
          currentOffset(0),
          settings(set),
          path(set.DbPath / "seg" / std::format("{}.seg", id)),
          file(openFile(path)),
          pendingOffset(0) {
        std::error_code ec;
        const std::uintmax_t size = std::filesystem::file_size(this->path, ec);
        if (this->file == -1 || ec) {
            ZestLog(LogLevel::Error, std::format("DataSegment::DataSegment - failed to open segment: {}", this->path.string()));
            return;
        }
        this->currentOffset = static_cast<unsigned long>(size);
        this->pendingOffset = static_cast<unsigned long>(size);
    }

    DataSegment::~DataSegment() {
        this->writePending();
        if (this->file != -1) {
            closeFile(this->file);
        }
    }

    unsigned long DataSegment::getWritePosition() const {
        return this->currentOffset.load();
    }

    unsigned long DataSegment::write(const std::string& value) {
        std::lock_guard<std::mutex> lock(this->mtx);

        unsigned long startOffset = this->currentOffset.load();

        if (startOffset + value.size() > this->settings.SegSize) {
            return this->settings.SegSize + 1;
        }

        this->pending += value;
        this->canFlush = true;
        if (this->pending.size() >= WRITE_BUFFER_SIZE && !this->writePending()) {
            this->pending.resize(this->pending.size() - value.size());
            return this->settings.SegSize + 1;
        }

        // Fits: write() returned early unless startOffset + value.size() <= SegSize, itself an unsigned long
        this->currentOffset.store(startOffset + static_cast<unsigned long>(value.size()));

        return startOffset;
    }

    bool DataSegment::writePending() {
        const unsigned long start = this->pendingOffset.load();
        for (size_t done = 0; done < this->pending.size();) {
            const int64_t n = writeSome(this->file, this->pending.data() + done, this->pending.size() - done, start + done);
            if (n <= 0) {
                ZestLog(LogLevel::Error, std::format("DataSegment - cannot write to segment {}", this->path.string()));
                return false;
            }
            done += static_cast<size_t>(n);
        }
        this->pendingOffset.store(start + static_cast<unsigned long>(this->pending.size()));
        this->pending = std::string(); // frees the buffer: a full segment never uses it again
        return true;
    }

    std::string DataSegment::read(unsigned long offset, unsigned int size) {
        std::string res;

        if (offset >= this->pendingOffset.load()) {
            std::lock_guard<std::mutex> lock(this->mtx);
            const unsigned long start = this->pendingOffset.load();
            if (offset >= start) { // still in memory now that we hold the lock
                if (offset - start < this->pending.size()) {
                    res = this->pending.substr(offset - start, size);
                }
                if (res.size() != size) {
                    ZestLog(LogLevel::Error, std::format("DataSegment::read - expected {} bytes at offset {} in segment {}, got {}", size, offset, this->segmentId, res.size()));
                    return "";
                }
                return res;
            }
        }

        res.resize(size);
        size_t done = 0;
        while (done < size) {
            const int64_t n = readSome(this->file, res.data() + done, size - done, static_cast<uint64_t>(offset) + done);
            if (n <= 0) {
                ZestLog(LogLevel::Error, std::format("DataSegment::read - expected {} bytes at offset {} in segment {}, got {}", size, offset, this->segmentId, done));
                return "";
            }
            done += static_cast<size_t>(n);
        }
        return res;
    }

    bool DataSegment::isFull() const {
        return this->currentOffset.load() >= this->settings.SegSize;
    }

    uint32_t DataSegment::getSegmentId() const {
        return this->segmentId;
    }

    bool DataSegment::flush() {
        std::lock_guard<std::mutex> syncLock(this->syncMtx);
        {
            std::lock_guard<std::mutex> lock(this->mtx);
            if (!this->canFlush) {
                return true;
            }
            if (!this->writePending()) {
                return false;
            }
            this->canFlush = false;
        }
        if (sync_to_disk(this->file, this->path)) { // by its handle: a compaction may delete the file meanwhile
            return true;
        }
        std::lock_guard<std::mutex> lock(this->mtx);
        this->canFlush = true;
        return false;
    }

} // namespace Zest
