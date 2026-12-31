#include "Shard.hpp"

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <format>
#include <fstream>
#include <future>
#include <iostream>
#include <openssl/evp.h>
#include <regex>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "Logger.hpp"
#include "lib/json.hpp"

namespace Zest {

    namespace fs = std::filesystem;

    namespace {
        constexpr auto COMPACTION_CHECK_PERIOD = std::chrono::seconds(1);
        constexpr uint64_t COMPACTION_DEAD_PERCENT = 50; // matches moveLiveValues(), which empties the segments less than half live
        constexpr size_t MOVES_PER_LOCK = 1000;          // keys moved at once by a compaction, in less than 1 ms

        // Held by the shard that is compacting: the others wait for their turn, so they never all use the disk at once
        std::mutex compactionTurnMtx;
    } // namespace

    bool appendIfUtf8(std::string& out, std::string_view text) {
        if (std::ranges::all_of(text, [](char c) { return c >= ' ' && c <= '~' && c != '"' && c != '\\'; })) {
            // Nothing to escape or to check: far cheaper than the library
            out += '"';
            out += text;
            out += '"';
            return true;
        }
        try {
            out += nlohmann::json(text).dump();
            return true;
        } catch (const nlohmann::json::type_error&) {
            return false;
        }
    }

    void appendJsonString(std::string& out, std::string_view text) {
        if (!appendIfUtf8(out, text)) {
            out += nlohmann::json(text).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
        }
    }

    void appendJsonValue(std::string& out, std::string_view value) {
        if (!appendIfUtf8(out, value)) {
            out += "{\"base64\":\"" + toBase64(value) + "\"}";
        }
    }

    std::string toBase64(std::string_view bytes) {
        std::string out((bytes.size() + 2) / 3 * 4 + 1, '\0'); // with the null that OpenSSL adds
        EVP_EncodeBlock(reinterpret_cast<unsigned char*>(out.data()), reinterpret_cast<const unsigned char*>(bytes.data()), static_cast<int>(bytes.size()));
        out.pop_back();
        return out;
    }

    std::string fromBase64(std::string_view text) {
        std::string out(text.size() / 4 * 3, '\0');
        EVP_DecodeBlock(reinterpret_cast<unsigned char*>(out.data()), reinterpret_cast<const unsigned char*>(text.data()), static_cast<int>(text.size()));
        out.resize(out.size() - static_cast<size_t>(std::ranges::count(text, '='))); // decoded as zeros
        return out;
    }

