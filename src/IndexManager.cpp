#include "IndexManager.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <format>
#include <iterator>
#include <string_view>
#include <utility>

#include "Checksum.hpp"
#include "File.hpp"
#include "Logger.hpp"

namespace Zest {

    namespace {
        constexpr std::string_view INDEX_MAGIC("ZIDX\x01", 5); // file header: format name and version
        constexpr unsigned int PAGE_KEYS = 1024;               // read at once by forEachPage(), in about 30 us

#pragma pack(push, 1)

        /// Record header, followed by the key bytes. `crc` covers everything after it: the rest of the header and the key.
        struct RecordHeader {
            uint32_t crc;
            uint32_t klen;
            uint64_t offset;
            uint32_t segmentId;
            uint32_t size;
            uint8_t flags;
            uint64_t expiresAt;
            uint32_t valueCrc;
        };

#pragma pack(pop)

        constexpr uint8_t FLAG_TOMBSTONE = 1;

        std::string encodeRecord(const IndexEntry& entry) {
            const RecordHeader header{ 0, static_cast<uint32_t>(entry.key.size()), entry.offset, entry.segmentId, entry.size, static_cast<uint8_t>(entry.isTombstone ? FLAG_TOMBSTONE : 0), entry.expiresAt, entry.valueCrc };
            std::string out;
            out.reserve(sizeof(header) + entry.key.size());
            out.append(reinterpret_cast<const char*>(&header), sizeof(header));
            out += entry.key;
            const uint32_t crc = crc32Of(std::string_view(out).substr(sizeof(header.crc)));
            std::memcpy(out.data(), &crc, sizeof(crc));
            return out;
        }

        /// Decodes the record at `pos` and moves `pos` past it. False if it is cut short, has an impossible key
        /// length or flags, or fails its checksum.
        bool decodeRecord(std::string_view data, size_t& pos, IndexEntry& out) {
            RecordHeader header;
            if (data.size() - pos < sizeof(header)) {
                return false;
            }
            std::memcpy(&header, data.data() + pos, sizeof(header));
            if (header.klen > MAX_KEY_SIZE || data.size() - pos - sizeof(header) < header.klen || (header.flags & ~FLAG_TOMBSTONE) != 0) {
                return false;
            }
            if (crc32Of(data.substr(pos + sizeof(header.crc), sizeof(header) - sizeof(header.crc) + header.klen)) != header.crc) {
                return false;
            }
            out = { std::string(data.substr(pos + sizeof(header), header.klen)), header.offset, header.segmentId, header.size, (header.flags & FLAG_TOMBSTONE) != 0, header.expiresAt, header.valueCrc };
            pos += sizeof(header) + header.klen;
            return true;
        }

    } // namespace

    IndexManager::IndexManager(Settings& set, const std::function<bool(const IndexEntry&)>& isStored, std::function<bool()> syncLog, bool cleanStop)
        : settings(set),
          syncWAL(std::move(syncLog)) {
        ZestLog(LogLevel::Info, "Opening INDEX file...");
        this->indexPath = set.IndexPath;

        std::filesystem::remove(this->settings.DbPath / "INDEX.tmp");

        close_file(open_file(this->indexPath)); // creates it, or throws: compact() would replace an INDEX it could not read by an empty one
        this->index.open(this->indexPath, std::ios::in | std::ios::out | std::ios::binary);

        this->loadIndexIntoMemory(isStored, cleanStop);
        this->compact();
    }

    IndexManager::~IndexManager() {
        this->push();
        if (this->index.is_open()) {
            this->index.close();
        }
    }

    IndexEntry IndexManager::toEntry(std::string_view key, const Location& loc) {
        return { std::string(key), loc.offset, loc.segmentId, loc.size, false, loc.expiresAt, loc.valueCrc };
    }

    Location IndexManager::toLocation(const IndexEntry& entry) {
        return { entry.offset, entry.segmentId, entry.size, entry.expiresAt, entry.valueCrc };
    }

