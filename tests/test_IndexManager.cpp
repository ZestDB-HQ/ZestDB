#include <algorithm>
#include <atomic>
#include <catch2/catch_all.hpp>
#include <filesystem>
#include <format>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>

#include "IndexManager.hpp"
#include "testPort.hpp"

using namespace Zest;
namespace fs = std::filesystem;

class IndexManagerFixture {
public:
    Settings settings;
    fs::path testDir;

    IndexManagerFixture() {
        testDir = fs::temp_directory_path() / ("zestdb_test_im_" + std::to_string(testPort()));
        fs::create_directories(testDir);
        settings.DbPath = testDir;
        settings.IndexPath = testDir / "INDEX";
        settings.SegSize = 100000;
    }

    ~IndexManagerFixture() {
        fs::remove_all(testDir);
    }
};

static IndexEntry makeEntry(const std::string& key, uint32_t segId = 1, unsigned long offset = 0) {
    IndexEntry e{};
    e.key = key;
    e.segmentId = segId;
    e.offset = offset;
    e.size = static_cast<unsigned int>(key.size());
    e.isTombstone = false;
    return e;
}

TEST_CASE_METHOD(IndexManagerFixture, "IndexManager hides expired entries and drops them on compaction", "[indexmanager]") {
    IndexManager im(settings);
    IndexEntry expired = makeEntry("expired");
    expired.expiresAt = nowMs() - 1;
    IndexEntry later = makeEntry("later");
    later.expiresAt = nowMs() + 60000;
    im.insert(expired);
    im.insert(later);

    REQUIRE(im.search("expired").segmentId == INVALID_SEGMENT_ID);
    REQUIRE(im.search("later").expiresAt == later.expiresAt);
    REQUIRE(im.getAll().size() == 1);
    REQUIRE(im.keys() == std::vector<std::string>{ "later" });

    im.compact();
    IndexManager reloaded(settings);
    REQUIRE(reloaded.search("later").expiresAt == later.expiresAt);
    REQUIRE(reloaded.getAll().size() == 1);
}

TEST_CASE_METHOD(IndexManagerFixture, "IndexManager count skips expired keys and applies the filter", "[indexmanager][count]") {
    IndexManager im(settings);
    im.insert(makeEntry("a1"));
    im.insert(makeEntry("a2"));
    im.insert(makeEntry("b1"));
    IndexEntry expired = makeEntry("a3");
    expired.expiresAt = nowMs() - 1;
    im.insert(expired);

    ValidationRule startsWithA;
    startsWithA.func = [](std::string_view key) { return key.starts_with("a"); };
    ValidationRule nothing;
    nothing.func = [](std::string_view) { return false; };
    REQUIRE(im.count() == 3);
    REQUIRE(im.count(startsWithA) == 2);
    REQUIRE(im.count(nothing) == 0);

    std::vector<std::string> aKeys = im.keys(startsWithA);
    std::sort(aKeys.begin(), aKeys.end());
    REQUIRE(aKeys == std::vector<std::string>{ "a1", "a2" });
    REQUIRE(im.keys().size() == 3);
}

TEST_CASE_METHOD(IndexManagerFixture, "IndexManager insert and search", "[indexmanager]") {
    IndexManager im(settings);
    im.insert(makeEntry("key1", 1, 0));
    auto result = im.search("key1");
    REQUIRE(result.segmentId == 1);
    REQUIRE(result.key == "key1");
}

TEST_CASE_METHOD(IndexManagerFixture, "IndexManager search key not found", "[indexmanager]") {
    IndexManager im(settings);
    auto result = im.search("nonexistent");
    REQUIRE(result.segmentId == INVALID_SEGMENT_ID);
}

TEST_CASE_METHOD(IndexManagerFixture, "IndexManager insert duplicate key updates", "[indexmanager]") {
    IndexManager im(settings);
    im.insert(makeEntry("key1", 1, 0));
    im.insert(makeEntry("key1", 2, 100));
    auto result = im.search("key1");
    REQUIRE(result.segmentId == 2);
    REQUIRE(result.offset == 100);
}

TEST_CASE_METHOD(IndexManagerFixture, "IndexManager update existing key", "[indexmanager]") {
    IndexManager im(settings);
    im.insert(makeEntry("key1", 1, 0));
    IndexEntry updated = makeEntry("key1", 3, 50);
    im.update("key1", updated);
    auto result = im.search("key1");
    REQUIRE(result.segmentId == 3);
    REQUIRE(result.offset == 50);
}

