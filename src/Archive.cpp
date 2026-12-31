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
#include <map>
#include <memory>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <random>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <zip.h>

#include "File.hpp"
#include "IndexManager.hpp"
#include "Logger.hpp"
#include "ZestDB.hpp"
#include "lib/json.hpp"

namespace Zest {

    namespace fs = std::filesystem;

    using json = nlohmann::json;

    /// What an archive holds, by path in the zip.
    struct ArchiveContent {
        std::map<std::string, std::uintmax_t> files; // of DbPath, with the size to archive: they keep growing meanwhile
        std::map<std::string, std::string> texts;    // those already read
    };

    /// Gives a second name, under `links`, to the files of `content`: a compaction can then delete the first one while they are read.
    /// @return false without hard links: on some file systems, and on Windows, where a file cannot be deleted while it is read.
    static bool linkFiles([[maybe_unused]] const ArchiveContent& content, [[maybe_unused]] const fs::path& folder, [[maybe_unused]] const fs::path& links) {
#ifdef _WIN32
        return false;
#else
        std::error_code ec;
        for (const auto& [name, size] : content.files) {
            fs::create_directories((links / name).parent_path(), ec);
            fs::create_hard_link(folder / name, links / name, ec);
            if (ec) {
                return false;
            }
        }
        return true;
#endif
    }

    /// Writes `content` to the zip file `path`, its files read from `folder`. Gives up once `running` is false. Throws if it fails,
    /// and leaves no file.
    static void writeZip(const fs::path& path, const ArchiveContent& content, const fs::path& folder, std::atomic<bool>& running) {
        // Not libzippp, which can only add whole files
        std::unique_ptr<zip_t, decltype(&zip_discard)> zip(zip_open(path.string().c_str(), ZIP_CREATE | ZIP_TRUNCATE, nullptr), &zip_discard);
        if (!zip) {
            throw std::runtime_error("cannot create " + path.string());
        }
        zip_register_cancel_callback_with_state(zip.get(), [](zip_t*, void* flag) { return *static_cast<std::atomic<bool>*>(flag) ? 0 : 1; }, nullptr, &running);
        const auto add = [&zip](const std::string& name, zip_source_t* source) {
            const zip_int64_t index = source ? zip_file_add(zip.get(), name.c_str(), source, 0) : -1;
            if (index < 0 || zip_set_file_compression(zip.get(), static_cast<zip_uint64_t>(index), ZIP_CM_DEFLATE, 6) != 0) {
                std::string error = std::format("cannot add {}: {}", name, zip_strerror(zip.get()));
                if (index < 0) {
                    zip_source_free(source);
                }
                throw std::runtime_error(error);
            }
        };
        for (const auto& [name, size] : content.files) {
            add(name, zip_source_file(zip.get(), (folder / name).string().c_str(), 0, static_cast<zip_int64_t>(size)));
        }
        for (const auto& [name, text] : content.texts) {
            add(name, zip_source_buffer(zip.get(), text.data(), text.size(), 0));
        }
        if (zip_close(zip.get()) != 0) {
            throw std::runtime_error(std::format("cannot write {}: {}", path.string(), zip_strerror(zip.get())));
        }
        static_cast<void>(zip.release()); // freed by zip_close()
    }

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
        fs::path links;
        std::error_code ec;
        const auto fail = [&](const std::string& reason) {
            if (this->running) {
                ZestLog(LogLevel::Error, reason);
            } else {
                ZestLog(LogLevel::Warning, "The archive is abandoned, the server is stopping");
            }
            if (!links.empty()) {
                fs::remove_all(links, ec);
            }
            return false;
        };
        try {
            fs::path folder_to_zip;
            fs::path archivePath;
            ArchiveContent content;
            this->flush(); // while the commands go on, so that little is left to flush under the lock
            auto compactionLocks = this->shardManager->pauseCompaction();
            {
                const std::unique_lock<std::shared_mutex> lock = this->lockAlone();
                if (!this->flushLocked()) {
                    return fail("No archive: the last writes could not be flushed");
                }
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
                links = folder_to_zip / ".snapshot"; // on the same disk as the files, wherever the archives are
                fs::remove_all(links);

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
                            // The segments and the indexes are only appended to, so their size is enough to read this state of them
                            // after unlocking. A script can be replaced, and the WALs were just emptied by the flush.
                            const std::string file = fs::relative(it->path(), folder_to_zip).generic_string();
                            if (std::string_view(part) == "scripts") {
                                std::ifstream in(it->path(), std::ios::binary);
                                if (!in) {
                                    return fail("No archive: cannot read " + it->path().string());
                                }
                                std::ostringstream text;
                                text << in.rdbuf();
                                content.texts[file] = std::move(text).str();
                            } else if (it->path().filename() == "WAL" || it->file_size() == 0) {
                                content.texts[file] = "";
                            } else {
                                content.files[file] = it->file_size();
                            }
                        }
                    }
                }
            }

            // The zip is as large when nothing compresses. And a tenth more for the clients: on a full disk, their writes would fail too.
            std::uintmax_t needed = 0;
            for (const auto& [file, size] : content.files) {
                needed += size;
            }
            needed += needed / 10;
            if (const fs::space_info disk = fs::space(archivePath, ec); !ec && disk.available < needed) {
                return fail(std::format("No archive: {} has {} MB free, and it may take {} MB", archivePath.string(), disk.available >> 20, (needed >> 20) + 1));
            }

            const bool linked = linkFiles(content, folder_to_zip, links);
            if (linked) {
                compactionLocks.clear(); // or the compactions wait for the end of the zip
            }
            fs::create_directories(archivePath / subfolder);
            const fs::path zipPath = archivePath / subfolder / name;
            writeZip(zipPath, content, linked ? links : folder_to_zip, this->running);
            fs::remove_all(links, ec);
            written = zipPath;
            return true;
        } catch (const std::exception& e) {
            return fail(std::format("Error while creating the archive : {}", e.what()));
        }
    }

    void ZestDB::removeLeftovers() const {
        const fs::path& archives = this->settings.ArchiveStoragePath;
        // The older versions had their `.snapshot` in the archive folder
        std::vector<fs::path> leftovers = { this->settings.DbPath / ".restore", this->settings.DbPath / ".restore-previous", this->settings.DbPath / ".snapshot", archives / ".snapshot", archives / ".replication" };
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
                this->expiredKeys.clear();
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
