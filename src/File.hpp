#pragma once

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <stdexcept>
#include <system_error>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

#include "Logger.hpp"

namespace Zest {

    /// To throw when a file of the database cannot be opened, with the reason that the system just gave.
    inline std::system_error open_error(const std::filesystem::path& path) {
#ifdef _WIN32
        const int code = static_cast<int>(GetLastError());
#else
        const int code = errno;
#endif
        return { code, std::system_category(), "cannot open " + path.string() };
    }

    /// Opens the file at `path` to read and write it, or creates it. Throws if it cannot.
    /// @return its file descriptor, or its HANDLE on Windows.
    inline std::intptr_t open_file(const std::filesystem::path& path) {
#ifdef _WIN32
        const auto file = reinterpret_cast<std::intptr_t>(CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
#else
        const std::intptr_t file = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0666);
#endif
        if (file == -1) { // INVALID_HANDLE_VALUE too
            throw open_error(path);
        }
        return file;
    }

    inline void close_file(std::intptr_t file) {
#ifdef _WIN32
        CloseHandle(reinterpret_cast<HANDLE>(file));
#else
        ::close(static_cast<int>(file));
#endif
    }

    /// Keeps every other server out of a folder as long as it lives, with a lock on its file `LOCK`. The system releases the
    /// lock when the process ends, even killed.
    class FolderLock {
    public:
        /// Throws if another server holds the lock.
        explicit FolderLock(const std::filesystem::path& folder)
            : file(open_file(folder / "LOCK")) {
#ifdef _WIN32
            // Past the end of the file: no other program can read a locked byte, and a backup reads the whole file
            const bool locked = LockFile(reinterpret_cast<HANDLE>(this->file), 0, 1, 1, 0) != 0;
            const bool taken = !locked && GetLastError() == ERROR_LOCK_VIOLATION;
#else
            const bool locked = ::flock(static_cast<int>(this->file), LOCK_EX | LOCK_NB) == 0;
            const bool taken = !locked && errno == EWOULDBLOCK;
#endif
            if (taken) {
                close_file(this->file);
                throw std::runtime_error(std::format("another ZestDB is using {}", folder.string()));
            }
            if (!locked) { // some network file systems have no locks
                ZestLog(LogLevel::Warning, std::format("{} cannot be locked: make sure that no other ZestDB uses it", folder.string()));
            }
        }

        ~FolderLock() {
            close_file(this->file);
        }

        FolderLock(const FolderLock&) = delete;
        FolderLock& operator=(const FolderLock&) = delete;

    private:
        std::intptr_t file;
    };

    /// Forces the data of an open file (a file descriptor, or a HANDLE on Windows) from the OS cache to the disk:
    /// `FlushFileBuffers` on Windows, `fsync` on macOS, `fdatasync` elsewhere (the data without the metadata, which is enough
    /// to read it back). `path` is for the error message. @return false if the sync fails.
    inline bool sync_to_disk(std::intptr_t file, const std::filesystem::path& path) {
#ifdef _WIN32
        const bool ok = FlushFileBuffers(reinterpret_cast<HANDLE>(file)) != 0;
#elif defined(__APPLE__)
        const bool ok = ::fsync(static_cast<int>(file)) == 0;
#else
        const bool ok = ::fdatasync(static_cast<int>(file)) == 0;
#endif
        if (!ok) {
            ZestLog(LogLevel::Error, std::format("sync_to_disk - sync failed for {}", path.string()));
        }
        return ok;
    }

    /// The same for the file at `path`, which is reopened: std::fstream does not give its descriptor.
    /// @return false if the file cannot be opened or the sync fails.
    inline bool sync_to_disk(const std::filesystem::path& path) {
#ifdef _WIN32
        HANDLE handle = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            ZestLog(LogLevel::Error, std::format("sync_to_disk - cannot open {} (error {})", path.string(), GetLastError()));
            return false;
        }
        const bool ok = sync_to_disk(reinterpret_cast<std::intptr_t>(handle), path);
        CloseHandle(handle);
#else
        const int fd = ::open(path.c_str(), O_RDONLY);
        if (fd == -1) {
            ZestLog(LogLevel::Error, std::format("sync_to_disk - cannot open {}: {}", path.string(), std::strerror(errno)));
            return false;
        }
        const bool ok = sync_to_disk(static_cast<std::intptr_t>(fd), path);
        ::close(fd);
#endif
        return ok;
    }

    /// Flushes the stream's buffer to the OS, then syncs the file to the disk.
    /// @return false if the stream is closed, the flush failed or the sync failed.
    inline bool flush_and_fsync(std::fstream& fs, const std::filesystem::path& path) {
        if (!fs.is_open()) {
            ZestLog(LogLevel::Error, "flush_and_fsync - stream is not open");
            return false;
        }
        fs.flush();
        if (!fs.good()) {
            ZestLog(LogLevel::Error, "flush_and_fsync - flush failed");
            return false;
        }
        return sync_to_disk(path);
    }
} // namespace Zest