TEST_CASE_METHOD(IndexManagerFixture, "IndexManager update non-existent key is no-op", "[indexmanager]") {
    IndexManager im(settings);
    im.update("ghost", makeEntry("ghost", 1, 0));
    auto result = im.search("ghost");
    REQUIRE(result.segmentId == INVALID_SEGMENT_ID);
}

TEST_CASE_METHOD(IndexManagerFixture, "IndexManager update to tombstone", "[indexmanager]") {
    IndexManager im(settings);
    im.insert(makeEntry("key1", 1, 0));
    IndexEntry tomb = makeEntry("key1", 1, 0);
    tomb.isTombstone = true;
    im.update("key1", tomb);
    auto result = im.search("key1");
    REQUIRE(result.segmentId == INVALID_SEGMENT_ID);
}

TEST_CASE_METHOD(IndexManagerFixture, "IndexManager getAll empty index", "[indexmanager]") {
    IndexManager im(settings);
    auto entries = im.getAll();
    REQUIRE(entries.empty());
}

TEST_CASE_METHOD(IndexManagerFixture, "IndexManager getAll with limit", "[indexmanager]") {
    IndexManager im(settings);
    im.insert(makeEntry("a", 1, 0));
    im.insert(makeEntry("b", 1, 10));
    im.insert(makeEntry("c", 1, 20));
    auto entries = im.getAll(2);
    REQUIRE(entries.size() == 2);
}

TEST_CASE_METHOD(IndexManagerFixture, "IndexManager getAll limit exceeds entries", "[indexmanager]") {
    IndexManager im(settings);
    im.insert(makeEntry("a", 1, 0));
    auto entries = im.getAll(100);
    REQUIRE(entries.size() == 1);
}

TEST_CASE_METHOD(IndexManagerFixture, "IndexManager compact removes tombstones", "[indexmanager]") {
    IndexManager im(settings);
    im.insert(makeEntry("a", 1, 0));
    im.insert(makeEntry("b", 1, 10));
    IndexEntry tomb = makeEntry("a", 1, 0);
    tomb.isTombstone = true;
    im.update("a", tomb);
    REQUIRE(im.compact() == std::unordered_set<uint32_t>{ 1 });
    auto result = im.getAll();
    REQUIRE(result.size() == 1);
    REQUIRE(result[0].key == "b");
}

TEST_CASE_METHOD(IndexManagerFixture, "IndexManager compact all tombstoned", "[indexmanager]") {
    IndexManager im(settings);
    im.insert(makeEntry("a", 1, 0));
    IndexEntry tomb = makeEntry("a", 1, 0);
    tomb.isTombstone = true;
    im.update("a", tomb);
    REQUIRE(im.compact() == std::unordered_set<uint32_t>{});
    REQUIRE(im.getAll().empty());
}

TEST_CASE_METHOD(IndexManagerFixture, "IndexManager keeps the changes made during a compaction", "[indexmanager][compaction]") {
    const bool flushed = GENERATE(false, true);
    const auto check = [](IndexManager& im) {
        REQUIRE(im.size() == 4);
        REQUIRE(im.search("added").segmentId == 2);
        REQUIRE(im.search("after").segmentId == 2);
        REQUIRE(im.search("kept").segmentId == 1);
        REQUIRE(im.search("overwritten").offset == 10);
    };
    {
        IndexManager im(settings);
        for (const char* key : { "deleted", "kept", "overwritten" }) {
            im.insert(makeEntry(key, 1, 0));
        }
        const auto used = im.compact([&](const std::unordered_set<uint32_t>&) {
            im.insert(makeEntry("added", 2, 0));
            im.insert(makeEntry("overwritten", 2, 5));
            IndexEntry tombstone = makeEntry("deleted", 1, 0);
            tombstone.isTombstone = true;
            im.update("deleted", tombstone);
            const bool ok = !flushed || im.flush();
            im.insert(makeEntry("overwritten", 2, 10));
            return ok;
        });
        REQUIRE(used == std::unordered_set<uint32_t>{ 1 });
        im.insert(makeEntry("after", 2, 20));
        check(im);
    }
    IndexManager reloaded(settings);
    check(reloaded);
}

TEST_CASE_METHOD(IndexManagerFixture, "IndexManager keeps the current INDEX when a compaction fails", "[indexmanager][compaction]") {
    {
        IndexManager im(settings);
        im.insert(makeEntry("a", 1, 0));
        REQUIRE_FALSE(im.compact([&im](const std::unordered_set<uint32_t>&) {
            im.insert(makeEntry("b", 1, 5));
            return false;
        }));
        REQUIRE_FALSE(fs::exists(testDir / "INDEX.tmp"));
        im.insert(makeEntry("c", 1, 9));
    }
    IndexManager reloaded(settings);
    REQUIRE(reloaded.size() == 3);
}

