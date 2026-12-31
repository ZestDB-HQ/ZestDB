#include <atomic>
#include <catch2/catch_all.hpp>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <future>
#include <mutex>
#include <thread>

#include "KeyHash.hpp"
#include "ShardManager.hpp"
#include "testPort.hpp"

using namespace Zest;
namespace fs = std::filesystem;

class ShardManagerFixture {
public:
    Settings settings;
    fs::path testDir;

    ShardManagerFixture() {
        testDir = fs::temp_directory_path() / ("zestdb_test_smgr_" + std::to_string(testPort()));
        fs::create_directories(testDir);
        settings.DbPath = testDir;
        settings.SegSize = 100000;
        settings.MaxKeySize = 255;
        settings.MaxValueSize = 10000;
        settings.CacheSize = 100;
        settings.CompactingInterval = 3600;
        settings.FlushInterval = 3600;
        settings.isDebug = false;
    }

    ~ShardManagerFixture() {
        fs::remove_all(testDir);
    }
};

TEST_CASE_METHOD(ShardManagerFixture, "ShardManager set and get", "[shardmanager]") {
    ShardManager sm(settings, 4);
    sm.set("key1", "value1");
    auto result = sm.get("key1");
    REQUIRE(result.code == ResultType::Code::Success);
    REQUIRE(result.response == "value1");
}

TEST_CASE_METHOD(ShardManagerFixture, "ShardManager del", "[shardmanager]") {
    ShardManager sm(settings, 4);
    sm.set("key1", "value1");
    sm.del("key1");
    auto result = sm.get("key1");
    REQUIRE(result.code == ResultType::Code::KeyNotFound);
}

TEST_CASE_METHOD(ShardManagerFixture, "ShardManager get non-existent", "[shardmanager]") {
    ShardManager sm(settings, 4);
    auto result = sm.get("ghost");
    REQUIRE(result.code == ResultType::Code::KeyNotFound);
}

TEST_CASE_METHOD(ShardManagerFixture, "ShardManager getBy parallel merged results", "[shardmanager]") {
    ShardManager sm(settings, 4);
    sm.set("abc_1", "v1");
    sm.set("abc_2", "v2");
    sm.set("xyz_1", "v3");
    ValidationRule vr;
    vr.func = [](std::string_view k) { return k.find("abc_") == 0; };
    vr.limit = UINT_MAX;
    auto result = sm.getBy(vr);
    REQUIRE(result.code == ResultType::Code::Success);
    REQUIRE(result.affectedRows == 2);
}

TEST_CASE_METHOD(ShardManagerFixture, "ShardManager setBy parallel", "[shardmanager]") {
    ShardManager sm(settings, 4);
    sm.set("abc_1", "old");
    sm.set("abc_2", "old");
    ValidationRule vr;
    vr.func = [](std::string_view k) { return k.find("abc_") == 0; };
    vr.limit = UINT_MAX;
    sm.setBy(vr, "new");
    REQUIRE(sm.get("abc_1").response == "new");
    REQUIRE(sm.get("abc_2").response == "new");
}

TEST_CASE_METHOD(ShardManagerFixture, "ShardManager delBy parallel", "[shardmanager]") {
    ShardManager sm(settings, 4);
    sm.set("abc_1", "v1");
    sm.set("abc_2", "v2");
    sm.set("xyz_1", "v3");
    ValidationRule vr;
    vr.func = [](std::string_view k) { return k.find("abc_") == 0; };
    vr.limit = UINT_MAX;
    sm.delBy(vr);
    REQUIRE(sm.get("abc_1").code == ResultType::Code::KeyNotFound);
    REQUIRE(sm.get("abc_2").code == ResultType::Code::KeyNotFound);
    REQUIRE(sm.get("xyz_1").code == ResultType::Code::Success);
}

TEST_CASE_METHOD(ShardManagerFixture, "ShardManager syncWAL writes the records of every shard", "[shardmanager][wal]") {
    settings.fsyncOnWrite = GENERATE(true, false);
    ShardManager sm(settings, 8);
    std::atomic<bool> ok = true;
    std::vector<std::jthread> writers;
    for (int t = 0; t < 4; t++) {
        writers.emplace_back([&sm, &ok, t] {
            for (int i = 0; i < 50; i++) {
                if (!sm.appendToWAL(std::format("k{}-{}", t, i), "s k v") || (i % 10 == 9 && !sm.syncWAL())) {
                    ok = false;
                }
            }
        });
    }
    writers.clear();
    REQUIRE(ok);
    size_t records = 0;
    for (const auto& shard : sm.getShards()) {
        REQUIRE_FALSE(shard->getWAL().needsSync());
        std::vector<WalEntry> onDisk;
        REQUIRE(WAL::read(testDir / "shards" / std::to_string(shard->getShardId()) / "WAL", onDisk));
        records += onDisk.size();
    }
    REQUIRE(records == 200);
}

