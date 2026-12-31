#include <algorithm>
#include <atomic>
#include <catch2/catch_all.hpp>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <future>
#include <iostream>
#include <libzippp/libzippp.h>
#include <map>
#include <random>
#include <regex>
#include <set>
#include <sstream>
#include <thread>

#include "WAL.hpp"
#include "ZestDB.hpp"
#include "lib/httplib.hpp"
#include "lib/json.hpp"
#include "testPort.hpp"

using namespace Zest;
namespace fs = std::filesystem;

class ZestDBCmdFixture {
public:
    fs::path testDir;
    fs::path originalCwd;
    ZestDB* db = nullptr;

    ZestDBCmdFixture() {
        originalCwd = fs::current_path();
        testDir = fs::temp_directory_path() / ("zestdb_test_cmd_" + std::to_string(testPort()));
        fs::create_directories(testDir);
        fs::create_directories(testDir / "archive");

        std::ofstream cfg(testDir / "config.yaml");
        cfg << "DbPath: " << (testDir / "db").string() << "\n";
        cfg << "SegSize: 100000\n";
        cfg << "MaxKeySize: 255\n";
        cfg << "MaxValueSize: 10000\n";
        cfg << "CacheSize: 100\n";
        cfg << "CompactingInterval: 3600\n";
        cfg << "FlushInterval: 3600\n";
        cfg << "isDebug: false\n";
        cfg << "readOnly: false\n";
        cfg << "jsonOnly: false\n";
        cfg << "DBPort: " << testPort() << "\n";
        cfg << "WebPort: " << testPort() + 1 << "\n";
        cfg << "useSSL: false\n";
        cfg << "NetworkValidation: .*\n";
        cfg << "ArchiveStoragePath: " << (testDir / "archive").string() << "\n";
        cfg << "ArchiveCreationDelay: 3600\n";
        cfg << "AutoArchiveSaving: false\n";
        cfg.close();

        fs::current_path(testDir);
        db = new ZestDB();
    }

    ~ZestDBCmdFixture() {
        if (db) {
            db->stop();
            delete db;
        }
        fs::current_path(originalCwd);
        fs::remove_all(testDir);
    }
};

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd empty input", "[commands]") {
    auto r = db->execCmd("");
    REQUIRE(r.code == ResultType::Code::NoCommand);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd whitespace only", "[commands]") {
    auto r = db->execCmd("   \t  ");
    REQUIRE(r.code == ResultType::Code::NoCommand);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd unknown command", "[commands]") {
    auto r = db->execCmd("xyz");
    REQUIRE(r.code == ResultType::Code::UnknownCommand);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd help", "[commands]") {
    auto r = db->execCmd("h");
    REQUIRE(r.code == ResultType::Code::Success);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd set and get", "[commands]") {
    auto s = db->execCmd(R"(s key1 "value1")");
    REQUIRE(s.code == ResultType::Code::Success);
    auto g = db->execCmd("g key1");
    REQUIRE(g.code == ResultType::Code::Success);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd get missing key", "[commands]") {
    auto r = db->execCmd("g");
    REQUIRE(r.code == ResultType::Code::MissingKey);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd set missing key", "[commands]") {
    auto r = db->execCmd("s");
    REQUIRE(r.code == ResultType::Code::MissingKey);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd set missing value", "[commands]") {
    auto r = db->execCmd("s key1");
    REQUIRE(r.code == ResultType::Code::MissingValue);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd set preserves spaces in value", "[commands]") {
    db->execCmd(R"(s key1 "hello world foo")");
    auto g = db->execCmd("g key1");
    REQUIRE(g.response == "hello world foo");
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd del existing key", "[commands]") {
    db->execCmd(R"(s key1 "val")");
    auto r = db->execCmd("d key1");
    REQUIRE(r.code == ResultType::Code::Success);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd del missing key", "[commands]") {
    auto r = db->execCmd("d");
    REQUIRE(r.code == ResultType::Code::MissingKey);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd getby missing args", "[commands]") {
    auto r = db->execCmd("gb");
    REQUIRE(r.code == ResultType::Code::MissingArguments);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd getby valid re", "[commands]") {
    db->execCmd(R"(s test_1 "v1")");
    db->execCmd(R"(s test_2 "v2")");
    auto r = db->execCmd("gb re test_.*");
    REQUIRE(r.code == ResultType::Code::Success);
    REQUIRE(r.affectedRows == 2);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd getby invalid mode", "[commands]") {
    auto r = db->execCmd("gb xx pat");
    REQUIRE(r.code == ResultType::Code::InvalidRegex);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd getby with lim", "[commands]") {
    db->execCmd(R"(s a1 "v1")");
    db->execCmd(R"(s a2 "v2")");
    db->execCmd(R"(s a3 "v3")");
    auto r = db->execCmd("gb sw a lim 2");
    REQUIRE(r.code == ResultType::Code::Success);
    REQUIRE(r.affectedRows == 2);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd setby missing value", "[commands]") {
    auto r = db->execCmd("sb re .*");
    REQUIRE(r.code == ResultType::Code::MissingValue);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd setby valid", "[commands]") {
    db->execCmd(R"(s abc_1 "old")");
    db->execCmd(R"(s abc_2 "old")");
    auto r = db->execCmd(R"(sb sw abc_ "newval")");
    REQUIRE(r.code == ResultType::Code::Success);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd setby preserves spaces in value", "[commands]") {
    db->execCmd(R"(s abc_1 "old")");
    db->execCmd(R"(sb sw abc_ "hello world")");
    auto g = db->execCmd("g abc_1");
    REQUIRE(g.response == "hello world");
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd delby missing pattern", "[commands]") {
    auto r = db->execCmd("db");
    REQUIRE(r.code == ResultType::Code::MissingPattern);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd delby valid", "[commands]") {
    db->execCmd(R"(s abc_1 "v1")");
    db->execCmd(R"(s abc_2 "v2")");
    db->execCmd(R"(s xyz_1 "v3")");
    auto r = db->execCmd("db sw abc_");
    REQUIRE(r.code == ResultType::Code::Success);
    REQUIRE(r.affectedRows == 2);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd delby invalid mode", "[commands]") {
    auto r = db->execCmd("db xx pat");
    REQUIRE(r.code == ResultType::Code::InvalidMode);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd case insensitive", "[commands]") {
    auto r = db->execCmd(R"(S key1 "value1")");
    REQUIRE(r.code == ResultType::Code::Success);
    auto g = db->execCmd("G key1");
    REQUIRE(g.code == ResultType::Code::Success);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd getconfig", "[commands]") {
    auto r = db->execCmd("gcfg");
    REQUIRE(r.code == ResultType::Code::Success);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd flush", "[commands]") {
    auto r = db->execCmd("f");
    REQUIRE(r.code == ResultType::Code::Success);
    REQUIRE(r.code == ResultType::Code::Success);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd scfg missing args", "[commands]") {
    auto r = db->execCmd("scfg");
    REQUIRE(r.code == ResultType::Code::MissingArguments);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd scfg segsize valid", "[commands]") {
    auto r = db->execCmd("scfg segsize 200000");
    REQUIRE(r.code == ResultType::Code::Success);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd scfg segsize too small", "[commands]") {
    auto r = db->execCmd("scfg segsize 5");
    REQUIRE(r.code == ResultType::Code::InvalidConfigValue);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd scfg maxkeysize valid", "[commands]") {
    auto r = db->execCmd("scfg maxkeysize 128");
    REQUIRE(r.code == ResultType::Code::Success);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd scfg maxkeysize too large", "[commands]") {
    auto r = db->execCmd("scfg maxkeysize 300");
    REQUIRE(r.code == ResultType::Code::InvalidConfigValue);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd scfg maxvaluesize valid", "[commands]") {
    auto r = db->execCmd("scfg maxvaluesize 5000");
    REQUIRE(r.code == ResultType::Code::Success);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd scfg maxvaluesize too large", "[commands]") {
    auto r = db->execCmd("scfg maxvaluesize 999999");
    REQUIRE(r.code == ResultType::Code::InvalidConfigValue);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd scfg cachesize", "[commands]") {
    auto r = db->execCmd("scfg cachesize 5000");
    REQUIRE(r.code == ResultType::Code::Success);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd scfg isdebug true", "[commands]") {
    auto r = db->execCmd("scfg isdebug true");
    REQUIRE(r.code == ResultType::Code::Success);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd scfg isdebug false", "[commands]") {
    auto r = db->execCmd("scfg isdebug 0");
    REQUIRE(r.code == ResultType::Code::Success);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd scfg isdebug invalid", "[commands]") {
    auto r = db->execCmd("scfg isdebug maybe");
    REQUIRE(r.code == ResultType::Code::InvalidConfigValue);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd scfg unknown param", "[commands]") {
    auto r = db->execCmd("scfg unknown 123");
    REQUIRE(r.code == ResultType::Code::UnknownConfigParam);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd scfg non-numeric int", "[commands]") {
    auto r = db->execCmd("scfg segsize abc");
    REQUIRE(r.code == ResultType::Code::InvalidConfigValue);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd delby with lim", "[commands]") {
    db->execCmd(R"(s a1 "v1")");
    db->execCmd(R"(s a2 "v2")");
    db->execCmd(R"(s a3 "v3")");
    auto r = db->execCmd("db sw a lim 1");
    REQUIRE(r.code == ResultType::Code::Success);
    REQUIRE(r.affectedRows == 1);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd readonly blocks set", "[commands]") {
    db->execCmd("scfg readonly true");
    auto r = db->execCmd(R"(s key1 "val")");
    REQUIRE(r.code == ResultType::Code::ReadOnly);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd readonly blocks del", "[commands]") {
    db->execCmd("scfg readonly true");
    auto r = db->execCmd("d key1");
    REQUIRE(r.code == ResultType::Code::ReadOnly);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd readonly allows get", "[commands]") {
    db->execCmd("scfg readonly true");
    auto r = db->execCmd("g key1");
    REQUIRE(r.code == ResultType::Code::KeyNotFound);
    REQUIRE(r.code != ResultType::Code::ReadOnly);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd jsononly blocks non-json", "[commands]") {
    db->execCmd("scfg jsononly true");
    auto r = db->execCmd(R"(s key1 "plainvalue")");
    REQUIRE(r.code == ResultType::Code::JsonOnly);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd jsononly allows json", "[commands]") {
    db->execCmd("scfg jsononly true");
    auto r = db->execCmd(R"(s key1 "{\"a\":1}")");
    REQUIRE(r.code == ResultType::Code::Success);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd getby lim counts matches, not scanned keys", "[commands]") {
    db->set("target", "x");
    for (int i = 0; i < 500; i++) {
        db->set("k" + std::to_string(i), "v");
    }
    REQUIRE(db->execCmd("gb sw target lim 1").affectedRows == 1);
    REQUIRE(db->execCmd(R"(sb sw target "y" lim 1)").affectedRows == 1);
    REQUIRE(db->execCmd("db sw target lim 1").affectedRows == 1);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd invalid lim is an error, not an exception", "[commands]") {
    for (const char* cmd : { "gb sw a lim abc", R"(sb sw a "val" lim x)", "db sw a lim -1" }) {
        ResultType r;
        REQUIRE_NOTHROW(r = db->execCmd(cmd));
        REQUIRE(r.code == ResultType::Code::InvalidLimit);
    }
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd set key that appears earlier in the command", "[commands]") {
    db->execCmd(R"(s s "hello")");
    REQUIRE(db->execCmd("g s").response == "hello");
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd setby value equal to pattern", "[commands]") {
    db->execCmd(R"(s user1 "a")");
    db->execCmd(R"(sb sw user "user")");
    REQUIRE(db->execCmd("g user1").response == "user");
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd accepts long command names", "[commands]") {
    REQUIRE(db->execCmd(R"(set key1 "v1")").code == ResultType::Code::Success);
    REQUIRE(db->execCmd("GET key1").response == "v1");
    REQUIRE(db->execCmd("getby sw key").affectedRows == 1);
    REQUIRE(db->execCmd(R"(setby sw key "v2")").affectedRows == 1);
    REQUIRE(db->execCmd("delby sw key").affectedRows == 1);
    REQUIRE(db->execCmd("del key1").code == ResultType::Code::KeyNotFound);
    REQUIRE(db->execCmd("flush").code == ResultType::Code::Success);
    REQUIRE(db->execCmd("help").code == ResultType::Code::Success);
}

TEST_CASE("ZestDB missing config fields fall back to defaults", "[commands]") {
    fs::path originalCwd = fs::current_path();
    fs::path testDir = fs::temp_directory_path() / "zestdb_test_cfg_defaults";
    fs::remove_all(testDir);
    fs::create_directories(testDir);
    {
        std::ofstream cfg(testDir / "config.yaml");
        cfg << "DbPath: " << (testDir / "db").string() << "\n";
        cfg << "DBPort: 29511\n";
        cfg << "WebPort: 29512\n";
        cfg << "ArchiveStoragePath: " << (testDir / "archive").string() << "\n";
        cfg << "AutoArchiveSaving: false\n";
    }
    fs::current_path(testDir);
    {
        ZestDB db;
        auto cfg = nlohmann::json::parse(db.execCmd("gcfg").response);
        db.stop();
        REQUIRE(cfg["MaxKeySize"] == 64);
        REQUIRE(cfg["MaxValueSize"] == 10000);
        REQUIRE(cfg["SegSize"] == 67108864);
        REQUIRE(cfg["CacheSize"] == 1000);
        REQUIRE(cfg["FlushInterval"] == 120);
        REQUIRE(cfg["fsyncOnWrite"] == true);
        REQUIRE(cfg["NetworkValidation"] == ".*");
    }
    fs::current_path(originalCwd);
    fs::remove_all(testDir);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd setby takes a trailing lim, as documented", "[commands]") {
    for (const char* k : { "k1", "k2", "k3" }) {
        db->set(k, "old");
    }
    REQUIRE(db->execCmd(R"(sb sw k "hello world" lim 2)").affectedRows == 2);
    int updated = 0;
    for (const char* k : { "k1", "k2", "k3" }) {
        updated += db->get(k).response == "hello world";
    }
    REQUIRE(updated == 2);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd getby regex without catastrophic backtracking", "[commands]") {
    db->set(std::string(30, 'a') + "b", "v");
    auto start = std::chrono::steady_clock::now();
    auto r = db->execCmd("gb re (a+)+$");
    REQUIRE(r.code == ResultType::Code::Success);
    REQUIRE(r.affectedRows == 0);
    REQUIRE(std::chrono::steady_clock::now() - start < std::chrono::seconds(1));
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd getby regex refuses back-references", "[commands]") {
    REQUIRE(db->execCmd(R"(gb re (a)\1)").code == ResultType::Code::InvalidRegex);
}

class TempDbDir {
public:
    fs::path dir;
    fs::path originalCwd = fs::current_path();

    TempDbDir(const std::string& name, const std::string& extraConfig, int port) {
        dir = fs::temp_directory_path() / name;
        fs::remove_all(dir);
        fs::create_directories(dir);
        writeConfig(std::format("DbPath: {}\nMaxKeySize: 255\nDBPort: {}\nWebPort: {}\nArchiveStoragePath: {}\nAutoArchiveSaving: false\n{}", (dir / "db").string(), port, port + 1, (dir / "archive").string(), extraConfig));
        fs::current_path(dir);
    }

    void writeConfig(const std::string& text) {
        std::ofstream(dir / "config.yaml") << text;
    }

    ~TempDbDir() {
        fs::current_path(originalCwd);
        fs::remove_all(dir);
    }
};

TEST_CASE("ZestDB WAL replay keeps writes that today's config would reject", "[commands]") {
    TempDbDir tmp("zestdb_test_replay_policy", "readOnly: true\nMaxValueSize: 5\n", 29531);
    fs::create_directories(tmp.dir / "db" / "shards" / "0");
    {
        Settings s;
        s.fsyncOnWrite = false;
        WAL wal(s, tmp.dir / "db" / "shards" / "0" / "WAL");
        REQUIRE(wal.append(R"(s replayed "a value longer than five")"));
    }
    ZestDB db;
    REQUIRE(db.get("replayed").response == "a value longer than five");
}

TEST_CASE("ZestDB reload with a broken config keeps the users", "[commands]") {
    TempDbDir tmp("zestdb_test_reload_users", "users:\n  - user: alice\n    password: secret\n", 29533);
    ZestDB db;
    REQUIRE(db.validateToken("alice", sha256("alicesecret")));
    tmp.writeConfig("users: [\n  - user: {\n");
    REQUIRE(db.execCmd("r").code == ResultType::Code::ReloadFailed);
    REQUIRE(db.validateToken("alice", sha256("alicesecret")));
}

TEST_CASE("ZestDB accepts ports above 32767", "[commands]") {
    TempDbDir tmp("zestdb_test_high_port", "", 40123);
    ZestDB db;
    auto cfg = nlohmann::json::parse(db.execCmd("gcfg").response);
    REQUIRE(cfg["DBPort"] == 40123);
    REQUIRE(cfg["WebPort"] == 40124);
}

TEST_CASE("ZestDB refuses an interval of 0 seconds in the config", "[commands]") {
    TempDbDir tmp("zestdb_test_zero_interval", "FlushInterval: 0\n", 29535);
    REQUIRE_THROWS(ZestDB());
}

TEST_CASE("ZestDB archives do not contain previous archives", "[commands]") {
    TempDbDir tmp("zestdb_test_archive_nesting", "", 29537);
    tmp.writeConfig(std::format("DbPath: {}\nDBPort: 29537\nWebPort: 29538\nArchiveStoragePath: {}\nAutoArchiveSaving: false\n", tmp.dir.string(), (tmp.dir / "archive").string()));
    std::ofstream(tmp.dir / "key.pem") << "secret";
    ZestDB db;
    db.execCmd(R"(s key "value")");
    REQUIRE(db.execCmd("save").code == ResultType::Code::Success);
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    REQUIRE(db.execCmd("save").code == ResultType::Code::Success);

    for (const auto& file : fs::directory_iterator(tmp.dir / "archive")) {
        libzippp::ZipArchive zip(file.path().string());
        REQUIRE(zip.open(libzippp::ZipArchive::ReadOnly));
        for (const auto& entry : zip.getEntries()) {
            REQUIRE_FALSE(entry.getName().ends_with(".zip"));
            REQUIRE((entry.getName().starts_with("shards/") || entry.getName().starts_with("scripts/"))); // no config.yaml, no key.pem
        }
        zip.close();
    }
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd setby/delby with lim pick the smallest matching keys", "[commands]") {
    for (const char* k : { "k5", "k2", "k9", "k1", "k7", "k3" }) {
        db->set(k, "old");
    }
    REQUIRE(db->execCmd(R"(sb sw k "new" lim 3)").affectedRows == 3);
    for (const char* k : { "k1", "k2", "k3" }) {
        REQUIRE(db->get(k).response == "new");
    }
    for (const char* k : { "k5", "k7", "k9" }) {
        REQUIRE(db->get(k).response == "old");
    }
    REQUIRE(db->execCmd("db sw k lim 2").affectedRows == 2);
    REQUIRE(db->get("k1").code == ResultType::Code::KeyNotFound);
    REQUIRE(db->get("k2").code == ResultType::Code::KeyNotFound);
    REQUIRE(db->get("k3").response == "new");
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd set keeps trailing spaces but not the line ending", "[commands]") {
    db->execCmd("s key1 \"value  \"\r\n");
    REQUIRE(db->get("key1").response == "value  ");
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd scfg refuses negative numbers and zero intervals", "[commands]") {
    REQUIRE(db->execCmd("scfg cachesize -1").code == ResultType::Code::InvalidConfigValue);
    REQUIRE(db->execCmd("scfg cachememory 0").code == ResultType::Code::InvalidConfigValue);
    REQUIRE(db->execCmd("scfg cachememory -1").code == ResultType::Code::InvalidConfigValue);
    REQUIRE(db->execCmd("scfg cachememory 18446744073709551615").code == ResultType::Code::InvalidConfigValue);
    REQUIRE(db->execCmd("scfg segsize -1").code == ResultType::Code::InvalidConfigValue);
    REQUIRE(db->execCmd("scfg flushinterval 0").code == ResultType::Code::InvalidConfigValue);
    REQUIRE(db->execCmd("scfg archivecreationdelay 0").code == ResultType::Code::InvalidConfigValue);
    REQUIRE(db->execCmd("scfg compactinginterval 0").code == ResultType::Code::InvalidConfigValue);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "responses stay valid JSON for values that are not UTF-8", "[commands]") {
    REQUIRE(db->execCmd(std::string("s k \"\xff\"")).code == ResultType::Code::Success);
    REQUIRE_NOTHROW(ZestDB::responseToJson(db->execCmd("g k")));
    REQUIRE_NOTHROW(ZestDB::responseToJson(db->execCmd("gb sw k")));
    REQUIRE_NOTHROW(ZestDB::responseToJson(db->execCmd(std::string("scfg \xff x"))));
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd scfg cannot toggle useSSL at runtime", "[commands]") {
    REQUIRE(db->execCmd("scfg usessl true").code == ResultType::Code::ConfigNotReloadable);
    REQUIRE(db->execCmd("scfg usessl false").code == ResultType::Code::ConfigNotReloadable);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd refuses regexes that would blow up the regex compiler", "[commands]") {
    REQUIRE(db->execCmd("gb re " + std::string(50000, '(') + "a" + std::string(50000, ')')).code == ResultType::Code::InvalidRegex);
    REQUIRE(db->execCmd("gb re ((a{1000}){1000}){1000}").code == ResultType::Code::InvalidRegex);
    REQUIRE(db->execCmd("gb re a{50}b{50}").code == ResultType::Code::Success);
    REQUIRE(db->execCmd("gb re (ab|cd)+[a-z]{3}").code == ResultType::Code::Success);
}

