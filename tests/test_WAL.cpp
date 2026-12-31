#include <atomic>
#include <catch2/catch_all.hpp>
#include <filesystem>
#include <format>
#include <fstream>
#include <thread>
#include <vector>

#include "File.hpp"
#include "WAL.hpp"
#include "testPort.hpp"
#ifndef _WIN32
#include <csignal>
#include <sys/resource.h>
#endif

using namespace Zest;
namespace fs = std::filesystem;

class WALFixture {
public:
    Settings settings;
    fs::path testDir;
    fs::path walPath;

    WALFixture() {
        settings.fsyncOnWrite = false;
        testDir = fs::temp_directory_path() / ("zestdb_test_wal_" + std::to_string(testPort()));
        fs::create_directories(testDir);
        walPath = testDir / "WAL";
    }

    ~WALFixture() {
        fs::remove_all(testDir);
    }
};

TEST_CASE_METHOD(WALFixture, "WAL constructor creates new file", "[wal]") {
    WAL wal(settings, walPath);
    auto cmds = wal.getCmds();
    REQUIRE(cmds.empty());
}

TEST_CASE_METHOD(WALFixture, "WAL append and getCmds single entry", "[wal]") {
    WAL wal(settings, walPath);
    wal.append("s key1 value1");
    auto cmds = wal.getCmds();
    REQUIRE(cmds.size() == 1);
    REQUIRE(cmds[0].cmd == "s key1 value1");
}

TEST_CASE_METHOD(WALFixture, "WAL append empty command", "[wal]") {
    WAL wal(settings, walPath);
    wal.append("");
    auto cmds = wal.getCmds();
    REQUIRE(cmds.size() == 1);
    REQUIRE(cmds[0].cmd.empty());
}

TEST_CASE_METHOD(WALFixture, "WAL append long command", "[wal]") {
    WAL wal(settings, walPath);
    std::string longCmd(10000, 'x');
    wal.append(longCmd);
    auto cmds = wal.getCmds();
    REQUIRE(cmds.size() == 1);
    REQUIRE(cmds[0].cmd == longCmd);
}

TEST_CASE_METHOD(WALFixture, "WAL getCmds empty WAL", "[wal]") {
    WAL wal(settings, walPath);
    auto cmds = wal.getCmds();
    REQUIRE(cmds.empty());
}

TEST_CASE_METHOD(WALFixture, "WAL getCmds multiple entries ordered by sequence", "[wal]") {
    WAL wal(settings, walPath);
    wal.append("cmd1");
    wal.append("cmd2");
    wal.append("cmd3");
    auto cmds = wal.getCmds();
    REQUIRE(cmds.size() == 3);
    for (size_t i = 1; i < cmds.size(); i++) {
        REQUIRE(cmds[i].seq > cmds[i - 1].seq);
    }
}

TEST_CASE_METHOD(WALFixture, "WAL moveTo moves the records and goes on with an empty file", "[wal]") {
    const bool fsyncOnWrite = GENERATE(false, true);
    settings.fsyncOnWrite = fsyncOnWrite;
    const fs::path first = testDir / "a" / "b" / "WAL";
    const fs::path second = testDir / "c" / "WAL";
    WAL wal(settings, walPath);
    REQUIRE(wal.append("one"));
    REQUIRE(wal.moveTo(first)); // not synced before: the move does it
    REQUIRE(wal.getCmds().empty());
    REQUIRE(wal.append("two"));
    REQUIRE(wal.getCmds().size() == 1);
    REQUIRE(wal.getCmds()[0].cmd == "two");

    std::vector<WalEntry> moved;
    REQUIRE(WAL::read(first, moved));
    REQUIRE(moved.size() == 1);
    REQUIRE(moved[0].cmd == "one");

    REQUIRE(wal.moveTo(second));
    REQUIRE(wal.moveTo(testDir / "d" / "WAL")); // nothing left to move
    REQUIRE_FALSE(fs::exists(testDir / "d"));
    REQUIRE(WAL::read(testDir / "d" / "WAL", moved));
    REQUIRE(moved.size() == 1);
}