TEST_CASE_METHOD(ShardManagerFixture, "ShardManager flush", "[shardmanager]") {
    ShardManager sm(settings, 4);
    sm.set("key1", "val1");
    REQUIRE_NOTHROW(sm.flush());
}

TEST_CASE_METHOD(ShardManagerFixture, "ShardManager replays the WALs of an unfinished flush before the current ones", "[shardmanager][wal]") {
    const fs::path flushing = testDir / "shards" / "flushing";
    const bool damaged = GENERATE(false, true);
    {
        ShardManager sm(settings, 1);
        WAL& wal = sm.getShards()[0]->getWAL();
        REQUIRE(wal.append("one"));
        REQUIRE(wal.moveTo(flushing / "00000000000000000001" / "0" / "WAL"));
        REQUIRE(wal.append("two"));
        REQUIRE(wal.moveTo(flushing / "00000000000000000002" / "0" / "WAL"));
        REQUIRE(wal.append("three"));
        REQUIRE(wal.sync());
        fs::create_directories(testDir / "crash");
        fs::copy(testDir / "shards", testDir / "crash" / "shards", fs::copy_options::recursive); // closing it flushes
    }
    settings.DbPath = testDir / "crash";
    const fs::path left = testDir / "crash" / "shards" / "flushing";
    if (damaged) {
        const fs::path file = left / "00000000000000000002" / "0" / "WAL";
        fs::resize_file(file, fs::file_size(file) - 1);

        const fs::path blocked = left / std::format("{:020}", WAL::nextSequence());
        fs::create_directories(blocked);
        std::ofstream(blocked / "0") << "in the way of the folder of shard 0";
        ShardManager failed(settings, 1);
        REQUIRE_THROWS(failed.replayAllWAL([](const std::string&) { return "ok"; })); // the writes to come would not be replayed
        fs::remove_all(blocked);
    }

    ShardManager sm(settings, 1);
    std::vector<std::string> replayed;
    sm.replayAllWAL([&](const std::string& cmd) {
        replayed.push_back(cmd);
        return "ok";
    });
    REQUIRE(replayed == (damaged ? std::vector<std::string>{ "one" } : std::vector<std::string>{ "one", "two", "three" }));
    REQUIRE_FALSE(fs::exists(left));
    REQUIRE_FALSE(fs::exists(left.parent_path() / "flushed"));
    REQUIRE(sm.getShards()[0]->getWAL().getCmds().empty());
}