TEST_CASE_METHOD(IndexManagerFixture, "IndexManager forgets the records whose value is not on disk, even if it cannot rewrite the file", "[indexmanager][compaction]") {
    settings.IndexPath = testDir / "index" / "INDEX"; // apart from DbPath, where the constructor deletes INDEX.tmp
    fs::create_directories(settings.IndexPath.parent_path());
    {
        IndexManager im(settings);
        im.insert(makeEntry("changed", 1));
        im.insert(makeEntry("changed", 2));
        im.insert(makeEntry("new", 2));
        im.insert(makeEntry("other", 1));
    }
    const auto before = fs::file_size(settings.IndexPath);
    fs::create_directories(testDir / "index" / "INDEX.tmp" / "full"); // the INDEX cannot be rewritten, as on a full disk
    {
        IndexManager im(settings, [](const IndexEntry& entry) { return entry.segmentId == 1; });
        REQUIRE(im.search("changed").segmentId == 1);
        REQUIRE(im.size() == 2);
    }
    REQUIRE(fs::file_size(settings.IndexPath) == before);

    IndexManager next(settings); // as if other values now took the place of the missing ones
    REQUIRE(next.search("changed").segmentId == 1);
    REQUIRE(next.search("new").segmentId == INVALID_SEGMENT_ID);
    REQUIRE(next.search("other").segmentId == 1);
}

TEST_CASE_METHOD(IndexManagerFixture, "IndexManager flush with changes", "[indexmanager]") {
    IndexManager im(settings);
    im.insert(makeEntry("a", 1, 0));
    REQUIRE_NOTHROW(im.flush());
}

TEST_CASE_METHOD(IndexManagerFixture, "IndexManager sync leaves the records that were not pushed", "[indexmanager]") {
    IndexManager im(settings);
    const auto size = [this] { return fs::file_size(settings.IndexPath); };
    const auto empty = size();
    im.insert({ "a", 0, 1, 10, false });
    REQUIRE(im.push());
    im.insert({ "b", 10, 1, 10, false });
    REQUIRE(im.sync());
    const auto one = size() - empty;
    REQUIRE(one > 0);
    REQUIRE(im.flush());
    REQUIRE(size() - empty == 2 * one);
}

TEST_CASE_METHOD(IndexManagerFixture, "IndexManager flush without changes", "[indexmanager]") {
    IndexManager im(settings);
    REQUIRE_NOTHROW(im.flush());
}

TEST_CASE_METHOD(IndexManagerFixture, "IndexManager insert tombstone slot reuse", "[indexmanager]") {
    IndexManager im(settings);
    im.insert(makeEntry("a", 1, 0));
    IndexEntry tomb = makeEntry("a", 1, 0);
    tomb.isTombstone = true;
    im.update("a", tomb);
    im.insert(makeEntry("b", 1, 50));
    auto result = im.search("b");
    REQUIRE(result.segmentId == 1);
    REQUIRE(result.offset == 50);
}

TEST_CASE_METHOD(IndexManagerFixture, "IndexManager persistence across instances", "[indexmanager]") {
    {
        IndexManager im(settings);
        im.insert(makeEntry("persistent", 1, 42));
    }
    IndexManager im2(settings);
    auto result = im2.search("persistent");
    REQUIRE(result.segmentId == 1);
    REQUIRE(result.offset == 42);
}

TEST_CASE_METHOD(IndexManagerFixture, "IndexManager insert after tombstone keeps neighbours intact", "[indexmanager]") {
    {
        IndexManager im(settings);
        im.insert(makeEntry("a", 1, 0));
        im.insert(makeEntry("b", 1, 10));
        IndexEntry tomb = makeEntry("a", 1, 0);
        tomb.isTombstone = true;
        im.update("a", tomb);
        im.insert(makeEntry("a_much_longer_key", 1, 20));
        REQUIRE(im.search("b").offset == 10);
        im.flush();
    }
    IndexManager im2(settings);
    REQUIRE(im2.search("b").offset == 10);
    REQUIRE(im2.search("a_much_longer_key").offset == 20);
    REQUIRE(im2.search("a").segmentId == INVALID_SEGMENT_ID);
}

