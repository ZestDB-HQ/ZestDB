#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <future>
#include <iostream>
#include <libzippp/libzippp.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <random>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>

#include "File.hpp"
#include "IndexManager.hpp"
#include "Logger.hpp"
#include "ZestDB.hpp"
#include "lib/json.hpp"

namespace Zest {

    namespace fs = std::filesystem;

    using json = nlohmann::json;

    /// Copies the first `size` bytes of `from` to `to`. Used by archiving: the files keep growing while they are copied,
    /// and only the part that was flushed when the snapshot was taken is consistent. Fails once `running` is false.
    static bool copyPrefix(const fs::path& from, const fs::path& to, std::uintmax_t size, const std::atomic<bool>& running) {
        std::ifstream in(from, std::ios::binary);
        std::ofstream out(to, std::ios::binary | std::ios::trunc);
        std::vector<char> buffer(1 << 20);
        while (size > 0) {
            const auto chunk = static_cast<std::streamsize>(std::min<std::uintmax_t>(size, buffer.size()));
            if (!running || !in.read(buffer.data(), chunk) || !out.write(buffer.data(), chunk)) {
                return false;
            }
            size -= static_cast<std::uintmax_t>(chunk);
        }
        return static_cast<bool>(out.flush());
    }

#ifdef __GNUC__
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wnon-virtual-dtor" // the one of libzippp
#endif
    /// Cancels the writing of a zip file once `running` is false.
    struct StopListener final : libzippp::ZipProgressListener {
        const std::atomic<bool>& running;

        explicit StopListener(const std::atomic<bool>& flag)
            : running(flag) {
        }

        void progression(double /*p*/) override {
        }

        int cancel() override {
            return this->running ? 0 : 1;
        }
    };
#ifdef __GNUC__
#pragma GCC diagnostic pop
#endif

    /// Clears `flag` when it goes out of scope, on every return path (the `archiving` flag of save and restore).
    struct ResetFlag {
        std::atomic<bool>& flag;

        ~ResetFlag() {
            flag = false;
        }
    };

    bool ZestDB::createArchive() {
        if (this->archiving.exchange(true)) {
            ZestLog(LogLevel::Warning, "An archive is already being created");
            return false;
        }
        ResetFlag resetFlag{ this->archiving };

        fs::path archivePath;
        unsigned int retention;
        {
            std::shared_lock<std::shared_mutex> lock(this->writeMtx);
            archivePath = this->settings.ArchiveStoragePath;
            retention = this->settings.ArchiveRetention;
        }
        fs::path written;
        if (!this->writeArchive("", std::format("zestdb_archive_{:%Y-%m-%d_%H-%M-%S}.zip", std::chrono::system_clock::now()), written, nullptr)) {
            return false;
        }

        std::error_code ec;
        if (!sync_to_disk(written)) { // the older ones, deleted below, may be the only good archives left
            fs::remove(written, ec);
            return false;
        }
        if (retention > 0) {
            std::vector<fs::path> archives;
            for (const auto& entry : fs::directory_iterator(archivePath, ec)) {
                const std::string name = entry.path().filename().string();
                if (entry.is_regular_file() && name.starts_with("zestdb_archive_") && name.ends_with(".zip")) {
                    archives.push_back(entry.path());
                }
            }
            std::sort(archives.begin(), archives.end());
            for (size_t i = 0; i + retention < archives.size(); i++) {
                fs::remove(archives[i], ec);
            }
        }
        return true;
    }

    bool ZestDB::createReplicaSnapshot(fs::path& zipPath, uint64_t& seq) {
        if (this->archiving.exchange(true)) {
            ZestLog(LogLevel::Warning, "Replication: an archive is being created or restored, the full sync is put off");
            return false;
        }
        ResetFlag resetFlag{ this->archiving };
        std::random_device rd;
        return this->writeArchive(".replication", std::format("snapshot_{:08x}{:08x}.zip", rd(), rd()), zipPath, &seq);
    }