TEST_CASE_METHOD(ShardManagerFixture, "ShardManager keeps a copy of the records that follow a damaged one", "[shardmanager][wal]") {
    const fs::path shards = testDir / "shards";
    const fs::path flushed = shards / "flushing" / "00000000000000000001" / "0" / "WAL";
    const fs::path current = shards / "0" / "WAL";
    const auto contentOf = [](const fs::path& path) {
        std::ifstream in(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    {
        ShardManager sm(settings, 1);
    }
    fs::remove(shards / "CLEAN");
    for (const fs::path& file : { flushed, current }) {
        fs::create_directories(file.parent_path());
        WAL wal(settings, file);
        REQUIRE(wal.append("first"));
        REQUIRE(wal.append("second"));
        REQUIRE(wal.append("third"));
    }
    const std::string damage = GENERATE("none", "cut", "current", "flushed");
    const fs::path file = damage == "flushed" ? flushed : current;
    if (damage == "cut") { // as a crash leaves it: nothing follows
        fs::resize_file(file, fs::file_size(file) - 1);
    } else if (damage != "none") {
        std::fstream f(file, std::ios::in | std::ios::out | std::ios::binary);
        f.seekp(static_cast<std::streamoff>(contentOf(file).find("second")) - 5); // its length: the end of the record is unknown
        f.put('\x7f');
    }
    std::vector<std::string> expected = { contentOf(current) };
    if (damage == "flushed") {
        expected.push_back(contentOf(flushed)); // nothing of the current one is replayed either
    }

    ShardManager sm(settings, 1);
    size_t replayed = 0;
    sm.replayAllWAL([&replayed](const std::string&) {
        replayed++;
        return "ok";
    });
    REQUIRE(replayed == (damage == "none" ? 6 : damage == "cut" ? 5 : damage == "current" ? 4 : 1));
    REQUIRE(fs::file_size(current) == WAL::HEADER_SIZE);
    std::vector<std::string> kept;
    if (fs::exists(testDir / "damaged")) {
        for (const auto& entry : fs::directory_iterator(testDir / "damaged")) {
            kept.push_back(contentOf(entry.path()));
        }
    }
    if (damage == "none" || damage == "cut") {
        REQUIRE(kept.empty());
    } else {
        std::ranges::sort(kept);
        std::ranges::sort(expected);
        REQUIRE(kept == expected);
    }
}

TEST_CASE_METHOD(ShardManagerFixture, "ShardManager keeps the moved WALs until a flush succeeds", "[shardmanager][wal]") {
    const fs::path flushing = testDir / "shards" / "flushing";
    ShardManager sm(settings, 2);
    REQUIRE(sm.getShards()[0]->getWAL().append("zero"));
    REQUIRE(sm.getShards()[1]->getWAL().append("one"));
    const fs::path target = flushing / std::format("{:020}", WAL::nextSequence());
    fs::create_directories(target);
    std::ofstream(target / "1") << "in the way of the folder of shard 1";
    sm.flush();
    REQUIRE(sm.getShards()[1]->getWAL().getCmds().size() == 1);
    std::vector<WalEntry> kept;
    REQUIRE(WAL::read(target / "0" / "WAL", kept));
    REQUIRE(kept.size() == 1);

    REQUIRE(sm.getShards()[0]->getWAL().append("next")); // the next flush uses another folder
    sm.flush();
    REQUIRE_FALSE(fs::exists(flushing));
    REQUIRE(sm.getShards()[1]->getWAL().getCmds().empty());
}

TEST_CASE_METHOD(ShardManagerFixture, "ShardManager loses no write after a cut record and a flush that fails", "[shardmanager][wal]") {
    const fs::path shards = testDir / "shards";
    {
        ShardManager sm(settings, 1);
    }
    {
        WAL wal(settings, shards / "0" / "WAL");
        REQUIRE(wal.append("one"));
    }
    std::ofstream(shards / "0" / "WAL", std::ios::binary | std::ios::app) << "cut";
    const fs::path blocked = shards / "flushing" / std::format("{:020}", WAL::nextSequence());
    fs::create_directories(blocked);
    std::ofstream(blocked / "0") << "in the way of the folder of shard 0";

    ShardManager sm(settings, 1);
    sm.replayAllWAL([](const std::string&) { return "ok"; });
    REQUIRE(sm.getShards()[0]->getWAL().append("two"));
    REQUIRE(sm.syncWAL());
    std::vector<WalEntry> afterCrash;
    REQUIRE(WAL::read(shards / "0" / "WAL", afterCrash));
    REQUIRE(afterCrash.size() == 2);
}

TEST_CASE_METHOD(ShardManagerFixture, "ShardManager calls a stop clean only once everything is on disk", "[shardmanager][wal]") {
    const fs::path shards = testDir / "shards";
    {
        ShardManager sm(settings, 1);
        REQUIRE(sm.getShards()[0]->getWAL().append("kept"));
        std::ofstream(shards / "flushing") << "in the way of the folder of the moved WALs";
    }
    REQUIRE_FALSE(fs::exists(shards / "CLEAN"));
    fs::remove(shards / "flushing");
    ShardManager(settings, 1);
    REQUIRE(fs::exists(shards / "CLEAN"));
}

// A `multi` is logged in one shard only: if the shards moved their WAL in turn, one that stays could be older than one that goes
TEST_CASE_METHOD(ShardManagerFixture, "ShardManager moves no WAL while a write is in progress on any shard", "[shardmanager][wal]") {
    ShardManager sm(settings, 2);
    WAL& first = sm.getShards()[0]->getWAL();
    REQUIRE(first.append("one"));
    std::unique_lock<std::mutex> write(sm.getShards()[1]->writeOrderMutex());
    std::thread flusher([&sm] { sm.flush(); });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const size_t kept = first.getCmds().size();
    write.unlock();
    flusher.join();
    REQUIRE(kept == 1);
    REQUIRE(first.getCmds().empty());
}

TEST_CASE_METHOD(ShardManagerFixture, "ShardManager flushes while writes go on without losing any", "[shardmanager][wal]") {
    constexpr int writers = 4;
    constexpr int keys = 50;
    constexpr int rounds = 40;
    settings.fsyncOnWrite = false;
    {
        ShardManager sm(settings, 4);
        std::atomic<bool> done = false;
        std::atomic<int> failed = 0;
        std::thread flusher([&] {
            do {
                sm.flush();
            } while (!done);
        });
        std::vector<std::thread> threads;
        for (int w = 0; w < writers; w++) {
            threads.emplace_back([&, w] {
                for (int round = 0; round < rounds; round++) {
                    for (int i = 0; i < keys; i++) {
                        const std::string key = std::format("k{}_{}", w, i);
                        const std::string value = std::to_string(round);
                        const auto order = sm.lockWrites(key);
                        const bool ok = sm.set(key, value).code == ResultType::Code::Success && sm.appendToWAL(key, key + " " + value);
                        failed += ok && sm.syncWAL(key) ? 0 : 1;
                    }
                }
            });
        }
        for (auto& t : threads) {
            t.join();
        }
        done = true;
        flusher.join();
        REQUIRE(failed == 0);
        fs::create_directories(testDir / "crash");
        fs::copy(testDir / "shards", testDir / "crash" / "shards", fs::copy_options::recursive);
    }
    settings.DbPath = testDir / "crash";
    ShardManager sm(settings, 4);
    sm.replayAllWAL([&](const std::string& cmd) {
        const size_t space = cmd.find(' ');
        sm.set(cmd.substr(0, space), cmd.substr(space + 1));
        return "ok";
    });
    int wrong = 0;
    for (int w = 0; w < writers; w++) {
        for (int i = 0; i < keys; i++) {
            wrong += sm.get(std::format("k{}_{}", w, i)).response == std::to_string(rounds - 1) ? 0 : 1;
        }
    }
    REQUIRE(wrong == 0);
}

TEST_CASE_METHOD(ShardManagerFixture, "ShardManager replayAllWAL", "[shardmanager]") {
    ShardManager sm(settings, 2);
    sm.set("key1", "val1");
    sm.flush();
    std::vector<std::string> replayed;
    sm.replayAllWAL([&](const std::string& cmd) {
        replayed.push_back(cmd);
        return "ok";
    });
    sm.flush();
    SUCCEED();
}

TEST_CASE_METHOD(ShardManagerFixture, "ShardManager getBy with global limit", "[shardmanager]") {
    ShardManager sm(settings, 4);
    for (int i = 0; i < 20; i++) {
        sm.set("item_" + std::to_string(i), "val");
    }
    ValidationRule vr;
    vr.func = [](std::string_view) { return true; };
    vr.limit = 5;
    auto result = sm.getBy(vr);
    REQUIRE(result.affectedRows >= 5);
    REQUIRE(result.affectedRows <= 5 + 3);
}

TEST_CASE_METHOD(ShardManagerFixture, "ShardManager routing consistency", "[shardmanager]") {
    ShardManager sm(settings, 4);
    sm.set("consistent_key", "val1");
    auto r1 = sm.get("consistent_key");
    auto r2 = sm.get("consistent_key");
    REQUIRE(r1.response == r2.response);
}

TEST_CASE("The hashes of the keys are the same on every system", "[shardmanager]") {
    // Changing one of these values loses the keys of the existing databases
    const std::string key = "user:42:\xC3\xA9t\xC3\xA9"; // one block, then a tail with bytes over 127
    CHECK(murmurHash("") == 0x553e93901e462a6e);
    CHECK(murmurHash("12345678") == 0x8c5b90a33a04dca5);
    CHECK(murmurHash(key) == 0x1a8fc43d548bef5);
    CHECK(fnv1aHash("") == 0xcbf29ce484222325);
    CHECK(fnv1aHash("a") == 0xaf63dc4c8601ec8c);
    CHECK(fnv1aHash(key) == 0x94993d6e168240f4);

    // The databases created before used std::hash
    std::string text;
    for (int size = 0; size < 40; ++size) {
#if defined(__GLIBCXX__)
        CHECK(murmurHash(text) == std::hash<std::string>{}(text));
#elif defined(_MSC_VER)
        CHECK(fnv1aHash(text) == std::hash<std::string>{}(text));
#endif
        text += static_cast<char>(200 + size);
    }
}

TEST_CASE_METHOD(ShardManagerFixture, "ShardManager reads a database whatever the system that created it", "[shardmanager]") {
    const KeyHash hash = GENERATE(&murmurHash, &fnv1aHash);
    const auto key = [](int i) { return "key" + std::to_string(i); };
    {
        std::vector<std::unique_ptr<Shard>> shards;
        for (int i = 0; i < 4; ++i) {
            shards.push_back(std::make_unique<Shard>(settings, i));
        }
        for (int i = 0; i < 100; ++i) {
            shards[hash(key(i)) % 4]->set(key(i), "old");
        }
    }
    for (int start = 0; start < 2; ++start) { // the new keys must go with the others: the second start finds them all too
        ShardManager sm(settings, 4);
        for (int i = 0; i < 100 + (start * 100); ++i) {
            CAPTURE(hash == &murmurHash, start, i);
            REQUIRE(sm.get(key(i)).code == ResultType::Code::Success);
        }
        for (int i = 50; i < 200; ++i) {
            sm.set(key(i), "new");
        }
        REQUIRE(sm.count(ValidationRule{}).affectedRows == 200);
    }
}

TEST_CASE_METHOD(ShardManagerFixture, "ShardManager keeps the hash that finds the most keys", "[shardmanager]") {
    {
        std::vector<std::unique_ptr<Shard>> shards;
        for (int i = 0; i < 4; ++i) {
            shards.push_back(std::make_unique<Shard>(settings, i));
        }
        for (int i = 0; i < 100; ++i) { // created on Windows, then an older version wrote a few keys on Linux
            const std::string key = "key" + std::to_string(i);
            shards[(i < 90 ? fnv1aHash(key) : murmurHash(key)) % 4]->set(key, "value");
        }
    }
    ShardManager sm(settings, 4);
    for (int i = 0; i < 90; ++i) {
        REQUIRE(sm.get("key" + std::to_string(i)).code == ResultType::Code::Success);
    }
}

TEST_CASE_METHOD(ShardManagerFixture, "ShardManager refuses a reply over MAX_REPLY_SIZE", "[shardmanager]") {
    settings.SegSize = MAX_REPLY_SIZE;
    ShardManager sm(settings, 2);
    const std::string half(MAX_REPLY_SIZE / 2 + 1, 'x');
    sm.set("a", half);
    sm.set("b", half);
    ValidationRule rule;
    REQUIRE(sm.getBy(rule).code == ResultType::Code::PayloadTooLarge);
    rule.limit = 2;
    REQUIRE(sm.getBy(rule).code == ResultType::Code::PayloadTooLarge);
    rule.limit = 1;
    REQUIRE(sm.getBy(rule).response.size() == half.size() + std::string(R"([{"a":""}])").size());

    // Refused before anything is deleted
    std::vector<TransactionOp> ops = { { .kind = TransactionOp::Kind::GetDel, .key = "a" }, { .kind = TransactionOp::Kind::GetDel, .key = "b" } };
    std::vector<ResultType> results;
    const auto log = [](const std::string&, const std::string&) { return ResultType::Code::Success; };
    REQUIRE(sm.transact(ops, log, results) == ResultType::Code::PayloadTooLarge);
    REQUIRE(sm.exists("a").response == "true");

    for (int i = 0; i < 46000; i++) {
        sm.set(std::string(245, '\x01') + std::format("{:05}", i), "v"); // each byte takes 6 in JSON
    }
    REQUIRE(sm.keys({}).code == ResultType::Code::PayloadTooLarge);
    REQUIRE(sm.keys(rule).affectedRows == 1);
}

TEST_CASE_METHOD(ShardManagerFixture, "ShardManager shows a transaction to a regex as soon as it has a number", "[shardmanager]") {
    // An observer that starts then gets no event for the transaction: it must find it when it reads the keys
    ShardManager sm(settings, 2);
    ValidationRule regex;
    regex.timeLeft = std::make_shared<std::atomic<int64_t>>(0);
    regex.func = [](std::string_view) { return true; };
    std::future<std::string> rows;
    std::future<long long> count;
    std::future<long long> keys;
    const auto log = [&](const std::string&, const std::string&) {
        rows = std::async(std::launch::async, [&] { return sm.getBy(regex).response; });
        count = std::async(std::launch::async, [&] { return sm.count(regex).affectedRows; });
        keys = std::async(std::launch::async, [&] { return sm.keys(regex).affectedRows; });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        return ResultType::Code::Success;
    };
    std::vector<ResultType> results;
    std::vector<TransactionOp> ops = { { .kind = TransactionOp::Kind::Set, .key = "a", .value = "new" } };
    REQUIRE(sm.transact(ops, log, results) == ResultType::Code::Success);
    REQUIRE(rows.get() == R"([{"a":"new"}])");
    REQUIRE(count.get() == 1);
    REQUIRE(keys.get() == 1);
}