    void IndexManager::loadIndexIntoMemory(const std::function<bool(const IndexEntry&)>& isStored, bool cleanStop) {
        std::unique_lock<std::mutex> lock(this->mtx);
        this->index.clear();
        this->index.seekg(0, std::ios::beg);
        const std::string data((std::istreambuf_iterator<char>(this->index)), std::istreambuf_iterator<char>());
        if (data.size() != std::filesystem::file_size(this->indexPath)) {
            throw std::runtime_error("cannot read the whole of " + this->indexPath.string());
        }
        this->index.clear();
        const auto refuse = [](const std::filesystem::path& file) {
            throw std::runtime_error(std::format("{} is missing or cut: is this copy of the database complete? If the file is lost, delete shards/CLEAN to start without its keys", file.string()));
        };
        if (cleanStop && data.size() < INDEX_MAGIC.size()) {
            refuse(this->indexPath);
        }

        if (data.empty()) {
            this->pending = INDEX_MAGIC;
        } else {
            if (!data.starts_with(INDEX_MAGIC)) {
                ZestLog(LogLevel::Warning, std::format("IndexManager - {} has a damaged file header, reading its records anyway", this->indexPath.string()));
            }
            size_t pos = INDEX_MAGIC.size();
            size_t goodEnd = pos;
            size_t skipped = 0;
            size_t pendingSkip = 0;
            size_t missing = 0;
            while (pos < data.size()) {
                IndexEntry entry;
                size_t next = pos;
                if (!decodeRecord(data, next, entry)) {
                    pos++;
                    pendingSkip++;
                    continue;
                }
                skipped += pendingSkip;
                pendingSkip = 0;
                if (entry.isTombstone) {
                    this->memoryTree.erase(entry.key);
                } else if (cleanStop || !isStored || isStored(entry)) {
                    this->memoryTree.put(entry.key, toLocation(entry));
                } else {
                    // Replaced in place by what the key had before, which takes no space: on a full disk, compact() cannot
                    // rewrite the file, and the next values could take the place that this record points to
                    const std::optional<Location> old = this->memoryTree.find(entry.key);
                    IndexEntry previous = old ? toEntry(entry.key, *old) : entry;
                    previous.isTombstone = !old;
                    const std::string record = encodeRecord(previous);
                    this->index.seekp(static_cast<std::streamoff>(pos));
                    this->index.write(record.data(), static_cast<std::streamsize>(record.size()));
                    missing++;
                }
                pos = next;
                goodEnd = next;
            }
            if (cleanStop && goodEnd < data.size()) {
                refuse(this->indexPath);
            }
            if (cleanStop && isStored) {
                // Only the last record of each key counts: a compaction may have deleted the segments of the others
                this->memoryTree.scan("", [&](std::string_view, const Location& loc) {
                    const IndexEntry entry = toEntry("", loc);
                    if (!entry.isExpired() && !isStored(entry)) {
                        refuse(this->indexPath.parent_path() / "seg" / std::format("{}.seg", loc.segmentId));
                    }
                    return true;
                });
            }

            if (skipped > 0) {
                ZestLog(LogLevel::Error, std::format("IndexManager - Skipped {} corrupted bytes in {}: the records they held are lost", skipped, this->indexPath.string()));
            }
            if (missing > 0) {
                if (!flush_and_fsync(this->index, this->indexPath)) {
                    throw std::runtime_error(std::format("cannot remove the records of {} whose value is not on disk", this->indexPath.string()));
                }
                ZestLog(LogLevel::Warning, std::format("IndexManager - Ignored {} records of {} whose value is not on disk", missing, this->indexPath.string()));
            }
            if (goodEnd < data.size()) {
                ZestLog(LogLevel::Warning, std::format("IndexManager - Truncating {} unreadable bytes at the end of the INDEX", data.size() - goodEnd));
                this->index.close();
                std::filesystem::resize_file(this->indexPath, static_cast<std::uintmax_t>(goodEnd));
                this->index.open(this->indexPath, std::ios::in | std::ios::out | std::ios::binary);
            }
        }
        this->index.seekp(0, std::ios::end);
        this->recomputeSizes();
        ZestLog(LogLevel::Info, "IndexManager - Loaded entries into memory tree.");
    }