    bool ZestDB::writeArchive(const fs::path& subfolder, const std::string& name, fs::path& written, uint64_t* seq) {
        fs::path snapshot;
        std::error_code ec;
        const auto fail = [&](const std::string& reason) {
            if (this->running) {
                ZestLog(LogLevel::Error, reason);
            } else {
                ZestLog(LogLevel::Warning, "The archive is abandoned, the server is stopping");
            }
            if (!snapshot.empty()) {
                fs::remove_all(snapshot, ec);
            }
            return false;
        };
        try {
            fs::path folder_to_zip;
            fs::path archivePath;
            std::vector<std::pair<fs::path, std::uintmax_t>> toCopy;
            this->flush(); // while the commands go on, so that little is left to flush under the lock
            auto compactionLocks = this->shardManager->pauseCompaction();
            {
                const std::unique_lock<std::shared_mutex> lock = this->lockAlone();
                this->flushLocked();
                // No write runs meanwhile: the archive holds exactly the writes numbered before this one
                if (seq) {
                    *seq = this->replicationLog->nextSeq();
                }
                folder_to_zip = this->settings.DbPath;
                archivePath = this->settings.ArchiveStoragePath;

                if (!fs::is_directory(folder_to_zip)) {
                    ZestLog(LogLevel::Error, std::format("Source folder does not exist : {}", folder_to_zip.string()));
                    return false;
                }
                fs::create_directories(archivePath);
                snapshot = archivePath / ".snapshot";
                fs::remove_all(snapshot);

                const fs::path archiveDir = fs::weakly_canonical(archivePath);
                // Only the database: DbPath may be the server's folder, with its config.yaml and its TLS key
                for (const char* part : { "shards", "scripts" }) {
                    if (!fs::exists(folder_to_zip / part)) {
                        continue;
                    }
                    for (auto it = fs::recursive_directory_iterator(folder_to_zip / part); it != fs::recursive_directory_iterator(); ++it) {
                        if (it->is_directory() && fs::weakly_canonical(it->path()) == archiveDir) {
                            it.disable_recursion_pending();
                            continue;
                        }
                        if (it->is_regular_file()) {
                            fs::path target = snapshot / fs::relative(it->path(), folder_to_zip);
                            fs::create_directories(target.parent_path());
                            // The WALs were just cleared by the flush, so they are copied now; the other files are only
                            // appended to, so recording their size here is enough to copy a consistent state after unlocking
                            if (it->path().filename() == "WAL") {
                                fs::copy_file(it->path(), target);
                            } else {
                                toCopy.emplace_back(it->path(), it->file_size());
                            }
                        }
                    }
                }
            }

            // The copy, then the zip: as large when nothing compresses. And a tenth more for the clients: on a full disk, their writes
            // would fail too.
            std::uintmax_t needed = 0;
            for (const auto& [source, size] : toCopy) {
                needed += 2 * size;
            }
            needed += needed / 10;
            if (const fs::space_info disk = fs::space(archivePath, ec); !ec && disk.available < needed) {
                return fail(std::format("No archive: {} has {} MB free, and it may take {} MB", archivePath.string(), disk.available >> 20, (needed >> 20) + 1));
            }

            for (const auto& [source, size] : toCopy) {
                if (!copyPrefix(source, snapshot / fs::relative(source, folder_to_zip), size, this->running)) {
                    return fail(std::format("Error while copying : {}", source.string()));
                }
            }
            compactionLocks.clear();

            fs::create_directories(archivePath / subfolder);
            fs::path archive_full_path = archivePath / subfolder / name;
            StopListener stopListener(this->running);
            libzippp::ZipArchive archive(archive_full_path.string());
            if (!archive.open(libzippp::ZipArchive::New)) {
                return fail(std::format("Impossible to create the archive : {}", archive_full_path.string()));
            }
            archive.addProgressListener(&stopListener);
            if (fs::exists(snapshot)) {
                for (const auto& entry : fs::recursive_directory_iterator(snapshot)) {
                    if (entry.is_regular_file() && !archive.addFile(fs::relative(entry.path(), snapshot).generic_string(), entry.path().string())) {
                        archive.discard();
                        return fail(std::format("Error while adding : {}", entry.path().string()));
                    }
                }
            }
            for (auto& entry : archive.getEntries(libzippp::ZipArchive::Current)) {
                entry.setCompressionMethod(libzippp::DEFLATE);
                entry.setCompressionLevel(6);
            }
            int close_result = archive.close();
            if (close_result != LIBZIPPP_OK) {
                archive.discard(); // or its destructor writes it again
                return fail(std::format("Error while saving the archive : Error code : {}", close_result));
            }
            fs::remove_all(snapshot, ec);
            written = archive_full_path;
            return true;
        } catch (const std::exception& e) {
            return fail(std::format("Error while creating the archive : {}", e.what()));
        }
    }