    ResultType addInteger(std::string_view text, int64_t delta) {
        int64_t current = 0;
        const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), current);
        if (ec != std::errc() || end != text.data() + text.size()) {
            return { ResultType::Code::NotAnInteger };
        }
        if ((delta > 0 && current > INT64_MAX - delta) || (delta < 0 && current < INT64_MIN - delta)) {
            return { ResultType::Code::IntegerOverflow };
        }
        return { ResultType::Code::Success, std::to_string(current + delta), 1 };
    }

    Shard::Shard(Settings& baseSettings, int shardIdNum, bool cleanStop)
        : settings(baseSettings),
          shardId(shardIdNum) {
        this->boot(cleanStop);
    }

    Shard::~Shard() {
        this->stop();
    }

    void Shard::boot(bool cleanStop) {
        fs::path shardPath = this->settings.DbPath / "shards" / std::to_string(shardId);
        fs::path indexPath = shardPath / "INDEX";
        fs::path walPath = shardPath / "WAL";

        if (!fs::exists(indexPath)) {
            // With a new INDEX, the next compaction would delete the segments as unused
            const auto holdsValues = [](const fs::directory_entry& segment) { return segment.is_regular_file() && segment.file_size() > 0; };
            if (fs::exists(shardPath / "seg") && std::ranges::any_of(fs::directory_iterator(shardPath / "seg"), holdsValues)) {
                throw std::runtime_error(std::format("{} is missing, but its shard holds values: is this copy of the database complete?", indexPath.string()));
            }
            ZestLog(LogLevel::Info, std::format("Creating INDEX for shard {} at {}", shardId, indexPath.string()));

            if (auto parent = indexPath.parent_path(); !fs::exists(parent)) {
                fs::create_directories(parent);
            }

            std::ofstream idx(indexPath);
            if (!idx) {
                ZestLog(LogLevel::Error, std::format("Failed to create INDEX for shard {}", shardId));
                throw std::runtime_error("Failed to create INDEX for shard");
            }
        }

        if (!fs::exists(shardPath / "seg")) {
            fs::create_directory(shardPath / "seg");
        }

        if (!fs::exists(walPath)) {
            ZestLog(LogLevel::Info, std::format("Creating the WAL at {}", walPath.string()));

            if (auto parent = walPath.parent_path(); !fs::exists(parent)) {
                fs::create_directories(parent);
            }

            std::ofstream walFile(walPath);
            if (!walFile) {
                ZestLog(LogLevel::Error, std::format("Failed to create WAL at {}", walPath.string()));
                throw std::runtime_error("Failed to create WAL");
            }
        }

        this->wal = std::make_unique<WAL>(this->settings, walPath);

        // From here on, the shard's components see the shard folder as their DbPath (segments go to <shard>/seg)
        this->settings.DbPath = shardPath;
        this->settings.IndexPath = indexPath;
        this->settings.WalPath = walPath;

        this->storageManager = std::make_unique<StorageManager>(this->settings);
        this->indexManager = std::make_unique<IndexManager>(this->settings, [this](const IndexEntry& entry) { return this->storageManager->contains(entry); }, [this] { return this->wal->sync(); }, cleanStop);

        this->cache = std::make_unique<LRUCache>(this->settings.CacheSize, this->settings.CacheMemory / NUM_SHARDS);

        ZestLog(LogLevel::Info, std::format("Shard {} initialized successfully", this->shardId));

        // The cache is warmed on a separate thread while the compactor starts; the constructor still waits for it
        std::promise<void> cachePromise;
        std::future<void> cacheFuture = cachePromise.get_future();

        std::thread cacheThread([this, promise = std::move(cachePromise)]() mutable {
            this->fillCache();
            promise.set_value();
        });

        this->compactorThread = std::jthread([this](const std::stop_token& stopToken) {
            std::unique_lock<std::mutex> lock(this->compactorThreadMtx);

            ZestLog(LogLevel::Info, "Starting the compactor...");

            auto lastCompaction = std::chrono::steady_clock::now();
            uint64_t deadAfterLast = 0;
            while (!stopToken.stop_requested()) {
                this->threadCV.wait_for(lock, stopToken, COMPACTION_CHECK_PERIOD, [stopToken] { return stopToken.stop_requested(); });
                if (stopToken.stop_requested()) {
                    break;
                }
                this->pushSettled(IndexManager::MAX_PENDING / 2); // here rather than in a write, which would sync the WAL under `readMtx`

                unsigned int interval;
                unsigned long segSize;
                {
                    std::shared_lock<std::shared_mutex> settingsLock(this->readMtx);
                    interval = this->settings.CompactingInterval;
                    segSize = this->settings.SegSize;
                }
                const uint64_t dead = this->deadBytes();
                // At least a segment of new dead data since the last run: dead data compaction could not move (in the
                // segment being written) must not start it again at every check
                const bool fragmented = dead * 100 >= this->storageManager->totalBytes() * COMPACTION_DEAD_PERCENT && dead >= deadAfterLast + segSize;
                // Expired keys only count as dead once a compaction drops them: the interval bounds how long they stay
                const bool overdue = std::chrono::steady_clock::now() - lastCompaction >= std::chrono::seconds(interval);
                if (!fragmented && !overdue) {
                    continue;
                }

                std::unique_lock<std::mutex> turn(compactionTurnMtx, std::try_to_lock);
                if (!turn.owns_lock()) {
                    continue; // another shard is compacting: try again at the next check
                }
                try {
                    this->compact();
                } catch (const std::exception& e) { // which would end the whole server
                    ZestLog(LogLevel::Error, std::format("Compactor - shard {} was not compacted: {}", this->shardId, e.what()));
                }
                turn.unlock();
                lastCompaction = std::chrono::steady_clock::now();
                deadAfterLast = this->deadBytes();
                ZestLog(LogLevel::Debug, std::format("Compactor - shard {} compacted, {} dead bytes left", this->shardId, deadAfterLast));
            }
            ZestLog(LogLevel::Info, "Stopping the compactor...");
        });

        cacheFuture.wait();

        if (cacheThread.joinable()) {
            cacheThread.join();
        }
    }

    uint64_t Shard::deadBytes() {
        const uint64_t total = this->storageManager->totalBytes();
        const uint64_t live = this->indexManager->liveBytes();
        return total > live ? total - live : 0;
    }

    size_t Shard::keyCount() {
        return this->indexManager->size();
    }

    size_t Shard::countKeys(const std::function<bool(const std::string& key)>& matches) {
        size_t count = 0;
        this->indexManager->forEachPage([&](const std::vector<IndexEntry>& page) {
            count += static_cast<size_t>(std::ranges::count_if(page, matches, &IndexEntry::key));
            return true;
        });
        return count;
    }

    uint64_t Shard::liveBytes() {
        return this->indexManager->liveBytes();
    }

    uint64_t Shard::storedBytes() {
        return this->storageManager->totalBytes();
    }

    uint64_t Shard::indexMemory() {
        return this->indexManager->memory();
    }

    bool Shard::hasRoom(const std::string& key) {
        return this->indexManager->hasRoom(key);
    }

    size_t Shard::cacheEntries() {
        return this->cache->size();
    }

    unsigned int Shard::cacheCapacity() {
        return this->cache->getCapacity();
    }

    void Shard::compact() {
        std::unique_lock<std::shared_mutex> compactionLock(this->compactionMtx);
        uint32_t current = 0;
        unsigned long segSize = 0;
        {
            // Between two writes, when every stored value is in the index: from here on, nothing new points to a segment before the current one
            std::shared_lock<std::shared_mutex> shardLock(this->readMtx);
            current = this->storageManager->currentSegmentId();
            segSize = this->settings.SegSize;
        }
        const std::unordered_set<uint32_t> usedBefore = this->moveLiveValues(current, segSize);

        const auto syncValues = [this](const std::unordered_set<uint32_t>& ids) { return this->storageManager->flush(&ids); };
        const auto rewriteIndex = [&] { return this->indexManager->compact(syncValues, [this] { return this->settleWAL(); }); };
        const auto removeAllBut = [this, current](const std::unordered_set<uint32_t>& used) {
            std::unique_lock<std::shared_mutex> shardLock(this->readMtx);
            if (this->indexManager->size() == 0) {
                this->storageManager->removeUnusedSegments({}); // the current one too
            } else {
                this->storageManager->removeUnusedSegments(used, current);
            }
        };

        std::optional<std::unordered_set<uint32_t>> used = rewriteIndex();
        if (!used) {
            // The disk may be full: the segments that were already dead go first, to make room for a second try. The flush
            // makes the current INDEX forget them: if it fails too, a crash before that try may lose the keys whose last
            // write was not on disk.
            this->pushSettled(0);
            this->syncData();
            removeAllBut(usedBefore);
            used = rewriteIndex();
        }
        if (used) {
            removeAllBut(*used);
        }
        this->pruneJsonIndexes();
        this->compactionCount++;
    }

    void Shard::setJsonIndexes(const std::vector<JsonIndexSettings>& wanted) {
        std::unique_lock<std::shared_mutex> lock(this->readMtx);
        std::vector<JsonIndex> kept;
        for (const JsonIndexSettings& def : wanted) {
            const auto existing = std::ranges::find(this->jsonIndexes, def, &JsonIndex::definition);
            if (existing != this->jsonIndexes.end()) {
                kept.push_back(std::move(*existing));
                continue;
            }
            JsonIndex& index = kept.emplace_back(def);
            ValidationRule rule;
            rule.restrictTo(def.prefix);
            this->indexManager->forEachPage(
                [&](const std::vector<IndexEntry>& page) {
                    for (const IndexEntry& entry : page) {
                        if (const std::optional<std::string> value = this->storageManager->read(entry)) {
                            index.put(entry.key, *value);
                        }
                    }
                    return true;
                },
                rule);
        }
        this->jsonIndexes = std::move(kept);
    }

    std::vector<std::string> Shard::findJson(const JsonIndexSettings& wanted, std::string_view value, const ValidationRule& rule) {
        std::shared_lock<std::shared_mutex> lock(this->readMtx);
        const auto index = std::ranges::find(this->jsonIndexes, wanted, &JsonIndex::definition);
        return index != this->jsonIndexes.end() ? index->find(value, rule) : std::vector<std::string>();
    }

    void Shard::pruneJsonIndexes() {
        const auto isGone = [this](const std::string& key) { return this->findLocked(key).segmentId == INVALID_SEGMENT_ID; };
        std::vector<std::string> gone;
        {
            std::shared_lock<std::shared_mutex> lock(this->readMtx);
            for (const JsonIndex& index : this->jsonIndexes) {
                std::ranges::copy_if(index.keys(), std::back_inserter(gone), isGone);
            }
        }
        if (gone.empty()) {
            return;
        }
        std::unique_lock<std::shared_mutex> lock(this->readMtx);
        for (const std::string& key : gone) {
            if (isGone(key)) { // not written again meanwhile
                for (JsonIndex& index : this->jsonIndexes) {
                    index.erase(key);
                }
            }
        }
    }

    std::unordered_set<uint32_t> Shard::moveLiveValues(uint32_t current, unsigned long segSize) {
        std::vector<IndexEntry> entries;
        std::unordered_set<uint32_t> used;
        std::unordered_map<uint32_t, uint64_t> liveBytes;
        this->indexManager->forEachPage([&](std::vector<IndexEntry>& page) {
            for (IndexEntry& entry : page) {
                if (entry.segmentId < current) {
                    used.insert(entry.segmentId);
                    liveBytes[entry.segmentId] += entry.size;
                    entries.push_back(std::move(entry));
                }
            }
            return true;
        });
        std::erase_if(entries, [&](const IndexEntry& entry) { return liveBytes[entry.segmentId] * 2 >= segSize; });

        std::vector<IndexEntry> copies;
        copies.reserve(entries.size());
        std::unordered_set<uint32_t> written;
        for (const IndexEntry& entry : entries) {
            {
                std::shared_lock<std::shared_mutex> shardLock(this->readMtx);
                copies.push_back(this->storageManager->copy(entry, false));
            }
            if (copies.back().segmentId == INVALID_SEGMENT_ID) {
                std::unique_lock<std::shared_mutex> shardLock(this->readMtx);
                copies.back() = this->storageManager->copy(entry, true);
            }
            written.insert(copies.back().segmentId);
        }
        // The copies must be on disk before the index points to them, otherwise a crash would lose the values
        if (!this->storageManager->flush(&written)) {
            ZestLog(LogLevel::Error, std::format("Shard {} - flush failed after copying values, keeping the old ones", this->shardId));
            return used;
        }

        for (size_t i = 0; i < entries.size();) {
            {
                std::lock_guard<std::mutex> order(this->writeOrderMtx);
                std::unique_lock<std::shared_mutex> shardLock(this->readMtx);
                for (const size_t end = std::min(i + MOVES_PER_LOCK, entries.size()); i < end; i++) {
                    IndexEntry entry = this->indexManager->search(entries[i].key);
                    const bool unchanged = entry.segmentId == entries[i].segmentId && entry.offset == entries[i].offset;
                    if (unchanged && copies[i].segmentId != INVALID_SEGMENT_ID) {
                        entry.segmentId = copies[i].segmentId;
                        entry.offset = copies[i].offset;
                        this->indexManager->update(entries[i].key, entry);
                    }
                }
            }
            this->pushSettled(IndexManager::MAX_PENDING / 2);
            std::this_thread::sleep_for(std::chrono::milliseconds(1)); // lets the waiting requests take the lock
        }
        return used;
    }

    void Shard::fillCache() {
        std::shared_lock<std::shared_mutex> lock(this->readMtx); // the compactor has started
        std::vector<IndexEntry> entries = this->indexManager->getAll();
        int numKeysInserted = 0;

        std::unordered_set<std::string> seenKeys;
        unsigned int entriesCount = static_cast<unsigned int>(entries.size());
        unsigned int cacheLimit = (this->settings.CacheSize < entriesCount) ? this->settings.CacheSize : entriesCount;

        for (unsigned int i = 0; i < cacheLimit; i++) {
            if (entries[i].segmentId == INVALID_SEGMENT_ID || entries[i].isTombstone) {
                continue;
            }
            if (seenKeys.find(entries[i].key) != seenKeys.end()) {
                continue;
            }
            seenKeys.insert(entries[i].key);

            const std::optional<std::string> value = this->storageManager->read(entries[i]);
            if (!value) {
                continue;
            }
            this->cache->put(entries[i].key, *value, entries[i].expiresAt);
            if (this->cache->size() <= static_cast<size_t>(numKeysInserted)) {
                break; // CacheMemory is reached: the next values would only evict these ones
            }
            numKeysInserted++;
        }
        ZestLog(LogLevel::Info, std::format("Shard {} cache filled with {} keys", shardId, numKeysInserted));
    }

    ResultType Shard::get(const std::string& key) {
        auto start = std::chrono::high_resolution_clock::now();
        std::shared_lock<std::shared_mutex> lock(this->readMtx);

        if (std::optional<CachedValue> cached = this->cache->get(key)) {
            auto end = std::chrono::high_resolution_clock::now();
            double latency = std::chrono::duration<double, std::milli>(end - start).count();
            this->perfMonitor.addGetStats(false, latency);
            return { ResultType::Code::Success, std::move(cached->value), 1 };
        }

        IndexEntry entry;
        entry = this->indexManager->search(key);

        if (entry.segmentId != INVALID_SEGMENT_ID && !entry.isTombstone) {
            std::optional<std::string> value = this->storageManager->read(entry);
            if (!value) {
                return { ResultType::Code::ReadFailed };
            }

            this->cache->offer(key, *value, entry.expiresAt);

            auto end = std::chrono::high_resolution_clock::now();
            double latency = std::chrono::duration<double, std::milli>(end - start).count();
            this->perfMonitor.addGetStats(true, latency);
            return { ResultType::Code::Success, std::move(*value), 1 };
        }

        auto end = std::chrono::high_resolution_clock::now();
        double latency = std::chrono::duration<double, std::milli>(end - start).count();
        this->perfMonitor.addGetStats(true, latency);
        return { ResultType::Code::KeyNotFound };
    }

    ResultType Shard::set(const std::string& key, const std::string& value, uint64_t expiresAt, bool returnOld) {
        std::unique_lock<std::shared_mutex> lock(this->readMtx);
        ResultType old;
        if (returnOld) {
            uint64_t unused = 0;
            old = this->readLocked(key, unused);
            if (old.code != ResultType::Code::Success && old.code != ResultType::Code::KeyNotFound) {
                return old;
            }
        }
        ResultType written = this->writeLocked(key, value, expiresAt);
        if (written.code == ResultType::Code::Success) {
            written.response = std::move(old.response);
        }
        return written;
    }

    ResultType Shard::setnx(const std::string& key, const std::string& value, uint64_t expiresAt) {
        std::unique_lock<std::shared_mutex> lock(this->readMtx);
        IndexEntry existing = this->indexManager->search(key);
        if (existing.segmentId != INVALID_SEGMENT_ID && !existing.isTombstone) {
            return { ResultType::Code::KeyExists };
        }
        return this->writeLocked(key, value, expiresAt);
    }

    ResultType Shard::replace(const std::string& key, const std::string& value, uint64_t& expiresAt) {
        std::unique_lock<std::shared_mutex> lock(this->readMtx);
        IndexEntry existing = this->indexManager->search(key);
        if (existing.segmentId == INVALID_SEGMENT_ID || existing.isTombstone) {
            expiresAt = 0;
            return { ResultType::Code::KeyNotFound };
        }
        expiresAt = existing.expiresAt;
        return this->writeLocked(key, value, expiresAt);
    }

    ResultType Shard::writeLocked(const std::string& key, const std::string& value, uint64_t expiresAt) {
        auto start = std::chrono::high_resolution_clock::now();

        // The value is stored first, then the index points to it. Both are buffered, so a crash can keep the second one only:
        // such a record is ignored when the INDEX is loaded
        const IndexEntry entry = this->storeLocked(key, value, expiresAt);

        if (entry.segmentId == INVALID_SEGMENT_ID) {
            ZestLog(LogLevel::Error, std::format("Shard::set - FAILED to write key: {} in shard {} "
                                                 "- segment id {}",
                                                 key, shardId, entry.segmentId));
            auto end = std::chrono::high_resolution_clock::now();
            double latency = std::chrono::duration<double, std::milli>(end - start).count();
            this->perfMonitor.addSetStats(false, latency);
            return { ResultType::Code::WriteFailed };
        }

        this->applyLocked(entry, value);

        auto end = std::chrono::high_resolution_clock::now();
        double latency = std::chrono::duration<double, std::milli>(end - start).count();
        this->perfMonitor.addSetStats(false, latency);
        return { ResultType::Code::Success, "", 1 };
    }

    IndexEntry Shard::storeLocked(const std::string& key, const std::string& value, uint64_t expiresAt) {
        IndexEntry entry = this->storageManager->append(value);
        entry.key = key;
        entry.expiresAt = expiresAt;
        return entry;
    }

    void Shard::applyLocked(const IndexEntry& entry, const std::string& value) {
        this->indexManager->insert(entry);

        // Only refresh a key that is already cached: writes must not evict the keys that are read often
        this->cache->update(entry.key, value, entry.expiresAt);
        for (JsonIndex& index : this->jsonIndexes) {
            index.put(entry.key, value);
        }
    }

    IndexEntry Shard::findLocked(const std::string& key) {
        return this->indexManager->search(key);
    }

    bool Shard::removeLocked(const std::string& key) {
        this->cache->remove(key);
        for (JsonIndex& index : this->jsonIndexes) {
            index.erase(key);
        }
        IndexEntry entry = this->indexManager->search(key);
        if (entry.segmentId == INVALID_SEGMENT_ID || entry.isTombstone) {
            return false;
        }
        entry.isTombstone = true;
        this->indexManager->update(key, entry);
        return true;
    }

    ResultType Shard::del(const std::string& key, const std::string* expected, bool returnOld) {
        auto start = std::chrono::high_resolution_clock::now();
        std::unique_lock<std::shared_mutex> lock(this->readMtx);

        ResultType stored;
        if (expected || returnOld) {
            uint64_t expiresAt = 0;
            stored = this->readLocked(key, expiresAt);
            if (stored.code != ResultType::Code::Success) {
                return stored;
            }
            if (expected && stored.response != *expected) {
                return { ResultType::Code::ValueMismatch };
            }
        }

        if (this->removeLocked(key)) {
            auto end = std::chrono::high_resolution_clock::now();
            double latency = std::chrono::duration<double, std::milli>(end - start).count();
            this->perfMonitor.addDelStats(false, latency);
            return { ResultType::Code::Success, returnOld ? std::move(stored.response) : "", 1 };
        }

        auto end = std::chrono::high_resolution_clock::now();
        double latency = std::chrono::duration<double, std::milli>(end - start).count();
        this->perfMonitor.addDelStats(false, latency);
        return { ResultType::Code::KeyNotFound };
    }

    ResultType Shard::setTTL(const std::string& key, uint64_t expiresAt, bool returnValue) {
        std::unique_lock<std::shared_mutex> lock(this->readMtx);

        ResultType stored;
        if (returnValue) {
            uint64_t unused = 0;
            stored = this->readLocked(key, unused);
            if (stored.code != ResultType::Code::Success) {
                return stored;
            }
        }

        IndexEntry entry = this->indexManager->search(key);
        if (entry.segmentId == INVALID_SEGMENT_ID || entry.isTombstone) {
            return { ResultType::Code::KeyNotFound };
        }

        entry.expiresAt = expiresAt;
        this->indexManager->update(key, entry);
        if (returnValue) {
            this->cache->offer(key, stored.response, expiresAt); // like a get
        } else {
            this->cache->remove(key);
        }
        return { ResultType::Code::Success, std::move(stored.response), 1 };
    }

    ResultType Shard::getTTL(const std::string& key) {
        std::shared_lock<std::shared_mutex> lock(this->readMtx);

        IndexEntry entry = this->indexManager->search(key);
        if (entry.segmentId == INVALID_SEGMENT_ID || entry.isTombstone) {
            return { ResultType::Code::Success, "-2", 0 };
        }
        if (entry.expiresAt == 0) {
            return { ResultType::Code::Success, "-1", 1 };
        }
        const uint64_t now = nowMs();
        if (entry.expiresAt <= now) {
            return { ResultType::Code::Success, "-2", 0 };
        }
        // Rounded up, so a key that still has a few milliseconds left reports 1 second rather than 0
        return { ResultType::Code::Success, std::to_string((entry.expiresAt - now + 999) / 1000), 1 };
    }

    bool Shard::addRow(ResultType& reply, const std::string& key, const std::string& value, const ValidationRule& rule) {
        const size_t before = reply.response.size();
        reply.response += reply.affectedRows > 0 ? ",{" : "{";
        appendJsonString(reply.response, key);
        reply.response += ':';
        appendJsonValue(reply.response, value);
        reply.response += '}';
        reply.affectedRows++;
        return rule.fitsInReply(reply.response.size() - before);
    }

    ResultType Shard::getBy(const ValidationRule& valid) {
        auto start = std::chrono::high_resolution_clock::now();
        std::shared_lock<std::shared_mutex> lock(this->readMtx); // waits for a transaction that has its number but is not in the index yet
        if (valid.timeLeft) {                                    // a regex is slow: the writes go on meanwhile
            lock.unlock();
        }

        ResultType reply = { ResultType::Code::Success, "[" };
        // By pages: the entries of a large shard would take more memory than the largest reply
        this->indexManager->forEachPage(
            [&](const std::vector<IndexEntry>& page) {
                for (const IndexEntry& entry : page) {
                    std::optional<std::string> value;
                    if (lock.owns_lock()) {
                        value = this->storageManager->read(entry);
                    } else {
                        ResultType current = this->peek(entry.key); // the value may have moved, or changed
                        if (current.code == ResultType::Code::KeyNotFound) {
                            continue;
                        }
                        if (current.code == ResultType::Code::Success) {
                            value = std::move(current.response);
                        }
                    }
                    if (!value) {
                        reply.code = ResultType::Code::ReadFailed; // with the rows that can be read
                    } else if (!addRow(reply, entry.key, *value, valid)) {
                        reply.code = ResultType::Code::PayloadTooLarge;
                        return false;
                    }
                }
                return true;
            },
            valid);
        reply.response += ']';

        auto end = std::chrono::high_resolution_clock::now();
        double latency = std::chrono::duration<double, std::milli>(end - start).count();
        this->perfMonitor.addGetByStats(false, latency);

        return reply;
    }

    ResultType Shard::setBy(ValidationRule& valid, const std::string& value) {
        auto start = std::chrono::high_resolution_clock::now();
        std::unique_lock<std::shared_mutex> lock(this->readMtx);
        std::vector<IndexEntry> entries = this->indexManager->findMatching(valid);

        int matchCount = 0;
        ResultType::Code code = ResultType::Code::Success;

        for (const IndexEntry& entry : entries) {
            if (entry.isTombstone || entry.segmentId == INVALID_SEGMENT_ID) {
                continue;
            }
            IndexEntry newEntry = this->storageManager->append(value);

            if (newEntry.segmentId == INVALID_SEGMENT_ID) {
                ZestLog(LogLevel::Error, std::format("Shard::setBy - FAILED to write for key: "
                                                     "{} - segment full",
                                                     entry.key));
                code = ResultType::Code::WriteFailed;
                continue;
            }

            newEntry.key = entry.key;
            newEntry.expiresAt = entry.expiresAt; // setby changes the value, not the expiry

            this->applyLocked(newEntry, value);

            matchCount++;
        }

        auto end = std::chrono::high_resolution_clock::now();
        double latency = std::chrono::duration<double, std::milli>(end - start).count();
        this->perfMonitor.addSetByStats(false, latency);

        return { code, "", matchCount };
    }

    ResultType Shard::delBy(ValidationRule& valid) {
        auto start = std::chrono::high_resolution_clock::now();
        std::unique_lock<std::shared_mutex> lock(this->readMtx);
        std::vector<IndexEntry> entries = this->indexManager->findMatching(valid);

        int matchCount = 0;

        for (const IndexEntry& entry : entries) {
            if (entry.isTombstone || entry.segmentId == INVALID_SEGMENT_ID) {
                continue;
            }
            IndexEntry tombstoneEntry = entry;
            tombstoneEntry.isTombstone = true;

            this->indexManager->update(entry.key, tombstoneEntry);
            this->cache->remove(entry.key);
            for (JsonIndex& index : this->jsonIndexes) {
                index.erase(entry.key);
            }

            matchCount++;
        }

        auto end = std::chrono::high_resolution_clock::now();
        double latency = std::chrono::duration<double, std::milli>(end - start).count();
        this->perfMonitor.addDelByStats(false, latency);

        return { ResultType::Code::Success, "", matchCount };
    }

    ResultType Shard::peek(const std::string& key, IndexEntry* readAt) {
        std::shared_lock<std::shared_mutex> lock(this->readMtx);
        uint64_t expiresAt = 0;
        return this->readLocked(key, expiresAt, readAt);
    }

    ResultType Shard::readLocked(const std::string& key, uint64_t& expiresAt, IndexEntry* readAt) {
        expiresAt = 0;
        if (std::optional<CachedValue> cached = this->cache->get(key)) {
            expiresAt = cached->expiresAt;
            return { ResultType::Code::Success, std::move(cached->value), 1 };
        }
        const IndexEntry entry = this->indexManager->search(key);
        if (entry.segmentId == INVALID_SEGMENT_ID || entry.isTombstone) {
            return { ResultType::Code::KeyNotFound };
        }
        std::optional<std::string> value = this->storageManager->read(entry);
        if (!value) {
            return { ResultType::Code::ReadFailed };
        }
        expiresAt = entry.expiresAt;
        if (readAt) {
            *readAt = entry;
        }
        return { ResultType::Code::Success, std::move(*value), 1 };
    }

    ResultType Shard::incr(const std::string& key, int64_t delta, uint64_t& expiresAt) {
        std::unique_lock<std::shared_mutex> lock(this->readMtx);

        ResultType stored = this->readLocked(key, expiresAt);
        if (stored.code != ResultType::Code::Success && stored.code != ResultType::Code::KeyNotFound) {
            return stored;
        }
        ResultType sum = addInteger(stored.code == ResultType::Code::Success ? stored.response : "0", delta);
        if (sum.code != ResultType::Code::Success) {
            return sum;
        }

        ResultType written = this->writeLocked(key, sum.response, expiresAt);
        if (written.code == ResultType::Code::Success) {
            written.response = std::move(sum.response);
        }
        return written;
    }

    ResultType Shard::cas(const std::string& key, const std::string& expected, const std::string& value, uint64_t& expiresAt, const IndexEntry* readAt) {
        std::unique_lock<std::shared_mutex> lock(this->readMtx);

        if (readAt && readAt->segmentId != INVALID_SEGMENT_ID) {
            const IndexEntry current = this->indexManager->search(key);
            if (current.segmentId == readAt->segmentId && current.offset == readAt->offset) {
                expiresAt = current.expiresAt;
                return this->writeLocked(key, value, expiresAt);
            }
        }
        ResultType stored = this->readLocked(key, expiresAt); // a compaction may have moved the same value
        if (stored.code != ResultType::Code::Success) {
            return stored;
        }
        if (stored.response != expected) {
            return { ResultType::Code::ValueMismatch };
        }
        return this->writeLocked(key, value, expiresAt);
    }

    ResultType Shard::exists(const std::string& key) {
        auto start = std::chrono::high_resolution_clock::now();
        std::shared_lock<std::shared_mutex> lock(this->readMtx);
        IndexEntry entry = this->indexManager->search(key);
        const bool found = entry.segmentId != INVALID_SEGMENT_ID && !entry.isTombstone;
        auto end = std::chrono::high_resolution_clock::now();
        this->perfMonitor.addExistsStats(false, std::chrono::duration<double, std::milli>(end - start).count());
        return { ResultType::Code::Success, found ? "true" : "false", found ? 1 : 0 };
    }

    void Shard::forEachExpiry(const std::function<void(const std::string&, uint64_t)>& visit) {
        this->indexManager->forEachPage([&](const std::vector<IndexEntry>& page) {
            const std::lock_guard<std::mutex> order(this->writeOrderMtx);
            for (const IndexEntry& entry : page) {
                // Read again: a write may have changed the date since the page was read
                if (entry.expiresAt != 0 && this->indexManager->search(entry.key).expiresAt == entry.expiresAt) {
                    visit(entry.key, entry.expiresAt);
                }
            }
            return true;
        });
    }

    size_t Shard::count(const ValidationRule& valid) {
        auto start = std::chrono::high_resolution_clock::now();
        std::shared_lock<std::shared_mutex> lock(this->readMtx); // waits for a transaction that has its number but is not in the index yet
        if (valid.timeLeft) {                                    // a regex is slow: the writes go on meanwhile
            lock.unlock();
        }
        const size_t n = this->indexManager->count(valid);
        auto end = std::chrono::high_resolution_clock::now();
        this->perfMonitor.addCountStats(false, std::chrono::duration<double, std::milli>(end - start).count());
        return n;
    }

    std::vector<std::string> Shard::matchingKeys(const ValidationRule& valid, AddStats addStats) {
        auto start = std::chrono::high_resolution_clock::now();
        std::shared_lock<std::shared_mutex> lock(this->readMtx); // waits for a transaction that has its number but is not in the index yet
        if (valid.timeLeft) {                                    // a regex is slow: the writes go on meanwhile
            lock.unlock();
        }
        std::vector<std::string> keys = this->indexManager->keys(valid);
        if (addStats) {
            auto end = std::chrono::high_resolution_clock::now();
            (this->perfMonitor.*addStats)(false, std::chrono::duration<double, std::milli>(end - start).count());
        }
        return keys;
    }

    bool Shard::flushData() {
        return this->pushIndex() && this->syncData();
    }

    bool Shard::pushIndex() {
        return this->indexManager->push();
    }

    std::unique_lock<std::mutex> Shard::settleWAL() {
        this->wal->sync(); // so that little is left to sync under the lock
        std::unique_lock<std::mutex> order(this->writeOrderMtx);
        return this->wal->sync() ? std::move(order) : std::unique_lock<std::mutex>();
    }

    void Shard::pushSettled(size_t size) {
        if (this->indexManager->pendingSize() < size) {
            return;
        }
        if (const std::unique_lock<std::mutex> noWrites = this->settleWAL()) {
            this->pushIndex();
        }
    }

    bool Shard::syncData() {
        if (this->storageManager->flush() && this->indexManager->sync()) {
            return true;
        }
        ZestLog(LogLevel::Error, std::format("Shard {} - flush failed", this->shardId));
        return false;
    }

    void Shard::stop() {
        if (!this->isStopped.load()) {
            ZestLog(LogLevel::Info, std::format("Exiting shard {}...", shardId));

            this->compactorThread.request_stop();
            this->threadCV.notify_all();

            this->flushData();

            this->isStopped.store(true);
        }
    }

    void Shard::reloadSettings(Settings& set) {
        fs::path shardPath = set.DbPath / "shards" / std::to_string(shardId);
        fs::path indexPath = shardPath / "INDEX";
        fs::path walPath = shardPath / "WAL";

        std::unique_lock<std::shared_mutex> lock(this->readMtx);
        this->settings = set;

        this->settings.DbPath = shardPath;
        this->settings.IndexPath = indexPath;
        this->settings.WalPath = walPath;

        this->cache->resize(set.CacheSize, set.CacheMemory / NUM_SHARDS);
    }

} // namespace Zest