TEST_CASE_METHOD(IndexManagerFixture, "IndexManager ignores a leftover INDEX.tmp from an interrupted compaction", "[indexmanager]") {
    {
        IndexManager im(settings);
        im.insert(makeEntry("keep", 1, 7));
        im.flush();
    }
    {
        std::ofstream tmp(testDir / "INDEX.tmp", std::ios::binary);
        tmp << "partial garbage";
    }
    IndexManager im(settings);
    REQUIRE(im.search("keep").offset == 7);
    REQUIRE_FALSE(fs::exists(testDir / "INDEX.tmp"));
}

TEST_CASE_METHOD(IndexManagerFixture, "IndexManager truncates a torn record so later inserts survive a restart", "[indexmanager]") {
    {
        IndexManager im(settings);
        im.insert(makeEntry("a", 1, 1));
        im.flush();
    }
    {
        std::ofstream raw(settings.IndexPath, std::ios::binary | std::ios::app);
        raw << "torn";
    }
    {
        IndexManager im(settings);
        REQUIRE(im.search("a").offset == 1);
        im.insert(makeEntry("b", 1, 2));
        im.flush();
    }
    IndexManager im(settings);
    REQUIRE(im.search("a").offset == 1);
    REQUIRE(im.search("b").offset == 2);
}

TEST_CASE_METHOD(IndexManagerFixture, "IndexManager rejects an absurd key length instead of allocating it", "[indexmanager]") {
    {
        IndexManager im(settings);
        im.insert(makeEntry("a", 1, 1));
        im.flush();
    }
    {
        std::ofstream raw(settings.IndexPath, std::ios::binary | std::ios::app);
        uint32_t klen = 0xFFFFFFFF;
        raw.write(reinterpret_cast<const char*>(&klen), sizeof(klen));
        std::string rest(17, '\0');
        raw.write(rest.data(), static_cast<std::streamsize>(rest.size()));
    }
    std::unique_ptr<IndexManager> im;
    REQUIRE_NOTHROW(im = std::make_unique<IndexManager>(settings));
    REQUIRE(im->search("a").offset == 1);
}

TEST_CASE_METHOD(IndexManagerFixture, "IndexManager liveBytes follows inserts, overwrites, deletes and reloads", "[indexmanager][compaction]") {
    {
        IndexManager im(settings);
        IndexEntry a = makeEntry("a");
        a.size = 10;
        IndexEntry b = makeEntry("b");
        b.size = 20;
        im.insert(a);
        im.insert(b);
        REQUIRE(im.liveBytes() == 30);

        a.size = 4;
        im.insert(a);
        REQUIRE(im.liveBytes() == 24);

        IndexEntry moved = b;
        moved.size = 7;
        im.update("b", moved);
        REQUIRE(im.liveBytes() == 11);

        IndexEntry tombstone = makeEntry("a");
        tombstone.isTombstone = true;
        im.update("a", tombstone);
        REQUIRE(im.liveBytes() == 7);
        im.update("unknown", tombstone);
        REQUIRE(im.liveBytes() == 7);
        REQUIRE(im.flush());
    }
    IndexManager reloaded(settings);
    REQUIRE(reloaded.liveBytes() == 7);
}

TEST_CASE_METHOD(IndexManagerFixture, "IndexManager compaction stops counting expired keys", "[indexmanager][compaction]") {
    IndexManager im(settings);
    IndexEntry expired = makeEntry("expired");
    expired.size = 50;
    expired.expiresAt = nowMs() - 1;
    im.insert(expired);
    REQUIRE(im.liveBytes() == 50);
    im.compact();
    REQUIRE(im.liveBytes() == 0);
}

static std::string readFile(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

/// Flips every bit of the byte at `pos`.
static void flipByte(const fs::path& path, size_t pos) {
    std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary);
    f.seekg(static_cast<std::streamoff>(pos));
    const char c = static_cast<char>(f.get());
    f.seekp(static_cast<std::streamoff>(pos));
    f.put(static_cast<char>(~c));
}

TEST_CASE_METHOD(IndexManagerFixture, "IndexManager files start with a versioned header", "[indexmanager][crc]") {
    {
        IndexManager im(settings);
        im.insert(makeEntry("k"));
        REQUIRE(im.flush());
    }
    REQUIRE(readFile(settings.IndexPath).starts_with(std::string("ZIDX\x01", 5)));
}