TEST_CASE_METHOD(WALFixture, "WAL sync confirms only records that are in a file, while others append and move it", "[wal]") {
    settings.fsyncOnWrite = true;
    WAL wal(settings, walPath);
    std::atomic<int> failures = 0;
    std::atomic<int> writers = 8;
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; t++) {
        threads.emplace_back([&, t] {
            for (int i = 0; i < 50; i++) {
                failures += !wal.append(std::format("{} {}", t, i)) || !wal.sync();
            }
            writers--;
        });
    }
    int moves = 0;
    while (writers > 0) {
        failures += !wal.moveTo(testDir / "moved" / std::to_string(moves++));
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    for (auto& thread : threads) {
        thread.join();
    }
    REQUIRE(failures == 0);
    REQUIRE_FALSE(wal.needsSync());
    std::vector<WalEntry> entries;
    for (int i = 0; i < moves; i++) {
        REQUIRE(WAL::read(testDir / "moved" / std::to_string(i), entries));
    }
    REQUIRE(WAL::read(walPath, entries)); // the file itself: everything was synced
    REQUIRE(entries.size() == 400);
}

TEST_CASE_METHOD(WALFixture, "WAL moveTo keeps the records it cannot move", "[wal]") {
    std::ofstream(testDir / "file") << "not a folder";
    WAL wal(settings, walPath);
    REQUIRE(wal.append("one"));
    REQUIRE_FALSE(wal.moveTo(testDir / "file" / "WAL"));
    REQUIRE(wal.append("two"));
    REQUIRE(wal.getCmds().size() == 2);
    REQUIRE(wal.moveTo(testDir / "moved"));
    REQUIRE(wal.getCmds().empty());
}

TEST_CASE_METHOD(WALFixture, "WAL writes again a header cut by a crash", "[wal]") {
    std::ofstream(walPath, std::ios::binary) << "ZW";
    WAL wal(settings, walPath);
    REQUIRE(wal.append("one"));
    REQUIRE(wal.getCmds().size() == 1);
}

TEST_CASE_METHOD(WALFixture, "WAL keeps the records of a file it cannot read", "[wal]") {
    {
        WAL wal(settings, walPath);
        REQUIRE(wal.append("one"));
    }
    fs::permissions(walPath, fs::perms::owner_write); // Windows and root can still read it
    {
        const WAL unreadable(settings, walPath);
    }
    fs::permissions(walPath, fs::perms::owner_read | fs::perms::owner_write);
    WAL wal(settings, walPath);
    REQUIRE(wal.getCmds().size() == 1);
}

TEST_CASE_METHOD(WALFixture, "WAL preserves command with newlines", "[wal]") {
    WAL wal(settings, walPath);
    wal.append("line1\nline2");
    auto cmds = wal.getCmds();
    REQUIRE(cmds.size() == 1);
    REQUIRE(cmds[0].cmd == "line1\nline2");
}

TEST_CASE_METHOD(WALFixture, "WAL append reaches the file without fsyncOnWrite", "[wal]") {
    WAL wal(settings, walPath);
    wal.append("s key value");
    REQUIRE(wal.sync());
    REQUIRE(fs::file_size(walPath) > 5);
}

TEST_CASE_METHOD(WALFixture, "WAL sequence numbers order entries across WAL files", "[wal]") {
    WAL a(settings, walPath);
    WAL b(settings, testDir / "WAL2");
    REQUIRE(a.append("a1"));
    REQUIRE(b.append("b1"));
    REQUIRE(a.append("a2"));
    auto ca = a.getCmds();
    auto cb = b.getCmds();
    REQUIRE(ca.size() == 2);
    REQUIRE(cb.size() == 1);
    REQUIRE(ca[0].seq < cb[0].seq);
    REQUIRE(cb[0].seq < ca[1].seq);
}

TEST_CASE_METHOD(WALFixture, "WAL replays a record larger than 1 MB and the ones after it", "[wal]") {
    WAL wal(settings, walPath);
    std::string big(2 * 1024 * 1024, 'x');
    REQUIRE(wal.append(big));
    REQUIRE(wal.append("after"));
    auto cmds = wal.getCmds();
    REQUIRE(cmds.size() == 2);
    REQUIRE(cmds[0].cmd == big);
    REQUIRE(cmds[1].cmd == "after");
}