TEST_CASE("ZestDB keeps only the configured number of archives", "[commands]") {
    TempDbDir tmp("zestdb_test_archive_retention", "ArchiveRetention: 2\n", 29541);
    ZestDB db;
    db.execCmd(R"(s key "value")");
    for (int i = 0; i < 3; i++) {
        REQUIRE(db.execCmd("save").code == ResultType::Code::Success);
    }
    size_t zips = 0;
    for (const auto& entry : fs::directory_iterator(tmp.dir / "archive")) {
        REQUIRE(entry.path().extension() == ".zip");
        zips++;
    }
    REQUIRE(zips == 2);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd setex stores a value with a TTL", "[commands][ttl]") {
    REQUIRE(db->execCmd(R"(setex k 60 "hello world")").code == ResultType::Code::Success);
    REQUIRE(db->get("k").response == "hello world");
    const int ttl = std::stoi(db->execCmd("ttl k").response);
    REQUIRE(ttl > 0);
    REQUIRE(ttl <= 60);

    REQUIRE(db->execCmd("persist k").code == ResultType::Code::Success);
    REQUIRE(db->execCmd("ttl k").response == "-1");
    REQUIRE(db->execCmd("ttl missing").response == "-2");
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd expired keys are invisible", "[commands][ttl]") {
    REQUIRE(db->execCmd(std::format("setexat gone {} \"value\"", nowMs() - 1)).code == ResultType::Code::Success);
    REQUIRE(db->execCmd(R"(s kept "value")").code == ResultType::Code::Success);

    REQUIRE(db->get("gone").code == ResultType::Code::KeyNotFound);
    REQUIRE(db->execCmd("ttl gone").response == "-2");
    REQUIRE(db->execCmd("d gone").code == ResultType::Code::KeyNotFound);
    REQUIRE(db->execCmd("expire gone 10").code == ResultType::Code::KeyNotFound);
    REQUIRE(db->execCmd("gb ew e").affectedRows == 0);
    REQUIRE(db->execCmd("gb ew t").affectedRows == 1);

    REQUIRE(db->execCmd(R"(s gone "back")").code == ResultType::Code::Success);
    REQUIRE(db->get("gone").response == "back");
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd expire makes a key disappear once its TTL is over", "[commands][ttl]") {
    db->execCmd(R"(s k "value")");
    REQUIRE(db->execCmd("expire k 1").code == ResultType::Code::Success);
    REQUIRE(db->get("k").response == "value");
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    REQUIRE(db->get("k").code == ResultType::Code::KeyNotFound);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd set removes the TTL of a key", "[commands][ttl]") {
    db->execCmd(R"(setex k 60 "old")");
    db->execCmd(R"(s k "new")");
    REQUIRE(db->execCmd("ttl k").response == "-1");
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd refuses invalid TTLs", "[commands][ttl]") {
    REQUIRE(db->execCmd(R"(setex k 0 "v")").code == ResultType::Code::InvalidTtl);
    REQUIRE(db->execCmd(R"(setex k -5 "v")").code == ResultType::Code::InvalidTtl);
    REQUIRE(db->execCmd(R"(setex k abc "v")").code == ResultType::Code::InvalidTtl);
    REQUIRE(db->execCmd("setex k 60").code == ResultType::Code::MissingValue);
    REQUIRE(db->execCmd("expire k").code == ResultType::Code::MissingArguments);
    REQUIRE(db->execCmd("expire missing 10").code == ResultType::Code::KeyNotFound);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd TTL commands respect roles", "[commands][ttl]") {
    db->execCmd(R"(s k "v")");
    REQUIRE(db->execCmd(R"(setex k 60 "v")", Role::Read).code == ResultType::Code::PermissionDenied);
    REQUIRE(db->execCmd("expire k 60", Role::Read).code == ResultType::Code::PermissionDenied);
    REQUIRE(db->execCmd("persist k", Role::Read).code == ResultType::Code::PermissionDenied);
    REQUIRE(db->execCmd("ttl k", Role::Read).response == "-1");
}

TEST_CASE("ZestDB journals TTLs as absolute dates", "[commands][ttl]") {
    TempDbDir tmp("zestdb_test_ttl_wal", "", 29563);
    ZestDB db;
    REQUIRE(db.execCmd(R"(setex k 60 "hello world")").code == ResultType::Code::Success);
    REQUIRE(db.execCmd("expire k 120").code == ResultType::Code::Success);

    std::string wal;
    for (const auto& entry : fs::recursive_directory_iterator(tmp.dir / "db")) {
        if (entry.path().filename() == "WAL") {
            std::ifstream in(entry.path(), std::ios::binary);
            wal += std::string(std::istreambuf_iterator<char>(in), {});
        }
    }
    REQUIRE(wal.find("setexat k ") != std::string::npos);
    REQUIRE(wal.find(R"("hello world")") != std::string::npos);
    REQUIRE(wal.find("expireat k ") != std::string::npos);
    REQUIRE(wal.find("setex k") == std::string::npos);
}

