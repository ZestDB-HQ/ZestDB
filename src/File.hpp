#pragma once

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include "Logger.hpp"

namespace Zest {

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