TEST_CASE_METHOD(WALFixture, "WAL stops on a truncated record instead of allocating its announced size", "[wal]") {
    {
        WAL wal(settings, walPath);
        REQUIRE(wal.append("ok"));
    }
    {
        std::ofstream raw(walPath, std::ios::binary | std::ios::app);
        uint32_t hugeSize = 0xFFFFFFF0;
        raw.write(reinterpret_cast<const char*>(&hugeSize), sizeof(hugeSize));
    }
    const auto damagedSize = fs::file_size(walPath);
    {
        WAL failedStart(settings, walPath);
        REQUIRE(failedStart.getCmds().size() == 1);
    }
    REQUIRE(fs::file_size(walPath) == damagedSize);

    WAL wal(settings, walPath);
    auto cmds = wal.getCmds();
    REQUIRE(cmds.size() == 1);
    REQUIRE(cmds[0].cmd == "ok");

    // The rest of the record must not hide the next ones
    const bool moved = GENERATE(false, true);
    if (!moved) {
        REQUIRE(wal.append("next"));
    }
    REQUIRE(wal.moveTo(testDir / "moved"));
    std::vector<WalEntry> read;
    REQUIRE(WAL::read(testDir / "moved", read));
    REQUIRE(read.size() == (moved ? 1 : 2));
}

TEST_CASE_METHOD(WALFixture, "flush_and_fsync reports a stream that is not open", "[wal]") {
    std::fstream closed;
    REQUIRE_FALSE(flush_and_fsync(closed, walPath));
    std::fstream open(walPath, std::ios::out | std::ios::binary);
    open << "data";
    REQUIRE(flush_and_fsync(open, walPath));
}

TEST_CASE_METHOD(WALFixture, "WAL sequence continues after the entries found at replay", "[wal]") {
    WAL::advanceSequence(1u << 30);
    WAL wal(settings, walPath);
    REQUIRE(wal.append("after replay"));
    REQUIRE(wal.getCmds().back().seq >= (1u << 30));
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

TEST_CASE_METHOD(WALFixture, "WAL files start with a versioned header", "[wal][crc]") {
    WAL wal(settings, walPath);
    REQUIRE(readFile(walPath) == std::string("ZWAL\x01", 5));
    REQUIRE(wal.append("a"));
    REQUIRE(wal.moveTo(testDir / "moved"));
    REQUIRE(readFile(walPath) == std::string("ZWAL\x01", 5));
}

TEST_CASE_METHOD(WALFixture, "WAL replay stops at a record that fails its checksum", "[wal][crc]") {
    {
        WAL wal(settings, walPath);
        REQUIRE(wal.append("first"));
        REQUIRE(wal.append("second"));
        REQUIRE(wal.append("third"));
        REQUIRE(wal.sync());
    }
    flipByte(walPath, readFile(walPath).find("second") + 2);
    WAL wal(settings, walPath);
    auto cmds = wal.getCmds();
    REQUIRE(cmds.size() == 1);
    REQUIRE(cmds[0].cmd == "first");
}

#ifndef _WIN32
TEST_CASE_METHOD(WALFixture, "WAL writes everything once a full disk has room again", "[wal]") {
    WAL wal(settings, walPath);
    REQUIRE(wal.append("one"));
    REQUIRE(wal.sync());

    // A file size limit fails the writes as a full disk does, after a part of the record
    std::signal(SIGXFSZ, SIG_IGN);
    rlimit unlimited{};
    REQUIRE(getrlimit(RLIMIT_FSIZE, &unlimited) == 0);
    rlimit full = unlimited;
    full.rlim_cur = fs::file_size(walPath) + 20;
    REQUIRE(setrlimit(RLIMIT_FSIZE, &full) == 0);
    const bool logged = wal.append(std::string(100, 'x'));
    const bool synced = wal.sync();
    const bool next = wal.append("refused");
    const bool moved = wal.moveTo(testDir / "moved");
    REQUIRE(setrlimit(RLIMIT_FSIZE, &unlimited) == 0);
    REQUIRE(logged);
    REQUIRE_FALSE(synced);
    REQUIRE_FALSE(next);
    REQUIRE_FALSE(moved);

    REQUIRE(wal.sync());
    REQUIRE(wal.append("two"));
    const auto cmds = wal.getCmds();
    REQUIRE(cmds.size() == 3);
    REQUIRE(cmds[1].cmd == std::string(100, 'x'));
    REQUIRE(cmds[2].cmd == "two");
}
#endif