TEST_CASE("ZestDB keeps TTLs across a restart", "[commands][ttl]") {
    TempDbDir tmp("zestdb_test_ttl_restart", "", 29565);
    {
        ZestDB db;
        db.execCmd(R"(setex k 60 "value")");
        db.execCmd(std::format("setexat gone {} \"value\"", nowMs() + 300));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    ZestDB db;
    REQUIRE(db.get("k").response == "value");
    const int ttl = std::stoi(db.execCmd("ttl k").response);
    REQUIRE(ttl > 0);
    REQUIRE(ttl <= 60);
    REQUIRE(db.get("gone").code == ResultType::Code::KeyNotFound);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd incr and decr update an integer value", "[commands][incr]") {
    REQUIRE(db->execCmd("incr n").response == "1");
    REQUIRE(db->execCmd("incr n 10").response == "11");
    REQUIRE(db->execCmd("incr n -3").response == "8");
    REQUIRE(db->execCmd("decr n").response == "7");
    REQUIRE(db->execCmd("decr n 10").response == "-3");
    REQUIRE(db->get("n").response == "-3");
    REQUIRE(db->execCmd("incr n").affectedRows == 1);

    db->execCmd(R"(s counter "41")");
    REQUIRE(db->execCmd("incr counter").response == "42");
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd incr refuses values and increments that are not integers", "[commands][incr]") {
    db->execCmd(R"(s name "Bob")");
    db->execCmd(R"(s spaced "5 ")");
    REQUIRE(db->execCmd("incr name").code == ResultType::Code::NotAnInteger);
    REQUIRE(db->execCmd("incr spaced").code == ResultType::Code::NotAnInteger);
    REQUIRE(db->get("name").response == "Bob");

    REQUIRE(db->execCmd("incr n abc").code == ResultType::Code::InvalidIncrement);
    REQUIRE(db->execCmd("incr n 1.5").code == ResultType::Code::InvalidIncrement);
    REQUIRE(db->execCmd("incr").code == ResultType::Code::MissingKey);
    REQUIRE(db->get("n").code == ResultType::Code::KeyNotFound);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd incr reports overflows without changing the value", "[commands][incr]") {
    db->execCmd(std::format("s big \"{}\"", INT64_MAX));
    REQUIRE(db->execCmd("incr big").code == ResultType::Code::IntegerOverflow);
    REQUIRE(db->get("big").response == std::to_string(INT64_MAX));

    db->execCmd(std::format("s small \"{}\"", INT64_MIN));
    REQUIRE(db->execCmd("decr small").code == ResultType::Code::IntegerOverflow);
    REQUIRE(db->execCmd(std::format("decr n {}", INT64_MIN)).code == ResultType::Code::IntegerOverflow);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd incr keeps the TTL and restarts expired keys at 0", "[commands][incr]") {
    db->execCmd(R"(setex n 60 "5")");
    REQUIRE(db->execCmd("incr n").response == "6");
    const int ttl = std::stoi(db->execCmd("ttl n").response);
    REQUIRE(ttl > 0);
    REQUIRE(ttl <= 60);

    db->execCmd(std::format("setexat gone {} \"100\"", nowMs() - 1));
    REQUIRE(db->execCmd("incr gone").response == "1");
    REQUIRE(db->execCmd("ttl gone").response == "-1");
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd incr respects roles and read-only mode", "[commands][incr]") {
    REQUIRE(db->execCmd("incr n", Role::Read).code == ResultType::Code::PermissionDenied);
    REQUIRE(db->execCmd("decr n", Role::Read).code == ResultType::Code::PermissionDenied);
    db->execCmd("scfg readonly true");
    REQUIRE(db->execCmd("incr n").code == ResultType::Code::ReadOnly);
}

TEST_CASE("ZestDB journals the result of incr, not the increment", "[commands][incr]") {
    TempDbDir tmp("zestdb_test_incr_wal", "", 29567);
    {
        ZestDB db;
        db.execCmd("incr n 5");
        db.execCmd(R"(setex t 60 "1")");
        db.execCmd("incr t");

        std::string wal;
        for (const auto& entry : fs::recursive_directory_iterator(tmp.dir / "db")) {
            if (entry.path().filename() == "WAL") {
                std::ifstream in(entry.path(), std::ios::binary);
                wal += std::string(std::istreambuf_iterator<char>(in), {});
            }
        }
        REQUIRE(wal.find(R"(s n "5")") != std::string::npos);
        REQUIRE(wal.find("setexat t ") != std::string::npos);
        REQUIRE(wal.find("incr") == std::string::npos);
    }
    ZestDB db;
    REQUIRE(db.get("n").response == "5");
    REQUIRE(db.get("t").response == "2");
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd setnx only writes keys that do not exist", "[commands][setnx]") {
    auto created = db->execCmd(R"(setnx lock "worker A")");
    REQUIRE(created.code == ResultType::Code::Success);
    REQUIRE(created.affectedRows == 1);
    REQUIRE(db->get("lock").response == "worker A");

    auto refused = db->execCmd(R"(setnx lock "worker B")");
    REQUIRE(refused.code == ResultType::Code::KeyExists);
    REQUIRE(refused.affectedRows == 0);
    REQUIRE(db->get("lock").response == "worker A");

    db->execCmd("d lock");
    REQUIRE(db->execCmd(R"(setnx lock "worker B")").code == ResultType::Code::Success);
    REQUIRE(db->get("lock").response == "worker B");
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd setnx treats an expired key as absent", "[commands][setnx]") {
    db->execCmd(std::format("setexat lock {} \"old\"", nowMs() - 1));
    REQUIRE(db->execCmd(R"(setnx lock "new")").code == ResultType::Code::Success);
    REQUIRE(db->get("lock").response == "new");
    REQUIRE(db->execCmd("ttl lock").response == "-1");
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd setnx validates like set", "[commands][setnx]") {
    REQUIRE(db->execCmd("setnx").code == ResultType::Code::MissingKey);
    REQUIRE(db->execCmd("setnx k").code == ResultType::Code::MissingValue);
    REQUIRE(db->execCmd(R"(setnx k "v")", Role::Read).code == ResultType::Code::PermissionDenied);
    db->execCmd("scfg jsononly true");
    REQUIRE(db->execCmd(R"(setnx k "notjson")").code == ResultType::Code::JsonOnly);
    db->execCmd("scfg jsononly false");
    db->execCmd("scfg readonly true");
    REQUIRE(db->execCmd(R"(setnx k "v")").code == ResultType::Code::ReadOnly);
    REQUIRE(db->get("k").code == ResultType::Code::KeyNotFound);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd setnx with ex sets the TTL along with the value", "[commands][setnx]") {
    REQUIRE(db->execCmd(R"(setnx lock "worker A ex 5" EX 60)").code == ResultType::Code::Success);
    REQUIRE(db->get("lock").response == "worker A ex 5");
    REQUIRE(db->execCmd("ttl lock").response == "60");

    // A refused setnx leaves the TTL of the holder
    REQUIRE(db->execCmd(R"(setnx lock "worker B" ex 900)").code == ResultType::Code::KeyExists);
    REQUIRE(db->execCmd("ttl lock").response == "60");

    for (const char* cmd : { R"(setnx k "v" ex)", R"(setnx k "v" 60)", R"(setnx k "v" px 60)", R"(setnx k "v" ex 60 extra)", R"(setnx k "v"ex 60)", R"(setnx k "v ex 60)", "setnx k v ex 60" }) {
        CAPTURE(cmd);
        REQUIRE(db->execCmd(cmd).code == ResultType::Code::InvalidValueFormat);
    }
    for (const char* cmd : { R"(setnx k "v" ex 0)", R"(setnx k "v" ex -5)", R"(setnx k "v" ex abc)" }) {
        CAPTURE(cmd);
        REQUIRE(db->execCmd(cmd).code == ResultType::Code::InvalidTtl);
    }
    REQUIRE(db->get("k").code == ResultType::Code::KeyNotFound);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd delif deletes a key only when its value matches", "[commands][delif]") {
    db->execCmd(R"(s lock "worker \"A\"")");
    REQUIRE(db->execCmd(R"(delif lock "worker B")").code == ResultType::Code::ValueMismatch);
    REQUIRE(db->execCmd(R"(delif lock "")").code == ResultType::Code::ValueMismatch);
    REQUIRE(db->get("lock").response == R"(worker "A")");

    auto deleted = db->execCmd(R"(delif lock "worker \"A\"")");
    REQUIRE(deleted.code == ResultType::Code::Success);
    REQUIRE(deleted.affectedRows == 1);
    REQUIRE(db->get("lock").code == ResultType::Code::KeyNotFound);
    REQUIRE(db->execCmd(R"(delif lock "worker A")").code == ResultType::Code::KeyNotFound);

    db->execCmd(std::format(R"(setexat old {} "v")", nowMs() - 1));
    REQUIRE(db->execCmd(R"(delif old "v")").code == ResultType::Code::KeyNotFound);

    REQUIRE(db->execCmd("delif").code == ResultType::Code::MissingKey);
    REQUIRE(db->execCmd("delif k").code == ResultType::Code::MissingValue);
    REQUIRE(db->execCmd("delif k v").code == ResultType::Code::InvalidValueFormat);
    REQUIRE(db->execCmd(R"(delif k "v" extra)").code == ResultType::Code::InvalidValueFormat);
    REQUIRE(db->execCmd(R"(delif k "v")", Role::Read).code == ResultType::Code::PermissionDenied);
    db->execCmd(R"(s k "v")");
    db->execCmd("scfg readonly true");
    REQUIRE(db->execCmd(R"(delif k "v")").code == ResultType::Code::ReadOnly);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd check compares a key without changing it", "[commands][check]") {
    db->execCmd(R"(s k "a \"quoted\" value")");
    auto same = db->execCmd(R"(check k "a \"quoted\" value")");
    REQUIRE(same.code == ResultType::Code::Success);
    REQUIRE(same.response.empty());
    REQUIRE(same.affectedRows == 1);
    REQUIRE(db->execCmd(R"(check k "other")").code == ResultType::Code::ValueMismatch);
    REQUIRE(db->execCmd(R"(check k "")").code == ResultType::Code::ValueMismatch);
    REQUIRE(db->execCmd(R"(check missing "v")").code == ResultType::Code::KeyNotFound);

    REQUIRE(db->execCmd("check missing absent").code == ResultType::Code::Success);
    REQUIRE(db->execCmd("CHECK k ABSENT").code == ResultType::Code::KeyExists);
    db->execCmd(std::format(R"(setexat old {} "v")", nowMs() - 1));
    REQUIRE(db->execCmd("check old absent").code == ResultType::Code::Success);
    REQUIRE(db->execCmd(R"(check old "v")").code == ResultType::Code::KeyNotFound);
    // Between quotes, `absent` is a value like any other
    db->execCmd(R"(s word "absent")");
    REQUIRE(db->execCmd(R"(check word "absent")").code == ResultType::Code::Success);

    REQUIRE(db->execCmd("check").code == ResultType::Code::MissingKey);
    REQUIRE(db->execCmd("check k").code == ResultType::Code::MissingValue);
    for (const char* cmd : { "check k value", "check k absent extra", R"(check k "v" extra)" }) {
        INFO(cmd);
        REQUIRE(db->execCmd(cmd).code == ResultType::Code::InvalidValueFormat);
    }
    db->execCmd("scfg readonly true");
    REQUIRE(db->execCmd(R"(check word "absent")", Role::Read).code == ResultType::Code::Success);
    REQUIRE(db->get("k").response == R"(a "quoted" value)");
}

/// What a `multi` answers: its code, then the codes of its commands, or `index:code` of the one that stopped it.
static std::string multiCodes(const ResultType& r) {
    std::string out = std::to_string(static_cast<int>(r.code));
    const auto response = nlohmann::json::parse(r.response, nullptr, false);
    if (response.is_array()) {
        for (const auto& result : response) {
            out += " " + result["code"].dump();
        }
    } else if (response.is_object()) {
        out += " " + response["index"].dump() + ":" + response["code"].dump();
    }
    return out;
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd multi applies every write and returns every result", "[commands][multi]") {
    db->execCmd(R"(s alice "100")");
    db->execCmd(R"(s job "{\"id\": 42}")");
    const ResultType r = db->execCmd("multi\n"
                                     "check alice \"100\"\n"
                                     "check bob absent\r\n"
                                     "\n"
                                     "  SET alice \"80\"  \n"
                                     "setex bob 60 \"70\"\n"
                                     "getdel job\n"
                                     "del missing\n"
                                     "getset alice \"a \\\"b\\\"\nset bob \\\\\"\n");
    REQUIRE(multiCodes(r) == "0 0 0 0 0 0 200 0");
    REQUIRE(r.affectedRows == 5);
    const auto results = nlohmann::json::parse(r.response);
    REQUIRE(results[4]["response"]["id"] == 42);
    REQUIRE(results[6]["response"] == "80"); // a command sees the ones before it
    REQUIRE(db->get("alice").response == "a \"b\"\nset bob \\");
    REQUIRE(db->get("bob").response == "70");
    REQUIRE(std::stoi(db->execCmd("ttl bob").response) > 0);
    REQUIRE(db->get("job").code == ResultType::Code::KeyNotFound);

    // Only the last state of a key is kept
    REQUIRE(multiCodes(db->execCmd("multi\ns t \"1\"\ncheck t \"1\"\nd t\ncheck t absent\ngetset t \"2\"\ncheck t \"2\"\nd t")) == "0 0 0 0 0 0 0 0");
    REQUIRE(db->get("t").code == ResultType::Code::KeyNotFound);
    REQUIRE(multiCodes(db->execCmd("multi\ncheck alice absent")) == "211 0:207");
    REQUIRE(multiCodes(db->execCmd("multi\ncheck bob \"70\"")) == "0 0");
    // A quote in a key opens no value
    REQUIRE(multiCodes(db->execCmd("multi\ns \"odd \"1\"\ns a\"b \"2\"\nd \"odd")) == "0 0 0 0");
    REQUIRE(db->get("a\"b").response == "2");
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd multi applies nothing when a command stops it", "[commands][multi]") {
    db->execCmd(R"(s k "v")");
    const std::string big(20000, 'x');
    for (const auto& [last, expected] : std::vector<std::pair<std::string, std::string>>{
             { "check k \"v\"", "211 2:200" },
             { "check missing \"v\"", "211 2:200" },
             { "check new \"2\"", "211 2:208" },
             { "set k", "103 2:103" },
             { "set k v", "113 2:113" },
             { "set k \"unterminated\ndel k", "113 2:113" },
             { "set k \"" + big + "\"", "202 2:202" },
             { "set " + big.substr(0, 300) + " \"v\"", "201 2:201" },
             { "setex k 0 \"v\"", "109 2:109" },
             { "del", "102 2:102" },
             { "set k \"x\"\nincr k", "205 3:205" },
             { "decr n -9223372036854775808", "206 2:206" },
             { "incr n one", "112 2:112" },
             { "setnx new \"2\"", "211 2:207" },
             { "cas new \"2\" \"3\"", "211 2:208" },
             { "cas k \"v\" \"3\"", "211 2:200" },
             { "delif new \"2\"", "211 2:208" },
             { "jset new /a \"1\"", "213 2:213" },
             { "jset k /a \"1\"", "200 2:200" },
             { "jdel new a", "114 2:114" },
             { "jset new /a \"x\"", "204 2:204" },
             { "expire new", "105 2:105" },
             { "getex new 0", "109 2:109" },
             { "keys", "101 2:101" },
             { "multi", "101 2:101" },
         }) {
        INFO(last.substr(0, 60));
        const ResultType r = db->execCmd("multi\nset new \"1\"\ndel k\n" + last);
        REQUIRE(multiCodes(r) == expected);
        REQUIRE(r.affectedRows == 0);
        REQUIRE(db->get("k").response == "v");
        REQUIRE(db->get("new").code == ResultType::Code::KeyNotFound);
    }

    REQUIRE(db->execCmd("multi").code == ResultType::Code::MissingArguments);
    REQUIRE(db->execCmd("multi\n \r\n").code == ResultType::Code::MissingArguments);
    REQUIRE(db->execCmd("multi\ncheck k \"v\"", Role::Read).code == ResultType::Code::PermissionDenied);
    db->execCmd("scfg readonly true");
    REQUIRE(multiCodes(db->execCmd("multi\ncheck k \"v\"\nd k")) == "303 1:303");
}

TEST_CASE("execCmd multi holds every write of one key, and its record is replayed exactly", "[commands][multi]") {
    TempDbDir tmp("zestdb_test_multi_writes", "", testPort());
    std::string before;
    {
        ZestDB db;
        db.execCmd(R"(s n "5")");
        db.execCmd(R"(setex session 600 "data")");
        db.execCmd(R"(setex doc 600 "{\"n\": 1, \"old\": true}")");
        db.execCmd(R"(s gone "x")");
        const ResultType r = db.execCmd("multi\n"
                                        "incr n 10\n"
                                        "decr n\n"
                                        "incr created\n"
                                        "setnx lock \"me\" ex 60\n"
                                        "cas n \"14\" \"15\"\n"
                                        "delif gone \"x\"\n"
                                        "expire n 600\n"
                                        "persist session\n"
                                        "getex lock 900\n"
                                        "jset doc /list \"[1, \\\"a b\\\"]\"\n"
                                        "jincr doc /n 41\n"
                                        "jincr doc /list/0\n"
                                        "jdel doc /old\n"
                                        "expire missing 60\n"
                                        "getex missing 60\n"
                                        "set empty \"\"\n"
                                        "check empty \"\"");
        INFO(r.response);
        REQUIRE(multiCodes(r) == "0 0 0 0 0 0 0 0 0 0 0 0 0 0 200 200 0 0");
        const auto results = nlohmann::json::parse(r.response);
        REQUIRE(results[0]["response"] == "15");
        REQUIRE(results[1]["response"] == "14");
        REQUIRE(results[2]["response"] == "1");
        REQUIRE(results[8]["response"] == "me");
        REQUIRE(results[10]["response"] == "42");
        before = db.execCmd("getby re .* lim 100").response;
        REQUIRE(before == R"([{"created":"1"},{"doc":"{\"n\": 42, \"list\":[2, \"a b\"]}"},{"empty":""},{"lock":"me"},{"n":"15"},{"session":"data"}])");
        db.execCmd("multi\nexpire doc 5000"); // a record with nothing but a TTL
        // Not saved by a clean stop: the WAL is all that the next one has
        fs::copy(tmp.dir / "db", tmp.dir / "copy", fs::copy_options::recursive);
    }
    fs::remove_all(tmp.dir / "db");
    fs::rename(tmp.dir / "copy", tmp.dir / "db");
    ZestDB db;
    REQUIRE(db.execCmd("getby re .* lim 100").response == before);
    REQUIRE(db.execCmd("ttl session").response == "-1");
    REQUIRE(std::stoi(db.execCmd("ttl n").response) > 500);
    REQUIRE(std::stoi(db.execCmd("ttl lock").response) > 800);
    REQUIRE(std::stoi(db.execCmd("ttl doc").response) > 4000);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "Concurrent multi and single increments lose no update", "[commands][multi]") {
    db->execCmd(R"(s doc "{}")");
    std::atomic<int> failed{ 0 };
    std::vector<std::thread> workers;
    for (int t = 0; t < 6; t++) {
        workers.emplace_back([&, t] {
            for (int i = 0; i < 100; i++) {
                const char* cmd = t % 2 == 0 ? "multi\nincr n\njincr doc /n" : "jincr doc /n";
                failed += db->execCmd(cmd).code != ResultType::Code::Success;
            }
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }
    REQUIRE(failed == 0);
    REQUIRE(db->get("n").response == "300");
    REQUIRE(db->execCmd("jget doc /n").response == "600");
}

TEST_CASE_METHOD(ZestDBCmdFixture, "A user limited to a prefix reaches no other key", "[commands][prefix]") {
    const auto as = [&](const std::string& cmd) { return db->execCmd(cmd, Role::Write, true, "tenant", "app1:"); };
    const std::vector<std::string> outside = { "app2:k", "app1", "app10:k", "APP1:k", "k", "xapp1:k" };
    for (const auto& key : outside) {
        db->execCmd("s " + key + " \"[1,\\\"secret\\\"]\"");
    }
    db->execCmd(R"(setex app2:ttl 600 "secret")");
    db->execCmd(R"(s app2:n "7")");
    db->execCmd(R"(s app1:mine "v")");
    const std::string before = db->execCmd("getby re ^(?!app1:).* lim 100").response;

    for (const auto& key : outside) {
        for (const std::string cmd : { "get {}",
                                       "exists {}",
                                       "ttl {}",
                                       "check {} absent",
                                       "check {} \"x\"",
                                       "jget {} /0",
                                       "set {} \"x\"",
                                       "setex {} 10 \"x\"",
                                       "setexat {} 99999999999999 \"x\"",
                                       "expire {} 10",
                                       "expireat {} 99999999999999",
                                       "persist {}",
                                       "setnx {} \"x\"",
                                       "setnx {} \"x\" ex 5",
                                       "cas {} \"x\" \"y\"",
                                       "delif {} \"x\"",
                                       "getdel {}",
                                       "getset {} \"x\"",
                                       "getex {} 10",
                                       "jincr {} /0",
                                       "jset {} /0 \"1\"",
                                       "jdel {} /0",
                                       "incr {}",
                                       "decr {}",
                                       "del {}" }) {
            const std::string line = std::vformat(cmd, std::make_format_args(key));
            INFO(line);
            const ResultType r = as(line);
            REQUIRE(r.code == ResultType::Code::PermissionDenied);
            REQUIRE(r.response.empty());
        }
        REQUIRE(multiCodes(as("multi\nset app1:a \"1\"\nset " + key + " \"1\"")) == "301 1:301");
        REQUIRE(multiCodes(as("multi\ncheck " + key + " absent")) == "301 0:301");
        REQUIRE(multiCodes(as("multi\ngetdel " + key)) == "301 0:301");
    }
    REQUIRE(as("get app1:a").code == ResultType::Code::KeyNotFound); // the refused multi wrote nothing

    // The patterns only see the user's keys, whatever they ask for
    for (const char* pattern : { "sw app", "ct :", "ct secret", "re .*", "re app2:.*", "eq app2:k", "ew k" }) {
        INFO(pattern);
        for (const char* option : { "", " lim 100", " lim 100 after a" }) {
            for (const char* cmd : { "keys ", "getby " }) {
                const ResultType r = as(std::string(cmd) + pattern + option);
                REQUIRE(r.code == ResultType::Code::Success);
                REQUIRE(r.response.find("app2") == std::string::npos);
                REQUIRE(r.response.find("secret") == std::string::npos);
            }
        }
        const std::string taken = as(std::string("take ") + pattern + " lim 100").response;
        REQUIRE((taken == "[]" || taken == R"([{"app1:mine":"v"}])"));
        if (taken != "[]") {
            db->execCmd(R"(s app1:mine "v")");
        }
        as(std::string("setby ") + pattern + " \"owned\"");
        as(std::string("setby ") + pattern + " \"owned\" lim 50");
        as(std::string("delby ") + pattern + " lim 50");
        as(std::string("delby ") + pattern);
    }
    REQUIRE(db->execCmd("getby re ^(?!app1:).* lim 100").response == before);
    REQUIRE(as("count").response == "0");
    REQUIRE(as("keys").response == "[]");
    REQUIRE(as("info").code == ResultType::Code::PermissionDenied);
    REQUIRE(as("stats").code == ResultType::Code::PermissionDenied);

    // Everything works inside the prefix
    REQUIRE(as(R"(set app1:a "1")").code == ResultType::Code::Success);
    REQUIRE(as("incr app1:a").response == "2");
    REQUIRE(multiCodes(as("multi\ncheck app1:a \"2\"\nset app1:b \"x\"")) == "0 0 0");
    REQUIRE(as("keys").response == R"(["app1:a","app1:b"])");
    REQUIRE(as("setby re .* \"z\"").affectedRows == 2);
    REQUIRE(as("count").response == "2");
    REQUIRE(as("delby re .*").affectedRows == 2);
    // The limit ends with the command
    REQUIRE(db->execCmd("get app2:n").response == "7");
}

TEST_CASE("The setby and delby of a limited user are replayed within its prefix", "[commands][prefix]") {
    TempDbDir tmp("zestdb_test_prefix_wal", "", testPort());
    const fs::path crashed = tmp.dir / "crashed";
    {
        ZestDB db;
        for (const char* key : { "app1:a", "app1:b", "app2:a", "app2:b" }) {
            db.execCmd(std::format(R"(s {} "old")", key));
        }
        REQUIRE(db.execCmd(R"(setby ew a "new")", Role::Write, true, "tenant", "app1:").affectedRows == 1);
        REQUIRE(db.execCmd("delby ew b", Role::Write, true, "tenant", "app1:").affectedRows == 1);
        fs::copy(tmp.dir / "db", crashed, fs::copy_options::recursive);
    }
    fs::remove_all(tmp.dir / "db");
    fs::rename(crashed, tmp.dir / "db");
    ZestDB db;
    REQUIRE(db.execCmd("getby re .* lim 10").response == R"([{"app1:a":"new"},{"app2:a":"old"},{"app2:b":"old"}])");
}

TEST_CASE("The audit log holds every admin command, without any password", "[commands][audit]") {
    TempDbDir tmp("zestdb_test_audit", "AuditLogPath: logs/audit.log\nusers:\n  - user: root\n    role: admin\n    password: r\n", testPort());
    const fs::path file = tmp.dir / "logs" / "audit.log";
    const auto lines = [&] {
        std::ifstream in(file);
        std::vector<nlohmann::ordered_json> all;
        for (std::string line; std::getline(in, line);) {
            all.push_back(nlohmann::ordered_json::parse(line));
        }
        return all;
    };
    ZestDB db;
    REQUIRE(lines().empty());

    const auto run = [&](const std::string& cmd, Role role = Role::Admin) { return db.execCmd(cmd, role, true, "ada", "", "10.0.0.7").code; };
    run(R"(s k "v")"); // not an admin command
    run("get k");
    run("nope");
    REQUIRE(lines().empty());

    REQUIRE(run("SCFG  CacheSize 50") == ResultType::Code::Success);
    REQUIRE(run("flush", Role::Write) == ResultType::Code::PermissionDenied);
    REQUIRE(run("restore missing.zip") != ResultType::Code::Success);
    db.execCmd("save", Role::Admin, true, "ZestLocalAdmin");
    auto log = lines();
    REQUIRE(log.size() == 4);
    REQUIRE(std::regex_match(log[0]["time"].get<std::string>(), std::regex(R"(\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d\.\d{3}Z)")));
    log[0].erase("time");
    REQUIRE(log[0].dump() == R"({"user":"ada","ip":"10.0.0.7","command":"SCFG  CacheSize 50","code":0})");
    REQUIRE(log[1]["command"] == "flush");
    REQUIRE(log[1]["code"] == 301);
    REQUIRE(log[2]["code"] != 0);
    REQUIRE(log[3]["user"] == "ZestLocalAdmin");
    REQUIRE(log[3]["ip"].is_null());

    // However it is typed, a password never reaches the file
    for (const auto& [cmd, logged] : std::vector<std::pair<std::string, std::string>>{
             { R"(user add bob "S3cr\"et x" write  app1:)", R"(user add bob "***" write  app1:)" },
             { R"(user passwd bob "S3cret")", R"(user passwd bob "***")" },
             { R"(user passwd bob S3cret)", R"(user passwd bob "***")" },
             { R"(user passwd bob "S3cret)", R"(user passwd bob "***")" },
             { R"(user passwd bob "a" S3cret)", R"(user passwd bob "***")" },
             { R"(user add eve "a"S3cret" admin)", R"(user add eve "***")" },
             { R"(user add eve "a" S3cret)", R"(user add eve "***")" },
             { R"(user add "S3cret" eve)", R"(user add *** "***")" },
             { R"(user pasword bob "S3cret")", R"(user pasword bob "***")" },
             { "USER PASSWD bob \"S3cret\"", R"(user PASSWD bob "***")" },
             { "user role bob read", "user role bob read" },
             { "user prefix bob", "user prefix bob" },
             { "user del bob", "user del bob" },
             { "user ls", "user ls" },
             { R"(script load lib "local token = 'S3cret'")", "script load lib" },
             { "script del lib", "script del lib" },
             { "script ls", "script ls" },
         }) {
        INFO(cmd);
        run(cmd);
        REQUIRE(lines().back()["command"] == logged);
    }
    std::ifstream in(file);
    const std::string all(std::istreambuf_iterator<char>(in), {});
    REQUIRE(all.find("S3cret") == std::string::npos);
    REQUIRE(all.find("S3cr") == std::string::npos);

    // One line per command, whatever it holds
    const size_t before = lines().size();
    run("restore a\nforged \xff " + std::string(100000, 'x'));
    REQUIRE(lines().size() == before + 1);
    REQUIRE(lines().back()["command"].get<std::string>().size() < 600);

    // The file can be rotated under the server, and its path only changes with a restart
    in.close();
    fs::rename(file, tmp.dir / "logs" / "audit.log.1");
    run("gcfg");
    REQUIRE(lines().size() == 1);
    tmp.writeConfig(std::format("DbPath: {}\nMaxKeySize: 255\nDBPort: {}\nWebPort: {}\nAutoArchiveSaving: false\n", (tmp.dir / "db").string(), testPort(), testPort() + 1));
    REQUIRE(run("reload") == ResultType::Code::ConfigNotReloadable);
    REQUIRE(lines().size() == 2);
}

TEST_CASE("slowlog keeps the latest commands above the threshold", "[commands][slowlog]") {
    TempDbDir tmp("zestdb_test_slowlog", "SlowLogThreshold: 5\n", testPort());
    ZestDB db;
    const auto list = [&] { return nlohmann::ordered_json::parse(db.execCmd("slowlog").response); };
    REQUIRE(list().empty());
    REQUIRE(db.execCmd("slowlog").response == "[]");
    db.execCmd(R"lua(script load busy "zest.register_function(\"busy\", function(n) local x = 0 for i = 1, tonumber(n) do x = x + i end return x end)")lua");
    db.execCmd("slowlog clear"); // loading a script may be slow too
    REQUIRE(list().empty());

    REQUIRE(db.execCmd(R"(call busy "4000000")", Role::Write, true, "ada", "", "10.0.0.7").code == ResultType::Code::Success);
    db.execCmd("get k");
    auto slow = list();
    REQUIRE(slow.size() == 1);
    REQUIRE(slow[0]["ms"].get<double>() >= 5);
    REQUIRE(slow[0]["ms"].get<double>() < 60000);
    slow[0].erase("ms");
    slow[0].erase("time");
    REQUIRE(slow[0].dump() == R"({"user":"ada","ip":"10.0.0.7","command":"call busy \"4000000\"","code":0})");

    // The newest first, and only the latest ones
    for (int i = 0; i < 130; i++) {
        db.execCmd(std::format(R"(call busy "{}")", 2000000 + i));
    }
    slow = list();
    REQUIRE(slow.size() == 128);
    REQUIRE(slow[0]["command"] == R"(call busy "2000129")");
    REQUIRE(slow[127]["command"] == R"(call busy "2000002")");
    REQUIRE(db.execCmd("slowlog").affectedRows == 128);
    REQUIRE(db.execCmd("SLOWLOG CLEAR").affectedRows == 128);
    REQUIRE(list().empty());

    REQUIRE(db.execCmd("slowlog nope").code == ResultType::Code::UnknownCommand);
    REQUIRE(db.execCmd("slowlog", Role::Write).code == ResultType::Code::PermissionDenied);

    // A reload changes the threshold; 0 turns it off
    tmp.writeConfig(std::format("DbPath: {}\nMaxKeySize: 255\nDBPort: {}\nWebPort: {}\nArchiveStoragePath: {}\nAutoArchiveSaving: false\nSlowLogThreshold: 0\n", (tmp.dir / "db").string(), testPort(), testPort() + 1, (tmp.dir / "archive").string()));
    REQUIRE(db.execCmd("reload").code == ResultType::Code::Success);
    db.execCmd("slowlog clear");
    db.execCmd(R"(call busy "4000000")");
    REQUIRE(list().empty());
}

TEST_CASE("The probes /health and /ready tell a lost replica from a stopped server", "[commands][health]") {
    const auto probe = [](const std::string& name, const std::string& config) {
        TempDbDir tmp(name, config, testPort());
        ZestDB db;
        std::thread http([&db] { db.httpServer().listen("127.0.0.1", testPort() + 1); });
        db.httpServer().wait_until_ready();
        httplib::Client client("127.0.0.1", testPort() + 1);
        const auto health = client.Get("/health");
        const auto ready = client.Get("/ready");
        db.httpServer().stop();
        http.join();
        REQUIRE(health);
        REQUIRE(ready);
        return std::format("{} {} | {} {}", health->status, health->body, ready->status, ready->body);
    };
    REQUIRE(probe("zestdb_test_health", "") == R"(200 {"role":"primary","status":"ok"} | 200 {"role":"primary","status":"ok"})");
    // Its primary does not answer
    REQUIRE(probe("zestdb_test_health_replica", "replication:\n  role: replica\n  primary: 127.0.0.1:29590\n  user: repl\n  password: p\n") ==
            R"(200 {"connected":false,"role":"replica","status":"ok"} | 503 {"connected":false,"role":"replica","status":"unavailable"})");
}

TEST_CASE("The server refuses to start without the audit log it was asked for", "[commands][audit]") {
    TempDbDir tmp("zestdb_test_audit_bad", "AuditLogPath: logs\n", testPort());
    fs::create_directories(tmp.dir / "logs");
    REQUIRE_THROWS(ZestDB());
}

TEST_CASE("Rewriting config.yaml keeps the strings that need quotes", "[commands][config]") {
    for (const std::string value : { "[0-9:]+", "10.0.0.1 #x", "a: b", "app:", "-x", "- x", "*", "&a", "!t", "%d", "@h", "{a}", "x\\\\.y \\\"q\\\"", "null", "12", "'q'" }) {
        INFO(value);
        TempDbDir tmp("zestdb_test_config_quotes", "users:\n  - user: root\n    role: admin\n    password: r\n    note: \"" + value + "\"\nreplication:\n  allowedReplicas: '[0-9:]+'\nother: \"" + value + "\"\n", testPort());
        const auto read = [&] {
            std::ifstream in(tmp.dir / "config.yaml");
            return std::string(std::istreambuf_iterator<char>(in), {});
        };
        ZestDB db;
        REQUIRE(db.execCmd("scfg CacheSize 77").code == ResultType::Code::Success);
        const std::string saved = read();
        REQUIRE(db.execCmd("reload").code == ResultType::Code::Success);
        REQUIRE(db.execCmd("user role root admin").code == ResultType::Code::Success);
        REQUIRE(db.execCmd("reload").code == ResultType::Code::Success);
        // Written once or twice, the value reads the same
        REQUIRE(db.execCmd("scfg CacheSize 77").code == ResultType::Code::Success);
        const auto lineOf = [](const std::string& text) { return text.substr(text.find("\nother:"), text.find('\n', text.find("\nother:") + 1) - text.find("\nother:")); };
        REQUIRE(lineOf(read()) == lineOf(saved));
        REQUIRE(lineOf(saved) == "\nother: \"" + value + "\"");
    }
}

TEST_CASE("keyPrefix is read from config.yaml and kept by the user commands", "[commands][prefix]") {
    const std::string users = "users:\n  - user: root\n    role: admin\n    password: r\n  - user: tenant\n    password: t\n    keyPrefix: 'app1:'\n";
    {
        TempDbDir tmp("zestdb_test_prefix_config", users, testPort());
        const auto rights = [](ZestDB& db) { return db.rightsOf("tenant", sha256(sha256("tenantt"))); };
        ZestDB db;
        REQUIRE(rights(db)->keyPrefix == "app1:");
        REQUIRE(db.rightsOf("root", sha256(sha256("rootr")))->keyPrefix.empty());
        REQUIRE(db.execCmd("user ls").response == R"([{"role":"admin","user":"root"},{"keyPrefix":"app1:","role":"write","user":"tenant"}])");
        // An admin or a replica cannot be limited: the prefix would silently stop protecting anything
        REQUIRE(db.execCmd("user role tenant admin").code == ResultType::Code::InvalidRole);
        REQUIRE(db.execCmd("user role tenant replica").code == ResultType::Code::InvalidRole);
        REQUIRE(db.execCmd("user role tenant read").code == ResultType::Code::Success);
        REQUIRE(rights(db)->keyPrefix == "app1:");
        REQUIRE(db.execCmd("reload").code == ResultType::Code::Success); // from the file `user role` rewrote
        REQUIRE(rights(db)->keyPrefix == "app1:");
        REQUIRE(rights(db)->role == Role::Read);

        // `user prefix` and `user add` write it to the file too
        const auto listed = [&](const std::string& entry) {
            REQUIRE(db.execCmd("reload").code == ResultType::Code::Success);
            return db.execCmd("user ls").response.find(entry) != std::string::npos;
        };
        REQUIRE(db.execCmd("user prefix tenant b\"c#:").code == ResultType::Code::Success);
        REQUIRE(listed(R"({"keyPrefix":"b\"c#:","role":"read","user":"tenant"})"));
        REQUIRE(db.execCmd("user prefix tenant").code == ResultType::Code::Success);
        REQUIRE(listed(R"({"role":"read","user":"tenant"})"));
        REQUIRE(db.execCmd(R"(user add carol "c c" write  app2: )").code == ResultType::Code::Success);
        REQUIRE(listed(R"({"keyPrefix":"app2:","role":"write","user":"carol"})"));
        REQUIRE(db.rightsOf("carol", sha256(sha256("carolc c")))->keyPrefix == "app2:");
        REQUIRE(db.execCmd(R"(user add dave "d")").code == ResultType::Code::Success);
        REQUIRE(listed(R"({"role":"write","user":"dave"})"));
        for (const auto& [cmd, code] : std::vector<std::pair<std::string, ResultType::Code>>{
                 { "user prefix root app1:", ResultType::Code::InvalidRole },
                 { "user prefix nobody app1:", ResultType::Code::UserNotFound },
                 { "user prefix", ResultType::Code::MissingArguments },
                 { "user prefix tenant a b", ResultType::Code::InvalidUserName },
                 { R"(user add eve "e" admin app1:)", ResultType::Code::InvalidRole },
                 { R"(user add eve "e" app1:)", ResultType::Code::InvalidRole },
                 { R"(user add eve "e" write app1: x)", ResultType::Code::InvalidValueFormat },
             }) {
            INFO(cmd);
            REQUIRE(db.execCmd(cmd).code == code);
        }
        REQUIRE_FALSE(listed("eve"));
    }
    for (const char* bad : { "keyPrefix: ''", "keyPrefix: 'a b'", "keyPrefix: 12", "keyPrefix:", "role: admin\n    keyPrefix: 'a:'", "role: replica\n    keyPrefix: 'a:'" }) {
        INFO(bad);
        TempDbDir tmp("zestdb_test_prefix_bad", std::format("users:\n  - user: t\n    password: t\n    {}\n", bad), testPort());
        REQUIRE_THROWS(ZestDB());
    }
}

TEST_CASE_METHOD(ZestDBCmdFixture, "Concurrent multi transfers keep the total", "[commands][multi]") {
    constexpr int ACCOUNTS = 8;
    for (int i = 0; i < ACCOUNTS; i++) {
        db->execCmd(std::format(R"(s acc:{} "100")", i));
    }
    std::atomic<int> done{ 0 };
    std::atomic<int> unexpected{ 0 };
    std::vector<std::thread> workers;
    for (int t = 0; t < 8; t++) {
        workers.emplace_back([&, t] {
            for (int n = 0; n < 100; n++) {
                const int from = (t * 7 + n) % ACCOUNTS; // the two accounts come in both orders
                const int to = (from + 1 + (n % (ACCOUNTS - 1))) % ACCOUNTS;
                ResultType r{ ResultType::Code::TransactionConflict };
                while (r.code == ResultType::Code::TransactionConflict) {
                    const int a = std::stoi(db->get(std::format("acc:{}", from)).response);
                    const int b = std::stoi(db->get(std::format("acc:{}", to)).response);
                    r = db->execCmd(std::format("multi\ncheck acc:{0} \"{2}\"\ncheck acc:{1} \"{3}\"\nset acc:{0} \"{4}\"\nset acc:{1} \"{5}\"", from, to, a, b, a - 1, b + 1));
                }
                (r.code == ResultType::Code::Success ? done : unexpected)++;
            }
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }
    REQUIRE(unexpected == 0);
    REQUIRE(done == 800);
    int total = 0;
    for (int i = 0; i < ACCOUNTS; i++) {
        total += std::stoi(db->get(std::format("acc:{}", i)).response);
    }
    REQUIRE(total == ACCOUNTS * 100);
}

TEST_CASE("A crash keeps the whole of a multi, or nothing of it", "[commands][multi]") {
    constexpr int KEYS = 40;
    TempDbDir tmp("zestdb_test_multi_crash", "", testPort());
    const fs::path live = tmp.dir / "db";
    const fs::path crashed = tmp.dir / "crashed";
    {
        ZestDB db;
        std::string multi = "multi";
        for (int i = 0; i < KEYS; i++) {
            multi += std::format("\nset k{} \"a\nb\"", i);
        }
        // Not synced by execCmd: a transaction must reach the disk by itself before it changes the index
        REQUIRE(db.execCmd(multi, Role::Write, false).code == ResultType::Code::Success);
        fs::copy(live, crashed, fs::copy_options::recursive);
    }
    const auto keysAfterRestart = [&] {
        fs::remove_all(live);
        fs::copy(crashed, live, fs::copy_options::recursive);
        ZestDB db;
        return std::stoi(db.execCmd("count").response);
    };
    const auto wals = [&] {
        std::vector<fs::path> found;
        for (const auto& entry : fs::recursive_directory_iterator(crashed)) {
            if (entry.path().filename() == "WAL" && entry.file_size() > 5) {
                found.push_back(entry.path());
            }
        }
        return found;
    };
    // One record for every key, whatever their shards
    REQUIRE(wals().size() == 1);

    SECTION("the record is complete, the index of some shards was written too") {
        for (int shard = 0; shard < NUM_SHARDS; shard += 2) {
            const fs::path to = crashed / "shards" / std::to_string(shard);
            for (const auto& entry : fs::directory_iterator(live / "shards" / std::to_string(shard))) {
                if (entry.path().filename() != "WAL") {
                    fs::copy(entry.path(), to / entry.path().filename(), fs::copy_options::recursive | fs::copy_options::overwrite_existing);
                }
            }
        }
        REQUIRE(keysAfterRestart() == KEYS);
        // The case is real: without the record, only a part of the keys is there
        fs::remove(wals()[0]);
        const int partial = keysAfterRestart();
        REQUIRE(partial > 0);
        REQUIRE(partial < KEYS);
    }
    SECTION("the record was cut") {
        const fs::path wal = wals()[0];
        fs::resize_file(wal, fs::file_size(wal) - 1);
        REQUIRE(keysAfterRestart() == 0);
    }
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd jget, jset and jdel work on a part of a JSON value", "[commands][json]") {
    db->execCmd(R"(setex u 600 "{\"name\": \"Bob\", \"address\": {\"city\": \"Paris\"}, \"first name\": 1, \"tags\": [1.50]}")");
    const auto get = [&](const std::string& pointer) { return db->execCmd("jget u " + pointer).response; };
    REQUIRE(get("/address/city") == "\"Paris\"");
    REQUIRE(get("/address") == R"({"city": "Paris"})");
    REQUIRE(get(R"("/first name")") == "1");
    REQUIRE(get(R"("")") == db->get("u").response);
    REQUIRE(db->execCmd("JGET u /tags/0").affectedRows == 1);

    auto set = db->execCmd(R"(jset u /address/city "\"Lyon\"")");
    REQUIRE(set.code == ResultType::Code::Success);
    REQUIRE(set.affectedRows == 1);
    REQUIRE(db->execCmd(R"(jset u "/first name" "{\"a\": null}")").code == ResultType::Code::Success);
    REQUIRE(db->execCmd(R"(jset u /tags/- "true")").code == ResultType::Code::Success);
    REQUIRE(db->execCmd("jdel u /name").code == ResultType::Code::Success);
    REQUIRE(db->get("u").response == R"({"address": {"city": "Lyon"}, "first name": {"a": null}, "tags": [1.50,true]})");
    REQUIRE(std::stoi(db->execCmd("ttl u").response) > 0);

    const std::string before = db->get("u").response;
    db->execCmd(R"(s text "not json")");
    for (const auto& [cmd, code] : std::vector<std::pair<std::string, ResultType::Code>>{
             { "jget", ResultType::Code::MissingKey },
             { "jget u", ResultType::Code::MissingArguments },
             { "jset u /a", ResultType::Code::MissingValue },
             { "jset u /a 1", ResultType::Code::InvalidValueFormat },
             { R"(jset u /a "1" x)", ResultType::Code::InvalidValueFormat },
             { "jget u /a x", ResultType::Code::InvalidValueFormat },
             { R"(jdel u "/a)", ResultType::Code::InvalidValueFormat },
             { "jget u address", ResultType::Code::InvalidPointer },
             { R"(jset u /a~ "1")", ResultType::Code::InvalidPointer },
             { R"(jdel u "")", ResultType::Code::InvalidPointer },
             { R"(jset u /a "Lyon")", ResultType::Code::JsonOnly },
             { R"(jset u /a "")", ResultType::Code::JsonOnly },
             { "jget missing /a", ResultType::Code::KeyNotFound },
             { R"(jset missing /a "1")", ResultType::Code::KeyNotFound },
             { "jget text /a", ResultType::Code::NotJson },
             { "jdel text /a", ResultType::Code::NotJson },
             { "jget u /nope", ResultType::Code::PathNotFound },
             { R"(jset u /nope/a "1")", ResultType::Code::PathNotFound },
             { "jdel u /nope", ResultType::Code::PathNotFound },
             { "jset u /a \"\\\"" + std::string(10000, 'x') + "\\\"\"", ResultType::Code::InvalidValue },
         }) {
        INFO(cmd.substr(0, 60));
        REQUIRE(db->execCmd(cmd).code == code);
    }
    REQUIRE(db->execCmd("jget u /tags", Role::Read).code == ResultType::Code::Success);
    REQUIRE(db->execCmd("jdel u /tags", Role::Read).code == ResultType::Code::PermissionDenied);
    db->execCmd("scfg readonly true");
    REQUIRE(db->execCmd("jdel u /tags").code == ResultType::Code::ReadOnly);
    REQUIRE(db->get("u").response == before);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd jincr adds to an integer of a JSON value", "[commands][json]") {
    db->execCmd(R"(setex doc 600 "{\"n\": 1, \"list\": [5], \"x\": 1.5, \"s\": \"1\", \"max\": 9223372036854775807}")");
    REQUIRE(db->execCmd("jincr doc /n").response == "2");
    REQUIRE(db->execCmd("JINCR doc /n -12").response == "-10");
    REQUIRE(db->execCmd("jincr doc /list/0 1  ").response == "6");
    REQUIRE(db->execCmd("jincr doc \"/two words\" 7").response == "7");
    REQUIRE(db->get("doc").response == R"({"n": -10, "list": [6], "x": 1.5, "s": "1", "max": 9223372036854775807,"two words":7})");
    REQUIRE(std::stoi(db->execCmd("ttl doc").response) > 0);
    db->execCmd(R"(s number "4")");
    REQUIRE(db->execCmd("jincr number \"\" 2").response == "6");
    db->execCmd(R"(s text "a b")");
    for (const auto& [cmd, code] : std::vector<std::pair<std::string, ResultType::Code>>{
             { "jincr", ResultType::Code::MissingKey },
             { "jincr doc", ResultType::Code::MissingArguments },
             { "jincr doc /n x", ResultType::Code::InvalidIncrement },
             { "jincr doc /n 1 2", ResultType::Code::InvalidIncrement },
             { "jincr doc n", ResultType::Code::InvalidPointer },
             { "jincr doc /x", ResultType::Code::NotAnInteger },
             { "jincr doc /s", ResultType::Code::NotAnInteger },
             { "jincr doc /list", ResultType::Code::NotAnInteger },
             { "jincr doc /max", ResultType::Code::IntegerOverflow },
             { "jincr doc /a/b", ResultType::Code::PathNotFound },
             { "jincr text /n", ResultType::Code::NotJson },
             { "jincr missing /n", ResultType::Code::KeyNotFound },
         }) {
        INFO(cmd);
        REQUIRE(db->execCmd(cmd).code == code);
    }
    REQUIRE(db->execCmd("jincr doc /n", Role::Read).code == ResultType::Code::PermissionDenied);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd getex returns the value and changes its TTL", "[commands][getex]") {
    db->execCmd(R"(s session "data")");
    REQUIRE(db->execCmd("getex session 60").response == "data");
    REQUIRE(std::stoi(db->execCmd("ttl session").response) > 50);
    REQUIRE(db->execCmd("GETEX session 600").response == "data"); // from the cache or not
    REQUIRE(std::stoi(db->execCmd("ttl session").response) > 500);
    REQUIRE(db->get("session").response == "data");
    REQUIRE(db->execCmd("getex missing 60").code == ResultType::Code::KeyNotFound);
    REQUIRE(db->execCmd("getex session").code == ResultType::Code::MissingArguments);
    REQUIRE(db->execCmd("getex session 0").code == ResultType::Code::InvalidTtl);
    REQUIRE(db->execCmd("getex session 60 x").code == ResultType::Code::InvalidValueFormat);
    REQUIRE(db->execCmd("getex session 60", Role::Read).code == ResultType::Code::PermissionDenied);
    db->execCmd("scfg readonly true");
    REQUIRE(db->execCmd("getex session 60").code == ResultType::Code::ReadOnly);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "Empty and binary values are stored and read back", "[commands][binary]") {
    std::string value;
    std::string bytes; // escaped
    for (int i = 0; i < 256; i++) {
        value += static_cast<char>(i);
        bytes += i == '"' || i == '\\' ? "\\" : "";
        bytes += static_cast<char>(i);
    }
    REQUIRE(db->execCmd("s bin \"" + bytes + "\"").code == ResultType::Code::Success);
    REQUIRE(db->execCmd(R"(s empty "")").code == ResultType::Code::Success);
    db->execCmd("f"); // out of the WAL
    db->execCmd("compact");
    REQUIRE(db->get("bin").response == value);
    REQUIRE(db->get("empty").code == ResultType::Code::Success);
    REQUIRE(db->get("empty").response.empty());
    REQUIRE(db->execCmd("exists empty").response == "true");
    REQUIRE(db->execCmd("gb eq empty").response == R"([{"empty":""}])");
    REQUIRE(nlohmann::json::parse(db->execCmd("gb eq bin").response)[0]["bin"]["base64"] == toBase64(value));
    REQUIRE(nlohmann::json::parse(ZestDB::responseToJson(db->get("bin")))["encoding"] == "base64");
    REQUIRE(db->execCmd(R"(check empty "")").code == ResultType::Code::Success);
    REQUIRE(db->execCmd(R"(cas empty "" "x")").code == ResultType::Code::Success);
    REQUIRE(db->execCmd(R"(sb eq empty "")").affectedRows == 1);
    REQUIRE(db->execCmd(R"(delif empty "")").code == ResultType::Code::Success);
    db->execCmd("scfg jsononly true");
    REQUIRE(db->execCmd(R"(s k "")").code == ResultType::Code::JsonOnly);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd take deletes the first matching keys and returns them", "[commands][take]") {
    for (const char* key : { "job:3", "job:1", "job:2", "job:4", "other" }) {
        db->execCmd(std::format(R"(s {} "do {}")", key, key));
    }
    REQUIRE(db->execCmd("take sw job:").response == R"([{"job:1":"do job:1"}])");
    const ResultType two = db->execCmd("TAKE sw job: lim 2");
    REQUIRE(two.response == R"([{"job:2":"do job:2"},{"job:3":"do job:3"}])");
    REQUIRE(two.affectedRows == 2);
    db->execCmd(R"(s job:5 "last")");
    REQUIRE(db->execCmd("take sw job: rev").response == R"([{"job:5":"last"}])");
    REQUIRE(db->execCmd("take sw job: lim 10").affectedRows == 1);
    const ResultType none = db->execCmd("take sw job:");
    REQUIRE(none.code == ResultType::Code::Success);
    REQUIRE(none.response == "[]");
    REQUIRE(db->execCmd("keys").response == R"(["other"])");
    REQUIRE(db->execCmd("take sw").code == ResultType::Code::MissingArguments);
    REQUIRE(db->execCmd("take sw a lim").code == ResultType::Code::InvalidLimit);
    REQUIRE(db->execCmd("take sw o", Role::Read).code == ResultType::Code::PermissionDenied);
    db->execCmd("scfg readonly true");
    REQUIRE(db->execCmd("take sw o").code == ResultType::Code::ReadOnly);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "Concurrent take hands each job to exactly one worker", "[commands][take]") {
    constexpr int JOBS = 300;
    for (int i = 0; i < JOBS; i++) {
        db->execCmd(std::format(R"(s job:{} "{}")", i, i));
    }
    std::mutex mtx;
    std::vector<std::string> taken;
    std::vector<std::thread> workers;
    for (int t = 0; t < 8; t++) {
        workers.emplace_back([&, t] {
            while (true) {
                const auto rows = nlohmann::json::parse(db->execCmd(std::format("take sw job: lim {}", 1 + t % 3)).response);
                if (rows.empty()) { // only once there is none left
                    return;
                }
                std::lock_guard<std::mutex> lock(mtx);
                for (const auto& row : rows) {
                    taken.push_back(row.begin().key());
                }
            }
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }
    REQUIRE(taken.size() == JOBS);
    REQUIRE(std::set<std::string>(taken.begin(), taken.end()).size() == JOBS);
}

TEST_CASE("execCmd jfind finds the keys by a JSON field", "[commands][jfind]") {
    const std::string config = "JsonIndexes:\n  - prefix: \"user:\"\n    pointer: /city\n";
    TempDbDir tmp("zestdb_test_jfind", config + "CompactingInterval: 3600\n", testPort());
    const std::string paris = R"(jfind user: /city "\"Paris\"")";
    const auto found = [](const ResultType& r) {
        INFO(r.response);
        REQUIRE(r.code == ResultType::Code::Success);
        std::string keys;
        for (const auto& row : nlohmann::json::parse(r.response)) {
            keys += row.begin().key() + " ";
        }
        return keys;
    };
    {
        ZestDB db;
        for (const auto& [key, city] : std::vector<std::pair<std::string, std::string>>{ { "user:1", "Paris" }, { "user:2", "Lyon" }, { "user:3", "Paris" }, { "user:4", "Paris" }, { "other:1", "Paris" } }) {
            db.execCmd(std::format(R"(s {} "{{\"city\": \"{}\"}}")", key, city));
        }
        db.execCmd(R"(s user:text "Paris")");
        REQUIRE(found(db.execCmd(paris)) == "user:1 user:3 user:4 ");
        REQUIRE(db.execCmd(paris + " lim 1").response == R"([{"user:1":"{\"city\": \"Paris\"}"}])");
        REQUIRE(found(db.execCmd(paris + " lim 1 after user:1")) == "user:3 ");
        REQUIRE(found(db.execCmd(paris + " rev")) == "user:4 user:3 user:1 ");
        REQUIRE(found(db.execCmd(paris + " rev after user:4 lim 1")) == "user:3 ");
        REQUIRE(found(db.execCmd(paris + " between user:2 user:3")) == "user:3 ");
        REQUIRE(found(db.execCmd(paris + " between user:4 user:2 rev")).empty());
        REQUIRE(found(db.execCmd(R"(jfind user: /city "\"Par\u0069s\"")")) == "user:1 user:3 user:4 ");

        // Every kind of write keeps it up to date
        db.execCmd(R"(jset user:1 /city "\"Lyon\"")");
        db.execCmd("del user:3");
        db.execCmd("multi\njset user:2 /city \"\\\"Paris\\\"\"\nexpire user:2 600");
        REQUIRE(found(db.execCmd(paris)) == "user:2 user:4 ");
        db.execCmd("delby eq user:4");
        db.execCmd(R"(setby eq user:text "{\"city\": \"Paris\"}")");
        REQUIRE(found(db.execCmd(paris)) == "user:2 user:text ");
        db.execCmd(std::format("expireat user:2 {}", nowMs() + 50));
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
        REQUIRE(found(db.execCmd(paris)) == "user:text ");
        db.execCmd("compact");
        REQUIRE(found(db.execCmd(paris)) == "user:text ");

        REQUIRE(db.execCmd(R"(jfind user: /name "1")").code == ResultType::Code::IndexNotFound);
        REQUIRE(db.execCmd(R"(jfind user: /city "Paris")").code == ResultType::Code::JsonOnly);
        REQUIRE(db.execCmd("jfind user: /city Paris").code == ResultType::Code::InvalidValueFormat);
        REQUIRE(db.execCmd("jfind user: /city").code == ResultType::Code::MissingArguments);
        REQUIRE(db.execCmd(paris + " limit 2").code == ResultType::Code::InvalidLimit);
        REQUIRE(db.execCmd(paris, Role::Read).code == ResultType::Code::Success);
        REQUIRE(db.execCmd(paris, Role::Read, true, "bob", "other:").response == "[]");
    }
    ZestDB db; // built again from the values
    REQUIRE(found(db.execCmd(paris)) == "user:text ");
    tmp.writeConfig(std::format("DbPath: {}\nDBPort: {}\nWebPort: {}\nArchiveStoragePath: {}\nAutoArchiveSaving: false\nJsonIndexes:\n  - {{ prefix: other, pointer: /city }}\n", (tmp.dir / "db").string(), testPort(), testPort() + 1,
                                (tmp.dir / "archive").string()));
    REQUIRE(db.execCmd("r").code == ResultType::Code::Success);
    REQUIRE(db.execCmd(paris).code == ResultType::Code::IndexNotFound);
    REQUIRE(found(db.execCmd(R"(jfind other /city "\"Paris\"")")) == "other:1 ");
    REQUIRE(nlohmann::json::parse(db.execCmd("gcfg").response)["JsonIndexes"][0]["prefix"] == "other");
    tmp.writeConfig("JsonIndexes:\n  - prefix: a\n    pointer: city\n");
    REQUIRE(db.execCmd("r").code == ResultType::Code::ReloadFailed);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "Concurrent jset on one key lose no field", "[commands][json]") {
    db->execCmd(R"(s doc "{}")");
    std::atomic<int> failed{ 0 };
    std::vector<std::thread> workers;
    for (int t = 0; t < 8; t++) {
        workers.emplace_back([&, t] {
            for (int i = 0; i < 50; i++) {
                failed += db->execCmd(std::format(R"(jset doc /f{}-{} "{}")", t, i, i)).code != ResultType::Code::Success;
            }
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }
    REQUIRE(failed == 0);
    REQUIRE(nlohmann::json::parse(db->get("doc").response).size() == 400);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd getdel returns the value it deletes", "[commands][getdel]") {
    db->execCmd(R"(s token "user \"42\"")");
    auto taken = db->execCmd("getdel token");
    REQUIRE(taken.code == ResultType::Code::Success);
    REQUIRE(taken.response == R"(user "42")");
    REQUIRE(taken.affectedRows == 1);
    REQUIRE(db->get("token").code == ResultType::Code::KeyNotFound);
    REQUIRE(db->execCmd("getdel token").code == ResultType::Code::KeyNotFound);

    db->execCmd(R"(s k "v")");
    REQUIRE(db->execCmd("del k").response.empty());
    db->execCmd(std::format(R"(setexat old {} "v")", nowMs() - 1));
    REQUIRE(db->execCmd("getdel old").code == ResultType::Code::KeyNotFound);

    REQUIRE(db->execCmd("getdel").code == ResultType::Code::MissingKey);
    db->execCmd(R"(s k "v")");
    REQUIRE(db->execCmd("getdel k", Role::Read).code == ResultType::Code::PermissionDenied);
    db->execCmd("scfg readonly true");
    REQUIRE(db->execCmd("getdel k").code == ResultType::Code::ReadOnly);
    REQUIRE(db->get("k").response == "v");
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd getset returns the value it replaces", "[commands][getset]") {
    auto created = db->execCmd(R"(getset k "first")");
    REQUIRE(created.code == ResultType::Code::Success);
    REQUIRE(created.response.empty());
    REQUIRE(created.affectedRows == 1);

    db->execCmd("expire k 60");
    REQUIRE(db->execCmd(R"(GETSET k "a \"new\" one")").response == "first");
    REQUIRE(db->get("k").response == R"(a "new" one)");
    REQUIRE(db->execCmd("ttl k").response == "-1");
    REQUIRE(db->execCmd(R"(set k "v")").response.empty());

    db->execCmd(std::format(R"(setexat old {} "v")", nowMs() - 1));
    REQUIRE(db->execCmd(R"(getset old "new")").response.empty());

    REQUIRE(db->execCmd("getset").code == ResultType::Code::MissingKey);
    REQUIRE(db->execCmd("getset k").code == ResultType::Code::MissingValue);
    REQUIRE(db->execCmd("getset k new").code == ResultType::Code::InvalidValueFormat);
    REQUIRE(db->execCmd(R"(getset k "w")", Role::Read).code == ResultType::Code::PermissionDenied);
    REQUIRE(db->get("k").response == "v");
}

TEST_CASE_METHOD(ZestDBCmdFixture, "Concurrent getdel hands each key to exactly one caller", "[commands][getdel]") {
    constexpr int KEYS = 200;
    for (int i = 0; i < KEYS; i++) {
        db->execCmd(std::format(R"(s job:{} "{}")", i, i));
    }
    std::atomic<int> taken{ 0 };
    std::atomic<int> sum{ 0 };
    std::vector<std::thread> workers;
    for (int t = 0; t < 8; t++) {
        workers.emplace_back([&] {
            for (int i = 0; i < KEYS; i++) {
                const ResultType r = db->execCmd(std::format("getdel job:{}", i));
                if (r.code == ResultType::Code::Success) {
                    taken++;
                    sum += std::stoi(r.response);
                }
            }
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }
    REQUIRE(taken == KEYS);
    REQUIRE(sum == KEYS * (KEYS - 1) / 2);
}

TEST_CASE("ZestDB replays setnx with a TTL, delif, getdel and getset from the WAL", "[commands][setnx][delif][getdel][getset]") {
    TempDbDir tmp("zestdb_test_lock_wal", "", testPort());
    const fs::path crashed = tmp.dir / "crashed";
    {
        ZestDB db;
        db.execCmd(R"(setnx lock "me" ex 600)");
        db.execCmd(R"(s kept "v")");
        db.execCmd(R"(s gone "v")");
        db.execCmd(R"(delif kept "other")");
        db.execCmd(R"(delif gone "v")");
        db.execCmd(R"(s taken "v")");
        db.execCmd("getdel taken");
        db.execCmd(R"(getset swapped "old")");
        db.execCmd(R"(getset swapped "new")");
        // The files as a crash would leave them: closing the database flushes and empties the WAL
        fs::copy(tmp.dir / "db", crashed, fs::copy_options::recursive);
    }
    fs::remove_all(tmp.dir / "db");
    fs::rename(crashed, tmp.dir / "db");

    ZestDB db;
    REQUIRE(db.get("lock").response == "me");
    REQUIRE(std::stoi(db.execCmd("ttl lock").response) > 0);
    REQUIRE(db.get("kept").response == "v");
    REQUIRE(db.get("gone").code == ResultType::Code::KeyNotFound);
    REQUIRE(db.get("taken").code == ResultType::Code::KeyNotFound);
    REQUIRE(db.get("swapped").response == "new");
}

TEST_CASE("ZestDB journals a successful setnx as a set, and nothing when the key exists", "[commands][setnx]") {
    TempDbDir tmp("zestdb_test_setnx_wal", "", testPort());
    ZestDB db;
    db.execCmd(R"(setnx k "first")");
    db.execCmd(R"(setnx k "second")");

    std::string wal;
    for (const auto& entry : fs::recursive_directory_iterator(tmp.dir / "db")) {
        if (entry.path().filename() == "WAL") {
            std::ifstream in(entry.path(), std::ios::binary);
            wal += std::string(std::istreambuf_iterator<char>(in), {});
        }
    }
    REQUIRE(wal.find(R"(s k "first")") != std::string::npos);
    REQUIRE(wal.find("second") == std::string::npos);
    REQUIRE(wal.find("setnx") == std::string::npos);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd cas replaces the value only when it matches", "[commands][cas]") {
    db->execCmd(R"(s balance "100")");
    auto swapped = db->execCmd(R"(cas balance "100" "80")");
    REQUIRE(swapped.code == ResultType::Code::Success);
    REQUIRE(swapped.affectedRows == 1);
    REQUIRE(db->get("balance").response == "80");

    REQUIRE(db->execCmd(R"(cas balance "100" "50")").code == ResultType::Code::ValueMismatch);
    REQUIRE(db->execCmd(R"(cas balance "8" "50")").code == ResultType::Code::ValueMismatch);
    REQUIRE(db->get("balance").response == "80");
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd cas handles spaces in both values", "[commands][cas]") {
    db->execCmd(R"(s user "{\"a\": 1}")");
    REQUIRE(db->execCmd(R"(cas user "{\"a\": 1}" "{\"a\": 2, \"b\": 3}")").code == ResultType::Code::Success);
    REQUIRE(db->get("user").response == R"({"a": 2, "b": 3})");
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd cas fails on missing or expired keys and keeps the TTL", "[commands][cas]") {
    REQUIRE(db->execCmd(R"(cas missing "a" "b")").code == ResultType::Code::KeyNotFound);
    db->execCmd(std::format("setexat gone {} \"a\"", nowMs() - 1));
    REQUIRE(db->execCmd(R"(cas gone "a" "b")").code == ResultType::Code::KeyNotFound);

    db->execCmd(R"(setex lock 60 "owner1")");
    REQUIRE(db->execCmd(R"(cas lock "owner1" "owner2")").code == ResultType::Code::Success);
    const int ttl = std::stoi(db->execCmd("ttl lock").response);
    REQUIRE(ttl > 0);
    REQUIRE(ttl <= 60);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd cas rejects malformed values", "[commands][cas]") {
    db->execCmd(R"(s k "abc")");
    REQUIRE(db->execCmd("cas").code == ResultType::Code::MissingKey);
    REQUIRE(db->execCmd("cas k").code == ResultType::Code::MissingArguments);
    REQUIRE(db->execCmd("cas k abc new").code == ResultType::Code::InvalidValueFormat);
    REQUIRE(db->execCmd(R"(cas k "abc" new)").code == ResultType::Code::InvalidValueFormat);
    REQUIRE(db->execCmd(R"(cas k "abc" "new" extra)").code == ResultType::Code::InvalidValueFormat);
    REQUIRE(db->execCmd(R"(cas k "abc)").code == ResultType::Code::InvalidValueFormat);
    REQUIRE(db->execCmd(R"(cas k "abc")").code == ResultType::Code::MissingValue);
    REQUIRE(db->execCmd(R"(cas k "abc"   )").code == ResultType::Code::MissingValue);
    REQUIRE(db->execCmd(R"(cas k "abc" "new")", Role::Read).code == ResultType::Code::PermissionDenied);
    REQUIRE(db->get("k").response == "abc");
}

TEST_CASE("ZestDB journals a successful cas as a set", "[commands][cas]") {
    TempDbDir tmp("zestdb_test_cas_wal", "", 29571);
    ZestDB db;
    db.execCmd(R"(s k "old")");
    db.execCmd(R"(cas k "old" "new value")");
    db.execCmd(R"(cas k "old" "refused")");

    std::string wal;
    for (const auto& entry : fs::recursive_directory_iterator(tmp.dir / "db")) {
        if (entry.path().filename() == "WAL") {
            std::ifstream in(entry.path(), std::ios::binary);
            wal += std::string(std::istreambuf_iterator<char>(in), {});
        }
    }
    REQUIRE(wal.find(R"(s k "new value")") != std::string::npos);
    REQUIRE(wal.find("refused") == std::string::npos);
    REQUIRE(wal.find("cas") == std::string::npos);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd values are quoted and unescape \\\" and \\\\ only", "[commands][quoting]") {
    REQUIRE(db->execCmd(R"(s k "say \"hi\" and \\ bye")").code == ResultType::Code::Success);
    REQUIRE(db->get("k").response == R"(say "hi" and \ bye)");

    REQUIRE(db->execCmd(R"(s k "line\nbreak")").code == ResultType::Code::Success);
    REQUIRE(db->get("k").response == R"(line\nbreak)");

    REQUIRE(db->execCmd(R"(s k "  padded  "   )").code == ResultType::Code::Success);
    REQUIRE(db->get("k").response == "  padded  ");
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd rejects values that are not properly quoted", "[commands][quoting]") {
    for (const char* cmd : { "s k value", R"(s k "unterminated)", R"(s k "a" b)", R"(s k "a\")", "setex k 60 value", "setnx k value", "sb sw k value", R"(sb sw k "v" lim)", R"(sb sw k "v" extra)" }) {
        CAPTURE(cmd);
        REQUIRE(db->execCmd(cmd).code == ResultType::Code::InvalidValueFormat);
    }
    REQUIRE(db->get("k").code == ResultType::Code::KeyNotFound);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd setby reads lim only after the closing quote", "[commands][quoting]") {
    db->execCmd(R"(s k1 "a")");
    db->execCmd(R"(s k2 "b")");
    REQUIRE(db->execCmd(R"(sb sw k "paid lim 5")").affectedRows == 2);
    REQUIRE(db->get("k1").response == "paid lim 5");
    REQUIRE(db->execCmd(R"(sb sw k "x" lim 1)").affectedRows == 1);
    REQUIRE(db->execCmd(R"(sb sw k "x" LIM 1   )").affectedRows == 1);
}

TEST_CASE("ZestDB journals escaped values and replays them exactly", "[commands][quoting]") {
    TempDbDir tmp("zestdb_test_quoted_wal", "", 29573);
    {
        ZestDB db;
        REQUIRE(db.execCmd(R"(setex k 60 "a \"q\" \\ b")").code == ResultType::Code::Success);
        std::string wal;
        for (const auto& entry : fs::recursive_directory_iterator(tmp.dir / "db")) {
            if (entry.path().filename() == "WAL") {
                std::ifstream in(entry.path(), std::ios::binary);
                wal += std::string(std::istreambuf_iterator<char>(in), {});
            }
        }
        REQUIRE(wal.find(R"("a \"q\" \\ b")") != std::string::npos);
    }

    fs::create_directories(tmp.dir / "db" / "shards" / "0");
    {
        Settings s;
        s.fsyncOnWrite = false;
        WAL wal(s, tmp.dir / "db" / "shards" / "0" / "WAL");
        REQUIRE(wal.append(R"(s replayed "x \"y\" \\ z")"));
    }
    ZestDB db;
    REQUIRE(db.get("k").response == R"(a "q" \ b)");
    REQUIRE(db.get("replayed").response == R"(x "y" \ z)");
}

static std::string onlyArchive(const fs::path& archiveDir) {
    for (const auto& entry : fs::directory_iterator(archiveDir)) {
        if (entry.path().extension() == ".zip") {
            return entry.path().filename().string();
        }
    }
    return "";
}

static void writeZip(const fs::path& path, const std::vector<std::pair<std::string, std::string>>& entries) {
    libzippp::ZipArchive zip(path.string());
    REQUIRE(zip.open(libzippp::ZipArchive::New));
    for (const auto& [name, content] : entries) {
        REQUIRE(zip.addData(name, content.data(), content.size()));
    }
    REQUIRE(zip.close() == LIBZIPPP_OK);
}

TEST_CASE("ZestDB restore brings the database back to the archived state", "[commands][restore]") {
    TempDbDir tmp("zestdb_test_restore", "", 29575);
    std::string archive;
    {
        ZestDB db;
        db.execCmd(R"(s a "1")");
        db.execCmd(R"(s b "2")");
        db.execCmd(R"(setex t 60 "x")");
        REQUIRE(db.execCmd("save").code == ResultType::Code::Success);
        archive = onlyArchive(tmp.dir / "archive");
        REQUIRE_FALSE(archive.empty());

        db.execCmd(R"(s a "changed")");
        db.execCmd("d b");
        db.execCmd(R"(s c "new")");

        auto restored = db.execCmd("restore " + archive);
        REQUIRE(restored.code == ResultType::Code::Success);
        REQUIRE(db.get("a").response == "1");
        REQUIRE(db.get("b").response == "2");
        REQUIRE(db.get("c").code == ResultType::Code::KeyNotFound);
        const int ttl = std::stoi(db.execCmd("ttl t").response);
        REQUIRE(ttl > 0);
        REQUIRE(ttl <= 60);

        REQUIRE(db.execCmd(R"(s d "after")").code == ResultType::Code::Success);
        REQUIRE_FALSE(fs::exists(tmp.dir / "db" / ".restore"));
        REQUIRE_FALSE(fs::exists(tmp.dir / "db" / ".restore-previous"));
    }
    ZestDB reopened;
    REQUIRE(reopened.get("a").response == "1");
    REQUIRE(reopened.get("d").response == "after");
}

TEST_CASE("An archive holds the database as it was when save began, while the writes and the compactions go on", "[commands][archive]") {
    TempDbDir tmp("zestdb_test_archive_nonblocking", "SegSize: 1048576\nMaxValueSize: 100000\nfsyncOnWrite: false\nCompactingInterval: 1\n", 29561);
    ZestDB db;
    std::mt19937 random(1);
    std::vector<std::string> values; // that no zip makes much smaller, or it would be done at once
    for (int i = 0; i < 300; i++) {
        std::string value(100000, ' ');
        std::ranges::generate(value, [&random] { return static_cast<char>('0' + random() % 64); });
        std::ranges::replace(value, '\\', '_');
        values.push_back(value);
        REQUIRE(db.set(std::format("key{}", i), value).code == ResultType::Code::Success);
    }

    auto save = std::async(std::launch::async, [&db] { return db.execCmd("save").code; });
    const auto saving = [&save] { return save.wait_for(std::chrono::seconds(0)) != std::future_status::ready; };
    while (saving() && fs::is_empty(tmp.dir / "archive")) { // the zip under its temporary name
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(db.set("during", "x").code == ResultType::Code::Success);
    REQUIRE(saving());
    for (int i = 0; i < 300; i++) {
        REQUIRE(db.set(std::format("key{}", i), "changed").code == ResultType::Code::Success);
    }
    REQUIRE(save.get() == ResultType::Code::Success);
    REQUIRE_FALSE(fs::exists(tmp.dir / "db" / ".snapshot"));

    REQUIRE(db.execCmd("restore " + onlyArchive(tmp.dir / "archive")).code == ResultType::Code::Success);
    REQUIRE(db.execCmd("count").response == "300");
    for (int i = 0; i < 300; i++) {
        const bool same = db.get(std::format("key{}", i)).response == values[static_cast<size_t>(i)];
        REQUIRE(same);
    }
}

TEST_CASE("ZestDB restore only warns about a WAL that holds records", "[commands][restore]") {
    TempDbDir tmp("zestdb_test_restore_wal", "", 29749);
    fs::create_directories(tmp.dir / "archive");
    const std::string header("ZWAL\x01", 5);
    writeZip(tmp.dir / "archive" / "a.zip", { { "shards/0/WAL", header }, { "shards/1/WAL", header + "record" } });

    std::ostringstream captured;
    auto* old = std::cout.rdbuf(captured.rdbuf()); // for the whole life of the database, whose threads log too
    ResultType::Code code{};
    {
        ZestDB db;
        code = db.execCmd("restore a.zip").code;
    }
    std::cout.rdbuf(old);
    REQUIRE(code == ResultType::Code::Success);
    REQUIRE(captured.str().find("shards/0/WAL is not empty") == std::string::npos);
    REQUIRE(captured.str().find("shards/1/WAL is not empty") != std::string::npos);
}

TEST_CASE("ZestDB restore only accepts archive names from ArchiveStoragePath", "[commands][restore]") {
    TempDbDir tmp("zestdb_test_restore_names", "", 29577);
    ZestDB db;
    db.execCmd(R"(s a "1")");
    REQUIRE(db.execCmd("save").code == ResultType::Code::Success);
    const std::string archive = onlyArchive(tmp.dir / "archive");
    fs::copy_file(tmp.dir / "archive" / archive, tmp.dir / "outside.zip");

    REQUIRE(db.execCmd("restore").code == ResultType::Code::MissingArguments);
    REQUIRE(db.execCmd("restore missing.zip").code == ResultType::Code::ArchiveNotFound);
    REQUIRE(db.execCmd("restore ../outside.zip").code == ResultType::Code::ArchiveNotFound);
    REQUIRE(db.execCmd("restore " + (tmp.dir / "outside.zip").string()).code == ResultType::Code::ArchiveNotFound);
    REQUIRE(db.execCmd("restore " + archive, Role::Write).code == ResultType::Code::PermissionDenied);
    REQUIRE(db.get("a").response == "1");
}

TEST_CASE("ZestDB restore refuses invalid archives and keeps the data", "[commands][restore]") {
    TempDbDir tmp("zestdb_test_restore_invalid", "", 29579);
    ZestDB db;
    db.execCmd(R"(s a "1")");
    fs::create_directories(tmp.dir / "archive");

    std::ofstream(tmp.dir / "archive" / "garbage.zip") << "not a zip file";
    REQUIRE(db.execCmd("restore garbage.zip").code == ResultType::Code::InvalidArchive);

    writeZip(tmp.dir / "archive" / "empty.zip", { { "notes.txt", "no shards here" } });
    REQUIRE(db.execCmd("restore empty.zip").code == ResultType::Code::InvalidArchive);

    writeZip(tmp.dir / "archive" / "slip.zip", { { "shards/0/WAL", "" }, { "../../evil.txt", "escaped" } });
    REQUIRE(db.execCmd("restore slip.zip").code == ResultType::Code::InvalidArchive);
    REQUIRE_FALSE(fs::exists(tmp.dir / "evil.txt"));
    REQUIRE_FALSE(fs::exists(tmp.dir.parent_path() / "evil.txt"));

    REQUIRE(db.get("a").response == "1");
    REQUIRE(db.execCmd(R"(s b "2")").code == ResultType::Code::Success);
}

TEST_CASE("ZestDB lsaves lists the archives oldest first", "[commands][restore]") {
    TempDbDir tmp("zestdb_test_lsaves", "", 29581);
    ZestDB db;

    auto empty = db.execCmd("lsaves");
    REQUIRE(empty.code == ResultType::Code::Success);
    REQUIRE(empty.response == "[]");
    REQUIRE(empty.affectedRows == 0);

    db.execCmd(R"(s a "1")");
    REQUIRE(db.execCmd("save").code == ResultType::Code::Success);
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    db.execCmd(R"(s a "2")");
    REQUIRE(db.execCmd("save").code == ResultType::Code::Success);
    std::ofstream(tmp.dir / "archive" / "notes.txt") << "not an archive";

    auto listed = db.execCmd("lsaves");
    REQUIRE(listed.affectedRows == 2);
    const auto names = nlohmann::json::parse(listed.response).get<std::vector<std::string>>();
    REQUIRE(names.size() == 2);
    REQUIRE(names[0] < names[1]);
    REQUIRE(names[0].starts_with("zestdb_archive_"));

    REQUIRE(db.execCmd("restore " + names[0]).code == ResultType::Code::Success);
    REQUIRE(db.get("a").response == "1");

    REQUIRE(db.execCmd("lsaves", Role::Write).code == ResultType::Code::PermissionDenied);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd exists tells whether a key is live", "[commands][exists]") {
    auto missing = db->execCmd("exists k");
    REQUIRE(missing.code == ResultType::Code::Success);
    REQUIRE(missing.response == "false");
    REQUIRE(missing.affectedRows == 0);

    db->execCmd(R"(s k "v")");
    auto present = db->execCmd("exists k");
    REQUIRE(present.response == "true");
    REQUIRE(present.affectedRows == 1);

    db->execCmd("d k");
    REQUIRE(db->execCmd("exists k").response == "false");

    db->execCmd(std::format(R"(setexat gone {} "v")", nowMs() - 1));
    REQUIRE(db->execCmd("exists gone").response == "false");
    db->execCmd(R"(setex later 60 "v")");
    REQUIRE(db->execCmd("exists later").response == "true");
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd exists validates the key and is allowed to readers", "[commands][exists]") {
    REQUIRE(db->execCmd("exists").code == ResultType::Code::MissingKey);
    REQUIRE(db->execCmd("exists " + std::string(300, 'k')).code == ResultType::Code::InvalidKey);

    db->execCmd(R"(s k "v")");
    REQUIRE(db->execCmd("exists k", Role::Read).response == "true");
}

TEST_CASE("ZestDB exists finds keys after a restart", "[commands][exists]") {
    TempDbDir tmp("zestdb_test_exists_restart", "CacheSize: 0\n", 29583);
    {
        ZestDB db;
        db.execCmd(R"(s k "v")");
    }
    ZestDB db;
    REQUIRE(db.execCmd("exists k").response == "true");
    REQUIRE(db.execCmd("exists other").response == "false");
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd count counts live keys, optionally by pattern", "[commands][count]") {
    auto empty = db->execCmd("count");
    REQUIRE(empty.code == ResultType::Code::Success);
    REQUIRE(empty.response == "0");
    REQUIRE(empty.affectedRows == 0);

    for (int i = 0; i < 50; i++) {
        db->execCmd(std::format(R"(s user:{} "u")", i));
        db->execCmd(std::format(R"(s order:{} "o")", i));
    }
    auto all = db->execCmd("count");
    REQUIRE(all.response == "100");
    REQUIRE(all.affectedRows == 100);

    REQUIRE(db->execCmd("count sw user:").response == "50");
    REQUIRE(db->execCmd("count SW user:").response == "50");
    REQUIRE(db->execCmd("count ew :7").response == "2");
    REQUIRE(db->execCmd("count ct :4").response == "22");
    REQUIRE(db->execCmd(R"(count re order:\d)").response == "10");
    REQUIRE(db->execCmd("count sw nothing").response == "0");

    db->execCmd("db sw order:");
    db->execCmd(std::format(R"(setexat user:0 {} "u")", nowMs() - 1));
    REQUIRE(db->execCmd("count").response == "49");
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd count rejects incomplete or invalid patterns", "[commands][count]") {
    REQUIRE(db->execCmd("count sw").code == ResultType::Code::MissingPattern);
    REQUIRE(db->execCmd("count xx abc").code == ResultType::Code::InvalidRegex);
    REQUIRE(db->execCmd(R"(count re (a)\1)").code == ResultType::Code::InvalidRegex);
    REQUIRE(db->execCmd("count", Role::Read).code == ResultType::Code::Success);
}

static std::vector<std::string> keysOf(const ResultType& result) {
    return nlohmann::json::parse(result.response).get<std::vector<std::string>>();
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd keys lists the live keys sorted", "[commands][keys]") {
    auto empty = db->execCmd("keys");
    REQUIRE(empty.code == ResultType::Code::Success);
    REQUIRE(empty.response == "[]");
    REQUIRE(empty.affectedRows == 0);

    for (const char* key : { "user:3", "order:1", "user:1", "user:2", "order:2" }) {
        db->execCmd(std::format(R"(s {} "v")", key));
    }
    auto all = db->execCmd("keys");
    REQUIRE(keysOf(all) == std::vector<std::string>{ "order:1", "order:2", "user:1", "user:2", "user:3" });
    REQUIRE(all.affectedRows == 5);

    REQUIRE(keysOf(db->execCmd("keys sw user:")) == std::vector<std::string>{ "user:1", "user:2", "user:3" });
    REQUIRE(keysOf(db->execCmd("keys ew :2")) == std::vector<std::string>{ "order:2", "user:2" });

    db->execCmd("d user:2");
    db->execCmd(std::format(R"(setexat order:1 {} "v")", nowMs() - 1));
    REQUIRE(keysOf(db->execCmd("keys")) == std::vector<std::string>{ "order:2", "user:1", "user:3" });
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd keys with lim returns the smallest keys", "[commands][keys]") {
    for (int i = 0; i < 20; i++) {
        db->execCmd(std::format(R"(s k{:02} "v")", i));
    }
    auto limited = db->execCmd("keys lim 3");
    REQUIRE(keysOf(limited) == std::vector<std::string>{ "k00", "k01", "k02" });
    REQUIRE(limited.affectedRows == 3);

    REQUIRE(keysOf(db->execCmd("keys sw k1 lim 2")) == std::vector<std::string>{ "k10", "k11" });
    REQUIRE(keysOf(db->execCmd("keys sw k1 LIM 50")).size() == 10);
    REQUIRE(db->execCmd("keys lim 0").response == "[]");
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd keys and getby page through every match once, in order", "[commands][keys][paging]") {
    std::vector<std::string> expected;
    for (int i = 0; i < 100; i++) {
        expected.push_back(std::format("k{}", i));
        db->execCmd(std::format(R"(s k{} "value {}")", i, i));
        db->execCmd(std::format(R"(s other{} "x")", i));
    }
    std::ranges::sort(expected);

    for (const int size : { 1, 7, 50, 100, 1000 }) {
        CAPTURE(size);
        for (const bool values : { false, true }) {
            CAPTURE(values);
            std::vector<std::string> seen;
            std::string after;
            while (true) {
                const ResultType page = db->execCmd(std::format("{} re k.* lim {}{}", values ? "gb" : "keys", size, after));
                REQUIRE(page.code == ResultType::Code::Success);
                const auto rows = nlohmann::json::parse(page.response);
                REQUIRE(page.affectedRows == static_cast<long long>(rows.size()));
                if (rows.empty()) {
                    break;
                }
                for (const auto& row : rows) {
                    seen.push_back(values ? row.begin().key() : row.get<std::string>());
                    if (values) {
                        REQUIRE(row.begin().value() == "value " + seen.back().substr(1));
                    }
                }
                after = " after " + seen.back();
            }
            REQUIRE(seen == expected);
        }
    }
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd after needs neither a limit, a pattern nor an existing key", "[commands][keys][paging]") {
    for (const char* key : { "a", "b", "c", "d" }) {
        db->execCmd(std::format(R"(s {} "v")", key));
    }
    REQUIRE(keysOf(db->execCmd("keys after b")) == std::vector<std::string>{ "c", "d" });
    REQUIRE(keysOf(db->execCmd("keys after bb LIM 1")) == std::vector<std::string>{ "c" });
    REQUIRE(db->execCmd("keys after d").response == "[]");
    REQUIRE(db->execCmd("gb re .* after b").affectedRows == 2);
    REQUIRE(db->execCmd("gb re .* lim 0").response == "[]");
    REQUIRE(db->execCmd("gb re .* after a lim 1").response == R"([{"b":"v"}])");

    // A mistyped option must not answer the first page again and again
    for (const char* cmd : { "keys after", "keys sw a after", "gb sw a after", "gb sw a lim", "gb sw a afer b", "gb sw a lim 2 b" }) {
        CAPTURE(cmd);
        REQUIRE(db->execCmd(cmd).code == ResultType::Code::InvalidLimit);
    }
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd keys and getby read a range, and the last keys first", "[commands][keys][paging]") {
    std::vector<std::string> all;
    for (int i = 100; i < 200; i++) {
        all.push_back(std::format("log:{}", i));
        db->execCmd(std::format(R"(s log:{} "{}")", i, i));
    }
    db->execCmd(R"(s zz "last")");
    using Keys = std::vector<std::string>;
    REQUIRE(keysOf(db->execCmd("keys between log:110 log:112")) == Keys{ "log:110", "log:111", "log:112" });
    REQUIRE(keysOf(db->execCmd("keys sw log: BETWEEN log:198 zzz")) == Keys{ "log:198", "log:199" });
    REQUIRE(db->execCmd("keys between b a").response == "[]");
    REQUIRE(db->execCmd("keys between b a rev").response == "[]");
    REQUIRE(keysOf(db->execCmd("keys rev lim 2")) == Keys{ "zz", "log:199" });
    REQUIRE(keysOf(db->execCmd("keys rev after log:102")) == Keys{ "log:101", "log:100" });
    REQUIRE(keysOf(db->execCmd("keys after log:102 rev")) == Keys{ "log:101", "log:100" }); // in any order
    REQUIRE(db->execCmd("gb sw log: between log:110 log:112 rev").response == R"([{"log:112":"112"},{"log:111":"111"},{"log:110":"110"}])");
    REQUIRE(db->execCmd("gb between log:110 log:110").response == R"([{"log:110":"110"}])");

    for (const char* cmd : { "keys", "gb" }) {
        Keys seen;
        std::string after;
        while (true) {
            const auto rows = nlohmann::json::parse(db->execCmd(std::format("{} re log.* rev lim 7{}", cmd, after)).response);
            if (rows.empty()) {
                break;
            }
            for (const auto& row : rows) {
                seen.push_back(row.is_string() ? row.get<std::string>() : row.begin().key());
            }
            after = " after " + seen.back();
        }
        std::ranges::reverse(seen);
        REQUIRE(seen == all);
    }
    for (const char* cmd : { "keys between", "keys between a", "gb sw a between b", "keys rev rev2" }) {
        CAPTURE(cmd);
        REQUIRE(db->execCmd(cmd).code == ResultType::Code::InvalidLimit);
    }
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd keys rejects malformed arguments", "[commands][keys]") {
    REQUIRE(db->execCmd("keys sw").code == ResultType::Code::MissingPattern);
    REQUIRE(db->execCmd("keys xx abc").code == ResultType::Code::InvalidRegex);
    for (const char* cmd : { "keys lim", "keys lim abc", "keys lim -1", "keys sw a lim", "keys sw a extra", "keys sw a lim 2 extra" }) {
        CAPTURE(cmd);
        REQUIRE(db->execCmd(cmd).code == ResultType::Code::InvalidLimit);
    }
    REQUIRE(db->execCmd("keys", Role::Read).code == ResultType::Code::Success);
}

TEST_CASE("ZestDB stats server reports exists, count and keys", "[commands][perf]") {
    TempDbDir tmp("zestdb_test_http_stats", "", 29585);
    ZestDB db;
    db.execCmd(R"(s k1 "v")");
    db.execCmd(R"(s k2 "v")");
    db.execCmd("exists k1");
    db.execCmd("exists missing");
    db.execCmd("count");
    db.execCmd("keys sw k");
    db.execCmd(R"(sb sw k "w" lim 1)");

    std::thread http([&db] { db.httpServer().listen("127.0.0.1", 29586); });
    db.httpServer().wait_until_ready();
    httplib::Client client("127.0.0.1", 29586);
    auto res = client.Get("/");
    db.httpServer().stop();
    http.join();
    REQUIRE(res);
    REQUIRE(res->status == 200);

    auto stats = nlohmann::json::parse(res->body)["stats"];
    unsigned int exists = 0;
    unsigned int count = 0;
    unsigned int keys = 0;
    for (const auto& [shard, perf] : stats.items()) {
        exists += perf["exists"]["nbRequests"].get<unsigned int>();
        count += perf["count"]["nbRequests"].get<unsigned int>();
        keys += perf["keys"]["nbRequests"].get<unsigned int>();
    }
    REQUIRE(exists == 2);
    REQUIRE(count == stats.size());
    REQUIRE(keys == stats.size());
}

TEST_CASE("ZestDB stats server applies NetworkValidation", "[commands]") {
    TempDbDir tmp("zestdb_test_http_filter", "NetworkValidation: '^10\\.'\n", 29543);
    ZestDB db;
    std::thread http([&db] { db.httpServer().listen("127.0.0.1", 29544); });
    db.httpServer().wait_until_ready();
    httplib::Client client("127.0.0.1", 29544);
    auto res = client.Get("/");
    db.httpServer().stop();
    http.join();
    REQUIRE(res);
    REQUIRE(res->status == 403);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "execCmd setby keeps the TTL of the keys", "[commands][ttl]") {
    db->execCmd(R"(setex t:1 60 "a")");
    db->execCmd(R"(setex t:2 60 "a")");
    db->execCmd(R"(s t:3 "a")");

    REQUIRE(db->execCmd(R"(sb sw t: "b")").affectedRows == 3);
    REQUIRE(db->execCmd("g t:1").response == "b");
    REQUIRE(std::stoi(db->execCmd("ttl t:1").response) > 0);
    REQUIRE(db->execCmd("ttl t:3").response == "-1");

    // With a limit, setby goes through another path: the `lim` smallest keys, one by one
    REQUIRE(db->execCmd(R"(sb sw t: "c" lim 2)").affectedRows == 2);
    REQUIRE(db->execCmd("g t:2").response == "c");
    REQUIRE(std::stoi(db->execCmd("ttl t:1").response) > 0);
    REQUIRE(std::stoi(db->execCmd("ttl t:2").response) > 0);
    REQUIRE(db->execCmd("ttl t:3").response == "-1");
}

TEST_CASE("ZestDB exposes its statistics as Prometheus metrics", "[commands][metrics]") {
    TempDbDir tmp("zestdb_test_metrics", "", 29591);
    ZestDB db;
    for (int i = 0; i < 5; i++) {
        db.execCmd(std::format(R"(s k{} "value {}")", i, i));
    }
    db.execCmd("g k0");
    db.execCmd("g k0");
    db.execCmd("g missing");

    std::thread http([&db] { db.httpServer().listen("127.0.0.1", 29592); });
    db.httpServer().wait_until_ready();
    httplib::Client client("127.0.0.1", 29592);
    auto res = client.Get("/metrics");
    db.httpServer().stop();
    http.join();
    REQUIRE(res);
    REQUIRE(res->status == 200);
    REQUIRE(res->get_header_value("Content-Type").starts_with("text/plain; version=0.0.4"));

    // name -> op (or "" without an op label) -> sum over the shards
    std::map<std::string, std::map<std::string, double>> sums;
    std::set<std::string> typed;
    const std::regex sampleLine(R"(^([a-z_]+)(\{([^{}]*)\})? (\S+)$)");
    const std::regex opLabel(R"re(op="([a-z]+)")re");
    std::istringstream body(res->body);
    for (std::string line; std::getline(body, line);) {
        if (line.starts_with("# TYPE ")) {
            typed.insert(line.substr(7, line.find(' ', 7) - 7));
            continue;
        }
        if (line.starts_with("#")) {
            continue;
        }
        std::smatch m;
        INFO(line);
        REQUIRE(std::regex_match(line, m, sampleLine));
        std::smatch op;
        const std::string labels = m[3].str();
        const std::string opName = std::regex_search(labels, op, opLabel) ? op[1].str() : "";
        if (labels.find("le=") == std::string::npos) {
            sums[m[1].str()][opName] += std::stod(m[4].str());
        }
    }

    for (const char* name : { "zestdb_requests_total", "zestdb_cache_misses_total", "zestdb_request_latency_avg_seconds", "zestdb_cache_miss_ratio", "zestdb_request_duration_seconds", "zestdb_keys", "zestdb_live_bytes", "zestdb_stored_bytes",
                              "zestdb_index_bytes", "zestdb_cache_entries", "zestdb_cache_capacity", "zestdb_compactions_total", "zestdb_connections" }) {
        INFO(name);
        REQUIRE(typed.contains(name));
    }
    REQUIRE(sums["zestdb_requests_total"]["set"] == 5);
    REQUIRE(sums["zestdb_requests_total"]["get"] == 3);
    REQUIRE(sums["zestdb_request_duration_seconds_count"]["get"] == 3);
    REQUIRE(sums["zestdb_request_duration_seconds_sum"]["get"] > 0);
    REQUIRE(sums["zestdb_cache_misses_total"]["get"] >= 1);
    REQUIRE(sums["zestdb_keys"][""] == 5);
    REQUIRE(sums["zestdb_live_bytes"][""] > 0);
    REQUIRE(sums["zestdb_stored_bytes"][""] >= sums["zestdb_live_bytes"][""]);
    REQUIRE(sums["zestdb_cache_entries"][""] >= 1);
    REQUIRE(sums["zestdb_cache_capacity"][""] == static_cast<double>(db.getSettings().CacheSize) * 32);
    REQUIRE(sums["zestdb_connections"][""] == 0);
}

TEST_CASE("ZestDB resolves each user's limits against the top-level ones", "[commands][ratelimit]") {
    const std::string users = "users:\n"
                              "  - user: plain\n    password: p\n"
                              "  - user: fast\n    password: f\n    rateLimit: 1000\n"
                              "  - user: wide\n    password: w\n    bandwidthLimit: 2 MB\n";
    SECTION("without any limit, everyone is unlimited") {
        TempDbDir tmp("zestdb_test_limits_none", users, 29593);
        ZestDB db;
        REQUIRE(db.limiterOf("plain") == nullptr);
        REQUIRE(db.limiterOf("fast") != nullptr);
        REQUIRE(db.limiterOf("unknown") == nullptr);
    }
    SECTION("the top-level limits apply to the users that do not set their own") {
        TempDbDir tmp("zestdb_test_limits_global", "rateLimit: 10\nburst: 20\nbandwidthLimit: 1KB\n" + users, 29593);
        ZestDB db;
        REQUIRE(db.limiterOf("plain")->allowCommands(100) == 20);
        // A user's own rateLimit comes with a burst of the same value, not the top-level burst
        REQUIRE(db.limiterOf("fast")->allowCommands(5000) == 1000);
        REQUIRE(db.limiterOf("wide")->allowCommands(100) == 20);
        // One instant for both calls, so nothing refills in between
        const auto now = TokenBucket::Clock::now();
        REQUIRE(db.limiterOf("plain")->allowBytes(1024, now));
        REQUIRE_FALSE(db.limiterOf("plain")->allowBytes(1, now));
        REQUIRE(db.limiterOf("wide")->allowBytes(2 * 1024 * 1024, now));
        REQUIRE_FALSE(db.limiterOf("wide")->allowBytes(1, now));
    }
}

TEST_CASE("CacheMemory is read with its unit and written back by scfg", "[commands]") {
    TempDbDir tmp("zestdb_test_cache_memory", "CacheMemory: 64MB\n", 29599);
    {
        ZestDB db;
        REQUIRE(db.getSettings().CacheMemory == 64ULL * 1024 * 1024);
        REQUIRE(db.execCmd("scfg cachememory 5000000000", Role::Admin).code == ResultType::Code::Success);
    }
    ZestDB db;
    REQUIRE(db.getSettings().CacheMemory == 5'000'000'000);
}

TEST_CASE("New keys are refused once the index reaches IndexMemory", "[commands]") {
    TempDbDir tmp("zestdb_test_index_memory", "IndexMemory: 256KB\nfsyncOnWrite: false\n", 29601);
    const auto put = [](ZestDB& db, const std::string& key) { return db.execCmd("set " + key + " \"v\"").code; };
    std::vector<std::string> stored;
    std::string refused;
    {
        ZestDB db;
        for (int i = 0; i < 40000; i++) {
            const std::string key = "user:" + std::to_string(i);
            const ResultType::Code code = put(db, key);
            if (code == ResultType::Code::Success) {
                stored.push_back(key);
            } else {
                REQUIRE(code == ResultType::Code::IndexFull);
                refused = key;
            }
        }
        REQUIRE(stored.size() > 5000);
        REQUIRE(stored.size() < 25000);

        // Only what adds a key is refused
        REQUIRE(put(db, refused) == ResultType::Code::IndexFull);
        REQUIRE(db.execCmd("setnx " + refused + " \"v\"").code == ResultType::Code::IndexFull);
        REQUIRE(db.execCmd("incr " + refused).code == ResultType::Code::IndexFull);
        REQUIRE(db.execCmd("multi\nset " + stored[0] + " \"changed\"\nset " + refused + " \"v\"").code == ResultType::Code::IndexFull);
        REQUIRE(db.get(stored[0]).response == "v");
        REQUIRE(put(db, stored[1]) == ResultType::Code::Success);
        REQUIRE(db.execCmd("expire " + stored[1] + " 1000").code == ResultType::Code::Success);
        REQUIRE(db.execCmd("setby sw user:1 \"w\"").code == ResultType::Code::Success);
    }
    // Every key comes back, whatever the limit
    ZestDB db;
    REQUIRE(db.execCmd("count").affectedRows == static_cast<long long>(stored.size()));

    // The room of the deleted keys is usable at once
    for (size_t i = 0; i < stored.size(); i += 2) {
        db.execCmd("del " + stored[i]);
    }
    size_t added = 0;
    for (size_t i = 0; i < stored.size() / 3; i++) {
        added += put(db, "order:" + std::to_string(i)) == ResultType::Code::Success ? 1U : 0U;
    }
    REQUIRE(added == stored.size() / 3);

    REQUIRE(db.execCmd("scfg indexmemory 1", Role::Admin).code == ResultType::Code::Success);
    REQUIRE(db.execCmd("scfg indexmemory 0", Role::Admin).code == ResultType::Code::Success);
    REQUIRE(put(db, refused) == ResultType::Code::Success);
    REQUIRE(db.execCmd("reload", Role::Admin).code == ResultType::Code::Success); // reads the 0 written by scfg
    REQUIRE(db.getSettings().IndexMemory == 0);
}

TEST_CASE("The expired keys make room for new ones once the index reaches IndexMemory", "[commands]") {
    TempDbDir tmp("zestdb_test_index_expired", "IndexMemory: 256KB\nfsyncOnWrite: false\n", 29693);
    ZestDB db;
    REQUIRE(db.execCmd(R"(set kept "v")").code == ResultType::Code::Success);
    std::vector<std::string> refused;
    for (int i = 0; i < 25000; i++) {
        const std::string key = "session:" + std::to_string(i);
        if (db.execCmd("setex " + key + " 2 \"v\"").code == ResultType::Code::IndexFull) {
            refused.push_back(key);
        }
    }
    REQUIRE(refused.size() > 1000);
    std::this_thread::sleep_for(std::chrono::milliseconds(3500)); // CompactingInterval is one hour
    refused.resize(1000);
    for (const std::string& key : refused) {
        INFO(key);
        REQUIRE(db.execCmd("set " + key + " \"w\"").code == ResultType::Code::Success);
    }
    REQUIRE(db.execCmd("count").response == "1001");
    REQUIRE(db.execCmd("get kept").response == "v");
}

TEST_CASE("ZestDB refuses an invalid limit in config.yaml", "[commands][ratelimit]") {
    for (const char* bad : { "rateLimit: 0\n", "rateLimit: fast\n", "burst: 0.5\n", "bandwidthLimit: 10XB\n", "bandwidthLimit: MB\n", "bandwidthLimit: -5\n", "CacheMemory: 0\n", "CacheMemory: 10XB\n", "IndexMemory: -1\n" }) {
        INFO(bad);
        TempDbDir tmp("zestdb_test_limits_invalid", bad, 29595);
        REQUIRE_THROWS(ZestDB());
    }
}

TEST_CASE("ZestDB reload updates the limits without resetting the buckets", "[commands][ratelimit]") {
    const std::string base = "users:\n  - user: root\n    role: admin\n    password: r\n  - user: u\n    password: p\n    rateLimit: 1\n    burst: 10\n";
    TempDbDir tmp("zestdb_test_limits_reload", base, 29597);
    ZestDB db;
    auto limiter = db.limiterOf("u");
    REQUIRE(limiter->allowCommands(8) == 8);

    tmp.writeConfig(std::format("DbPath: {}\nMaxKeySize: 255\nDBPort: 29597\nWebPort: 29598\nArchiveStoragePath: {}\nAutoArchiveSaving: false\n{}", (tmp.dir / "db").string(), (tmp.dir / "archive").string(),
                                "users:\n  - user: root\n    role: admin\n    password: r\n  - user: u\n    password: p\n    rateLimit: 2\n    burst: 100\n"));
    REQUIRE(db.execCmd("r", Role::Admin).code == ResultType::Code::Success);
    REQUIRE(db.limiterOf("u") == limiter);
    REQUIRE(limiter->allowCommands(100) == 2); // a slow machine has 500 ms before the next one

    tmp.writeConfig(
        std::format("DbPath: {}\nMaxKeySize: 255\nDBPort: 29597\nWebPort: 29598\nArchiveStoragePath: {}\nAutoArchiveSaving: false\n{}", (tmp.dir / "db").string(), (tmp.dir / "archive").string(), base.substr(0, base.find("    rateLimit"))));
    REQUIRE(db.execCmd("r", Role::Admin).code == ResultType::Code::Success);
    REQUIRE(db.limiterOf("u") == nullptr);
}

TEST_CASE("ZestDB info reports the keys, the size on disk, the cache hit ratio and the last archive", "[commands][info]") {
    TempDbDir tmp("zestdb_test_info", "", 29623);
    ZestDB db;

    auto info = nlohmann::json::parse(db.execCmd("info", Role::Read).response);
    REQUIRE(info["keys"] == 0);
    REQUIRE(info["cacheHitRatio"].is_null());
    REQUIRE(info["lastArchive"].is_null());

    for (int i = 0; i < 10; i++) {
        db.execCmd(std::format(R"(s k{} "value {}")", i, i));
    }
    db.execCmd("g k0");
    db.execCmd("g k0");
    db.execCmd("exists k1");
    db.execCmd("getby sw k");
    db.execCmd("f", Role::Admin);
    REQUIRE(db.execCmd("save", Role::Admin).code == ResultType::Code::Success);

    auto res = db.execCmd("stats", Role::Read);
    REQUIRE(res.code == ResultType::Code::Success);
    info = nlohmann::json::parse(res.response);
    REQUIRE(info["keys"] == 10);
    REQUIRE(info["diskBytes"].get<uint64_t>() > 0);
    // exists and getby never use the cache: only the two gets count
    const double ratio = info["cacheHitRatio"].get<double>();
    REQUIRE((ratio == 0.0 || ratio == 0.5 || ratio == 1.0));
    REQUIRE(info["lastArchive"]["name"].get<std::string>().starts_with("zestdb_archive_"));
    REQUIRE(std::regex_match(info["lastArchive"]["date"].get<std::string>(), std::regex(R"(\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z)")));
}

TEST_CASE_METHOD(ZestDBCmdFixture, "getby reports a value that cannot be read, with the others", "[commands][getby]") {
    REQUIRE(db->execCmd(R"(set k:bad "damaged value")").code == ResultType::Code::Success);
    REQUIRE(db->execCmd(R"(set k:good "v")").code == ResultType::Code::Success);
    REQUIRE(db->execCmd("flush", Role::Admin).code == ResultType::Code::Success);
    bool damaged = false;
    for (const auto& entry : fs::recursive_directory_iterator(testDir / "db" / "shards")) {
        if (entry.path().extension() == ".seg") {
            std::fstream file(entry.path(), std::ios::in | std::ios::out | std::ios::binary);
            const std::string content(std::istreambuf_iterator<char>(file), {});
            if (const size_t pos = content.find("damaged value"); pos != std::string::npos) {
                file.clear();
                file.seekp(static_cast<std::streamoff>(pos));
                file.put('D');
                damaged = true;
            }
        }
    }
    REQUIRE(damaged);
    for (const char* cmd : { "getby sw k:", "getby sw k: lim 10" }) {
        INFO(cmd);
        const ResultType r = db->execCmd(cmd);
        REQUIRE(r.code == ResultType::Code::ReadFailed);
        REQUIRE(r.affectedRows == 1);
        REQUIRE(r.response == R"([{"k:good":"v"}])");
    }
    REQUIRE(db->execCmd("getby sw k:g").code == ResultType::Code::Success);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "save gives up once the server stops, and leaves no file", "[commands][archive]") {
    REQUIRE(db->execCmd(R"(set k "v")").code == ResultType::Code::Success);
    db->stop();
    REQUIRE(db->execCmd("save", Role::Admin).code == ResultType::Code::ArchiveFailed);
    REQUIRE(fs::is_empty(testDir / "archive"));
}

TEST_CASE_METHOD(ZestDBCmdFixture, "scfg refuses the values that the next start would refuse", "[commands][config]") {
    for (const char* cmd : { "scfg SegSize 9223372036854775808", "scfg MaxKeySize 0", "scfg MaxValueSize 0" }) {
        INFO(cmd);
        REQUIRE(db->execCmd(cmd, Role::Admin).code == ResultType::Code::InvalidConfigValue);
    }
}

TEST_CASE("The unknown settings are reported, and a size of 0 is refused", "[config]") {
    TempDbDir tmp("zestdb_test_typos", "MaxValuSize: 5\nusers:\n  - user: bob\n    password: b\n    rol: admin\nreplication:\n  historySise: 5\n", 29681);
    std::ostringstream captured;
    auto* old = std::cout.rdbuf(captured.rdbuf());
    {
        ZestDB db;
    }
    std::cout.rdbuf(old);
    const std::string log = captured.str();
    REQUIRE(log.find("config.yaml: unknown setting 'MaxValuSize'") != std::string::npos);
    REQUIRE(log.find("user bob: unknown setting 'rol'") != std::string::npos);
    REQUIRE(log.find("replication: unknown setting 'historySise'") != std::string::npos);
    size_t warnings = 0;
    for (size_t pos = log.find("unknown setting"); pos != std::string::npos; pos = log.find("unknown setting", pos + 1)) {
        warnings++;
    }
    REQUIRE(warnings == 3);

    for (const char* setting : { "MaxValueSize: 0", "ArchiveCreationDelay: 0" }) {
        tmp.writeConfig(std::format("DbPath: {}\nDBPort: 29681\nWebPort: 29682\n{}\n", (tmp.dir / "db").string(), setting));
        REQUIRE_THROWS(ZestDB());
    }
    tmp.writeConfig(std::format("DbPath: {}\nDBPort: 29681\nWebPort: 29682\nMaxKeySize: 0\n", (tmp.dir / "db").string()));
    REQUIRE_THROWS(ZestDB());
}

TEST_CASE("The files left by an interrupted archive or restore are deleted at startup, and no other", "[archive]") {
    TempDbDir tmp("zestdb_test_leftovers", "", 29683);
    {
        ZestDB db;
        REQUIRE(db.execCmd(R"(set k "v")").code == ResultType::Code::Success);
    }
    const std::vector<fs::path> leftovers = { "db/.restore/shards/0/WAL",
                                              "db/.restore-previous/0/WAL",
                                              "db/.snapshot/shards/0/INDEX",
                                              "archive/.snapshot/shards/0/WAL",
                                              "archive/.replication/snapshot_1.zip",
                                              "archive/zestdb_archive_2026.zip.aB3xYz.part",
                                              "archive/zestdb_archive_2026.zip.0123abcd" };
    const std::vector<fs::path> others = { "archive/zestdb_archive_2026.zip", "archive/zestdb_archive_2026.zip.bak", "archive/zestdb_archive_2026.zip.sha256", "archive/mine.zip.aB3xYz.part" };
    for (const auto& files : { leftovers, others }) {
        for (const fs::path& file : files) {
            fs::create_directories((tmp.dir / file).parent_path());
            std::ofstream(tmp.dir / file) << "x";
        }
    }
    ZestDB db;
    for (const fs::path& file : leftovers) {
        INFO(file.string());
        REQUIRE_FALSE(fs::exists(tmp.dir / *file.begin() / *std::next(file.begin())));
    }
    for (const fs::path& file : others) {
        INFO(file.string());
        REQUIRE(fs::exists(tmp.dir / file));
    }
    REQUIRE(db.execCmd("get k").response == "v");
}

TEST_CASE("Two servers cannot listen on the same port", "[server]") {
    TempDbDir first("zestdb_test_port_1", "", 29685);
    TempDbDir second("zestdb_test_port_2", "", 29687);
    second.writeConfig(std::format("DbPath: {}\nDBPort: 29687\nWebPort: 29686\nAutoArchiveSaving: false\n", (second.dir / "db").string()));
    TempDbDir third("zestdb_test_port_3", "", 29689);
    third.writeConfig(std::format("DbPath: {}\nDBPort: 29685\nWebPort: 29690\nAutoArchiveSaving: false\n", (third.dir / "db").string()));

    ZestDB a(first.dir);
    ZestDB b(second.dir);
    std::thread http([&a] { a.serveHttp(); });
    a.waitForHttp();
    auto shared = std::async(std::launch::async, [&b] { return b.serveHttp(); });
    const bool refused = shared.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    b.stop();
    a.stop();
    http.join();
    REQUIRE(refused);
    REQUIRE_FALSE(shared.get());

    TempDbDir again("zestdb_test_port_4", "", 29691);
    ZestDB d(again.dir);
    third.writeConfig(std::format("DbPath: {}\nDBPort: 29691\nWebPort: 29690\nAutoArchiveSaving: false\n", (third.dir / "db").string()));
    REQUIRE_THROWS(ZestDB(third.dir));
}

TEST_CASE("ZestDB manages users at runtime and saves them in config.yaml", "[commands][users]") {
    TempDbDir tmp("zestdb_test_users", "users:\n  - user: root\n    role: admin\n    password: r\n  - user: bob\n    password: b\n    rateLimit: 50\n", 29625);
    {
        ZestDB db;
        REQUIRE(db.execCmd(R"(user add carol "c4rol")", Role::Admin).code == ResultType::Code::Success);
        REQUIRE(db.execCmd(R"(user add dave "d" admin)", Role::Admin).code == ResultType::Code::Success);
        REQUIRE(db.execCmd(R"(user passwd bob "new pass")", Role::Admin).code == ResultType::Code::Success);
        REQUIRE(db.execCmd("user role carol read", Role::Admin).code == ResultType::Code::Success);
        REQUIRE(db.execCmd("user del dave", Role::Admin).code == ResultType::Code::Success);

        auto res = db.execCmd("user ls", Role::Admin);
        REQUIRE(res.code == ResultType::Code::Success);
        REQUIRE(res.affectedRows == 3);
        REQUIRE(nlohmann::json::parse(res.response) == nlohmann::json::parse(R"([{"role":"write","user":"bob"},{"role":"read","user":"carol"},{"role":"admin","user":"root"}])"));
    }

    const std::string saved = [&] {
        std::ifstream in(tmp.dir / "config.yaml");
        return std::string(std::istreambuf_iterator<char>(in), {});
    }();
    REQUIRE(saved.find("rateLimit") != std::string::npos);
    REQUIRE(saved.find("tokenHash: scrypt-") != std::string::npos);
    REQUIRE(saved.find(sha256(sha256("bobnew pass"))) == std::string::npos);
    REQUIRE(saved.find("new pass") == std::string::npos);
    REQUIRE(saved.find("password") == std::string::npos);
    REQUIRE(saved.find("dave") == std::string::npos);

    ZestDB db;
    REQUIRE(db.authenticate("bob", sha256("bobnew pass")) == Role::Write);
    REQUIRE_FALSE(db.authenticate("bob", sha256("bobb")));
    REQUIRE(db.authenticate("carol", sha256("carolc4rol")) == Role::Read);
    REQUIRE(db.authenticate("root", sha256("rootr")) == Role::Admin);
    REQUIRE_FALSE(db.authenticate("dave", sha256("daved")));
    REQUIRE(db.limiterOf("bob") != nullptr);
}

TEST_CASE("The fast password hashes of config.yaml are replaced at startup", "[commands][users]") {
    const std::string token = sha256("alicesecret");
    const std::string fast = sha256(token);
    TempDbDir tmp("zestdb_test_slow_hash", "# who may connect\nusers:\n  - user: alice # the admin\n    role: admin\n    tokenHash: " + fast + "\n", testPort());
    const auto read = [&] {
        std::ifstream in(tmp.dir / "config.yaml");
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    const std::string before = read();
    {
        ZestDB db;
        REQUIRE(db.authenticate("alice", token) == Role::Admin);
    }
    const std::string saved = read();
    const size_t at = before.find(fast);
    const std::string slow = saved.substr(at, saved.size() - before.size() + fast.size());
    REQUIRE(slow == slowHash(fast, slow));
    REQUIRE(saved == before.substr(0, at) + slow + before.substr(at + fast.size())); // the comments too

    ZestDB db;
    REQUIRE(read() == saved);
    REQUIRE_FALSE(db.authenticate("alice", sha256("alicewrong")));
    REQUIRE(db.authenticate("alice", token) == Role::Admin);
    REQUIRE_FALSE(db.authenticate("alice", sha256("alicewrong")));
    REQUIRE(db.execCmd("reload").code == ResultType::Code::Success);
    REQUIRE(db.rightsOf("alice", fast)); // the open sessions go on
}

TEST_CASE("ZestDB refuses invalid user commands", "[commands][users]") {
    TempDbDir tmp("zestdb_test_users_errors", "users:\n  - user: root\n    role: admin\n    password: r\n  - user: bob\n    password: b\n", 29603);
    ZestDB db;
    const std::pair<const char*, ResultType::Code> cases[] = {
        { R"(user add a.b "x")", ResultType::Code::InvalidUserName },
        { R"(user add "quoted" "x")", ResultType::Code::InvalidUserName },
        { R"(user add bob "x")", ResultType::Code::UserExists },
        { R"(user add eve "x" superuser)", ResultType::Code::InvalidRole },
        { R"(user add eve "")", ResultType::Code::EmptyValue },
        { "user add eve nopassword", ResultType::Code::InvalidValueFormat },
        { "user add eve", ResultType::Code::MissingArguments },
        { R"(user passwd nobody "x")", ResultType::Code::UserNotFound },
        { "user role nobody read", ResultType::Code::UserNotFound },
        { "user role bob boss", ResultType::Code::InvalidRole },
        { "user del nobody", ResultType::Code::UserNotFound },
        { "user del root", ResultType::Code::LastAdmin },
        { "user role root write", ResultType::Code::LastAdmin },
        { "user rename bob", ResultType::Code::UnknownCommand },
        { "user", ResultType::Code::MissingArguments },
    };
    for (const auto& [cmd, code] : cases) {
        INFO(cmd);
        REQUIRE(db.execCmd(cmd, Role::Admin).code == code);
    }
    REQUIRE(db.execCmd(R"(user add eve "x")", Role::Write).code == ResultType::Code::PermissionDenied);
    REQUIRE(db.execCmd("user ls", Role::Read).code == ResultType::Code::PermissionDenied);

    // With a second admin, the first one can go
    REQUIRE(db.execCmd(R"(user add root2 "x" admin)", Role::Admin).code == ResultType::Code::Success);
    REQUIRE(db.execCmd("user del root", Role::Admin).code == ResultType::Code::Success);
}

TEST_CASE("ZestDB keeps user commands and passwords out of the WAL", "[commands][users]") {
    TempDbDir tmp("zestdb_test_users_wal", "users:\n  - user: root\n    role: admin\n    password: r\n", 29605);
    ZestDB db;
    REQUIRE(db.execCmd(R"(user add carol "s3cret-pass")", Role::Admin).code == ResultType::Code::Success);
    REQUIRE(db.execCmd(R"(s k "v")").code == ResultType::Code::Success);
    std::string wal;
    for (const auto& entry : fs::recursive_directory_iterator(tmp.dir / "db")) {
        if (entry.path().filename() == "WAL") {
            std::ifstream in(entry.path(), std::ios::binary);
            wal += std::string(std::istreambuf_iterator<char>(in), {});
        }
    }
    REQUIRE(wal.find(R"(s k "v")") != std::string::npos);
    REQUIRE(wal.find("s3cret-pass") == std::string::npos);
    REQUIRE(wal.find("user") == std::string::npos);
}

TEST_CASE("ZestDB numbers the WAL records of a key in the order its writes were applied", "[commands][wal]") {
    TempDbDir tmp("zestdb_test_wal_order", "fsyncOnWrite: false\n", 29607);
    std::string lastValue;
    {
        ZestDB db;
        std::vector<std::jthread> writers;
        for (int t = 0; t < 8; t++) {
            writers.emplace_back([&db, t] {
                for (int i = 0; i < 2000; i++) {
                    db.execCmd(std::format(R"(s k "{}-{}")", t, i), Role::Write, false);
                    db.execCmd("incr n", Role::Write, false);
                }
            });
        }
        writers.clear();
        lastValue = db.execCmd("g k").response;
        REQUIRE(db.execCmd("g n").response == "16000");
        REQUIRE(db.syncWAL());

        // The last record of each key, by sequence number, must hold its current value
        std::vector<WalEntry> records;
        Settings s;
        for (const auto& entry : fs::recursive_directory_iterator(tmp.dir / "db")) {
            if (entry.path().filename() == "WAL") {
                auto cmds = WAL(s, entry.path()).getCmds();
                records.insert(records.end(), cmds.begin(), cmds.end());
            }
        }
        std::ranges::sort(records, {}, &WalEntry::seq);
        std::string lastK, lastN;
        for (const WalEntry& r : records) {
            if (r.cmd.starts_with("s k ")) {
                lastK = r.cmd;
            } else if (r.cmd.starts_with("s n ")) {
                lastN = r.cmd;
            }
        }
        REQUIRE(lastK == std::format(R"(s k "{}")", lastValue));
        REQUIRE(lastN == R"(s n "16000")");
    }
}

TEST_CASE("ZestDB reads the replication block of config.yaml", "[commands][replication]") {
    SECTION("an instance is a primary by default") {
        TempDbDir tmp("zestdb_test_repl_default", "", 29609);
        ZestDB db;
        const ReplicationSettings& r = db.getSettings().replication;
        REQUIRE_FALSE(r.replica);
        REQUIRE(r.historySize == 100000);
        REQUIRE(std::regex_match("10.0.0.7", db.getSettings().AllowedReplicas));
    }
    SECTION("a primary limits the replica addresses and its history") {
        TempDbDir tmp("zestdb_test_repl_primary", "replication:\n  allowedReplicas: '10\\.0\\.0\\..*'\n  historySize: 500\n", 29609);
        ZestDB db;
        REQUIRE(db.getSettings().replication.historySize == 500);
        REQUIRE(std::regex_match("10.0.0.7", db.getSettings().AllowedReplicas));
        REQUIRE_FALSE(std::regex_match("192.168.1.2", db.getSettings().AllowedReplicas));
    }
    SECTION("a replica names its primary and how to log in") {
        TempDbDir tmp("zestdb_test_repl_replica", "replication:\n  role: replica\n  primary: \"[::1]:7321\"\n  user: repl\n  password: \"s3cret\"\n", 29609);
        ZestDB db;
        const ReplicationSettings& r = db.getSettings().replication;
        REQUIRE(r.replica);
        REQUIRE(r.primaryHost == "::1");
        REQUIRE(r.primaryPort == 7321);
        REQUIRE(r.user == "repl");
        REQUIRE(r.password == "s3cret");
    }
}

TEST_CASE("ZestDB refuses an invalid replication block", "[commands][replication]") {
    for (const char* bad : {
             "replication:\n  role: master\n",
             "replication:\n  historySize: 0\n",
             "replication:\n  allowedReplicas: \"(\"\n",
             "replication:\n  role: replica\n  user: repl\n  password: p\n",
             "replication:\n  role: replica\n  primary: \"host\"\n  user: repl\n  password: p\n",
             "replication:\n  role: replica\n  primary: \"host:99999\"\n  user: repl\n  password: p\n",
             "replication:\n  role: replica\n  primary: \"host:7321\"\n  password: p\n",
             "replication:\n  role: replica\n  primary: \"host:7321\"\n  user: repl\n",
         }) {
        INFO(bad);
        TempDbDir tmp("zestdb_test_repl_invalid", bad, 29611);
        REQUIRE_THROWS(ZestDB());
    }
}

TEST_CASE("ZestDB cannot change the replication block on reload", "[commands][replication]") {
    TempDbDir tmp("zestdb_test_repl_reload", "", 29613);
    ZestDB db;
    tmp.writeConfig(std::format("DbPath: {}\nMaxKeySize: 255\nDBPort: 29613\nWebPort: 29614\nArchiveStoragePath: {}\nAutoArchiveSaving: false\nreplication:\n  historySize: 10\n", (tmp.dir / "db").string(), (tmp.dir / "archive").string()));
    REQUIRE(db.execCmd("r", Role::Admin).code == ResultType::Code::ConfigNotReloadable);
    REQUIRE(db.getSettings().replication.historySize == 100000);
}

TEST_CASE("The replica role runs no ordinary command", "[commands][replication]") {
    TempDbDir tmp("zestdb_test_repl_role", "users:\n  - user: root\n    role: admin\n    password: r\n  - user: repl\n    role: replica\n    password: p\n", 29615);
    ZestDB db;
    REQUIRE(db.authenticate("repl", sha256("replp")) == Role::Replica);
    for (const char* cmd : { "g k", R"(s k "v")", "info", "user ls", "help" }) {
        INFO(cmd);
        REQUIRE(db.execCmd(cmd, Role::Replica).code == ResultType::Code::PermissionDenied);
    }
    REQUIRE(db.execCmd(R"(user add repl2 "x" replica)", Role::Admin).code == ResultType::Code::Success);
    REQUIRE(db.execCmd("user ls", Role::Admin).response.find(R"({"role":"replica","user":"repl2"})") != std::string::npos);
}

TEST_CASE("ZestDB keeps its writes for the replicas once the replication log is started", "[commands][replication]") {
    TempDbDir tmp("zestdb_test_repl_log", "", 29617);
    ZestDB db;
    REQUIRE(db.execCmd(R"(s before "x")").code == ResultType::Code::Success);
    REQUIRE_FALSE(db.getReplicationLog().active());

    db.startReplicationLog();
    const uint64_t from = db.getReplicationLog().nextSeq();
    REQUIRE(db.execCmd(R"(s u:1 "a")").code == ResultType::Code::Success);
    REQUIRE(db.execCmd(R"(s u:2 "b")").code == ResultType::Code::Success);
    REQUIRE(db.execCmd("incr n 5").code == ResultType::Code::Success);
    REQUIRE(db.execCmd(R"(sb sw u: "z")").code == ResultType::Code::Success);
    REQUIRE(db.execCmd("db sw u:").code == ResultType::Code::Success);
    REQUIRE(db.execCmd("expire n 60").code == ResultType::Code::Success);

    std::vector<ReplicationEvent> events;
    REQUIRE(db.getReplicationLog().since(from, events, 1000));
    std::vector<std::string> cmds;
    for (const auto& e : events) {
        cmds.push_back(e.cmd);
    }
    // setby / delby arrive as the keys they touched, in any order between the two keys
    REQUIRE(cmds.size() == 8);
    REQUIRE(cmds[0] == R"(s u:1 "a")");
    REQUIRE(cmds[1] == R"(s u:2 "b")");
    REQUIRE(cmds[2] == R"(s n "5")");
    REQUIRE(std::set<std::string>{ cmds[3], cmds[4] } == std::set<std::string>{ R"(s u:1 "z")", R"(s u:2 "z")" });
    REQUIRE(std::set<std::string>{ cmds[5], cmds[6] } == std::set<std::string>{ "d u:1", "d u:2" });
    REQUIRE(cmds[7].starts_with("expireat n "));
    REQUIRE(std::ranges::is_sorted(events, {}, &ReplicationEvent::seq));

    // The WAL replays the per-key records just as well
    REQUIRE(db.execCmd("g u:1").code == ResultType::Code::KeyNotFound);
}

TEST_CASE("The eq mode matches one exact key", "[commands]") {
    TempDbDir tmp("zestdb_test_eq", "", 29627);
    ZestDB db;
    for (const char* cmd : { R"(s user:1 "a")", R"(s user:12 "b")", R"(s xuser:1 "c")" }) {
        REQUIRE(db.execCmd(cmd).code == ResultType::Code::Success);
    }
    REQUIRE(db.execCmd("count eq user:1").response == "1");
    REQUIRE(db.execCmd("count eq user").response == "0");
    REQUIRE(db.execCmd("delby eq user:1").affectedRows == 1);
    REQUIRE(db.execCmd("count").response == "2");
}

TEST_CASE("ZestDB turns the replication log into the events an observer asked for", "[commands][observe]") {
    TempDbDir tmp("zestdb_test_observe", "", 29629);
    ZestDB db;
    auto observer = [&db](const std::string& cmd) {
        Observer o;
        REQUIRE(db.parseObserve(cmd, Role::Read, o).code == ResultType::Code::Success);
        return o;
    };
    auto observed = [](const Observer& o, const ReplicationEvent& e) {
        std::string lines;
        for (const KeyEvent& event : ZestDB::keyEvents(e)) {
            lines += o.wants(event) ? event.toJson() : "";
        }
        return lines;
    };
    const Observer all = observer("OBSERVE sw k");
    REQUIRE(observed(all, { 7, R"(s k "say \"hi\" \\ bye")" }) == R"({"event":"set","key":"k","seq":7,"value":"say \"hi\" \\ bye"})"
                                                                  "\n");
    REQUIRE(observed(all, { 8, R"(setexat k 1800000000000 "v")" }) == R"({"event":"set","key":"k","seq":8,"value":"v"})"
                                                                      "\n");
    REQUIRE(observed(all, { 9, "d k" }) == R"({"event":"del","key":"k","seq":9})"
                                           "\n");
    REQUIRE(observed(all, { 10, "expireat k 1800000000000" }).empty());
    REQUIRE(observed(all, { 11, "persist k" }).empty());
    REQUIRE(observed(all, { 11, "multi\ns k \"a\ns k2 b\"\nd other\nd k3" }) == R"({"event":"set","key":"k","seq":11,"value":"a\ns k2 b"})"
                                                                                "\n"
                                                                                R"({"event":"del","key":"k3","seq":11})"
                                                                                "\n");
    REQUIRE(observed(all, { 12, R"(s other "k")" }).empty());
    REQUIRE(observed(all, { 13, "s k \"\xff\"" }) == R"({"event":"set","key":"k","seq":13,"value":{"base64":"/w=="}})"
                                                     "\n");

    REQUIRE(observed(observer("observe eq k on set"), { 1, "d k" }).empty());
    REQUIRE(observed(observer("observe eq k ON DEL"), { 1, R"(s k "v")" }).empty());
    REQUIRE_FALSE(observed(observer("observe re k\\d+ on del"), { 1, "d k12" }).empty());

    REQUIRE(observed(all, { 14, "expired k" }).empty()); // only for those that ask for it
    const Observer some = observer("observe sw k on expire SET");
    REQUIRE(observed(some, { 14, "expired k" }) == R"({"event":"expire","key":"k","seq":14})"
                                                   "\n");
    REQUIRE_FALSE(observed(some, { 15, R"(s k "v")" }).empty());
    REQUIRE(observed(some, { 16, "d k" }).empty());
    const Observer resumed = observer("observe sw k on del from abc 16");
    REQUIRE(resumed.historyId == "abc");
    REQUIRE(observed(resumed, { 15, "d k" }).empty());
    REQUIRE_FALSE(observed(resumed, { 16, "d k" }).empty());
    REQUIRE(observer("observe sw k from abc 3").from == 3);

    Observer o;
    REQUIRE(db.parseObserve("observe sw", Role::Read, o).code == ResultType::Code::MissingArguments);
    REQUIRE(db.parseObserve("observe xx k", Role::Read, o).code == ResultType::Code::InvalidRegex);
    REQUIRE(db.parseObserve("observe re (", Role::Read, o).code == ResultType::Code::InvalidRegex);
    for (const char* cmd :
         { "observe sw k on", "observe sw k on get", "observe sw k set", "observe sw k on set get", "observe sw k on from abc 1", "observe sw k from abc", "observe sw k from abc x", "observe sw k from abc -1", "observe sw k from abc 1 on set" }) {
        REQUIRE(db.parseObserve(cmd, Role::Read, o).code == ResultType::Code::InvalidMode);
    }
    REQUIRE(db.parseObserve("observe sw k", Role::Replica, o).code == ResultType::Code::PermissionDenied);
    REQUIRE(db.execCmd("observe sw k").code == ResultType::Code::UnknownCommand); // console, scripts
}

TEST_CASE("ZestDB logs the expiry of a key once, before the write that follows it", "[commands][observe]") {
    TempDbDir tmp("zestdb_test_expiry", "fsyncOnWrite: false\n", 29657);
    ZestDB db;
    const auto in = [](int ms) { return std::to_string(static_cast<int64_t>(nowMs()) + ms); };
    // What happens to each key, as `set`, `del` and `expire`
    const auto history = [&db](uint64_t from) {
        std::vector<ReplicationEvent> events;
        REQUIRE(db.getReplicationLog().since(from, events, 100000));
        std::map<std::string, std::string> keys;
        uint64_t last = 0;
        for (const ReplicationEvent& e : events) {
            REQUIRE(e.seq > last);
            last = e.seq;
            for (const KeyEvent& event : ZestDB::keyEvents(e)) {
                std::string& all = keys[std::string(event.key)];
                all += all.empty() ? "" : " ";
                all += event.type == KeyEvent::Type::Set ? "set" : event.type == KeyEvent::Type::Del ? "del" : "expire";
            }
        }
        return keys;
    };
    const auto run = [&db](const std::string& cmd) {
        INFO(cmd);
        REQUIRE(db.execCmd(cmd).code == ResultType::Code::Success);
    };

    run("setexat old " + in(1500) + " \"v\""); // before anyone asks for the expiries
    run("setexat gone " + in(-1000) + " \"v\"");
    run("s plain \"v\"");
    const uint64_t from = db.startExpiryEvents();
    REQUIRE(db.startExpiryEvents() == from);

    const std::string soon = in(1500);
    for (const char* key : { "expires", "extended", "kept", "deleted", "counted", "reused", "taken", "added", "swapped" }) {
        run(std::format("setexat {} {} \"1\"", key, soon));
    }
    run("expire extended 1000");
    run("persist kept");
    run("d deleted");
    run("incr counted 1");
    run("expireat plain " + soon);
    while (nowMs() <= std::stoull(soon)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    // Before or after the timer sees them: the events are the same
    run("s reused \"2\"");
    run("setnx taken \"2\"");
    run("incr added 1");
    run("multi\nset swapped \"2\"\nset swapped \"3\"");
    for (int i = 0; i < 100 && history(from).size() < 11; i++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(300)); // nothing must come twice
    REQUIRE(history(from) == std::map<std::string, std::string>{
                                 { "old", "expire" },
                                 { "plain", "expire" },
                                 { "expires", "set expire" },
                                 { "extended", "set" },
                                 { "kept", "set" },
                                 { "deleted", "set del" },
                                 { "counted", "set set expire" },
                                 { "reused", "set expire set" },
                                 { "taken", "set expire set" },
                                 { "added", "set expire set" },
                                 { "swapped", "set expire set set" },
                             });
}

TEST_CASE("ZestDB misses no expiry while the keys change", "[commands][observe]") {
    TempDbDir tmp("zestdb_test_expiry_load", "fsyncOnWrite: false\n", 29667);
    ZestDB db;
    constexpr int THREADS = 4;
    constexpr int KEYS = 1500;
    const auto write = [&db](int t, int i) { db.execCmd(std::format("setexat k{}-{} {} \"v\"", t, i, nowMs() + 20 + static_cast<uint64_t>(i % 50)), Role::Write, false); };
    std::vector<std::jthread> writers;
    for (int t = 0; t < THREADS; t++) {
        writers.emplace_back([&write, t] {
            for (int i = 0; i < KEYS; i++) {
                write(t, i % 500); // each key is written again, sometimes after its expiry
            }
        });
    }
    const uint64_t from = db.startExpiryEvents(); // in the middle of the writes
    writers.clear();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    std::vector<ReplicationEvent> events;
    REQUIRE(db.getReplicationLog().since(from, events, 100000));
    std::map<std::string, KeyEvent::Type> last;
    for (const ReplicationEvent& e : events) {
        for (const KeyEvent& event : ZestDB::keyEvents(e)) {
            const auto it = last.find(std::string(event.key));
            const bool twice = it != last.end() && it->second == KeyEvent::Type::Expire && event.type == KeyEvent::Type::Expire;
            REQUIRE_FALSE(twice);
            last[std::string(event.key)] = event.type;
        }
    }
    REQUIRE_FALSE(last.empty());
    for (const auto& [key, type] : last) {
        INFO(key);
        REQUIRE(type == KeyEvent::Type::Expire);
    }
}

TEST_CASE("ZestDB keeps the replication log in sequence order under concurrent writes", "[commands][replication]") {
    TempDbDir tmp("zestdb_test_repl_log_order", "fsyncOnWrite: false\n", 29619);
    ZestDB db;
    db.startReplicationLog();
    const uint64_t from = db.getReplicationLog().nextSeq();
    std::vector<std::jthread> writers;
    for (int t = 0; t < 8; t++) {
        writers.emplace_back([&db, t] {
            for (int i = 0; i < 500; i++) {
                db.execCmd(std::format(R"(s k{}-{} "v")", t, i), Role::Write, false);
            }
        });
    }
    writers.clear();
    std::vector<ReplicationEvent> events;
    REQUIRE(db.getReplicationLog().since(from, events, 100000));
    REQUIRE(events.size() == 4000);
    REQUIRE(std::ranges::is_sorted(events, {}, &ReplicationEvent::seq));
}

TEST_CASE("ZestDB refuses a replica outside allowedReplicas, and replication from a replica", "[commands][replication]") {
    SECTION("allowedReplicas") {
        TempDbDir tmp("zestdb_test_repl_allowed", "replication:\n  allowedReplicas: '10\\.0\\..*'\n", 29621);
        ZestDB db;
        REQUIRE(db.replicationHandshake("127.0.0.1", "-", 0).code == ResultType::Code::ReplicaNotAllowed);
        REQUIRE_FALSE(db.getReplicationLog().active());
        REQUIRE(db.replicationHandshake("10.0.3.4", "-", 0).code == ResultType::Code::Success);
    }
    SECTION("a replica serves no replica") {
        TempDbDir tmp("zestdb_test_repl_notprimary", "replication:\n  role: replica\n  primary: \"192.0.2.1:7321\"\n  user: repl\n  password: p\n", 29621);
        const auto start = std::chrono::steady_clock::now();
        {
            ZestDB db;
            REQUIRE(db.replicationHandshake("127.0.0.1", "-", 0).code == ResultType::Code::NotPrimary);
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        REQUIRE(std::chrono::steady_clock::now() - start < std::chrono::seconds(4)); // the connection in progress does not hold the stop
    }
}

/// The WAL files of `db`, with what they hold, as a crash would leave them.
static std::vector<std::pair<fs::path, std::string>> readWals(const fs::path& db) {
    std::vector<std::pair<fs::path, std::string>> wals;
    for (const auto& entry : fs::recursive_directory_iterator(db)) {
        if (entry.path().filename() == "WAL") {
            std::ifstream in(entry.path(), std::ios::binary);
            wals.emplace_back(entry.path(), std::string(std::istreambuf_iterator<char>(in), {}));
        }
    }
    return wals;
}

static void writeWals(const std::vector<std::pair<fs::path, std::string>>& wals) {
    for (const auto& [path, bytes] : wals) {
        std::ofstream(path, std::ios::binary | std::ios::trunc) << bytes;
    }
}

TEST_CASE("setby and delby with a lim change no other key when they are replayed", "[commands][wal]") {
    TempDbDir tmp("zestdb_test_lim_replay", "", testPort());
    std::vector<std::pair<fs::path, std::string>> wals;
    {
        ZestDB db;
        for (int i = 0; i < 10; i++) {
            db.execCmd(std::format("s k{} \"old\"", i));
        }
        db.execCmd("f");
        REQUIRE(db.execCmd("delby sw k lim 3").affectedRows == 3);
        REQUIRE(db.execCmd("setby sw k \"new\"LIM 2").affectedRows == 2); // k3 and k4
        REQUIRE(db.execCmd("d k3").code == ResultType::Code::Success);
        wals = readWals(tmp.dir / "db");
    }
    writeWals(wals); // a crash after the index reached the disk, before the WAL was deleted
    ZestDB db;
    REQUIRE(db.execCmd("keys").response == R"(["k4","k5","k6","k7","k8","k9"])");
    REQUIRE(db.execCmd("g k4").response == "new");
    REQUIRE(db.execCmd("g k5").response == "old");
}

TEST_CASE("The server refuses to start rather than lose the writes it cannot replay", "[commands][wal]") {
    TempDbDir tmp("zestdb_test_replay_full", "", testPort());
    const std::string config = std::format("DbPath: {}\nMaxKeySize: 255\nDBPort: {}\nWebPort: {}\nArchiveStoragePath: {}\nAutoArchiveSaving: false\n", (tmp.dir / "db").string(), testPort(), testPort() + 1, (tmp.dir / "archive").string());
    const auto [set, replayed] = GENERATE(table<std::string, std::string>({ { "s k{} \"{}\"", "" }, { "s k{} \"a\"", "setby sw k \"{}\"" } }));
    const std::string value(2000, 'v');
    std::vector<std::pair<fs::path, std::string>> wals;
    {
        ZestDB db;
        for (int i = 0; i < 20; i++) {
            REQUIRE(db.execCmd(std::vformat(set, std::make_format_args(i, value))).code == ResultType::Code::Success);
        }
        if (!replayed.empty()) {
            REQUIRE(db.execCmd(std::vformat(replayed, std::make_format_args(value))).affectedRows == 20);
        }
        wals = readWals(tmp.dir / "db");
    }
    fs::remove_all(tmp.dir / "db" / "shards");
    for (const auto& [path, bytes] : wals) {
        fs::create_directories(path.parent_path());
    }
    writeWals(wals);

    // Segments too small for the values: every write fails, as on a full disk
    tmp.writeConfig(config + "SegSize: 1000\nMaxValueSize: 100\n");
    REQUIRE_THROWS_WITH(ZestDB(), Catch::Matchers::ContainsSubstring("cannot be replayed"));
    REQUIRE_THROWS_WITH(ZestDB(), Catch::Matchers::ContainsSubstring("cannot be replayed"));

    tmp.writeConfig(config);
    ZestDB db;
    for (int i = 0; i < 20; i++) {
        REQUIRE(db.execCmd(std::format("g k{}", i)).response == value);
    }
}

TEST_CASE("delby refuses a limit it cannot read", "[commands]") {
    TempDbDir tmp("zestdb_test_delby_limit", "", testPort());
    ZestDB db;
    REQUIRE(db.execCmd("multi\nset k1 \"v\"\nset k2 \"v\"").code == ResultType::Code::Success);
    for (const char* cmd : { "delby sw k limit 1", "delby sw k lim", "delby sw k lim x", "delby sw k 1", "delby sw k lim 1 2" }) {
        INFO(cmd);
        REQUIRE(db.execCmd(cmd).code == ResultType::Code::InvalidLimit);
    }
    REQUIRE(db.execCmd("count").response == "2");
    REQUIRE(db.execCmd("delby sw k LIM 1").affectedRows == 1);
    REQUIRE(db.execCmd("delby sw k").affectedRows == 1);
}

TEST_CASE("A crash in the middle of a restore keeps the previous data", "[commands][restore]") {
    TempDbDir tmp("zestdb_test_restore_crash", "", testPort());
    {
        ZestDB db;
        REQUIRE(db.execCmd("s a \"1\"").code == ResultType::Code::Success);
    }
    fs::rename(tmp.dir / "db" / "shards", tmp.dir / "db" / ".restore-previous");
    ZestDB db;
    REQUIRE(db.get("a").response == "1");
}

TEST_CASE("ZestDB does not start without one of its files, and loses nothing", "[commands]") {
    TempDbDir tmp("zestdb_test_unusable_file", "fsyncOnWrite: false\n", testPort());
    const fs::path shard = tmp.dir / "db" / "shards" / "0";
    {
        ZestDB db;
        for (int i = 0; i < 100; i++) {
            REQUIRE(db.set(std::format("k{}", i), "v").code == ResultType::Code::Success);
        }
    }
    Settings s;
    s.fsyncOnWrite = false;
    REQUIRE(WAL(s, shard / "WAL").append(R"(s replayed "v")"));

    for (const char* name : { "INDEX", "seg/1.seg", "WAL" }) {
        INFO(name);
        fs::rename(shard / name, tmp.dir / "aside");
        fs::create_directory(shard / name); // nobody can open a folder as a file, not even root
        REQUIRE_THROWS_WITH(ZestDB(), Catch::Matchers::ContainsSubstring(fs::path(name).filename().string()));
        fs::remove(shard / name);
        fs::rename(tmp.dir / "aside", shard / name);
    }
    fs::rename(shard / "INDEX", tmp.dir / "aside");
    REQUIRE_THROWS_WITH(ZestDB(), Catch::Matchers::ContainsSubstring("INDEX is missing"));
    fs::rename(tmp.dir / "aside", shard / "INDEX");
    ZestDB db;
    REQUIRE(db.execCmd("count").response == "101");
}

TEST_CASE("ZestDB does not start on an incomplete copy of its folder, and loses nothing", "[commands]") {
    TempDbDir tmp("zestdb_test_incomplete_copy", "fsyncOnWrite: false\n", testPort());
    const fs::path shards = tmp.dir / "db" / "shards";
    const fs::path whole = tmp.dir / "whole";
    {
        ZestDB db;
        for (int i = 0; i < 100; i++) {
            REQUIRE(db.set(std::format("k{}", i), "v").code == ResultType::Code::Success);
        }
        REQUIRE_FALSE(fs::exists(shards / "CLEAN")); // after a crash, a value may be missing
    }
    fs::copy(shards / "1", whole, fs::copy_options::recursive);
    const auto refuses = [&](const std::string& name) {
        INFO(name);
        for (int i = 0; i < 2; i++) { // the first start changes nothing for the second one
            REQUIRE_THROWS_WITH(ZestDB(), Catch::Matchers::ContainsSubstring(fs::path(name).filename().string() + " is missing"));
        }
        fs::copy(whole, shards / "1", fs::copy_options::recursive | fs::copy_options::overwrite_existing);
    };
    for (const char* name : { "INDEX", "seg/1.seg" }) {
        const fs::path file = shards / "1" / name;
        fs::resize_file(file, fs::file_size(file) - 1);
        refuses(name);
        fs::resize_file(file, 0);
        refuses(name);
        fs::remove(file);
        refuses(name);
    }
    fs::remove_all(shards / "1");
    refuses("INDEX");
    {
        ZestDB db;
        REQUIRE(db.execCmd("count").response == "100");
    }

    // Without `CLEAN`, or with records that a crash of an older version left, a value may be missing
    fs::remove(shards / "1" / "seg" / "1.seg");
    fs::remove(shards / "CLEAN");
    REQUIRE(std::stoi(ZestDB().execCmd("count").response) < 100);
    fs::remove(shards / "2" / "seg" / "1.seg");
    Settings s;
    s.fsyncOnWrite = false;
    REQUIRE(WAL(s, shards / "0" / "WAL").append(R"(s replayed "v")"));
    REQUIRE(ZestDB().execCmd("exists replayed").response == "true");
}

TEST_CASE("Only one ZestDB can use a folder", "[commands]") {
    TempDbDir tmp("zestdb_test_lock", "", testPort());
    {
        ZestDB db;
        REQUIRE(db.set("k", "v").code == ResultType::Code::Success);
        REQUIRE_THROWS_WITH(ZestDB(), Catch::Matchers::ContainsSubstring("another ZestDB"));
    }
    ZestDB db;
    REQUIRE(db.get("k").response == "v");
}

TEST_CASE("Writing config.yaml keeps its permissions and reports a failure", "[commands][config]") {
    TempDbDir tmp("zestdb_test_config_write", "users:\n  - user: root\n    role: admin\n    password: r\n", testPort());
    const fs::path config = tmp.dir / "config.yaml";
    fs::permissions(config, fs::perms::owner_read | fs::perms::owner_write);
    const fs::perms before = fs::status(config).permissions(); // Windows only knows read-only
    ZestDB db;
    REQUIRE(db.execCmd("user add bob \"b\"").code == ResultType::Code::Success);
    REQUIRE(fs::status(config).permissions() == before);
    REQUIRE(db.execCmd("scfg CacheSize 77").code == ResultType::Code::Success);
    REQUIRE(fs::status(config).permissions() == before);
    std::ifstream in(config);
    const std::string text(std::istreambuf_iterator<char>(in), {});
    in.close();
    REQUIRE(text.find("CacheSize: 77") != std::string::npos);
    REQUIRE(text.find("bob") != std::string::npos);

    // Nothing to read back: writing the settings alone would lose the users
    fs::remove(config);
    REQUIRE(db.execCmd("scfg CacheSize 78").code == ResultType::Code::WriteFailed);
    REQUIRE_FALSE(fs::exists(config));
}

TEST_CASE("A regex too slow for the keys is stopped", "[commands]") {
    TempDbDir tmp("zestdb_test_slow_regex", "fsyncOnWrite: false\n", testPort());
    ZestDB db;
    REQUIRE(db.execCmd("count re (a?){5000}").code == ResultType::Code::InvalidRegex); // too many states
    const std::string key(240, 'a');
    for (int i = 0; i < 20000; i++) {
        db.set(std::format("{}{}", key, i), "v");
    }
    db.set("k1", "v");
    db.set("b", "v");
    for (const char* cmd : { "count re (a?){500}a*b", "sb re (a?){500}a*b \"w\"", "sb re (a?){500}a*b \"w\" lim 1", "db re (a?){500}a*b" }) {
        INFO(cmd);
        REQUIRE(db.execCmd(cmd).code == ResultType::Code::InvalidRegex);
        REQUIRE(db.execCmd("g b").response == "v"); // it matches, but nothing is written
    }
    REQUIRE(db.execCmd("count re k[0-9]").response == "1"); // cheap on the long keys, even with the sanitizers
    REQUIRE(db.execCmd("sb re [bk].? \"w\"").affectedRows == 2);
    REQUIRE(db.execCmd("gb re [bk].? lim 2").response == R"([{"b":"w"},{"k1":"w"}])");
    REQUIRE(db.execCmd("db re [bk].? lim 1").affectedRows == 1);
    REQUIRE(db.execCmd("db re k.").affectedRows == 1);
    REQUIRE(db.execCmd("count").response == "20000");
}

TEST_CASE_METHOD(ZestDBCmdFixture, "A command refuses the words it does not take", "[commands]") {
    for (const char* k : { "a", "b", "c" }) {
        db->set(k, "1");
    }
    for (const char* cmd : { "del a b c", "getdel a b", "get a b", "exists a b", "ttl a b", "persist a b", "expire a 100 b", "expireat a 1 b", "incr a 1 b", "decr a 1 b", "count sw a b", "save x", "scfg CacheSize 100 200", "multi\ndel a b",
                             "multi\ngetdel a b", "script del a b" }) {
        INFO(cmd);
        REQUIRE(db->execCmd(cmd).code == ResultType::Code::InvalidValueFormat);
    }
    REQUIRE(db->execCmd("script ls a").code == ResultType::Code::UnknownCommand);
    REQUIRE(db->execCmd("count").response == "3");
    REQUIRE(db->execCmd("ttl a").response == "-1");
    REQUIRE(db->execCmd("get a").response == "1");
    REQUIRE(db->execCmd("del a ").code == ResultType::Code::Success); // a blank is no word
}

TEST_CASE("ZestDB runs without a usable archive folder", "[commands]") {
    TempDbDir tmp("zestdb_test_archive_folder", "", testPort());
    std::ofstream(tmp.dir / "archive") << "a file where the folder should be";
    ZestDB db;
    std::this_thread::sleep_for(std::chrono::milliseconds(200)); // the archive thread looks at the folder as it starts
    REQUIRE(db.execCmd("set k \"v\"").code == ResultType::Code::Success);
    REQUIRE(db.execCmd("save").code == ResultType::Code::ArchiveFailed);
    REQUIRE(db.execCmd("lsaves").response == "[]");
    REQUIRE(db.execCmd("get k").response == "v");
}

TEST_CASE("save makes no archive without a part of the database", "[commands]") {
    TempDbDir tmp("zestdb_test_archive_part", "", testPort());
    ZestDB db;
    REQUIRE(db.execCmd("save").code == ResultType::Code::Success);
    const std::string archives = db.execCmd("lsaves").response;
#ifndef _WIN32
    REQUIRE(db.loadScript("hidden", "x = 1").code == ResultType::Code::Success);
    fs::permissions(tmp.dir / "db" / "scripts" / "hidden.lua", fs::perms::none);
    if (!std::ifstream(tmp.dir / "db" / "scripts" / "hidden.lua")) { // root can still read it
        REQUIRE(db.execCmd("save").code == ResultType::Code::ArchiveFailed);
    }
#endif
    fs::remove_all(tmp.dir / "db" / "scripts");
    std::ofstream(tmp.dir / "db" / "scripts") << "a file, which cannot be read as a folder";
    REQUIRE(db.execCmd("save").code == ResultType::Code::ArchiveFailed);
    REQUIRE(db.execCmd("lsaves").response == archives);
}

TEST_CASE_METHOD(ZestDBCmdFixture, "jset refuses a value that starts with a BOM", "[commands][json]") {
    db->set("doc", R"({"a":1})");
    REQUIRE(db->execCmd("jset doc /a \"\xEF\xBB\xBF"
                        "2\"")
                .code == ResultType::Code::JsonOnly);
    REQUIRE(db->execCmd("jget doc /a").response == "1");
}

TEST_CASE("The HTTP server refuses a request with a large body", "[commands][stats]") {
    TempDbDir tmp("zestdb_test_http_body", "", testPort());
    ZestDB db;
    std::thread http([&db] { db.httpServer().listen("127.0.0.1", testPort() + 1); });
    db.httpServer().wait_until_ready();
    httplib::Request large;
    large.method = "GET";
    large.path = "/metrics";
    large.body = std::string(1 << 20, 'x');
    const auto refused = httplib::Client("127.0.0.1", testPort() + 1).send(large);
    const auto health = httplib::Client("127.0.0.1", testPort() + 1).Get("/health");
    db.httpServer().stop();
    http.join();
    const bool closed = !refused; // before the client sent everything
    REQUIRE((closed || refused->status == 413));
    REQUIRE(health);
    REQUIRE(health->status == 200);
}

TEST_CASE("A replica may connect during a reload", "[commands][replication]") {
    TempDbDir tmp("zestdb_test_repl_reload", "replication:\n  allowedReplicas: '10\\.0\\..*'\n", testPort());
    ZestDB db;
    std::atomic<bool> done = false;
    std::jthread reloads([&] {
        for (int i = 0; i < 100; i++) {
            db.execCmd("reload");
        }
        done = true;
    });
    bool accepted = true;
    while (!done) {
        accepted = db.replicationHandshake("10.0.3.4", "-", 0).code == ResultType::Code::Success && accepted;
    }
    REQUIRE(accepted);
}