    void IndexManager::dropExpired(uint64_t date) {
        std::vector<std::string> expired;
        this->memoryTree.scan("", [&expired, date](std::string_view key, const Location& loc) {
            if (loc.expiresAt != 0 && loc.expiresAt <= date) {
                expired.emplace_back(key);
            }
            return true;
        });
        for (const auto& key : expired) {
            this->memoryTree.erase(key);
        }
        this->memoryTree.shrink();
        this->recomputeSizes();
    }

    void IndexManager::recomputeSizes() {
        uint64_t total = 0;
        this->memoryTree.scan("", [&total](std::string_view, const Location& loc) {
            total += loc.size;
            return true;
        });
        this->liveSize = total;
        this->treeMemory = this->memoryTree.memory();
    }

    void IndexManager::append(const IndexEntry& entry) {
        // The WAL already has the records of the pending changes, but not the one of this change
        if (this->pending.size() >= MAX_PENDING && (!this->syncWAL || this->syncWAL())) {
            this->writePending();
        }
        const std::string record = encodeRecord(entry);
        this->pending += record;
        if (this->changes) {
            this->changes->records += record;
        }
    }

    bool IndexManager::writePending() {
        this->index.clear();
        this->index.write(this->pending.data(), static_cast<std::streamsize>(this->pending.size()));
        if (!this->index.flush().good()) {
            return false;
        }
        this->pending = std::string();
        this->canSync = true;
        return true;
    }

    template <typename Visitor>
    void IndexManager::forEachMatching(const ValidationRule& rule, Visitor&& visit) const {
        const uint64_t now = nowMs();
        const auto visitLive = [&](std::string_view key, const Location& loc) {
            if (rule.reverse ? key < rule.from : rule.isPast(key)) {
                return false;
            }
            const bool expired = loc.expiresAt != 0 && loc.expiresAt <= now;
            return expired || (rule.func && !rule.func(key)) || visit(key, loc);
        };
        if (rule.reverse) {
            this->memoryTree.scanBack(rule.to, visitLive);
        } else {
            this->memoryTree.scan(rule.from, visitLive);
        }
    }

    IndexEntry IndexManager::search(const std::string& key) {
        std::unique_lock<std::mutex> lock(this->mtx);

        if (const std::optional<Location> loc = this->memoryTree.find(key)) {
            IndexEntry entry = toEntry(key, *loc);
            if (!entry.isExpired()) {
                return entry;
            }
        }

        return { "", INVALID_OFFSET, INVALID_SEGMENT_ID, 0, false };
    }

    void IndexManager::update(const std::string& key, const IndexEntry& entry) {
        std::unique_lock<std::mutex> lock(this->mtx);

        const std::optional<Location> old = this->memoryTree.find(key);
        if (!old) {
            return;
        }

        IndexEntry record = entry;
        record.key = key;
        this->append(record);
        this->liveSize -= old->size;
        if (entry.isTombstone) {
            this->memoryTree.erase(key);
        } else {
            this->memoryTree.put(key, toLocation(entry));
            this->treeMemory = this->memoryTree.memory();
            this->liveSize += entry.size;
        }
    }

    void IndexManager::insert(const IndexEntry& entry) {
        std::unique_lock<std::mutex> lock(this->mtx);
        this->append(entry);
        if (const std::optional<Location> old = this->memoryTree.put(entry.key, toLocation(entry))) {
            this->liveSize -= old->size;
        }
        this->treeMemory = this->memoryTree.memory();
        this->liveSize += entry.size;
    }