TEST_CASE_METHOD(IndexManagerFixture, "IndexManager skips a corrupted record and keeps the ones after it", "[indexmanager][crc]") {
    {
        IndexManager im(settings);
        im.compact();
        im.insert(makeEntry("first_key", 1, 1));
        im.insert(makeEntry("middle_key", 1, 2));
        im.insert(makeEntry("last_key", 1, 3));
        REQUIRE(im.flush());
    }
    flipByte(settings.IndexPath, readFile(settings.IndexPath).find("middle_key") + 3);
    IndexManager im(settings);
    REQUIRE(im.search("first_key").offset == 1);
    REQUIRE(im.search("middle_key").segmentId == INVALID_SEGMENT_ID);
    REQUIRE(im.search("last_key").offset == 3);
}

TEST_CASE_METHOD(IndexManagerFixture, "IndexManager still reads its records when the file header is damaged", "[indexmanager][crc]") {
    {
        IndexManager im(settings);
        im.insert(makeEntry("k", 1, 9));
        REQUIRE(im.flush());
    }
    flipByte(settings.IndexPath, 0);
    IndexManager im(settings);
    REQUIRE(im.search("k").offset == 9);
}

TEST_CASE_METHOD(IndexManagerFixture, "IndexManager keeps the value checksum of each entry", "[indexmanager][crc]") {
    {
        IndexManager im(settings);
        IndexEntry e = makeEntry("k");
        e.valueCrc = 0xDEADBEEF;
        im.insert(e);
        REQUIRE(im.flush());
    }
    IndexManager im(settings);
    REQUIRE(im.search("k").valueCrc == 0xDEADBEEF);
}

TEST_CASE_METHOD(IndexManagerFixture, "IndexManager does not hold the writes while a regex runs", "[indexmanager]") {
    IndexManager index(settings);
    for (int i = 0; i < 3000; i++) {
        index.insert({ std::format("k{:04}", i), 0, 1, 1, false });
    }
    ValidationRule rule;
    rule.timeLeft = std::make_shared<std::atomic<int64_t>>(INT64_MAX);
    int calls = 0;
    int waited = 0;
    std::vector<std::future<void>> writes;
    rule.func = [&](std::string_view key) { // stands for the regex: another command writes while it runs
        if (calls++ % 1500 == 0) {
            writes.push_back(std::async(std::launch::async, [&index] { index.insert({ "a", 0, 1, 1, false }); }));
            waited += writes.back().wait_for(std::chrono::seconds(2)) == std::future_status::timeout;
        }
        return key.ends_with('7');
    };
    REQUIRE(index.count(rule) == 300); // over several pages
    REQUIRE(index.keys(rule).size() == 300);
    rule.limit = 250;
    const std::vector<std::string> first = index.keys(rule);
    REQUIRE(first.size() == 250);
    REQUIRE(first.front() == "k0007");
    REQUIRE(first.back() == "k2497");
    rule.limit = 0;
    REQUIRE(index.keys(rule).empty());
    REQUIRE(waited == 0);
}

TEST_CASE_METHOD(IndexManagerFixture, "IndexManager lists no more keys than the reply holds", "[indexmanager]") {
    IndexManager im(settings);
    for (int i = 0; i < 2000; i++) {
        im.insert(makeEntry("key" + std::to_string(i)));
    }
    std::atomic<size_t> replySize = 0;
    ValidationRule rule;
    rule.replySize = &replySize;
    REQUIRE(im.keys(rule).size() == 2000);
    replySize = MAX_REPLY_SIZE;
    REQUIRE(im.keys(rule).size() < 1000);
}

// After a power cut, the replay of an older record would otherwise change a value that the WAL has lost
TEST_CASE_METHOD(IndexManagerFixture, "The INDEX file is never ahead of the WAL on disk", "[indexmanager][wal]") {
    int syncs = 0;
    bool synced = false;
    IndexManager im(settings, {}, [&] {
        syncs++;
        return synced;
    });
    const auto size = [this] { return fs::file_size(settings.IndexPath); };
    const auto empty = size();
    int i = 0;
    while (syncs < 2) {
        im.insert(makeEntry(std::format("{:0200}", i++)));
    }
    REQUIRE(size() == empty);
    synced = true;
    const size_t before = im.pendingSize();
    im.insert(makeEntry("last"));
    REQUIRE(size() == empty + before);
    REQUIRE(im.pendingSize() > 0); // the WAL does not have the record of "last" yet

    const auto written = size();
    REQUIRE_FALSE(im.compact({}, [] { return std::unique_lock<std::mutex>(); }));
    REQUIRE(size() == written);
    std::mutex writes;
    REQUIRE(im.compact({}, [&] {
        REQUIRE(size() == written);
        return std::unique_lock<std::mutex>(writes);
    }));
    REQUIRE(size() != written);
    REQUIRE(im.pendingSize() == 0);
}
