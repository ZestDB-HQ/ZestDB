#include <atomic>
#include <catch2/catch_all.hpp>
#include <filesystem>
#include <format>
#include <fstream>
#include <future>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "ScriptEngine.hpp"
#include "ZestDB.hpp"
#include "lib/json.hpp"
#include "testPort.hpp"

using namespace Zest;
namespace fs = std::filesystem;

class ScriptFixture {
public:
    fs::path testDir;
    fs::path originalCwd;
    ZestDB* db = nullptr;

    ScriptFixture() {
        originalCwd = fs::current_path();
        testDir = fs::temp_directory_path() / ("zestdb_test_scripts_" + std::to_string(testPort()));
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

    ~ScriptFixture() {
        if (db) {
            db->stop();
            delete db;
        }
        fs::current_path(originalCwd);
        fs::remove_all(testDir);
    }

    void restart() {
        db->stop();
        delete db;
        db = new ZestDB();
    }

    ResultType load(const std::string& name, const std::string& code, Role role = Role::Admin) {
        std::string quoted;
        for (char c : code) {
            if (c == '"' || c == '\\') {
                quoted += '\\';
            }
            quoted += c;
        }
        return db->execCmd(std::format("script load {} \"{}\"", name, quoted), role);
    }

    /// True once `key` holds `value`, within 20 s.
    bool eventually(const std::string& key, const std::string& value) {
        for (int i = 0; i < 1000 && db->get(key).response != value; i++) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return db->get(key).response == value;
    }
};

TEST_CASE_METHOD(ScriptFixture, "script load registers a function that call runs", "[scripts]") {
    REQUIRE(load("hello", R"lua(
        zest.register_function("hello", function(name) return "hello " .. name end)
    )lua")
                .code == ResultType::Code::Success);

    auto r = db->execCmd(R"(call hello "bob")");
    REQUIRE(r.code == ResultType::Code::Success);
    REQUIRE(r.response == "hello bob");
}

TEST_CASE_METHOD(ScriptFixture, "script load writes the file under DbPath/scripts", "[scripts]") {
    REQUIRE(load("lib", R"lua(zest.register_function("f", function() return "1" end))lua").code == ResultType::Code::Success);
    REQUIRE(fs::is_regular_file(testDir / "db" / "scripts" / "lib.lua"));
}

TEST_CASE_METHOD(ScriptFixture, "the scripts folder is created at startup", "[scripts]") {
    REQUIRE(fs::is_directory(testDir / "db" / "scripts"));

    db->stop();
    delete db;
    fs::remove_all(testDir / "db" / "scripts");
    db = new ZestDB();
    REQUIRE(fs::is_directory(testDir / "db" / "scripts"));
}

TEST_CASE_METHOD(ScriptFixture, "script load rejects a syntax error and changes nothing", "[scripts]") {
    REQUIRE(load("bad", "zest.register_function(\"f\", function() return end").code == ResultType::Code::ScriptError);
    REQUIRE_FALSE(fs::exists(testDir / "db" / "scripts" / "bad.lua"));
    REQUIRE(db->execCmd("call f").code == ResultType::Code::FunctionNotFound);
}

TEST_CASE_METHOD(ScriptFixture, "script load rejects invalid script names", "[scripts]") {
    REQUIRE(load("../evil", R"lua(zest.register_function("f", function() end))lua").code == ResultType::Code::ScriptError);
    REQUIRE(load("a/b", R"lua(zest.register_function("f", function() end))lua").code == ResultType::Code::ScriptError);
    REQUIRE_FALSE(fs::exists(testDir / "db" / "evil.lua"));
}

TEST_CASE_METHOD(ScriptFixture, "a script cannot read or write data while loading", "[scripts]") {
    REQUIRE(load("side", R"lua(zest.set("loaded", "yes"))lua").code == ResultType::Code::ScriptError);
    REQUIRE(load("peek", R"lua(local v = zest.get("k"))lua").code == ResultType::Code::ScriptError);
    REQUIRE(db->execCmd("g loaded").code == ResultType::Code::KeyNotFound);
}

TEST_CASE_METHOD(ScriptFixture, "a function name can only be registered by one script", "[scripts]") {
    REQUIRE(load("a", R"lua(zest.register_function("f", function() return "a" end))lua").code == ResultType::Code::Success);
    REQUIRE(load("b", R"lua(zest.register_function("f", function() return "b" end))lua").code == ResultType::Code::ScriptError);
    REQUIRE(db->execCmd("call f").response == "a");
}

TEST_CASE_METHOD(ScriptFixture, "reloading a script replaces everything it registered", "[scripts]") {
    REQUIRE(load("lib", R"lua(
        zest.register_function("old", function() return "old" end)
    )lua")
                .code == ResultType::Code::Success);
    REQUIRE(load("lib", R"lua(
        zest.register_function("new", function() return "new" end)
    )lua")
                .code == ResultType::Code::Success);

    REQUIRE(db->execCmd("call old").code == ResultType::Code::FunctionNotFound);
    REQUIRE(db->execCmd("call new").response == "new");
}

TEST_CASE_METHOD(ScriptFixture, "script del removes the script with its functions and triggers", "[scripts]") {
    REQUIRE(load("lib", R"lua(
        zest.register_function("f", function() return "1" end)
        zest.register_trigger{ name = "reject_all", phase = "before", event = "set",
            fn = function(key, value) error("no") end }
    )lua")
                .code == ResultType::Code::Success);
    REQUIRE(db->execCmd(R"(s k "v")").code == ResultType::Code::TriggerRejected);

    REQUIRE(db->execCmd("script del lib").code == ResultType::Code::Success);
    REQUIRE(db->execCmd("call f").code == ResultType::Code::FunctionNotFound);
    REQUIRE(db->execCmd(R"(s k "v")").code == ResultType::Code::Success);
    REQUIRE_FALSE(fs::exists(testDir / "db" / "scripts" / "lib.lua"));
}

TEST_CASE_METHOD(ScriptFixture, "script del of an unknown script fails", "[scripts]") {
    REQUIRE(db->execCmd("script del ghost").code == ResultType::Code::ScriptNotFound);
}

TEST_CASE_METHOD(ScriptFixture, "script ls lists the scripts", "[scripts]") {
    REQUIRE(load("one", R"lua(zest.register_function("f1", function() end))lua").code == ResultType::Code::Success);
    REQUIRE(load("two", R"lua(zest.register_function("f2", function() end))lua").code == ResultType::Code::Success);

    auto r = db->execCmd("script ls");
    REQUIRE(r.code == ResultType::Code::Success);
    REQUIRE(r.response.find("one") != std::string::npos);
    REQUIRE(r.response.find("two") != std::string::npos);
}

TEST_CASE_METHOD(ScriptFixture, "scripts, functions and triggers survive a restart", "[scripts]") {
    REQUIRE(load("lib", R"lua(
        zest.register_function("f", function() return "still here" end)
        zest.register_trigger{ name = "upper", phase = "before", event = "set", mode = "sw", pattern = "up:",
            fn = function(key, value) return value:upper() end }
    )lua")
                .code == ResultType::Code::Success);

    restart();

    REQUIRE(db->execCmd("call f").response == "still here");
    REQUIRE(db->execCmd(R"(s up:1 "abc")").code == ResultType::Code::Success);
    REQUIRE(db->execCmd("g up:1").response == "ABC");
}

TEST_CASE_METHOD(ScriptFixture, "an invalid file in DbPath/scripts does not stop the server", "[scripts]") {
    REQUIRE(load("good", R"lua(zest.register_function("f", function() return "ok" end))lua").code == ResultType::Code::Success);
    db->stop();
    delete db;
    std::ofstream(testDir / "db" / "scripts" / "broken.lua") << "this is not lua (";
    db = new ZestDB();

    REQUIRE(db->execCmd("call f").response == "ok");
}

TEST_CASE_METHOD(ScriptFixture, "script commands require the admin role and call the write role", "[scripts]") {
    const std::string code = R"lua(zest.register_function("f", function() return "1" end))lua";
    REQUIRE(load("lib", code, Role::Write).code == ResultType::Code::PermissionDenied);
    REQUIRE(db->execCmd("script ls", Role::Write).code == ResultType::Code::PermissionDenied);
    REQUIRE(db->execCmd("script del lib", Role::Write).code == ResultType::Code::PermissionDenied);

    REQUIRE(load("lib", code).code == ResultType::Code::Success);
    REQUIRE(db->execCmd("call f", Role::Read).code == ResultType::Code::PermissionDenied);
    REQUIRE(db->execCmd("call f", Role::Write).code == ResultType::Code::Success);
}

TEST_CASE_METHOD(ScriptFixture, "register_trigger needs mode and pattern together", "[scripts][triggers]") {
    REQUIRE(load("only_mode", R"lua(
        zest.register_trigger{ name = "t", phase = "before", event = "set", mode = "sw", fn = function(k, v) return v end }
    )lua")
                .code == ResultType::Code::ScriptError);
    REQUIRE(load("only_pattern", R"lua(
        zest.register_trigger{ name = "t", phase = "before", event = "set", pattern = "a:", fn = function(k, v) return v end }
    )lua")
                .code == ResultType::Code::ScriptError);
}

TEST_CASE_METHOD(ScriptFixture, "register_trigger rejects invalid definitions", "[scripts][triggers]") {
    SECTION("missing name") {
        REQUIRE(load("t", R"lua(zest.register_trigger{ phase = "before", event = "set", fn = function(k, v) return v end })lua").code == ResultType::Code::ScriptError);
    }
    SECTION("unknown phase") {
        REQUIRE(load("t", R"lua(zest.register_trigger{ name = "t", phase = "during", event = "set", fn = function(k, v) return v end })lua").code == ResultType::Code::ScriptError);
    }
    SECTION("unknown event") {
        REQUIRE(load("t", R"lua(zest.register_trigger{ name = "t", phase = "before", event = "get", fn = function(k, v) return v end })lua").code == ResultType::Code::ScriptError);
    }
    SECTION("before an expiry") {
        REQUIRE(load("t", R"lua(zest.register_trigger{ name = "t", phase = "before", event = "expire", fn = function(k) end })lua").code == ResultType::Code::ScriptError);
    }
    SECTION("unknown mode") {
        REQUIRE(load("t", R"lua(zest.register_trigger{ name = "t", phase = "before", event = "set", mode = "xx", pattern = "a", fn = function(k, v) return v end })lua").code == ResultType::Code::ScriptError);
    }
    SECTION("invalid regex") {
        REQUIRE(load("t", R"lua(zest.register_trigger{ name = "t", phase = "before", event = "set", mode = "re", pattern = "(", fn = function(k, v) return v end })lua").code == ResultType::Code::ScriptError);
    }
    SECTION("missing fn") {
        REQUIRE(load("t", R"lua(zest.register_trigger{ name = "t", phase = "before", event = "set" })lua").code == ResultType::Code::ScriptError);
    }
}

TEST_CASE_METHOD(ScriptFixture, "register_* cannot be called once the script is loaded", "[scripts]") {
    REQUIRE(load("lib", R"lua(
        zest.register_function("sneaky", function()
            zest.register_function("other", function() return "x" end)
        end)
    )lua")
                .code == ResultType::Code::Success);

    REQUIRE(db->execCmd("call sneaky").code == ResultType::Code::ScriptError);
    REQUIRE(db->execCmd("call other").code == ResultType::Code::FunctionNotFound);
}

TEST_CASE_METHOD(ScriptFixture, "a before trigger rejects matching writes only", "[scripts][triggers]") {
    REQUIRE(load("json", R"lua(
        zest.register_trigger{ name = "user_json", phase = "before", event = "set", mode = "sw", pattern = "user:",
            fn = function(key, value)
                if not value:match("^%s*{") then error("JSON attendu") end
                return value
            end }
    )lua")
                .code == ResultType::Code::Success);

    REQUIRE(db->execCmd(R"(s user:1 "plain")").code == ResultType::Code::TriggerRejected);
    REQUIRE(db->execCmd("g user:1").code == ResultType::Code::KeyNotFound);

    REQUIRE(db->execCmd(R"(s user:2 "{\"a\":1}")").code == ResultType::Code::Success);
    REQUIRE(db->execCmd(R"(s other "plain")").code == ResultType::Code::Success);
}

TEST_CASE_METHOD(ScriptFixture, "a before trigger can transform the value", "[scripts][triggers]") {
    REQUIRE(load("trim", R"lua(
        zest.register_trigger{ name = "trim", phase = "before", event = "set", mode = "sw", pattern = "name:",
            fn = function(key, value) return (value:gsub("^%s+", ""):gsub("%s+$", "")) end }
    )lua")
                .code == ResultType::Code::Success);

    REQUIRE(db->execCmd(R"(s name:1 "  bob  ")").code == ResultType::Code::Success);
    REQUIRE(db->execCmd("g name:1").response == "bob");
}

TEST_CASE_METHOD(ScriptFixture, "a trigger without mode and pattern applies to every key", "[scripts][triggers]") {
    REQUIRE(load("nonempty", R"lua(
        zest.register_trigger{ name = "no_blank", phase = "before", event = "set",
            fn = function(key, value)
                if value:match("^%s*$") then error("blank") end
                return value
            end }
    )lua")
                .code == ResultType::Code::Success);

    REQUIRE(db->execCmd(R"(s a "  ")").code == ResultType::Code::TriggerRejected);
    REQUIRE(db->execCmd(R"(s some:other:key " ")").code == ResultType::Code::TriggerRejected);
    REQUIRE(db->execCmd(R"(s a "x")").code == ResultType::Code::Success);
}

TEST_CASE_METHOD(ScriptFixture, "triggers apply to every write command of their event", "[scripts][triggers]") {
    REQUIRE(load("upper", R"lua(
        zest.register_trigger{ name = "upper", phase = "before", event = "set", mode = "sw", pattern = "up:",
            fn = function(key, value) return value:upper() end }
        zest.register_trigger{ name = "keep", phase = "before", event = "del", mode = "eq", pattern = "up:kept",
            fn = function(key) error("protected") end }
    )lua")
                .code == ResultType::Code::Success);

    db->execCmd(R"(s up:doc "[\"a\"]")");
    REQUIRE(db->execCmd(R"(jset up:doc /- "\"b\"")").code == ResultType::Code::Success);
    REQUIRE(db->execCmd("g up:doc").response == R"(["A","B"])");
    REQUIRE(db->execCmd(R"(getset up:kept "a")").response.empty());
    REQUIRE(db->execCmd(R"(getset up:kept "b")").response == "A");
    REQUIRE(db->execCmd("getdel up:kept").code == ResultType::Code::TriggerRejected);
    REQUIRE(db->execCmd("g up:kept").response == "B");
    REQUIRE(db->execCmd(R"(setex up:ttl 60 "a")").code == ResultType::Code::Success);
    REQUIRE(db->execCmd("g up:ttl").response == "A");
    REQUIRE(db->execCmd(R"(setnx up:nx "b")").code == ResultType::Code::Success);
    REQUIRE(db->execCmd("g up:nx").response == "B");
}

TEST_CASE_METHOD(ScriptFixture, "a multi runs the triggers of its writes", "[scripts][triggers][multi]") {
    REQUIRE(load("multi", R"lua(
        zest.register_trigger{ name = "upper", phase = "before", event = "set", mode = "sw", pattern = "up:",
            fn = function(key, value) if value == "bad" then error("refused") end return value:upper() end }
        zest.register_trigger{ name = "seen", phase = "after", event = "set", mode = "sw", pattern = "up:",
            fn = function(key, value) if value == "FAIL" then error("after failed") end zest.incr("seen") end }
        zest.register_trigger{ name = "gone", phase = "after", event = "del", mode = "sw", pattern = "up:",
            fn = function(key) zest.incr("gone") end }
    )lua")
                .code == ResultType::Code::Success);

    REQUIRE(db->execCmd("multi\nset up:a \"a\"\ncheck up:a \"A\"\ndel up:a\ndel up:missing").code == ResultType::Code::Success);
    REQUIRE(db->execCmd("g seen").response == "1");
    REQUIRE(db->execCmd("g gone").response == "1");

    const ResultType refused = db->execCmd("multi\nset up:b \"b\"\nset up:c \"bad\"");
    REQUIRE(refused.code == ResultType::Code::TriggerRejected);
    REQUIRE(refused.response.find("\"index\":1") != std::string::npos);
    REQUIRE(refused.response.find("refused") != std::string::npos);
    REQUIRE(db->execCmd("g up:b").code == ResultType::Code::KeyNotFound);

    // An `after` trigger cannot undo the transaction: its error is in the result of its command
    const ResultType after = db->execCmd("multi\nset up:d \"fail\"\nset up:e \"e\"");
    REQUIRE(after.code == ResultType::Code::Success);
    REQUIRE(after.response.find("\"code\":600") != std::string::npos);
    REQUIRE(db->execCmd("g up:d").response == "FAIL");
    REQUIRE(db->execCmd("g up:e").response == "E");
}

TEST_CASE_METHOD(ScriptFixture, "an after trigger runs once the write is done", "[scripts][triggers]") {
    REQUIRE(load("audit", R"lua(
        zest.register_trigger{ name = "count_orders", phase = "after", event = "set", mode = "sw", pattern = "order:",
            fn = function(key, value) zest.incr("stats:orders") end }
        zest.register_trigger{ name = "last_deleted", phase = "after", event = "del", mode = "sw", pattern = "order:",
            fn = function(key) zest.set("stats:last_deleted", key) end }
    )lua")
                .code == ResultType::Code::Success);

    db->execCmd(R"(s order:1 "a")");
    db->execCmd(R"(s order:2 "b")");
    db->execCmd(R"(s other "c")");
    REQUIRE(db->execCmd("g stats:orders").response == "2");

    REQUIRE(db->execCmd("d order:1").code == ResultType::Code::Success);
    REQUIRE(db->execCmd("g stats:last_deleted").response == "order:1");
}

TEST_CASE_METHOD(ScriptFixture, "an after trigger sees the value a before trigger stored", "[scripts][triggers]") {
    REQUIRE(load("chain", R"lua(
        zest.register_trigger{ name = "upper", phase = "before", event = "set", mode = "sw", pattern = "c:",
            fn = function(key, value) return value:upper() end }
        zest.register_trigger{ name = "copy", phase = "after", event = "set", mode = "sw", pattern = "c:",
            fn = function(key, value) zest.set("copy:" .. key, value) end }
    )lua")
                .code == ResultType::Code::Success);

    db->execCmd(R"(s c:1 "abc")");
    REQUIRE(db->execCmd("g copy:c:1").response == "ABC");
}

TEST_CASE_METHOD(ScriptFixture, "writes made by a function fire the triggers", "[scripts][triggers]") {
    REQUIRE(load("lib", R"lua(
        zest.register_trigger{ name = "no_neg", phase = "before", event = "set", mode = "sw", pattern = "acc:",
            fn = function(key, value)
                if tonumber(value) < 0 then error("negative") end
                return value
            end }
        zest.register_function("put", function(key, value) zest.set(key, value) end)
    )lua")
                .code == ResultType::Code::Success);

    REQUIRE(db->execCmd(R"(call put "acc:1" "5")").code == ResultType::Code::Success);
    REQUIRE(db->execCmd(R"(call put "acc:1" "-5")").code == ResultType::Code::ScriptError);
    REQUIRE(db->execCmd("g acc:1").response == "5");
}

TEST_CASE_METHOD(ScriptFixture, "triggers that call each other forever stop at the recursion limit", "[scripts][triggers]") {
    REQUIRE(load("loop", R"lua(
        zest.register_trigger{ name = "ping", phase = "after", event = "set", mode = "sw", pattern = "loop:",
            fn = function(key, value) zest.set(key, tostring(tonumber(value) + 1)) end }
    )lua")
                .code == ResultType::Code::Success);

    REQUIRE(db->execCmd(R"(s loop:1 "0")").code == ResultType::Code::ScriptLimitExceeded);
    REQUIRE(db->execCmd(R"(s plain "still works")").code == ResultType::Code::Success);
}

TEST_CASE_METHOD(ScriptFixture, "setby and delby fire the triggers for every row", "[scripts][triggers]") {
    REQUIRE(load("lib", R"lua(
        zest.register_trigger{ name = "upper", phase = "before", event = "set", mode = "sw", pattern = "row:",
            fn = function(key, value) return value:upper() end }
        zest.register_trigger{ name = "count_del", phase = "after", event = "del", mode = "sw", pattern = "row:",
            fn = function(key) zest.incr("stats:deleted") end }
    )lua")
                .code == ResultType::Code::Success);

    for (int i = 0; i < 5; i++) {
        db->execCmd(std::format("s row:{} \"x\"", i));
    }
    REQUIRE(db->execCmd(R"(sb sw row: "abc")").affectedRows == 5);
    REQUIRE(db->execCmd("g row:3").response == "ABC");

    REQUIRE(db->execCmd("db sw row:").affectedRows == 5);
    REQUIRE(db->execCmd("g stats:deleted").response == "5");
}

TEST_CASE_METHOD(ScriptFixture, "triggers are not run again when the WAL is replayed", "[scripts][triggers]") {
    REQUIRE(load("audit", R"lua(
        zest.register_trigger{ name = "count", phase = "after", event = "set", mode = "sw", pattern = "ev:",
            fn = function(key, value) zest.incr("stats:events") end }
    )lua")
                .code == ResultType::Code::Success);

    db->execCmd(R"(s ev:1 "a")");
    db->execCmd(R"(s ev:2 "b")");
    REQUIRE(db->execCmd("g stats:events").response == "2");

    restart();

    REQUIRE(db->execCmd("g stats:events").response == "2");
    REQUIRE(db->execCmd("g ev:2").response == "b");
}

TEST_CASE_METHOD(ScriptFixture, "no trigger means writes behave as before", "[scripts][triggers]") {
    REQUIRE(load("lib", R"lua(zest.register_function("f", function() end))lua").code == ResultType::Code::Success);
    REQUIRE(db->execCmd(R"(s k "v")").code == ResultType::Code::Success);
    REQUIRE(db->execCmd("d k").code == ResultType::Code::Success);
}

TEST_CASE_METHOD(ScriptFixture, "call passes the arguments as strings", "[scripts][call]") {
    REQUIRE(load("lib", R"lua(
        zest.register_function("join", function(...) return table.concat({...}, ",") end)
        zest.register_function("count", function(...) return tostring(select("#", ...)) end)
    )lua")
                .code == ResultType::Code::Success);

    REQUIRE(db->execCmd(R"(call join "a" "b c" "d\"e")").response == R"(a,b c,d"e)");
    REQUIRE(db->execCmd("call count").response == "0");
}

TEST_CASE_METHOD(ScriptFixture, "call of an unknown function fails", "[scripts][call]") {
    REQUIRE(db->execCmd("call nope").code == ResultType::Code::FunctionNotFound);
}

TEST_CASE_METHOD(ScriptFixture, "a procedure runs several operations in one call", "[scripts][call]") {
    REQUIRE(load("bank", R"lua(
        zest.register_function("transfer", function(from, to, amount)
            amount = tonumber(amount)
            if zest.incr(from, -amount) < 0 then
                zest.incr(from, amount)
                error("solde insuffisant")
            end
            zest.incr(to, amount)
        end)
    )lua")
                .code == ResultType::Code::Success);
    db->execCmd(R"(s alice "100")");
    db->execCmd(R"(s bob "0")");

    REQUIRE(db->execCmd(R"(call transfer "alice" "bob" "30")").code == ResultType::Code::Success);
    REQUIRE(db->execCmd("g alice").response == "70");
    REQUIRE(db->execCmd("g bob").response == "30");

    REQUIRE(db->execCmd(R"(call transfer "alice" "bob" "500")").code == ResultType::Code::ScriptError);
    REQUIRE(db->execCmd("g alice").response == "70");
    REQUIRE(db->execCmd("g bob").response == "30");
}

TEST_CASE_METHOD(ScriptFixture, "a limited user keeps its prefix inside the scripts, not in the triggers", "[scripts][call][prefix]") {
    REQUIRE(load("shared", R"lua(
        zest.register_function("read", function(key) return zest.get(key) end)
        zest.register_function("nested", function(key) return zest.call("read", key) end)
        zest.register_function("list", function() return table.concat(zest.keys(), ",") .. " " .. zest.count() end)
        zest.register_function("attempts", function(key)
            local calls = {
                function() zest.set(key, "x") end, function() zest.del(key) end, function() zest.exists(key) end,
                function() zest.ttl(key) end, function() zest.expire(key, 5) end, function() zest.persist(key) end,
                function() zest.incr(key) end, function() zest.setnx(key, "x") end, function() zest.cas(key, "a", "b") end,
                function() zest.delif(key, "a") end, function() zest.getdel(key) end, function() zest.getset(key, "x") end,
                function() zest.jget(key, "/a") end, function() zest.jset(key, "/a", "1") end, function() zest.jdel(key, "/a") end,
                function() zest.multi({ { "check", key } }) end, function() zest.multi({ { "set", key, "x" } }) end,
            }
            for i, fn in ipairs(calls) do
                local done, err = pcall(fn)
                assert(not done and tostring(err):find("301", 1, true), i .. ": " .. tostring(err))
            end
            return #calls
        end)
        zest.register_trigger{ name = "audit", phase = "after", event = "set", mode = "sw", pattern = "app1:",
            fn = function(key) zest.set("audit:" .. zest.caller().user, zest.call("read", "app2:k") .. key) end }
    )lua")
                .code == ResultType::Code::Success);
    db->execCmd(R"(s app2:k "secret")");
    const auto as = [&](const std::string& cmd) { return db->execCmd(cmd, Role::Write, true, "tenant", "app1:"); };

    for (const char* cmd : { R"(call read "app2:k")", R"(call nested "app2:k")" }) {
        const ResultType r = as(cmd);
        REQUIRE(r.code == ResultType::Code::ScriptError);
        REQUIRE(r.response.find("301") != std::string::npos);
        REQUIRE(r.response.find("secret") == std::string::npos);
    }
    REQUIRE(as(R"(call attempts "app2:k")").response == "17");
    REQUIRE(db->execCmd("g app2:k").response == "secret");

    // The trigger is a rule of the database: it reaches the other keys, and the limit is back after it
    REQUIRE(as(R"(set app1:a "1")").code == ResultType::Code::Success);
    REQUIRE(db->execCmd("g audit:tenant").response == "secretapp1:a");
    REQUIRE(as("call list").response == "app1:a 1");
    REQUIRE(as("multi\nset app1:b \"1\"\nset app2:k \"1\"").code == ResultType::Code::PermissionDenied);
    REQUIRE(as("setby re .* \"2\"").affectedRows == 1);
    REQUIRE(db->execCmd("g app2:k").response == "secret");
}

TEST_CASE_METHOD(ScriptFixture, "zest.multi applies every command or none", "[scripts][call][multi]") {
    REQUIRE(load("tx", R"lua(
        zest.register_trigger{ name = "upper", phase = "before", event = "set", mode = "sw", pattern = "up:",
            fn = function(key, value) if value == "bad" then error("refused") end return value:upper() end }
        zest.register_trigger{ name = "late", phase = "after", event = "set", mode = "eq", pattern = "late",
            fn = function(key) error("too late") end }
        zest.register_function("ok", function()
            zest.set("a", "1")
            local r = zest.multi({
                { "check", "a", "1" }, { "check", "new", nil }, { "check", "new", zest.get("new") },
                { "set", "new", "x\n\"y\"", 60 }, { "getset", "a", "2" }, { "getset", "first", "z" },
                { "getdel", "a" }, { "getdel", "a" }, { "del", "first" }, { "del", "first" }, { "set", "up:a", "b" },
            })
            assert(r[1] == true and r[2] == true and r[3] == true and r[4] == true)
            assert(r[5] == "1" and r[6] == nil and r[7] == "2" and r[8] == nil)
            assert(r[9] == true and r[10] == false and r[11] == true)
            assert(zest.get("new") == "x\n\"y\"" and zest.ttl("new") > 0 and not zest.exists("a"))
            assert(zest.get("up:a") == "B")
        end)
        zest.register_function("conflict", function()
            zest.set("a", "1")
            assert(zest.multi({ { "set", "b", "1" }, { "check", "a", "0" } }) == nil)
            assert(zest.multi({ { "set", "b", "1" }, { "check", "a" } }) == nil)
            assert(not zest.exists("b"))
        end)
        local function fails(commands, message)
            local done, err = pcall(zest.multi, commands)
            assert(not done and tostring(err):find(message, 1, true), message .. " expected, not " .. tostring(err))
            assert(not zest.exists("b"))
        end
        zest.register_function("writes", function()
            zest.set("n", "5")
            zest.set("empty", "")
            zest.set("doc", '{"n":1}')
            local r = zest.multi({
                { "incr", "n" }, { "incr", "n", -2 }, { "setnx", "lock", "me", 60 }, { "cas", "n", "4", "40" }, { "delif", "n", "40" },
                { "jincr", "doc", "/n", 4 }, { "jset", "doc", "/a", "[]" }, { "jdel", "doc", "/a" }, { "getex", "doc", 60 },
                { "persist", "lock" }, { "expire", "missing", 60 }, { "getex", "missing", 60 }, { "getdel", "empty" },
            })
            assert(r[1] == 6 and r[2] == 4 and r[3] == true and r[4] == true and r[5] == true and r[6] == 5)
            assert(r[7] == true and r[8] == true and r[9] == '{"n":5}' and r[10] == true and r[11] == false and r[12] == nil and r[13] == "")
            assert(zest.ttl("lock") == -1 and zest.ttl("doc") > 0 and not zest.exists("n"))
            assert(zest.multi({ { "setnx", "lock", "you" } }) == nil and zest.multi({ { "cas", "lock", "you", "x" } }) == nil)
            assert(zest.getex("lock", 60) == "me" and zest.ttl("lock") > 0 and zest.getex("missing", 60) == nil)
            assert(zest.jincr("doc", "/n") == 6 and zest.jincr("doc", "/new", -3) == -3)
        end)
        zest.register_function("errors", function()
            zest.set("text", "x")
            fails({}, "a list of commands is expected")
            fails({ { "set", "b", "1" }, nil, { "set", "c", "1" } }, "without nil")
            fails({ { "set", "b", "1" }, "del b" }, "command 2: a table is expected")
            fails({ { "set", "b", "1" }, { "keys", "n" } }, "command 2: unknown command 'keys'")
            fails({ { "set", "b", 1 } }, "command 1: the value must be a string")
            fails({ { "check", "n", 100 } }, "command 1: the value must be a string")
            fails({ { "set" , "b" } }, "command 1: the value must be a string")
            fails({ { "del" } }, "command 1: the key must be a string")
            fails({ { "set", "b", "1", 1.5 } }, "the ttl must be a whole number")
            fails({ { "set", "b", "1", 0 } }, "positive")
            fails({ { "set", "b", "1" }, { "set", ("c"):rep(300), "1" } }, "code 201: command 2 of zest.multi")
            fails({ { "set", "b", "1" }, { "incr", "text" } }, "code 205: command 2 of zest.multi")
            fails({ { "set", "b", "1" }, { "jset", "doc", "nope", "1" } }, "code 114: command 2 of zest.multi")
            fails({ { "set", "b", "1" }, { "incr", "n", 1.5 } }, "command 2: the increment must be a whole number")
            fails({ { "set", "b", "1" }, { "set", "up:b", "bad" } }, "code 603: command 2 of zest.multi: ")
            -- The transaction is applied, as with zest.set
            local done, err = pcall(zest.multi, { { "set", "late", "1" } })
            assert(not done and tostring(err):find("too late", 1, true) and zest.get("late") == "1")
        end)
    )lua")
                .code == ResultType::Code::Success);
    for (const char* name : { "ok", "conflict", "writes", "errors" }) {
        const ResultType r = db->execCmd(std::format("call {}", name));
        INFO(name << ": " << r.response);
        REQUIRE(r.code == ResultType::Code::Success);
    }
    REQUIRE(load("early", R"lua(zest.multi({ { "set", "a", "1" } }))lua").code == ResultType::Code::ScriptError);
}

TEST_CASE_METHOD(ScriptFixture, "before triggers see the JSON documents and the conditional writes of a multi", "[scripts][triggers][multi]") {
    REQUIRE(load("seen", R"lua(
        zest.register_trigger{ name = "doc", phase = "before", event = "set", mode = "sw", pattern = "doc",
            fn = function(key, value) if value:find("bad") then error("refused") end return (value:gsub("}$", ',"seen":true}')) end }
        zest.register_trigger{ name = "keep", phase = "before", event = "del", mode = "eq", pattern = "keep",
            fn = function() error("kept") end }
    )lua")
                .code == ResultType::Code::Success);
    db->execCmd(R"(s n "1")");
    db->execCmd(R"(s keep "1")");
    REQUIRE(db->execCmd("multi\nset doc \"{\\\"n\\\":1}\"\njincr doc /n\nincr n").code == ResultType::Code::Success);
    const auto doc = nlohmann::json::parse(db->get("doc").response);
    REQUIRE(doc["n"] == 2);
    REQUIRE(doc["seen"] == true);
    REQUIRE(db->get("n").response == "2");
    REQUIRE(db->execCmd("multi\nincr n\njset doc /a \"\\\"bad\\\"\"").code == ResultType::Code::TriggerRejected);
    REQUIRE(db->execCmd("multi\nincr n\ndelif keep \"1\"").code == ResultType::Code::TriggerRejected);
    REQUIRE(db->execCmd("take eq keep").code == ResultType::Code::TriggerRejected);
    REQUIRE(db->get("n").response == "2");
    REQUIRE(db->get("keep").response == "1");
}

TEST_CASE_METHOD(ScriptFixture, "the zest API maps to the database commands", "[scripts][call]") {
    REQUIRE(load("api", R"lua(
        zest.register_function("api", function()
            zest.set("a", "1")
            assert(zest.get("a") == "1")
            assert(zest.get("missing") == nil)
            assert(zest.exists("a") and not zest.exists("missing"))
            assert(zest.incr("n", 5) == 5)
            assert(zest.setnx("a", "2") == false)
            assert(zest.setnx("nx-ttl", "v", 60) == true)
            assert(zest.ttl("nx-ttl") > 0)
            assert(not pcall(zest.setnx, "nx-bad", "v", 0))
            assert(zest.delif("nx-ttl", "other") == false and zest.exists("nx-ttl"))
            assert(zest.delif("nx-ttl", "v") == true and not zest.exists("nx-ttl"))
            assert(zest.delif("nx-ttl", "v") == false)
            assert(zest.getset("gs", "1") == nil and zest.getset("gs", "2", 60) == "1")
            assert(zest.ttl("gs") > 0)
            assert(zest.getdel("gs") == "2" and zest.getdel("gs") == nil)
            zest.set("doc", '{"n": 1, "l": []}')
            assert(zest.jget("doc", "/n") == "1" and zest.jget("doc", "/x") == nil and zest.jget("none", "/n") == nil)
            assert(zest.jset("doc", "/l/-", '"a"') == true and zest.jset("doc", "/x/y", "1") == false)
            assert(zest.jdel("doc", "/n") == true and zest.jdel("doc", "/n") == false)
            assert(zest.get("doc") == '{"l": ["a"]}')
            assert(not pcall(zest.jget, "doc", "n") and not pcall(zest.jset, "doc", "/a", "text"))
            assert(zest.cas("a", "1", "3") == true)
            assert(zest.get("a") == "3")
            zest.set("t", "x", 60)
            assert(zest.ttl("t") > 0)
            zest.persist("t")
            assert(zest.ttl("t") == -1)
            for i = 1, 3 do zest.set("p" .. i, "v") end
            assert(zest.count("sw", "p") == 3)
            assert(#zest.keys("sw", "p", 2) == 2)
            zest.set("p2", "a\0\255")
            local first = zest.take("sw", "p")
            assert(#first == 1 and first[1].key == "p1" and first[1].value == "v" and not zest.exists("p1"))
            local others = zest.take("sw", "p", 10)
            assert(#others == 2 and others[1].value == "a\0\255" and others[2].key == "p3" and #zest.take("sw", "p") == 0)
            assert(not pcall(zest.take) and not pcall(zest.take, "sw", "p", 0) and not pcall(zest.take, "zz", "p"))
            zest.del("a")
            assert(zest.get("a") == nil)
            return "ok"
        end)
    )lua")
                .code == ResultType::Code::Success);

    auto r = db->execCmd("call api");
    REQUIRE(r.code == ResultType::Code::Success);
    REQUIRE(r.response == "ok");
}

TEST_CASE_METHOD(ScriptFixture, "zest.jfind uses the JSON indexes, within the prefix of the caller", "[scripts][call][jfind]") {
    std::ofstream(testDir / "config.yaml", std::ios::app) << "JsonIndexes:\n  - { prefix: u, pointer: /city }\n";
    restart();
    REQUIRE(load("find", R"lua(
        zest.register_function("find", function(json, lim)
            local keys = {}
            for _, row in ipairs(zest.jfind("u", "/city", json, tonumber(lim))) do
                assert(row.value == zest.get(row.key))
                keys[#keys + 1] = row.key
            end
            return table.concat(keys, " ")
        end)
        zest.register_function("unknown", function() zest.jfind("u", "/name", "1") end)
    )lua")
                .code == ResultType::Code::Success);
    for (const char* key : { "u1", "u2", "ua:1" }) {
        db->execCmd(std::format(R"(s {} "{{\"city\": \"Paris\"}}")", key));
    }
    const std::string find = R"(call find "\"Paris\"")";
    REQUIRE(db->execCmd(find).response == "u1 u2 ua:1");
    REQUIRE(db->execCmd(find + R"( "2")").response == "u1 u2");
    REQUIRE(db->execCmd(find, Role::Write, true, "bob", "ua:").response == "ua:1");
    REQUIRE(db->execCmd(R"(call find "1")").response.empty());
    REQUIRE(db->execCmd("call unknown").response.find("code 215") != std::string::npos);
}

TEST_CASE_METHOD(ScriptFixture, "writes made by a procedure survive a restart", "[scripts][call]") {
    REQUIRE(load("lib", R"lua(
        zest.register_function("fill", function()
            for i = 1, 3 do zest.set("p:" .. i, "v" .. i) end
        end)
    )lua")
                .code == ResultType::Code::Success);
    REQUIRE(db->execCmd("call fill").code == ResultType::Code::Success);

    restart();

    REQUIRE(db->execCmd("g p:1").response == "v1");
    REQUIRE(db->execCmd("g p:3").response == "v3");
}

TEST_CASE_METHOD(ScriptFixture, "writes made by functions and triggers are journaled in the WAL", "[scripts][wal]") {
    REQUIRE(load("lib", R"lua(
        zest.register_trigger{ name = "audit", phase = "after", event = "set", mode = "sw", pattern = "acc:",
            fn = function(key, value) zest.set("audit:" .. key, value) end }
        zest.register_function("work", function()
            zest.set("acc:1", "10")
            zest.incr("counter", 3)
            zest.setnx("nx", "first")
            zest.cas("acc:1", "10", "20")
            zest.expire("nx", 60)
            zest.set("gone", "x")
            zest.del("gone")
        end)
    )lua")
                .code == ResultType::Code::Success);
    REQUIRE(db->execCmd("call work").code == ResultType::Code::Success);

    std::string wal;
    for (const auto& entry : fs::recursive_directory_iterator(testDir / "db")) {
        if (entry.path().filename() == "WAL") {
            std::ifstream in(entry.path(), std::ios::binary);
            wal += std::string(std::istreambuf_iterator<char>(in), {});
        }
    }
    for (const char* record : { R"(s acc:1 "10")", R"(s audit:acc:1 "10")", R"(s counter "3")", R"(s nx "first")", R"(s acc:1 "20")", R"(s audit:acc:1 "20")", "expireat nx ", R"(s gone "x")", "d gone" }) {
        INFO(record);
        REQUIRE(wal.find(record) != std::string::npos);
    }
}

TEST_CASE_METHOD(ScriptFixture, "a procedure that writes respects read-only mode", "[scripts][call]") {
    REQUIRE(load("lib", R"lua(zest.register_function("w", function() zest.set("k", "v") end))lua").code == ResultType::Code::Success);
    REQUIRE(db->execCmd("scfg readonly true").code == ResultType::Code::Success);

    REQUIRE(db->execCmd("call w").code != ResultType::Code::Success);
    REQUIRE(db->execCmd("g k").code == ResultType::Code::KeyNotFound);
}

TEST_CASE_METHOD(ScriptFixture, "dangerous libraries are not available", "[scripts][sandbox]") {
    REQUIRE(load("probe", R"lua(
        zest.register_function("has", function(name)
            local ok, v = pcall(function() return load("return " .. name)() end)
            return tostring(ok and v ~= nil)
        end)
    )lua")
                .code == ResultType::Code::Success);

    for (const char* name : { "io", "os", "package", "debug", "require", "dofile", "loadfile", "collectgarbage" }) {
        INFO(name);
        REQUIRE(db->execCmd(std::format("call has \"{}\"", name)).response == "false");
    }
    for (const char* name : { "string", "table", "math", "pairs", "tostring" }) {
        INFO(name);
        REQUIRE(db->execCmd(std::format("call has \"{}\"", name)).response == "true");
    }
}

TEST_CASE_METHOD(ScriptFixture, "precompiled bytecode is refused", "[scripts][sandbox]") {
    REQUIRE(load("bc", R"lua(
        zest.register_function("bc", function()
            local f = load(string.dump(function() return 1 end))
            return tostring(f ~= nil)
        end)
    )lua")
                .code == ResultType::Code::Success);

    auto r = db->execCmd("call bc");
    REQUIRE((r.code != ResultType::Code::Success || r.response == "false"));
}

TEST_CASE_METHOD(ScriptFixture, "an infinite loop stops at the instruction limit", "[scripts][sandbox]") {
    REQUIRE(load("spin", R"lua(zest.register_function("spin", function() while true do end end))lua").code == ResultType::Code::Success);

    REQUIRE(db->execCmd("call spin").code == ResultType::Code::ScriptLimitExceeded);
    REQUIRE(db->execCmd(R"(s k "v")").code == ResultType::Code::Success);
}

TEST_CASE_METHOD(ScriptFixture, "an infinite loop at load time is refused", "[scripts][sandbox]") {
    REQUIRE(load("spin", "while true do end").code == ResultType::Code::ScriptLimitExceeded);
}

TEST_CASE_METHOD(ScriptFixture, "a script that allocates without limit is stopped", "[scripts][sandbox]") {
    REQUIRE(load("hog", R"lua(
        zest.register_function("hog", function()
            local t = {}
            for i = 1, 1e9 do t[i] = string.rep("x", 1024) end
        end)
    )lua")
                .code == ResultType::Code::Success);

    REQUIRE(db->execCmd("call hog").code == ResultType::Code::ScriptLimitExceeded);
}

TEST_CASE_METHOD(ScriptFixture, "functions run correctly from several threads at once", "[scripts][threads]") {
    REQUIRE(load("lib", R"lua(zest.register_function("bump", function(key) return tostring(zest.incr(key)) end))lua").code == ResultType::Code::Success);

    constexpr int threads = 8;
    constexpr int calls = 200;
    std::vector<std::future<int>> futures;
    for (int t = 0; t < threads; t++) {
        futures.push_back(std::async(std::launch::async, [this]() {
            int failures = 0;
            for (int i = 0; i < calls; i++) {
                failures += db->execCmd(R"(call bump "shared")").code != ResultType::Code::Success;
            }
            return failures;
        }));
    }
    for (auto& f : futures) {
        REQUIRE(f.get() == 0);
    }
    REQUIRE(db->execCmd("g shared").response == std::to_string(threads * calls));
}

TEST_CASE_METHOD(ScriptFixture, "a thread that already ran a script sees its new version", "[scripts][threads]") {
    REQUIRE(load("lib", R"lua(zest.register_function("v", function() return "1" end))lua").code == ResultType::Code::Success);

    std::promise<void> firstDone, reloaded;
    std::string before, after;
    std::thread worker([&]() {
        before = db->execCmd("call v").response;
        firstDone.set_value();
        reloaded.get_future().wait();
        after = db->execCmd("call v").response;
    });

    firstDone.get_future().wait();
    REQUIRE(load("lib", R"lua(zest.register_function("v", function() return "2" end))lua").code == ResultType::Code::Success);
    reloaded.set_value();
    worker.join();

    REQUIRE(before == "1");
    REQUIRE(after == "2");
}

TEST_CASE_METHOD(ScriptFixture, "ZestDB::loadScript and ZestDB::call", "[scripts][api]") {
    REQUIRE(db->loadScript("lib", R"lua(zest.register_function("add", function(a, b) return tostring(tonumber(a) + tonumber(b)) end))lua").code == ResultType::Code::Success);

    auto r = db->call("add", { "2", "40" });
    REQUIRE(r.code == ResultType::Code::Success);
    REQUIRE(r.response == "42");
    REQUIRE(db->call("missing", {}).code == ResultType::Code::FunctionNotFound);
}

TEST_CASE_METHOD(ScriptFixture, "ZestDB::loadScript keeps the code as is, without unquoting", "[scripts][api]") {
    REQUIRE(db->loadScript("lib", R"lua(zest.register_function("q", function() return "a\"b\\c" end))lua").code == ResultType::Code::Success);
    REQUIRE(db->call("q", {}).response == R"(a"b\c)");
}

TEST_CASE_METHOD(ScriptFixture, "ZestDB::loadScript errors", "[scripts][api]") {
    REQUIRE(db->loadScript("bad", "end end").code == ResultType::Code::ScriptError);
    REQUIRE(db->loadScript("", R"lua(zest.register_function("f", function() end))lua").code == ResultType::Code::ScriptError);
    REQUIRE(db->loadScript("empty", "").code == ResultType::Code::Success);
}

TEST_CASE_METHOD(ScriptFixture, "ZestDB::listScripts returns the scripts, functions and triggers as JSON", "[scripts][api]") {
    REQUIRE(db->loadScript("lib", R"lua(
        zest.register_function("f", function() end)
        zest.register_trigger{ name = "t", phase = "after", event = "del", fn = function(key) end }
    )lua")
                .code == ResultType::Code::Success);

    auto r = db->listScripts();
    REQUIRE(r.code == ResultType::Code::Success);
    auto j = nlohmann::json::parse(r.response);
    REQUIRE(j["scripts"] == nlohmann::json::array({ "lib" }));
    REQUIRE(j["functions"] == nlohmann::json::array({ "f" }));
    REQUIRE(j["triggers"] == nlohmann::json::array({ "t" }));
}

TEST_CASE_METHOD(ScriptFixture, "ZestDB::listScripts on an empty database", "[scripts][api]") {
    auto r = db->listScripts();
    REQUIRE(r.code == ResultType::Code::Success);
    auto j = nlohmann::json::parse(r.response);
    REQUIRE(j["scripts"].empty());
    REQUIRE(j["functions"].empty());
    REQUIRE(j["triggers"].empty());
}

TEST_CASE_METHOD(ScriptFixture, "ZestDB::dropScript", "[scripts][api]") {
    REQUIRE(db->loadScript("lib", R"lua(zest.register_function("f", function() return "1" end))lua").code == ResultType::Code::Success);
    REQUIRE(db->dropScript("lib").code == ResultType::Code::Success);
    REQUIRE(db->dropScript("lib").code == ResultType::Code::ScriptNotFound);
    REQUIRE(db->call("f", {}).code == ResultType::Code::FunctionNotFound);
}

TEST_CASE_METHOD(ScriptFixture, "ZestDB::createValidationRule is usable from outside ZestDB", "[scripts][api]") {
    auto prefix = db->createValidationRule("sw", "user:");
    REQUIRE(prefix.result);
    REQUIRE(prefix.rule.matches("user:1"));
    REQUIRE_FALSE(prefix.rule.matches("order:1"));

    REQUIRE_FALSE(db->createValidationRule("xx", "a").result);
    REQUIRE_FALSE(db->createValidationRule("re", "(").result);
}

class EngineFixture : public ScriptFixture {
public:
    ScriptEngine engine{ *db, testDir / "engine_scripts" };
};

TEST_CASE_METHOD(EngineFixture, "ScriptEngine::hasTriggers follows the loaded scripts", "[scripts][engine]") {
    REQUIRE_FALSE(engine.hasTriggers());
    REQUIRE(engine.load("fns", R"lua(zest.register_function("f", function() end))lua").code == ResultType::Code::Success);
    REQUIRE_FALSE(engine.hasTriggers());

    REQUIRE(engine.load("trg", R"lua(zest.register_trigger{ name = "t", phase = "before", event = "set", fn = function(k, v) return v end })lua").code == ResultType::Code::Success);
    REQUIRE(engine.hasTriggers());

    REQUIRE(engine.drop("trg").code == ResultType::Code::Success);
    REQUIRE_FALSE(engine.hasTriggers());
}

TEST_CASE_METHOD(EngineFixture, "ScriptEngine::before transforms, rejects or ignores", "[scripts][engine]") {
    REQUIRE(engine
                .load("lib", R"lua(
        zest.register_trigger{ name = "up", phase = "before", event = "set", mode = "sw", pattern = "up:",
            fn = function(key, value)
                if value == "bad" then error("rejected") end
                return value:upper()
            end }
    )lua")
                .code == ResultType::Code::Success);

    std::string value = "abc";
    REQUIRE(engine.before(TriggerEvent::Set, "up:1", value).code == ResultType::Code::Success);
    REQUIRE(value == "ABC");

    value = "bad";
    REQUIRE(engine.before(TriggerEvent::Set, "up:1", value).code == ResultType::Code::TriggerRejected);

    value = "abc";
    REQUIRE(engine.before(TriggerEvent::Set, "other", value).code == ResultType::Code::Success);
    REQUIRE(value == "abc");

    REQUIRE(engine.before(TriggerEvent::Del, "up:1", value).code == ResultType::Code::Success);
    REQUIRE(value == "abc");
}

TEST_CASE_METHOD(EngineFixture, "ScriptEngine::before must return a string", "[scripts][engine]") {
    REQUIRE(engine
                .load("lib", R"lua(
        zest.register_trigger{ name = "nothing", phase = "before", event = "set", fn = function(key, value) end }
    )lua")
                .code == ResultType::Code::Success);

    std::string value = "abc";
    REQUIRE(engine.before(TriggerEvent::Set, "k", value).code == ResultType::Code::ScriptError);
}

TEST_CASE_METHOD(EngineFixture, "ScriptEngine::after runs the matching triggers through the database", "[scripts][engine]") {
    REQUIRE(engine
                .load("lib", R"lua(
        zest.register_trigger{ name = "log", phase = "after", event = "set", mode = "sw", pattern = "ev:",
            fn = function(key, value) zest.set("last", key .. "=" .. value) end }
    )lua")
                .code == ResultType::Code::Success);

    REQUIRE(engine.after(TriggerEvent::Set, "ev:1", "x").code == ResultType::Code::Success);
    REQUIRE(db->get("last").response == "ev:1=x");

    REQUIRE(engine.after(TriggerEvent::Set, "other", "y").code == ResultType::Code::Success);
    REQUIRE(db->get("last").response == "ev:1=x");
}

TEST_CASE_METHOD(EngineFixture, "ScriptEngine::loadAll rebuilds the registry from the folder", "[scripts][engine]") {
    REQUIRE(engine.load("lib", R"lua(zest.register_function("f", function() return "1" end))lua").code == ResultType::Code::Success);

    ScriptEngine fresh{ *db, testDir / "engine_scripts" };
    REQUIRE(fresh.call("f", {}).code == ResultType::Code::FunctionNotFound);
    fresh.loadAll();
    REQUIRE(fresh.call("f", {}).response == "1");
}

TEST_CASE_METHOD(EngineFixture, "ScriptEngine::reload makes the threads use the reloaded code", "[scripts][engine]") {
    REQUIRE(engine.load("lib", R"lua(zest.register_function("v", function() return "1" end))lua").code == ResultType::Code::Success);
    REQUIRE(engine.call("v", {}).response == "1");

    std::ofstream(testDir / "engine_scripts" / "lib.lua", std::ios::trunc) << R"lua(zest.register_function("v", function() return "2" end))lua";
    REQUIRE(engine.call("v", {}).response == "1");
    engine.loadAll();
    engine.reload();
    REQUIRE(engine.call("v", {}).response == "2");
}

TEST_CASE_METHOD(EngineFixture, "ScriptEngine::list is sorted", "[scripts][engine]") {
    REQUIRE(engine.load("b", R"lua(zest.register_function("fb", function() end))lua").code == ResultType::Code::Success);
    REQUIRE(engine.load("a", R"lua(zest.register_function("fa", function() end))lua").code == ResultType::Code::Success);

    auto j = nlohmann::json::parse(engine.list().response);
    REQUIRE(j["scripts"] == nlohmann::json::array({ "a", "b" }));
    REQUIRE(j["functions"] == nlohmann::json::array({ "fa", "fb" }));
}

TEST_CASE_METHOD(ScriptFixture, "print and zest.log write to the server log", "[scripts][log]") {
    REQUIRE(load("lib", R"lua(
        zest.register_function("talk", function()
            print("hello", 42, true, nil)
            zest.log("careful", "warning")
            zest.log("plain")
        end)
        zest.register_function("bad_level", function() zest.log("x", "loud") end)
        print("loading")
    )lua")
                .code == ResultType::Code::Success);

    std::ostringstream captured;
    std::streambuf* original = std::cout.rdbuf(captured.rdbuf());
    const ResultType talk = db->execCmd("call talk");
    std::cout.rdbuf(original);

    INFO(captured.str());
    REQUIRE(talk.code == ResultType::Code::Success);
    REQUIRE(captured.str().find(R"(Lua: hello\x0942\x09true\x09nil)") != std::string::npos);
    REQUIRE(captured.str().find("Lua: careful") != std::string::npos);
    REQUIRE(captured.str().find("Lua: plain") != std::string::npos);
    REQUIRE(db->execCmd("call bad_level").code == ResultType::Code::ScriptError);
}

TEST_CASE_METHOD(ScriptFixture, "script reload picks up a file edited on disk", "[scripts][reload]") {
    REQUIRE(load("lib", R"lua(zest.register_function("v", function() return "1" end))lua").code == ResultType::Code::Success);
    REQUIRE(load("other", R"lua(zest.register_function("o", function() return "other" end))lua").code == ResultType::Code::Success);

    std::ofstream(testDir / "db" / "scripts" / "lib.lua", std::ios::trunc) << R"lua(zest.register_function("v", function() return "2" end))lua";
    REQUIRE(db->execCmd("call v").response == "1");

    REQUIRE(db->execCmd("script reload lib").code == ResultType::Code::Success);
    REQUIRE(db->execCmd("call v").response == "2");
    REQUIRE(db->execCmd("call o").response == "other");
}

TEST_CASE_METHOD(ScriptFixture, "script reload loads a file added to the folder", "[scripts][reload]") {
    fs::create_directories(testDir / "db" / "scripts");
    std::ofstream(testDir / "db" / "scripts" / "dropped.lua") << R"lua(zest.register_function("d", function() return "here" end))lua";

    REQUIRE(db->execCmd("call d").code == ResultType::Code::FunctionNotFound);
    REQUIRE(db->reloadScript("dropped").code == ResultType::Code::Success);
    REQUIRE(db->execCmd("call d").response == "here");
}

TEST_CASE_METHOD(ScriptFixture, "script reload keeps the loaded version when the file is broken", "[scripts][reload]") {
    REQUIRE(load("lib", R"lua(zest.register_function("v", function() return "1" end))lua").code == ResultType::Code::Success);
    std::ofstream(testDir / "db" / "scripts" / "lib.lua", std::ios::trunc) << "this is not lua (";

    REQUIRE(db->execCmd("script reload lib").code == ResultType::Code::ScriptError);
    REQUIRE(db->execCmd("call v").response == "1");
}

TEST_CASE_METHOD(ScriptFixture, "script reload errors", "[scripts][reload]") {
    REQUIRE(db->execCmd("script reload ghost").code == ResultType::Code::ScriptNotFound);
    REQUIRE(db->execCmd("script reload ../config").code == ResultType::Code::ScriptError);
    REQUIRE(db->execCmd("script reload lib", Role::Write).code == ResultType::Code::PermissionDenied);
    REQUIRE(db->execCmd("script reload", Role::Write).code == ResultType::Code::PermissionDenied);
}

TEST_CASE_METHOD(ScriptFixture, "script reload without a name reloads the whole folder", "[scripts][reload]") {
    REQUIRE(load("edited", R"lua(zest.register_function("e", function() return "old" end))lua").code == ResultType::Code::Success);
    REQUIRE(load("removed", R"lua(zest.register_function("r", function() return "r" end))lua").code == ResultType::Code::Success);
    REQUIRE(load("kept", R"lua(zest.register_function("k", function() return "k" end))lua").code == ResultType::Code::Success);

    const fs::path dir = testDir / "db" / "scripts";
    std::ofstream(dir / "edited.lua", std::ios::trunc) << R"lua(zest.register_function("e", function() return "new" end))lua";
    std::ofstream(dir / "added.lua") << R"lua(zest.register_function("a", function() return "a" end))lua";
    std::ofstream(dir / "broken.lua") << "this is not lua (";
    fs::remove(dir / "removed.lua");

    auto r = db->execCmd("script reload");
    REQUIRE(r.code == ResultType::Code::Success);
    REQUIRE(r.affectedRows == 3);
    auto j = nlohmann::json::parse(r.response);
    REQUIRE(j["loaded"] == nlohmann::json::array({ "added", "edited", "kept" }));
    REQUIRE(j["failed"] == nlohmann::json::array({ "broken" }));

    REQUIRE(db->execCmd("call e").response == "new");
    REQUIRE(db->execCmd("call a").response == "a");
    REQUIRE(db->execCmd("call k").response == "k");
    REQUIRE(db->execCmd("call r").code == ResultType::Code::FunctionNotFound);
}

TEST_CASE_METHOD(ScriptFixture, "script reload of an empty folder unloads everything", "[scripts][reload]") {
    REQUIRE(db->reloadScripts().code == ResultType::Code::Success);
    REQUIRE(load("lib", R"lua(zest.register_function("f", function() return "1" end))lua").code == ResultType::Code::Success);
    fs::remove(testDir / "db" / "scripts" / "lib.lua");

    auto r = db->reloadScripts();
    REQUIRE(r.code == ResultType::Code::Success);
    REQUIRE(r.affectedRows == 0);
    REQUIRE(db->execCmd("call f").code == ResultType::Code::FunctionNotFound);
}

class ExamplesFixture : public ScriptFixture {
public:
    ExamplesFixture() {
        const fs::path dir = fs::path(__FILE__).parent_path().parent_path() / "examples" / "lua-scripts";
        for (const auto& entry : fs::directory_iterator(dir)) {
            if (entry.path().extension() != ".lua") {
                continue;
            }
            std::ifstream in(entry.path(), std::ios::binary);
            std::stringstream code;
            code << in.rdbuf();
            const ResultType loaded = db->loadScript(entry.path().stem().string(), code.str());
            INFO(entry.path().filename().string());
            REQUIRE(loaded.code == ResultType::Code::Success);
            loadedCount++;
        }
    }

    std::string call(const std::string& command) {
        const ResultType r = db->execCmd(command);
        INFO(command);
        REQUIRE(r.code == ResultType::Code::Success);
        return r.response;
    }

    int loadedCount = 0;
};

TEST_CASE_METHOD(ExamplesFixture, "every example script loads together with the others", "[scripts][examples]") {
    REQUIRE(loadedCount == 13);
}

TEST_CASE_METHOD(ExamplesFixture, "example getting_started", "[scripts][examples]") {
    REQUIRE(call(R"(call hello "Ada")") == "Hello, Ada!");
    REQUIRE(db->execCmd("call hello").code == ResultType::Code::ScriptError);
    REQUIRE(call(R"(call visits "home")") == "1");
    REQUIRE(call(R"(call visits "home")") == "2");
}

TEST_CASE_METHOD(ExamplesFixture, "example validation", "[scripts][examples]") {
    call(R"(s email:1 "  Ada@Example.COM ")");
    REQUIRE(call("g email:1") == "ada@example.com");
    REQUIRE(db->execCmd(R"(s email:2 "not an email")").code == ResultType::Code::TriggerRejected);

    call(R"(s stock:sku1 "12.0")");
    REQUIRE(call("g stock:sku1") == "12");
    REQUIRE(db->execCmd(R"(s stock:sku1 "-1")").code == ResultType::Code::TriggerRejected);
    REQUIRE(db->execCmd(R"(s stock:sku1 "1.5")").code == ResultType::Code::TriggerRejected);

    call(R"(s note:1 "short")");
    REQUIRE(db->execCmd(std::format("s note:2 \"{}\"", std::string(281, 'x'))).code == ResultType::Code::TriggerRejected);

    call(R"(s config:app "v1")");
    REQUIRE(db->execCmd(R"(s config:app "v2")", Role::Write, true, "bob").code == ResultType::Code::TriggerRejected);
    REQUIRE(db->execCmd("d config:app").code == ResultType::Code::TriggerRejected);
    REQUIRE(call("g config:app") == "v1");
}

TEST_CASE_METHOD(ExamplesFixture, "example audit", "[scripts][examples]") {
    call(R"(s order:1 "2 pizzas")");
    call(R"(s order:2 "1 salad")");
    call("d order:1");
    REQUIRE(call("call order_stats") == "written=2 deleted=1 live=1");
    REQUIRE(call("g stats:orders:last") == "order:2");
    REQUIRE(std::stoi(call("ttl audit:order:1")) > 0);
    REQUIRE(call(R"(call order_history "5")") == "2: order:2 = 1 salad by admin\n1: order:1 = 2 pizzas by admin");

    REQUIRE(db->execCmd(R"(s order:3 "soup")", Role::Write, true, "bob").code == ResultType::Code::Success);
    REQUIRE(call("g audit:order:3") == "order:3 = soup by bob");
}

TEST_CASE_METHOD(ExamplesFixture, "example secondary_index", "[scripts][examples]") {
    call(R"(s user:1 "name=Ada;email=Ada@Example.com;city=London")");
    call(R"(s user:2 "name=Bob;email=bob@example.com;city=Paris")");
    REQUIRE(call(R"(call find_user_by_email "ada@example.com")") == "user:1 name=Ada;email=Ada@Example.com;city=London");
    REQUIRE(db->execCmd(R"(s user:3 "name=Eve;email=ADA@example.com")").code == ResultType::Code::TriggerRejected);
    REQUIRE(db->execCmd(R"(s user:3 "name=Eve")").code == ResultType::Code::TriggerRejected);
    REQUIRE(call(R"(call users_in_city "London")") == "user:1");

    call(R"(s user:1 "name=Ada;email=ada@new.io;city=London")");
    REQUIRE(call(R"(call find_user_by_email "ada@example.com")").empty());
    REQUIRE(call(R"(call find_user_by_email "ada@new.io")").starts_with("user:1 "));

    call("d user:1");
    REQUIRE(call(R"(call find_user_by_email "ada@new.io")").empty());
    REQUIRE(db->execCmd("g idx:user:email:ada@new.io").code == ResultType::Code::KeyNotFound);
}

TEST_CASE_METHOD(ExamplesFixture, "example bank", "[scripts][examples]") {
    REQUIRE(call(R"(call deposit "alice" "10000")") == "10000");
    REQUIRE(call(R"(call transfer "alice" "bob" "2500")") == "1");
    REQUIRE(call(R"(call balance "alice")") == "7500");
    REQUIRE(call(R"(call balance "bob")") == "2500");
    REQUIRE(call("g ledger:1") == "alice>bob:2500");

    REQUIRE(db->execCmd(R"(call transfer "alice" "bob" "999999")").code == ResultType::Code::ScriptError);
    REQUIRE(db->execCmd(R"(call withdraw "bob" "3000")").code == ResultType::Code::ScriptError);
    REQUIRE(db->execCmd(R"(call deposit "bob" "-5")").code == ResultType::Code::ScriptError);
    REQUIRE(call(R"(call balance "alice")") == "7500");
    REQUIRE(call(R"(call balance "bob")") == "2500");
    REQUIRE(call(R"(call withdraw "bob" "500")") == "2000");

    REQUIRE(db->execCmd(R"(s balance:alice "-5")").code == ResultType::Code::TriggerRejected);

    std::atomic<int> failed{ 0 };
    std::vector<std::thread> clients;
    for (int t = 0; t < 4; t++) {
        clients.emplace_back([&, t] {
            for (int i = 0; i < 100; i++) {
                failed += db->execCmd(t % 2 == 0 ? R"(call transfer "alice" "bob" "1")" : R"(call transfer "bob" "alice" "1")").code != ResultType::Code::Success;
            }
        });
    }
    for (auto& client : clients) {
        client.join();
    }
    REQUIRE(failed == 0);
    REQUIRE(call(R"(call balance "alice")") == "7500");
    REQUIRE(call(R"(call balance "bob")") == "2000");
}

TEST_CASE_METHOD(ExamplesFixture, "example rate_limit", "[scripts][examples]") {
    REQUIRE(call(R"(call allow "key-1" "2" "60")") == "allowed");
    REQUIRE(call(R"(call allow "key-1" "2" "60")") == "allowed");
    REQUIRE(call(R"(call allow "key-1" "2" "60")").starts_with("blocked:"));
    REQUIRE(call(R"(call allow "key-2" "2" "60")") == "allowed");
    REQUIRE(std::stoi(call("ttl ratelimit:key-1")) > 0);

    call(R"(call reset_limit "key-1")");
    REQUIRE(call(R"(call allow "key-1" "2" "60")") == "allowed");
    REQUIRE(db->execCmd(R"(call allow "key-1" "x" "60")").code == ResultType::Code::ScriptError);
}

TEST_CASE_METHOD(ExamplesFixture, "example sessions", "[scripts][examples]") {
    REQUIRE(call(R"(call session_open "tok-1" "alice" "1800")") == "session:tok-1");
    REQUIRE(db->execCmd(R"(call session_open "tok-1" "mallory" "1800")").code == ResultType::Code::ScriptError);
    REQUIRE(call(R"(call session_user "tok-1")") == "alice");
    REQUIRE(call(R"(call session_touch "tok-1" "60")") == "extended");
    REQUIRE(std::stoi(call("ttl session:tok-1")) <= 60);
    REQUIRE(call("call sessions_active") == "1");
    REQUIRE(call(R"(call session_close "tok-1")") == "closed");
    REQUIRE(call(R"(call session_close "tok-1")") == "unknown");
    REQUIRE(call(R"(call session_touch "tok-1" "60")") == "expired");
    REQUIRE(call("call sessions_active") == "0");
}

TEST_CASE_METHOD(ExamplesFixture, "example reservations", "[scripts][examples]") {
    call(R"(s stock:chair "3")");
    REQUIRE(call(R"(call hold "cart-1" "chair" "2" "600")") == "held");
    REQUIRE(call(R"(call hold "cart-2" "chair" "2" "600")") == "out of stock");
    REQUIRE(call(R"(jget held:cart-1 "/quantity")") == "2");
    REQUIRE(call(R"(call hold_confirm "cart-1")") == "confirmed");
    REQUIRE(db->execCmd(R"(call hold_confirm "cart-1")").code == ResultType::Code::ScriptError);
    REQUIRE(call("g stock:chair") == "1");

    REQUIRE(call(R"(call hold "cart-2" "chair" "1" "1")") == "held");
    REQUIRE(db->execCmd(R"(call hold "cart-2" "chair" "1" "1")").code == ResultType::Code::ScriptError);
    REQUIRE(call("g stock:chair") == "0");
    REQUIRE(eventually("stock:chair", "1")); // the hold expired
    REQUIRE(db->execCmd("g held:cart-2").code == ResultType::Code::KeyNotFound);

    REQUIRE(call(R"(call hold "cart-3" "chair" "1" "600")") == "held");
    REQUIRE(call("call holds_sweep") == "0");
    call("d hold:cart-3"); // as if it had expired while the server was stopped
    REQUIRE(call("call holds_sweep") == "1");
    REQUIRE(call("g stock:chair") == "1");
}

TEST_CASE_METHOD(ExamplesFixture, "example locks", "[scripts][examples]") {
    REQUIRE(call(R"(call lock_acquire "report" "worker-1" "300")") == "acquired");
    REQUIRE(call(R"(call lock_acquire "report" "worker-2" "300")") == "busy:worker-1");
    REQUIRE(std::stoi(call("ttl lock:report")) > 0);
    REQUIRE(call(R"(call lock_release "report" "worker-2")") == "not owner");
    REQUIRE(call(R"(call lock_owner "report")") == "worker-1");
    REQUIRE(call(R"(call lock_release "report" "worker-1")") == "released");
    REQUIRE(call(R"(call lock_release "report" "worker-1")") == "free");
    REQUIRE(call(R"(call lock_acquire "report" "worker-2" "300")") == "acquired");
}

TEST_CASE_METHOD(ExamplesFixture, "example tokens", "[scripts][examples]") {
    REQUIRE(call(R"(call reset_request "f3a9" "alice" "900")") == "sent");
    REQUIRE(db->execCmd(R"(call reset_request "f3a9" "bob" "900")").code == ResultType::Code::ScriptError);
    REQUIRE(std::stoi(call("ttl reset:f3a9")) > 0);
    REQUIRE(call(R"(call reset_password "f3a9" "hash")") == "alice");
    REQUIRE(call("g password:alice") == "hash");
    REQUIRE(db->execCmd(R"(call reset_password "f3a9" "other")").code == ResultType::Code::ScriptError);

    REQUIRE(call(R"(call key_rotate "alice" "k1")").empty());
    REQUIRE(call("ttl apikey:k1") == "-1");
    REQUIRE(call(R"(call key_rotate "alice" "k2")") == "k1");
    REQUIRE(call(R"(call key_owner "k2")") == "alice");
    REQUIRE(call(R"(call key_owner "k1")") == "alice");
    REQUIRE(std::stoi(call("ttl apikey:k1")) > 0);
}

TEST_CASE_METHOD(ExamplesFixture, "example profiles", "[scripts][examples]") {
    REQUIRE(call(R"(call profile_create "ada" "Ada \"L\"")") == "created");
    REQUIRE(call(R"(call profile_create "ada" "x")") == "exists already");
    REQUIRE(call(R"(call profile_set "ada" "theme" "\"dark\"")") == "saved");
    REQUIRE(call(R"(call profile_set "ada" "a/b~c" "[1]")") == "saved");
    REQUIRE(call(R"(call profile_get "ada" "theme")") == "\"dark\"");
    REQUIRE(call(R"(call profile_get "ada" "a/b~c")") == "[1]");
    REQUIRE(call(R"(call profile_get "ada" "none")").empty());
    REQUIRE(call(R"(call profile_tag "ada" "admin")") == "saved");
    REQUIRE(call(R"(call profile_unset "ada" "theme")") == "removed");
    REQUIRE(call(R"(call profile_unset "ada" "theme")") == "not set");
    REQUIRE(call("g profile:ada") == R"({"name":"Ada \u0022L\u0022","settings":{"a/b~c":[1]},"tags":["admin"]})");
    REQUIRE(db->execCmd(R"(call profile_set "bob" "theme" "1")").code == ResultType::Code::ScriptError);
    REQUIRE(db->execCmd(R"(call profile_set "ada" "theme" "dark")").code == ResultType::Code::ScriptError);
}

TEST_CASE_METHOD(ExamplesFixture, "example api", "[scripts][examples]") {
    call(R"(call session_open "tok-1" "alice" "1800")");
    call(R"(call deposit "alice" "10000")");
    REQUIRE(call(R"(call api_transfer "tok-1" "bob" "2500")") == "7500");
    REQUIRE(call(R"(call balance "bob")") == "2500");
    REQUIRE(call(R"(call api_balance "tok-1")") == "7500");

    auto anonymous = db->execCmd(R"(call api_transfer "bad" "bob" "1")");
    REQUIRE(anonymous.code == ResultType::Code::ScriptError);
    REQUIRE(anonymous.response == "not logged in");

    auto poor = db->execCmd(R"(call api_transfer "tok-1" "bob" "999999")");
    REQUIRE(poor.code == ResultType::Code::ScriptError);
    REQUIRE(poor.response.ends_with("insufficient funds"));
    REQUIRE(call(R"(call lock_owner "account:alice")").empty());

    call(R"(call lock_acquire "account:alice" "other" "60")");
    REQUIRE(db->execCmd(R"(call api_transfer "tok-1" "bob" "1")").response == "another transfer from this account is in progress");
    call(R"(call lock_release "account:alice" "other")");

    call(R"(call reset_limit "api:alice")");
    for (int i = 0; i < 10; i++) {
        call(R"(call api_transfer "tok-1" "bob" "1")");
    }
    auto limited = db->execCmd(R"(call api_transfer "tok-1" "bob" "1")");
    REQUIRE(limited.code == ResultType::Code::ScriptError);
    REQUIRE(limited.response.starts_with("too many requests"));
    REQUIRE(call(R"(call api_balance "tok-1")") == "7490");
}

TEST_CASE_METHOD(ExamplesFixture, "example maintenance", "[scripts][examples]") {
    for (int i = 0; i < 5; i++) {
        call(std::format("s tmp:{} \"x\"", i));
    }
    call(R"(s cache:a "1")");
    call(R"(setex template:invoice 3600 "Dear customer")");

    REQUIRE(call(R"(call inventory "tmp:" "cache:")") == "tmp:=5 cache:=1");
    REQUIRE(call(R"(call purge "sw" "tmp:" "3")") == "3");
    REQUIRE(call(R"(call purge "sw" "tmp:" "3")") == "2");
    REQUIRE(call(R"(call purge "sw" "tmp:" "3")") == "0");

    REQUIRE(call(R"(call expire_matching "sw" "cache:" "600")") == "1");
    REQUIRE(std::stoi(call("ttl cache:a")) > 0);
    REQUIRE(call(R"(call persist_matching "sw" "cache:")") == "1");
    REQUIRE(call("ttl cache:a") == "-1");

    REQUIRE(call(R"(call copy_key "template:invoice" "invoice:42")") == "copied");
    REQUIRE(call("g invoice:42") == "Dear customer");
    REQUIRE(std::stoi(call("ttl invoice:42")) > 0);
    REQUIRE(call(R"(call rename_key "invoice:42" "invoice:43")") == "renamed");
    REQUIRE(db->execCmd("g invoice:42").code == ResultType::Code::KeyNotFound);
    REQUIRE(std::stoi(call("ttl invoice:43")) > 0);
    REQUIRE(db->execCmd(R"(call rename_key "template:invoice" "invoice:43")").code == ResultType::Code::ScriptError);
    REQUIRE(call("g template:invoice") == "Dear customer");
    REQUIRE(db->execCmd(R"(call copy_key "missing" "invoice:44")").code == ResultType::Code::ScriptError);
}

static bool contains(const std::string& text, const std::string& part) {
    return text.find(part) != std::string::npos;
}

TEST_CASE_METHOD(ScriptFixture, "a failing function returns its error message", "[scripts][errors]") {
    REQUIRE(load("lib", R"lua(
        zest.register_function("boom", function() error("kaboom") end)
        zest.register_function("ok", function() return "fine" end)
    )lua")
                .code == ResultType::Code::Success);

    auto r = db->execCmd("call boom");
    REQUIRE(r.code == ResultType::Code::ScriptError);
    INFO(r.response);
    REQUIRE(r.response == "lib.lua:2: kaboom");
    REQUIRE(contains(ZestDB::responseToJson(r), "kaboom"));

    REQUIRE(db->execCmd("call ok").response == "fine");
}

TEST_CASE_METHOD(ScriptFixture, "a rejecting trigger returns its error message", "[scripts][errors]") {
    REQUIRE(load("json", R"lua(
        zest.register_trigger{ name = "user_json", phase = "before", event = "set", mode = "sw", pattern = "user:",
            fn = function(key, value) error("JSON expected for " .. key) end }
        zest.register_trigger{ name = "no_string", phase = "before", event = "set", mode = "sw", pattern = "num:",
            fn = function(key, value) return 42 end }
    )lua")
                .code == ResultType::Code::Success);

    auto rejected = db->execCmd(R"(s user:1 "plain")");
    REQUIRE(rejected.code == ResultType::Code::TriggerRejected);
    INFO(rejected.response);
    REQUIRE(contains(rejected.response, "JSON expected for user:1"));

    auto notString = db->execCmd(R"(s num:1 "1")");
    REQUIRE(notString.code == ResultType::Code::ScriptError);
    REQUIRE(contains(notString.response, "no_string must return the value to write"));
}

TEST_CASE_METHOD(ScriptFixture, "a failure deep in nested calls keeps the original message", "[scripts][errors]") {
    REQUIRE(load("lib", R"lua(
        zest.register_trigger{ name = "no_neg", phase = "before", event = "set", mode = "sw", pattern = "acc:",
            fn = function(key, value)
                if tonumber(value) < 0 then error("negative balance") end
                return value
            end }
        zest.register_function("put", function(key, value) zest.set(key, value) end)
        zest.register_function("write", function() zest.set("k", "v") end)
    )lua")
                .code == ResultType::Code::Success);

    auto nested = db->execCmd(R"(call put "acc:1" "-5")");
    REQUIRE(nested.code == ResultType::Code::ScriptError);
    INFO(nested.response);
    REQUIRE(contains(nested.response, "code 603"));
    REQUIRE(contains(nested.response, "negative balance"));

    REQUIRE(db->execCmd("scfg readonly true").code == ResultType::Code::Success);
    auto readOnly = db->execCmd("call write");
    REQUIRE(readOnly.code == ResultType::Code::ScriptError);
    REQUIRE(contains(readOnly.response, "code 303"));
}

TEST_CASE_METHOD(ScriptFixture, "limits return a message saying which limit was reached", "[scripts][errors]") {
    REQUIRE(load("lib", R"lua(
        zest.register_function("spin", function() while true do end end)
        zest.register_function("hog", function()
            local t = {}
            for i = 1, 1e9 do t[i] = string.rep("x", 1024) end
        end)
        zest.register_function("alloc", function()
            local t = {}
            for i = 1, 10240 do t[i] = string.rep("y", 1024) end
            return #t
        end)
        zest.register_trigger{ name = "ping", phase = "after", event = "set", mode = "sw", pattern = "loop:",
            fn = function(key, value) zest.set(key, tostring(tonumber(value) + 1)) end }
    )lua")
                .code == ResultType::Code::Success);

    auto spin = db->execCmd("call spin");
    REQUIRE(spin.code == ResultType::Code::ScriptLimitExceeded);
    REQUIRE(contains(spin.response, "too many instructions"));

    // Few instructions, but slow ones
    REQUIRE(db->loadScript("slow", R"lua(
        zest.register_function("scan", function() for i = 1, 1e9 do zest.count() end end)
        zest.register_function("stubborn", function() while true do pcall(zest.count) end end)
    )lua")
                .code == ResultType::Code::Success);
    const auto usual = std::exchange(ScriptEngine::maxTime, std::chrono::milliseconds(50));
    for (const char* cmd : { "call scan", "call stubborn" }) {
        const auto late = db->execCmd(cmd);
        REQUIRE(late.code == ResultType::Code::ScriptLimitExceeded);
        REQUIRE(contains(late.response, "too much time"));
    }
    ScriptEngine::maxTime = usual;

    auto hog = db->execCmd("call hog");
    REQUIRE(hog.code == ResultType::Code::ScriptLimitExceeded);
    REQUIRE(contains(hog.response, "not enough memory"));
    REQUIRE(db->execCmd("call alloc").response == "10240");

    auto loop = db->execCmd(R"(s loop:1 "0")");
    INFO(loop.response);
    REQUIRE(loop.code == ResultType::Code::ScriptLimitExceeded);
    REQUIRE(contains(loop.response, "nested more than 16 levels"));
}

TEST_CASE_METHOD(ScriptFixture, "zest.call runs a function of another script", "[scripts][call]") {
    REQUIRE(load("math", R"lua(
        zest.register_function("add", function(a, b) return tonumber(a) + tonumber(b) end)
        zest.register_function("count_args", function(...) return select("#", ...) end)
        zest.register_function("nothing", function() end)
    )lua")
                .code == ResultType::Code::Success);
    REQUIRE(load("app", R"lua(
        zest.register_function("total", function(x) return zest.call("add", x, 2.5) .. "|" .. zest.call("count_args") .. "|" .. zest.call("nothing") .. "|" .. type(zest.call("add", 1, 1)) end)
        zest.register_function("flag", function() return zest.call("count_args", true, "x", 3) end)
        zest.register_function("missing", function() return zest.call("nope") end)
        zest.register_function("caught", function() local ok, err = pcall(zest.call, "nope") return tostring(ok) .. " " .. err end)
        zest.register_function("forever", function() return zest.call("forever") end)
    )lua")
                .code == ResultType::Code::Success);

    REQUIRE(db->execCmd(R"(call total "4")").response == "6.5|0||string");
    REQUIRE(db->execCmd("call flag").response == "3");

    auto missing = db->execCmd("call missing");
    REQUIRE(missing.code == ResultType::Code::ScriptError);
    REQUIRE(contains(missing.response, "code 602"));
    REQUIRE(contains(db->execCmd("call caught").response, "false"));

    auto forever = db->execCmd("call forever");
    INFO(forever.response);
    REQUIRE(forever.code == ResultType::Code::ScriptLimitExceeded);
    REQUIRE(contains(forever.response, "nested more than 16 levels"));

    auto loading = load("early", R"lua(zest.call("add", 1, 2))lua");
    REQUIRE(loading.code == ResultType::Code::ScriptError);
    REQUIRE(contains(loading.response, "cannot be called while the script loads"));
}

TEST_CASE_METHOD(ScriptFixture, "load errors return their message", "[scripts][errors]") {
    auto syntax = load("bad", "zest.register_function(\"f\", function() return end");
    REQUIRE(syntax.code == ResultType::Code::ScriptError);
    REQUIRE(contains(syntax.response, "bad.lua:1:"));

    auto loading = load("side", R"lua(zest.set("k", "v"))lua");
    REQUIRE(loading.code == ResultType::Code::ScriptError);
    REQUIRE(contains(loading.response, "cannot be called while the script loads"));

    auto definition = load("trg", R"lua(zest.register_trigger{ name = "t", phase = "before", event = "set", mode = "sw", fn = function(k, v) return v end })lua");
    REQUIRE(definition.code == ResultType::Code::ScriptError);
    REQUIRE(contains(definition.response, "mode and pattern go together"));

    REQUIRE(load("a", R"lua(zest.register_function("f", function() end))lua").code == ResultType::Code::Success);
    auto duplicate = load("b", R"lua(zest.register_function("f", function() end))lua");
    REQUIRE(duplicate.code == ResultType::Code::ScriptError);
    REQUIRE(contains(duplicate.response, "already uses"));

    REQUIRE(contains(load("../x", "").response, "invalid script name"));
    REQUIRE(contains(load("spin", "while true do end").response, "too many instructions"));
}

TEST_CASE_METHOD(ScriptFixture, "an error inside an after trigger is returned with the write already done", "[scripts][errors]") {
    REQUIRE(load("lib", R"lua(
        zest.register_trigger{ name = "audit", phase = "after", event = "set", mode = "sw", pattern = "o:",
            fn = function(key, value) error("audit store unavailable") end }
    )lua")
                .code == ResultType::Code::Success);

    auto r = db->execCmd(R"(s o:1 "x")");
    REQUIRE(r.code == ResultType::Code::ScriptError);
    REQUIRE(contains(r.response, "audit store unavailable"));
    REQUIRE(db->execCmd("g o:1").response == "x");
}

TEST_CASE_METHOD(ScriptFixture, "zest.caller gives the user and role that sent the command", "[scripts][caller]") {
    REQUIRE(load("lib", R"lua(
        zest.register_function("who", function()
            local caller = zest.caller()
            if caller == nil then return "none" end
            return (caller.user or "-") .. ":" .. caller.role
        end)
    )lua")
                .code == ResultType::Code::Success);

    REQUIRE(db->execCmd("call who", Role::Write, true, "alice").response == "alice:write");
    REQUIRE(db->execCmd("call who", Role::Admin, true, "root").response == "root:admin");
    REQUIRE(db->execCmd("call who").response == "-:admin");
    REQUIRE(db->call("who", {}).response == "none");
}

TEST_CASE_METHOD(ScriptFixture, "zest.caller is the client in triggers too, and is reset after the command", "[scripts][caller]") {
    REQUIRE(load("lib", R"lua(
        zest.register_trigger{ name = "stamp", phase = "after", event = "set", mode = "sw", pattern = "doc:",
            fn = function(key, value)
                local caller = zest.caller()
                zest.set("by:" .. key, caller and (caller.user or caller.role) or "server")
            end }
        zest.register_trigger{ name = "admin_only", phase = "before", event = "set", mode = "sw", pattern = "admin:",
            fn = function(key, value)
                local caller = zest.caller()
                if caller ~= nil and caller.role ~= "admin" then error("admins only") end
                return value
            end }
    )lua")
                .code == ResultType::Code::Success);

    REQUIRE(db->execCmd(R"(s doc:1 "x")", Role::Write, true, "bob").code == ResultType::Code::Success);
    REQUIRE(db->get("by:doc:1").response == "bob");

    REQUIRE(db->set("doc:2", "y").code == ResultType::Code::Success);
    REQUIRE(db->get("by:doc:2").response == "server");

    auto denied = db->execCmd(R"(s admin:k "v")", Role::Write, true, "bob");
    REQUIRE(denied.code == ResultType::Code::TriggerRejected);
    REQUIRE(denied.response.find("admins only") != std::string::npos);
    REQUIRE(db->execCmd(R"(s admin:k "v")", Role::Admin, true, "root").code == ResultType::Code::Success);
}

TEST_CASE_METHOD(ScriptFixture, "zest.caller is not available while a script loads", "[scripts][caller]") {
    auto r = load("lib", "local c = zest.caller()");
    REQUIRE(r.code == ResultType::Code::ScriptError);
    REQUIRE(r.response.find("cannot be called while the script loads") != std::string::npos);
}

TEST_CASE_METHOD(ScriptFixture, "zest.caller is per thread", "[scripts][caller]") {
    REQUIRE(load("lib", R"lua(zest.register_function("who", function() local c = zest.caller() return c and c.user or "none" end))lua").code == ResultType::Code::Success);

    std::vector<std::future<bool>> futures;
    for (int t = 0; t < 4; t++) {
        futures.push_back(std::async(std::launch::async, [this, t]() {
            const std::string user = "user" + std::to_string(t);
            for (int i = 0; i < 100; i++) {
                if (db->execCmd("call who", Role::Write, true, user).response != user) {
                    return false;
                }
            }
            return true;
        }));
    }
    for (auto& f : futures) {
        REQUIRE(f.get());
    }
}

TEST_CASE_METHOD(ScriptFixture, "setby keeps the TTL when it goes key by key for the triggers", "[scripts][triggers][ttl]") {
    REQUIRE(load("lib", R"lua(
        zest.register_trigger{ name = "upper", phase = "before", event = "set", mode = "sw", pattern = "t:",
            fn = function(key, value) return value:upper() end }
    )lua")
                .code == ResultType::Code::Success);
    db->execCmd(R"(setex t:1 60 "a")");
    db->execCmd(R"(s t:2 "a")");

    REQUIRE(db->execCmd(R"(sb sw t: "b")").affectedRows == 2);
    REQUIRE(db->execCmd("g t:1").response == "B");
    REQUIRE(std::stoi(db->execCmd("ttl t:1").response) > 0);
    REQUIRE(db->execCmd("ttl t:2").response == "-1");

    restart();

    REQUIRE(db->execCmd("g t:1").response == "B");
    REQUIRE(std::stoi(db->execCmd("ttl t:1").response) > 0);
}

TEST_CASE_METHOD(ScriptFixture, "too many or too large arguments fail the call, not the server", "[scripts][sandbox]") {
    REQUIRE(load("count", R"lua(
        zest.register_function("count", function(...) return select("#", ...) end)
        zest.register_trigger{ name = "t", phase = "before", event = "set", mode = "sw", pattern = "big:", fn = function(key, value) return value end }
    )lua")
                .code == ResultType::Code::Success);

    std::string many = "call count";
    for (int i = 0; i < 1'100'000; i++) {
        many += " \"\"";
    }
    REQUIRE(db->execCmd(many).code == ResultType::Code::ScriptError);
    REQUIRE(db->execCmd(std::format("call count \"{}\"", std::string(70 << 20, 'x'))).code == ResultType::Code::ScriptLimitExceeded);
    REQUIRE(db->execCmd(R"(call count "a" "b")").response == "2");
    REQUIRE(db->execCmd(R"(s big:1 "v")").code == ResultType::Code::Success);
}

TEST_CASE_METHOD(ScriptFixture, "a script cannot write a key that the WAL would read back as something else", "[scripts]") {
    REQUIRE(load("raw", R"lua(
        zest.register_function("raw", function(key) zest.set(key, "v") end)
        zest.register_function("two", function() zest.set("a b", "v") end)
        zest.register_function("line", function() zest.set("a\nd", "v") end)
    )lua")
                .code == ResultType::Code::Success);
    for (const char* cmd : { "call two", "call line", "call raw \"\"", "call raw \"a\tb\"" }) {
        INFO(cmd);
        const ResultType r = db->execCmd(cmd);
        REQUIRE(r.code == ResultType::Code::ScriptError);
        REQUIRE(r.response.find("code 201") != std::string::npos);
    }
    REQUIRE(db->execCmd("count").response == "0");
}

TEST_CASE_METHOD(ScriptFixture, "a script cannot get around the instruction limit", "[scripts][sandbox]") {
    REQUIRE(load("around", R"lua(
        zest.register_function("catch", function()
            while true do pcall(function() while true do end end) end
        end)
        zest.register_function("match", function(pattern)
            return tostring(string.find(string.rep("a", 5000), pattern))
        end)
    )lua")
                .code == ResultType::Code::Success);
    REQUIRE(db->execCmd("call catch").code == ResultType::Code::ScriptLimitExceeded);
    REQUIRE(db->execCmd("call match \"a*a*a*a*a*b\"").code == ResultType::Code::ScriptLimitExceeded);
    REQUIRE(db->execCmd("call match \"^a+$\"").response == "1");
}

TEST_CASE_METHOD(ScriptFixture, "zest refuses a ttl too large for a date", "[scripts][zest]") {
    REQUIRE(load("ttl", R"lua(
        zest.register_function("set", function(ttl) zest.set("k", "new", tonumber(ttl)) end)
        zest.register_function("expire", function(ttl) return zest.expire("k", tonumber(ttl)) end)
    )lua")
                .code == ResultType::Code::Success);
    REQUIRE(db->set("k", "old").code == ResultType::Code::Success);
    for (const char* ttl : { "4294967296", "18446744073709551", "9223372036854775807", "0", "-1" }) {
        INFO(ttl);
        REQUIRE(db->execCmd(std::format("call set \"{}\"", ttl)).code == ResultType::Code::ScriptError);
        REQUIRE(db->execCmd(std::format("call expire \"{}\"", ttl)).code == ResultType::Code::ScriptError);
        REQUIRE(db->get("k").response == "old");
    }
    REQUIRE(db->execCmd("call expire \"4294967295\"").response == "true");
    REQUIRE(db->get("k").response == "old");
}

TEST_CASE_METHOD(ScriptFixture, "zest.now, zest.json_decode and zest.json_encode", "[scripts][zest]") {
    REQUIRE(load("json", R"lua(
        local defaults = zest.json_decode('{"retries":3}') -- allowed while loading
        zest.register_function("now", zest.now)
        zest.register_function("again", function(text) return zest.json_encode(zest.json_decode(text)) end)
        zest.register_function("check", function()
            local doc = zest.json_decode('{"n":7,"x":1.5,"s":"\\u00e9","l":[1,null,[]],"none":null,"yes":true}')
            assert(defaults.retries == 3 and math.type(doc.n) == "integer" and doc.x == 1.5 and doc.s == "é" and doc.yes == true)
            assert(#doc.l == 3 and doc.l[2] == zest.null and doc.none == zest.null and doc.other == nil)
            doc.l[#doc.l + 1] = { a = 1 }
            doc.n = nil
            return zest.json_encode(doc)
        end)
        zest.register_function("bad", function(which)
            local loop = {}
            loop.loop = loop
            local doubled = {}
            for _ = 1, 100 do doubled = { doubled, doubled } end
            zest.json_encode(({ key = { [2] = 1 }, hole = { 1, nil, 3, x = 1 }, mix = { 1, x = 1 }, fn = { print }, nan = 0 / 0, inf = 1 / 0,
                                loop = loop, doubled = doubled, bytes = "\255" })[which])
        end)
        zest.register_function("add_tag", function(key, tag)
            repeat
                local text = zest.get(key)
                local doc = zest.json_decode(text or '{"tags":[]}')
                doc.tags[#doc.tags + 1] = tag
                doc.updated = zest.now()
                local new = zest.json_encode(doc)
                local done = text and zest.cas(key, text, new) or not text and zest.setnx(key, new)
            until done -- false: another client changed the document meanwhile, start over
        end)
        zest.register_function("memory", function() return #zest.json_decode("[" .. ("{},"):rep(2000000) .. "0]") end)
    )lua")
                .code == ResultType::Code::Success);

    const auto before = static_cast<long long>(nowMs());
    const long long now = std::stoll(db->call("now", {}).response);
    REQUIRE(now >= before);
    REQUIRE(now <= static_cast<long long>(nowMs()));

    REQUIRE(db->call("check", {}).response == R"({"l":[1,null,[],{"a":1}],"none":null,"s":"é","x":1.5,"yes":true})");
    for (const std::string text : { R"({"a":{},"b":[],"c":[[[]],{"d":[{}]}]})", "[]", "{}", "null", "3.0", "-9223372036854775808", "\"a\\u0000b\"", R"({"":"","1":2})" }) {
        INFO(text);
        const ResultType r = db->call("again", { text });
        REQUIRE(r.code == ResultType::Code::Success);
        REQUIRE(r.response == text);
    }
    REQUIRE(db->call("again", { std::string(200, '[') + std::string(200, ']') }).code == ResultType::Code::Success);
    for (const std::string& text : { std::string(), std::string("{"), std::string("[1,]"), std::string("1 2"), std::string("\"\xff\""), std::string("1e999"), std::string(201, '[') + std::string(201, ']') }) {
        INFO(text);
        const ResultType r = db->call("again", { text });
        REQUIRE(r.code == ResultType::Code::ScriptError);
        REQUIRE(r.response.find("zest.json_decode: ") != std::string::npos);
        REQUIRE_FALSE(r.response.ends_with("zest.json_decode: "));
    }
    REQUIRE(db->call("add_tag", { "doc", "a" }).code == ResultType::Code::Success); // the sample of docs/scripting.md
    REQUIRE(db->call("add_tag", { "doc", "b" }).code == ResultType::Code::Success);
    REQUIRE(db->get("doc").response.starts_with(R"({"tags":["a","b"],"updated":1)"));
    for (const char* which : { "key", "hole", "mix", "fn", "nan", "inf", "loop", "bytes" }) {
        INFO(which);
        REQUIRE(db->call("bad", { which }).code == ResultType::Code::ScriptError);
    }
    REQUIRE(db->call("bad", { "doubled" }).code == ResultType::Code::ScriptLimitExceeded); // 2^100 tables in JSON
    REQUIRE(db->call("memory", {}).code == ResultType::Code::ScriptLimitExceeded);
    REQUIRE(db->call("again", { "[1]" }).response == "[1]");
}

TEST_CASE_METHOD(ScriptFixture, "an expire trigger runs once a key has expired", "[scripts][triggers][ttl]") {
    REQUIRE(db->execCmd(R"(setex s:early 1 "v")").code == ResultType::Code::Success); // before the script
    REQUIRE(load("lib", R"lua(
        zest.register_trigger{ name = "gone", phase = "after", event = "expire", mode = "sw", pattern = "s:",
            fn = function(key)
                if key == "s:bad" then error("no luck") end
                assert(zest.get(key) == nil and zest.caller() == nil)
                zest.incr("gone:" .. key)
            end }
        zest.register_trigger{ name = "seen", phase = "after", event = "set", mode = "sw", pattern = "gone:",
            fn = function(key, value) zest.set("seen", key) end }
    )lua")
                .code == ResultType::Code::Success);
    REQUIRE(eventually("gone:s:early", "1"));
    REQUIRE(eventually("seen", "gone:s:early")); // what it writes fires the other triggers

    REQUIRE(db->execCmd(R"(setex s:bad 1 "v")").code == ResultType::Code::Success);
    REQUIRE(db->execCmd(R"(setex s:deleted 1 "v")").code == ResultType::Code::Success);
    REQUIRE(db->execCmd("d s:deleted").code == ResultType::Code::Success);
    REQUIRE(db->execCmd(R"(setex s:kept 1 "v")").code == ResultType::Code::Success);
    REQUIRE(db->execCmd("persist s:kept").code == ResultType::Code::Success);
    REQUIRE(db->execCmd(R"(setex other 1 "v")").code == ResultType::Code::Success);
    REQUIRE(db->execCmd(R"(setex s:last 2 "v")").code == ResultType::Code::Success);
    REQUIRE(eventually("gone:s:last", "1"));  // the error of `s:bad` stopped nothing
    REQUIRE(db->count({}).affectedRows == 4); // s:kept, seen and one gone: for each of the two others

    // They stay on after a restart, and after a restore, which forgets the dates
    REQUIRE(db->execCmd(R"(setex s:restart 2 "v")").code == ResultType::Code::Success);
    restart();
    REQUIRE(eventually("gone:s:restart", "1"));
    REQUIRE(db->execCmd("save").code == ResultType::Code::Success);
    const std::string archive = nlohmann::json::parse(db->execCmd("lsaves").response).at(0);
    REQUIRE(db->execCmd("restore " + archive).code == ResultType::Code::Success);
    REQUIRE(db->execCmd(R"(setex s:restored 1 "v")").code == ResultType::Code::Success);
    REQUIRE(eventually("gone:s:restored", "1"));
}

TEST_CASE_METHOD(ScriptFixture, "a scheduled function runs on its own until its script is dropped", "[scripts][schedule]") {
    REQUIRE(load("bad", R"lua(zest.register_schedule("f", 0, function() end))lua").code == ResultType::Code::ScriptError);
    REQUIRE(load("bad", R"lua(zest.register_function("f", print) zest.register_schedule("f", 1, print))lua").code == ResultType::Code::ScriptError);
    REQUIRE(load("jobs", R"lua(
        zest.register_schedule("fails", 1, function() error("no luck") end)
        zest.register_schedule("tick", 1, function(...)
            assert(select("#", ...) == 0 and zest.caller() == nil)
            return zest.incr("ticks")
        end)
        zest.register_schedule("yearly", 31536000, function() return zest.incr("years") end)
    )lua")
                .code == ResultType::Code::Success);
    REQUIRE(eventually("ticks", "2"));
    REQUIRE(db->execCmd("call yearly").response == "1"); // also a function like the others
    restart();
    REQUIRE(eventually("ticks", "4"));
    REQUIRE(db->get("years").response == "1");

    REQUIRE(db->dropScript("jobs").code == ResultType::Code::Success);
    std::this_thread::sleep_for(std::chrono::milliseconds(200)); // the end of a run in progress
    const std::string ticks = db->get("ticks").response;
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    REQUIRE(db->get("ticks").response == ticks);
}

TEST_CASE_METHOD(EngineFixture, "ScriptEngine::due gives the functions with a round date since the last look", "[scripts][engine][schedule]") {
    REQUIRE(engine
                .load("lib", R"lua(
        zest.register_function("never", print)
        zest.register_schedule("minute", 60, print)
        zest.register_schedule("hour", 3600, print)
    )lua")
                .code == ResultType::Code::Success);
    using Names = std::vector<std::string>;
    REQUIRE(engine.due(3600, 3659).empty());
    REQUIRE(engine.due(3659, 3660) == Names{ "minute" });
    REQUIRE(engine.due(7199, 7200) == Names{ "minute", "hour" });
    REQUIRE(engine.due(7100, 20000) == Names{ "minute", "hour" }); // once, however many were missed
    REQUIRE(engine.due(7200, 3500).empty());                       // the clock went back
}