    bool IndexManager::hasRoom(const std::string& key) {
        const uint64_t limit = this->settings.IndexMemory / NUM_SHARDS;
        if (this->settings.IndexMemory == 0 || this->treeMemory < limit) {
            return true;
        }
        std::unique_lock<std::mutex> lock(this->mtx);
        if (this->memoryTree.fits(key)) {
            return true;
        }
        {
            static std::mutex oneAtATime; // a rebuild copies the keys of its shard: never all the shards at once
            std::lock_guard<std::mutex> turn(oneAtATime);
            if (const auto now = std::chrono::steady_clock::now(); now >= this->nextDrop) { // it reads every key
                // Not those of the last second: a command may be giving one of them a new date
                this->dropExpired(nowMs() - 1000);
                this->nextDrop = now + std::chrono::seconds(1);
            }
            if (!this->memoryTree.fits(key)) {
                this->memoryTree.squeeze();
            }
        }
        this->treeMemory = this->memoryTree.memory();
        return this->treeMemory < limit || this->memoryTree.fits(key);
    }

    std::vector<IndexEntry> IndexManager::getAll(unsigned int limit) {
        ValidationRule everyKey;
        everyKey.limit = limit;
        return this->findMatching(everyKey);
    }

    std::vector<IndexEntry> IndexManager::findMatching(const ValidationRule& rule) {
        std::vector<IndexEntry> res;
        if (rule.limit == 0) {
            return res;
        }
        std::unique_lock<std::mutex> lock(this->mtx);
        this->forEachMatching(rule, [&](std::string_view key, const Location& loc) {
            res.push_back(toEntry(key, loc));
            return res.size() < rule.limit;
        });
        return res;
    }

    size_t IndexManager::size() {
        std::unique_lock<std::mutex> lock(this->mtx);
        return this->memoryTree.size();
    }

    size_t IndexManager::count(const ValidationRule& rule) {
        size_t n = 0;
        if (rule.timeLeft) {
            this->forEachPage(
                [&n](const std::vector<IndexEntry>& page) {
                    n += page.size();
                    return true;
                },
                rule);
            return n;
        }
        std::unique_lock<std::mutex> lock(this->mtx);
        this->forEachMatching(rule, [&n](std::string_view, const Location&) {
            n++;
            return true;
        });
        return n;
    }

    std::vector<std::string> IndexManager::keys(const ValidationRule& rule) {
        std::vector<std::string> res;
        if (rule.limit == 0) {
            return res;
        }
        size_t size = 0;
        const auto add = [&](std::string_view key) {
            res.emplace_back(key);
            size += key.size() + 3; // its quotes and its comma
            // By blocks: every shard changes the same counter
            return res.size() < rule.limit && (size < 4096 || rule.fitsInReply(std::exchange(size, 0)));
        };
        if (rule.timeLeft) {
            this->forEachPage([&add](const std::vector<IndexEntry>& page) { return std::ranges::all_of(page, [&add](const IndexEntry& entry) { return add(entry.key); }); }, rule);
            return res;
        }
        std::unique_lock<std::mutex> lock(this->mtx);
        this->forEachMatching(rule, [&add](std::string_view key, const Location&) { return add(key); });
        return res;
    }

    void IndexManager::forEachPage(const std::function<bool(std::vector<IndexEntry>&)>& visit, ValidationRule rule) {
        // A regex is slow, and may match nothing: it runs here, on whole pages
        const auto regex = rule.timeLeft ? std::exchange(rule.func, nullptr) : nullptr;
        rule.limit = PAGE_KEYS;
        for (std::vector<IndexEntry> page = this->findMatching(rule); !page.empty(); page = this->findMatching(rule)) {
            rule.startAfter(page.back().key);
            if (regex) {
                std::erase_if(page, [&regex](const IndexEntry& entry) { return !regex(entry.key); });
            }
            if (!visit(page)) {
                return;
            }
        }
    }