    void ZestDB::removeLeftovers() const {
        const fs::path& archives = this->settings.ArchiveStoragePath;
        std::vector<fs::path> leftovers = { this->settings.DbPath / ".restore", this->settings.DbPath / ".restore-previous", archives / ".snapshot", archives / ".replication" };
        // The name libzip gives to a zip file until it is whole: `.<6 characters>.part`, or `.<8 digits>` on Windows
        static const std::regex unfinished(R"(zestdb_archive_.*\.zip\.(\w{6}\.part|[0-9a-f]{8}))");
        std::error_code ec;
        for (auto it = fs::directory_iterator(archives, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
            if (std::regex_match(it->path().filename().string(), unfinished)) {
                leftovers.push_back(it->path());
            }
        }
        for (const fs::path& path : leftovers) {
            if (fs::remove_all(path, ec) > 0 && !ec) {
                ZestLog(LogLevel::Info, std::format("Deleted {}, left by an archive or a restore that was interrupted", path.string()));
            } else if (ec) {
                ZestLog(LogLevel::Warning, std::format("Cannot delete {}, left by an archive or a restore that was interrupted: {}", path.string(), ec.message()));
            }
        }
    }

    /// Extracts the `shards/` entries of an archive under `target`. Refuses archives with an absolute path or a `..`
    /// entry (zip slip), so nothing is written outside `target`. The WAL files are created empty: an archive is taken
    /// right after a flush, and a non-empty WAL is not replayed.
    /// @return Success, InvalidArchive (unreadable, no shard data, unsafe entry) or RestoreFailed (write error).
    static ResultType::Code extractShards(const fs::path& archivePath, const fs::path& target) {
        libzippp::ZipArchive archive(archivePath.string());
        if (!archive.open(libzippp::ZipArchive::ReadOnly)) {
            return ResultType::Code::InvalidArchive;
        }

        size_t files = 0;
        for (const auto& entry : archive.getEntries()) {
            const fs::path name = fs::path(entry.getName()).lexically_normal();
            if (name.has_root_path() || std::find(name.begin(), name.end(), fs::path("..")) != name.end()) {
                archive.close();
                return ResultType::Code::InvalidArchive;
            }
            if (name.empty() || *name.begin() != "shards") {
                continue;
            }

            const fs::path out = target / name;
            if (entry.isDirectory()) {
                fs::create_directories(out);
                continue;
            }
            fs::create_directories(out.parent_path());
            std::fstream file(out, std::ios::out | std::ios::binary | std::ios::trunc);
            if (out.filename() == "WAL") {
                if (entry.getSize() > WAL::HEADER_SIZE) {
                    ZestLog(LogLevel::Warning, std::format("Restore: {} is not empty and is not replayed", name.generic_string()));
                }
            } else if (entry.readContent(file) != LIBZIPPP_OK || !flush_and_fsync(file, out)) { // the previous data is deleted soon after
                archive.close();
                return ResultType::Code::RestoreFailed;
            }
            files++;
        }
        archive.close();
        return files > 0 ? ResultType::Code::Success : ResultType::Code::InvalidArchive;
    }

    /// Replaces the `live` shards folder by `restored` with two renames, keeping the old one as `previous`.
    /// If the second rename fails, the old folder is put back. @return true if `restored` is now live.
    static bool swapShards(const fs::path& live, const fs::path& restored, const fs::path& previous) {
        std::error_code ec;
        fs::remove_all(previous, ec);
        const bool hadLive = fs::exists(live, ec);
        if (hadLive) {
            fs::rename(live, previous, ec);
            if (ec) {
                return false;
            }
        }
        fs::rename(restored, live, ec);
        if (ec && hadLive) {
            std::error_code ignored;
            fs::rename(previous, live, ignored);
        }
        return !ec;
    }

    ResultType ZestDB::restore(const std::string& zipname) {
        if (zipname.empty() || fs::path(zipname).filename().string() != zipname || fs::path(zipname).extension() != ".zip") {
            return { ResultType::Code::ArchiveNotFound };
        }

        fs::path archivePath;
        {
            std::shared_lock<std::shared_mutex> lock(this->writeMtx);
            archivePath = this->settings.ArchiveStoragePath / zipname;
        }
        return this->restoreArchive(archivePath);
    }

    ResultType ZestDB::restoreArchive(const fs::path& archivePath) {
        if (!fs::is_regular_file(archivePath)) {
            return { ResultType::Code::ArchiveNotFound };
        }
        fs::path dbPath;
        {
            std::shared_lock<std::shared_mutex> lock(this->writeMtx);
            dbPath = this->settings.DbPath;
        }

        if (this->archiving.exchange(true)) {
            ZestLog(LogLevel::Warning, "Restore: an archive is being created or restored");
            return { ResultType::Code::RestoreFailed };
        }
        ResetFlag resetFlag{ this->archiving };

        const fs::path staging = dbPath / ".restore";
        const fs::path previous = dbPath / ".restore-previous";
        std::error_code ec;
        try {
            fs::remove_all(staging, ec);
            const ResultType::Code extracted = extractShards(archivePath, staging);
            if (extracted != ResultType::Code::Success) {
                fs::remove_all(staging, ec);
                return { extracted };
            }

            bool restored = false;
            {
                const std::unique_lock<std::shared_mutex> lock = this->lockAlone();
                this->shardManager.reset();
                restored = swapShards(dbPath / "shards", staging / "shards", previous);
                try {
                    this->shardManager = std::make_unique<ShardManager>(this->settings, NUM_SHARDS);
                } catch (const std::exception& e) {
                    ZestLog(LogLevel::Error, std::format("Restore: the restored shards cannot be opened ({}), going back to the previous data", e.what()));
                    this->shardManager.reset();
                    if (restored) {
                        fs::remove_all(dbPath / "shards", ec);
                        fs::rename(previous, dbPath / "shards", ec);
                    }
                    restored = false;
                    try {
                        this->shardManager = std::make_unique<ShardManager>(this->settings, NUM_SHARDS);
                    } catch (const std::exception& reason) {
                        ZestLog(LogLevel::Critical, std::format("Restore: the previous data cannot be opened either, ZestDB stopped: {}", reason.what()));
                        std::cout.flush();
                        std::_Exit(1); // every other thread needs the shards
                    }
                }
                // The dates are those of the previous data: the next observer that wants the expiries reads them again
                std::lock_guard<std::mutex> logLock(this->replicationLog->lock());
                this->expiries.clear();
                this->followsExpiries = false;
                this->expiriesSince.reset();
            }

            fs::remove_all(staging, ec);
            fs::remove_all(previous, ec);
            if (!restored) {
                return { ResultType::Code::RestoreFailed };
            }
            this->newHistory();
            ZestLog(LogLevel::Info, std::format("Restored the database from {}", archivePath.string()));
            return { ResultType::Code::Success };
        } catch (const std::exception& e) {
            ZestLog(LogLevel::Error, std::format("Restore failed: {}", e.what()));
            fs::remove_all(staging, ec);
            return { ResultType::Code::RestoreFailed };
        }
    }

    ResultType ZestDB::listSaves() const {
        std::vector<std::string> names;
        std::error_code ec;
        for (auto it = fs::directory_iterator(this->settings.ArchiveStoragePath, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
            if (it->is_regular_file(ec) && it->path().extension() == ".zip") {
                names.push_back(it->path().filename().string());
            }
        }
        std::sort(names.begin(), names.end());

        return { ResultType::Code::Success, json(names).dump(-1, ' ', false, json::error_handler_t::replace), static_cast<long long>(names.size()) };
    }

} // namespace Zest