    std::optional<std::unordered_set<uint32_t>> IndexManager::compact(const std::function<bool(const std::unordered_set<uint32_t>&)>& syncValues, const std::function<std::unique_lock<std::mutex>()>& settleWAL) {
        ZestLog(LogLevel::Debug, "Starting index compaction...");
        {
            std::scoped_lock lock(this->fileMtx, this->mtx);
            this->changes.emplace();
        }

        const std::filesystem::path tmpPath = this->indexPath.parent_path() / "INDEX.tmp";
        std::fstream tmp(tmpPath, std::ios::out | std::ios::in | std::ios::binary | std::ios::trunc);
        tmp.write(INDEX_MAGIC.data(), static_cast<std::streamsize>(INDEX_MAGIC.size()));
        std::unordered_set<uint32_t> used;
        this->forEachPage([&tmp, &used](const std::vector<IndexEntry>& page) {
            for (const auto& entry : page) {
                const std::string record = encodeRecord(entry);
                tmp.write(record.data(), static_cast<std::streamsize>(record.size()));
                used.insert(entry.segmentId);
            }
            return true;
        });
        bool written = tmp.good() && (!syncValues || syncValues(used)) && flush_and_fsync(tmp, tmpPath);

        std::lock_guard<std::mutex> fileLock(this->fileMtx);
        std::unique_lock<std::mutex> lock(this->mtx);
        // Replayed after the entries above, the last record of a key wins: the new file gives the same state as the current one.
        // Only what was already synced is synced again: the values of the later records may not be on disk yet. The lock is
        // released meanwhile, so that no command waits for the disk.
        if (written && this->changes && this->changes->synced > 0) {
            const std::string synced = this->changes->records.substr(0, this->changes->synced);
            this->changes->records.erase(0, synced.size());
            this->changes->pushed -= synced.size();
            lock.unlock();
            tmp.write(synced.data(), static_cast<std::streamsize>(synced.size()));
            written = flush_and_fsync(tmp, tmpPath);
            lock.lock();
        }
        // The new file also holds changes whose WAL record may not be on disk yet, see `pending`
        std::unique_lock<std::mutex> noWrites;
        if (written && settleWAL) {
            lock.unlock();
            noWrites = settleWAL();
            written = noWrites.owns_lock();
            lock.lock();
        }
        const std::string added = std::exchange(this->changes, std::nullopt).value_or(Changes{}).records;
        if (written) {
            tmp.write(added.data(), static_cast<std::streamsize>(added.size()));
            written = tmp.flush().good();
        }
        tmp.close();

        std::error_code ec;
        if (!written) {
            ZestLog(LogLevel::Error, "Compact failed: could not write INDEX.tmp or the WAL, keeping the current INDEX");
            std::filesystem::remove(tmpPath, ec);
            return std::nullopt;
        }

        this->index.close();
        std::filesystem::rename(tmpPath, this->indexPath, ec);
        this->index.open(this->indexPath, std::ios::in | std::ios::out | std::ios::binary);
        this->index.seekp(0, std::ios::end);
        if (ec || !this->index.is_open()) {
            ZestLog(LogLevel::Error, std::format("Compact failed: could not replace the INDEX: {}", ec.message()));
            return std::nullopt;
        }

        this->pending = std::string(); // the new file has them
        this->canSync = !added.empty();
        this->dropExpired(nowMs());
        ZestLog(LogLevel::Debug, "Index compaction completed successfully.");
        return used;
    }

    bool IndexManager::flush() {
        return this->push() && this->sync();
    }

    bool IndexManager::push() {
        std::lock_guard<std::mutex> lock(this->mtx);
        if (!this->pending.empty() && !this->writePending()) {
            ZestLog(LogLevel::Error, std::format("IndexManager::push - cannot write to {}", this->indexPath.string()));
            return false;
        }
        if (this->changes) {
            this->changes->pushed = this->changes->records.size();
        }
        return true;
    }

    size_t IndexManager::pendingSize() {
        std::lock_guard<std::mutex> lock(this->mtx);
        return this->pending.size();
    }

    bool IndexManager::sync() {
        std::lock_guard<std::mutex> fileLock(this->fileMtx);
        std::unique_lock<std::mutex> lock(this->mtx);
        if (!this->canSync) {
            return true;
        }
        this->canSync = false;
        const size_t pushed = this->changes ? this->changes->pushed : 0;
        lock.unlock();
        const bool ok = sync_to_disk(this->indexPath);
        lock.lock();
        if (!ok) {
            this->canSync = true;
        } else if (this->changes) {
            this->changes->synced = pushed;
        }
        return ok;
    }

} // namespace Zest
