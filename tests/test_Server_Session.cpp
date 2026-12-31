#include <asio.hpp>
#include <atomic>
#include <catch2/catch_all.hpp>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <future>
#include <libzippp/libzippp.h>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

#include "ZestDB.hpp"
#include "lib/json.hpp"
#include "testPort.hpp"

using namespace Zest;
namespace fs = std::filesystem;

static const unsigned short TEST_DB_PORT = testPort();

class SessionFixture {
public:
    fs::path testDir;
    fs::path originalCwd;
    std::unique_ptr<ZestDB> db;
    std::vector<std::thread> ioThreads;

    static constexpr int MAX_CONNECTIONS = 16;

    void writeConfig(bool withAlice, const std::string& tenantPrefix = "app1:") {
        std::ofstream cfg(testDir / "config.yaml");
        cfg << "DbPath: " << (testDir / "db").string() << "\n";
        cfg << "MaxKeySize: 255\n";
        cfg << "AuditLogPath: " << (testDir / "audit.log").string() << "\n";
        cfg << "DBPort: " << TEST_DB_PORT << "\n";
        cfg << "WebPort: " << TEST_DB_PORT + 1 << "\n";
        cfg << "ArchiveStoragePath: " << (testDir / "archive").string() << "\n";
        cfg << "AutoArchiveSaving: false\n";
        cfg << "MaxConnections: " << MAX_CONNECTIONS << "\n";
        cfg << "AuthTimeout: 1\n";
        cfg << "IdleTimeout: 2\n";
        cfg << "users:\n";
        if (withAlice) {
            cfg << "  - user: alice\n";
            cfg << "    password: secret\n";
        }
        cfg << "  - user: hashed\n"; // its password is "secret", hashed by Python's hashlib.scrypt
        cfg << "    tokenHash: scrypt-00112233445566778899aabbccddeeff-15a0f33d14a6f65bf42af9f6204e205dd1715e6984e64c73cc0f40b4a3942441\n";
        cfg << "  - user: bob\n";
        cfg << "    password: bob\n";
        cfg << "  - user: reader\n";
        cfg << "    role: read\n";
        cfg << "    password: r\n";
        cfg << "  - user: root\n";
        cfg << "    role: admin\n";
        cfg << "    password: r\n";
        cfg << "  - user: limited\n";
        cfg << "    password: l\n";
        cfg << "    rateLimit: 1\n"; // slow to refill: a busy machine can take 200 ms between two requests
        cfg << "    burst: 5\n";
        cfg << "  - user: narrow\n";
        cfg << "    password: n\n";
        cfg << "    bandwidthLimit: 1KB\n";
        cfg << "  - user: tenant\n";
        cfg << "    password: t\n";
        cfg << "    keyPrefix: '" << tenantPrefix << "'\n";
        cfg << "  - user: repl\n";
        cfg << "    role: replica\n";
        cfg << "    password: p\n";
        cfg << "replication:\n";
        cfg << "  historySize: 5000\n";
    }

    SessionFixture() {
        originalCwd = fs::current_path();
        testDir = fs::temp_directory_path() / ("zestdb_test_session_" + std::to_string(testPort()));
        fs::create_directories(testDir);
        writeConfig(true);

        fs::current_path(testDir);
        db = std::make_unique<ZestDB>();
        for (int i = 0; i < 4; i++) {
            ioThreads.emplace_back([this] { db->ioContext().run(); });
        }
    }

    ~SessionFixture() {
        db->stop();
        for (auto& t : ioThreads) {
            t.join();
        }
        db.reset();
        fs::current_path(originalCwd);
        fs::remove_all(testDir);
    }
};

static std::string be32(uint32_t v) {
    v = htonl(v);
    return std::string(reinterpret_cast<const char*>(&v), 4);
}

class Client {
public:
    asio::io_context ctx;
    asio::ip::tcp::socket sock{ ctx };

    explicit Client(const char* address = "127.0.0.1") {
        sock.connect({ asio::ip::make_address(address), TEST_DB_PORT });
    }

    std::string sendRaw(const std::string& bytes) {
        asio::error_code ec;
        asio::write(sock, asio::buffer(bytes), ec);
        if (ec) {
            return "";
        }
        asio::streambuf buf;
        asio::read_until(sock, buf, '\n', ec);
        return std::string(asio::buffers_begin(buf.data()), asio::buffers_end(buf.data()));
    }

    /// Sends `cmds` as one batch and reads the reply until it holds one response per command.
    std::string sendBatch(const std::vector<std::string>& cmds) {
        std::string payload;
        for (const auto& cmd : cmds) {
            payload += be32(static_cast<uint32_t>(cmd.size())) + cmd;
        }
        asio::write(sock, asio::buffer(be32(static_cast<uint32_t>(payload.size())) + payload));
        std::string reply;
        while (countOf(reply, "\"code\":") < cmds.size() || !reply.ends_with('\n')) {
            char buf[65536];
            reply.append(buf, sock.read_some(asio::buffer(buf)));
        }
        return reply;
    }

    static size_t countOf(const std::string& text, const std::string& what) {
        size_t n = 0;
        for (size_t pos = text.find(what); pos != std::string::npos; pos = text.find(what, pos + what.size())) {
            n++;
        }
        return n;
    }

    /// True if the server closes the connection within `timeout`, without anything being sent to it.
    bool closedWithin(std::chrono::milliseconds timeout) {
        bool closed = false;
        char byte;
        sock.async_read_some(asio::buffer(&byte, 1), [&closed](std::error_code ec, std::size_t) { closed = ec == asio::error::eof || ec == asio::error::connection_reset; });
        ctx.restart();
        ctx.run_for(timeout);
        return closed;
    }

    std::string send(const std::string& cmd) {
        std::string payload = be32(static_cast<uint32_t>(cmd.size())) + cmd;
        return sendRaw(be32(static_cast<uint32_t>(payload.size())) + payload);
    }
};

static std::string codeOf(ResultType::Code code) {
    return std::format("\"code\":{},", static_cast<int>(code));
}

TEST_CASE_METHOD(SessionFixture, "Session authenticates with a tokenHash user", "[session]") {
    Client c;
    REQUIRE(c.send("Authorization: hashed." + sha256("hashedsecret")).find(codeOf(ResultType::Code::Success)) != std::string::npos);
    REQUIRE(c.send(R"(s key1 "value1")").find(codeOf(ResultType::Code::Success)) != std::string::npos);
}

TEST_CASE_METHOD(SessionFixture, "Session still accepts a deprecated plaintext password user", "[session]") {
    Client c;
    REQUIRE(c.send("Authorization: bob." + sha256("bobbob")).find(codeOf(ResultType::Code::Success)) != std::string::npos);
}

TEST_CASE_METHOD(SessionFixture, "Session refuses a wrong token or the stored hash itself", "[session]") {
    Client wrong;
    REQUIRE(wrong.send("Authorization: hashed.deadbeef").find(codeOf(ResultType::Code::AuthFailed)) != std::string::npos);
    Client storedHash;
    REQUIRE(storedHash.send("Authorization: hashed." + sha256(sha256("hashedsecret"))).find(codeOf(ResultType::Code::AuthFailed)) != std::string::npos);
}

TEST_CASE_METHOD(SessionFixture, "Session refuses an oversized payload before authentication", "[session]") {
    Client c;
    REQUIRE(c.sendRaw(be32(0xFFFFFFFF)).find(codeOf(ResultType::Code::PayloadTooLarge)) != std::string::npos);
}

TEST_CASE_METHOD(SessionFixture, "Session closes the connection on an Authorization without a token", "[session]") {
    Client c;
    REQUIRE(c.send("Authorization: bob").find(codeOf(ResultType::Code::AuthFailed)) != std::string::npos);
    REQUIRE(c.send("Authorization: bob." + sha256("bobbob")).empty());
}

static std::string login(Client& c, const std::string& user, const std::string& password) {
    return c.send("Authorization: " + user + "." + sha256(user + password));
}

TEST_CASE_METHOD(SessionFixture, "Session survives values that are not valid UTF-8", "[session]") {
    Client c;
    REQUIRE(login(c, "bob", "bob").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    REQUIRE(c.send("s k \"\xff\xfe\"").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    REQUIRE(c.send("g k").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    REQUIRE(c.send("gb sw k").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    REQUIRE(c.send(R"(s k2 "v")").find(codeOf(ResultType::Code::Success)) != std::string::npos);
}

TEST_CASE_METHOD(SessionFixture, "Session enforces the user's role", "[session]") {
    Client reader;
    REQUIRE(login(reader, "reader", "r").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    REQUIRE(reader.send(R"(s k "v")").find(codeOf(ResultType::Code::PermissionDenied)) != std::string::npos);
    REQUIRE(reader.send("g k").find(codeOf(ResultType::Code::KeyNotFound)) != std::string::npos);

    Client writer;
    REQUIRE(login(writer, "bob", "bob").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    REQUIRE(writer.send(R"(s k "v")").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    for (const char* adminCmd : { "scfg readonly true", "gcfg", "r", "f", "save" }) {
        REQUIRE(writer.send(adminCmd).find(codeOf(ResultType::Code::PermissionDenied)) != std::string::npos);
    }

    Client admin;
    REQUIRE(login(admin, "root", "r").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    REQUIRE(admin.send("gcfg").find(codeOf(ResultType::Code::Success)) != std::string::npos);
}

TEST_CASE_METHOD(SessionFixture, "A reload that removes a user closes its idle connections at once", "[session]") {
    Client c;
    REQUIRE(c.send("Authorization: alice." + sha256("alicesecret")).find(codeOf(ResultType::Code::Success)) != std::string::npos);
    REQUIRE(c.send(R"(s k "v")").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    writeConfig(false);
    REQUIRE(db->execCmd("r").code == ResultType::Code::Success);
    REQUIRE(c.closedWithin(std::chrono::milliseconds(1000)));
}

TEST_CASE_METHOD(SessionFixture, "Session serves several clients in parallel", "[session]") {
    std::vector<std::thread> clients;
    std::atomic<int> failures = 0;
    for (int t = 0; t < 8; t++) {
        clients.emplace_back([t, &failures] {
            Client c;
            if (login(c, "bob", "bob").find(codeOf(ResultType::Code::Success)) == std::string::npos) {
                failures++;
                return;
            }
            for (int i = 0; i < 100; i++) {
                std::string key = std::format("c{}_{}", t, i);
                c.send("s " + key + " \"" + key + "\"");
                if (c.send("g " + key).find("\"response\":\"" + key + "\"") == std::string::npos) {
                    failures++;
                }
            }
        });
    }
    for (auto& c : clients) {
        c.join();
    }
    REQUIRE(failures == 0);
}

TEST_CASE_METHOD(SessionFixture, "Session refuses connections above MaxConnections", "[session]") {
    std::vector<std::unique_ptr<Client>> open;
    for (int i = 0; i < MAX_CONNECTIONS; i++) {
        open.push_back(std::make_unique<Client>());
        REQUIRE(login(*open.back(), "bob", "bob").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    }
    Client extra;
    REQUIRE(login(extra, "bob", "bob").empty());
}

TEST_CASE_METHOD(SessionFixture, "Session closes a client that does not authenticate in time", "[session]") {
    Client c;
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    REQUIRE(login(c, "bob", "bob").empty());
}

TEST_CASE_METHOD(SessionFixture, "Session closes an idle authenticated client", "[session]") {
    Client c;
    REQUIRE(login(c, "bob", "bob").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    std::this_thread::sleep_for(std::chrono::milliseconds(2500));
    REQUIRE(c.send("g k").empty());
}

TEST_CASE_METHOD(SessionFixture, "A client that receives a large reply slowly is not idle", "[session]") {
    REQUIRE(db->execCmd(std::format("s big \"{}\"", std::string(9900, 'x'))).code == ResultType::Code::Success);
    Client c;
    c.sock.set_option(asio::socket_base::receive_buffer_size(1 << 16)); // the reply waits in the server, not in the system
    REQUIRE(login(c, "bob", "bob").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    std::string payload;
    for (int i = 0; i < 3000; i++) { // 30 MB of replies
        payload += be32(5) + "g big";
    }
    asio::write(c.sock, asio::buffer(be32(static_cast<uint32_t>(payload.size())) + payload));
    std::string reply;
    std::string buf(1 << 16, '\0');
    std::error_code ec;
    const auto start = std::chrono::steady_clock::now();
    while (!ec && !reply.ends_with("}\n")) { // at 10 MB/s, so 3 s: IdleTimeout is 2 s
        reply.append(buf, 0, c.sock.read_some(asio::buffer(buf), ec));
        std::this_thread::sleep_until(start + std::chrono::milliseconds(reply.size() / 10'000));
    }
    REQUIRE(Client::countOf(reply, "\"code\":0") == 3000);
}

TEST_CASE_METHOD(SessionFixture, "A client that sends a request slowly is not idle once logged in", "[session]") {
    const auto sendSlowly = [](Client& c, const std::string& cmd) { // a piece every 500 ms for 3 s, then the rest
        const std::string request = be32(static_cast<uint32_t>(cmd.size() + 4)) + be32(static_cast<uint32_t>(cmd.size())) + cmd;
        std::error_code ec; // the server may close meanwhile
        for (size_t i = 0; i < 6; i++) {
            asio::write(c.sock, asio::buffer(request.substr(i * 10, 10)), ec);
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
        return c.sendRaw(request.substr(60));
    };
    const std::string set = std::format("s slow \"{}\"", std::string(100, 'x'));
    Client stranger;
    Client revoked;
    Client c;
    REQUIRE(login(revoked, "limited", "l").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    REQUIRE(login(c, "bob", "bob").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    auto strangerReply = std::async(std::launch::async, sendSlowly, std::ref(stranger), "Authorization: bob." + sha256("bobbob"));
    auto revokedReply = std::async(std::launch::async, sendSlowly, std::ref(revoked), set);
    auto reply = std::async(std::launch::async, sendSlowly, std::ref(c), set);
    std::this_thread::sleep_for(std::chrono::milliseconds(250)); // the requests have begun
    REQUIRE(db->execCmd("user del limited").code == ResultType::Code::Success);
    REQUIRE(strangerReply.get().empty()); // AuthTimeout is 1 s
    REQUIRE(revokedReply.get().empty());  // IdleTimeout is 2 s
    REQUIRE(reply.get().find(codeOf(ResultType::Code::Success)) != std::string::npos);
}

TEST_CASE_METHOD(SessionFixture, "Session locks a user out after repeated failed authentications, not the whole address", "[session]") {
    for (int i = 0; i < 5; i++) {
        Client c;
        REQUIRE(login(c, "bob", "wrong").find(codeOf(ResultType::Code::AuthFailed)) != std::string::npos);
    }
    Client lockedOut;
    REQUIRE(login(lockedOut, "bob", "bob").find(codeOf(ResultType::Code::AuthFailed)) != std::string::npos);

    Client other;
    REQUIRE(login(other, "reader", "r").find(codeOf(ResultType::Code::Success)) != std::string::npos);

    // The lock holds for that address only
    if (dualStackAvailable()) {
        Client elsewhere("::1");
        REQUIRE(login(elsewhere, "bob", "bob").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    }
    Client stillLockedOut;
    REQUIRE(login(stillLockedOut, "bob", "bob").find(codeOf(ResultType::Code::AuthFailed)) != std::string::npos);
}

TEST_CASE_METHOD(SessionFixture, "The lockout counts the failures by user and address", "[session][auth]") {
    const auto fail = [&](const std::string& user, const std::string& ip, int times) {
        for (int i = 0; i < times; i++) {
            db->recordAuthResult(user, ip, false);
        }
    };
    fail("bob", "10.0.0.1", 4);
    REQUIRE(db->authAllowed("bob", "10.0.0.1"));
    db->recordAuthResult("bob", "10.0.0.2", true); // a success elsewhere forgets nothing here
    fail("bob", "10.0.0.1", 1);
    REQUIRE_FALSE(db->authAllowed("bob", "10.0.0.1"));
    REQUIRE(db->authAllowed("bob", "10.0.0.2"));
    REQUIRE(db->authAllowed("reader", "10.0.0.1"));

    // An IPv6 client may take any address of its /64: they count as one
    for (int i = 1; i <= 5; i++) {
        fail("bob", std::format("2001:db8:0:1::{}", i), 1);
    }
    REQUIRE_FALSE(db->authAllowed("bob", "2001:db8:0:1:ffff::9"));
    REQUIRE(db->authAllowed("bob", "2001:db8:0:2::1"));

    // A new password lifts the lock everywhere
    REQUIRE(db->execCmd(R"(user passwd bob "new")").code == ResultType::Code::Success);
    REQUIRE(db->authAllowed("bob", "10.0.0.1"));
    REQUIRE(db->authAllowed("bob", "2001:db8:0:1::1"));
}

TEST_CASE("clientAddress unwraps IPv4-mapped addresses only", "[session][ipv6]") {
    REQUIRE(clientAddress("::ffff:10.0.0.1") == "10.0.0.1");
    REQUIRE(clientAddress("127.0.0.1") == "127.0.0.1");
    REQUIRE(clientAddress("::1") == "::1");
    REQUIRE(clientAddress("::ffff:a00:1") == "::ffff:a00:1");
}

TEST_CASE_METHOD(SessionFixture, "Session accepts IPv6 clients, and IPv4 clients keep their IPv4 address", "[session][ipv6]") {
    REQUIRE(db->execCmd(R"(scfg NetworkValidationStr ^(127\.0\.0\.1|::1)$)").code == ResultType::Code::Success);
    Client v4;
    REQUIRE(login(v4, "bob", "bob").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    if (!dualStackAvailable()) {
        SKIP("IPv6 is not available on this host");
    }
    Client v6("::1");
    REQUIRE(login(v6, "bob", "bob").find(codeOf(ResultType::Code::Success)) != std::string::npos);

    REQUIRE(db->execCmd(R"(scfg NetworkValidationStr ^127\.0\.0\.1$)").code == ResultType::Code::Success);
    Client refused("::1");
    REQUIRE(login(refused, "bob", "bob").find("unauthorized") != std::string::npos);
}

TEST_CASE_METHOD(SessionFixture, "Session passes its user and role to the scripts", "[session][scripts]") {
    REQUIRE(db->loadScript("who", "zest.register_function('who', function() local c = zest.caller() return c.user .. ':' .. c.role end)").code == ResultType::Code::Success);

    Client writer;
    REQUIRE(login(writer, "bob", "bob").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    REQUIRE(writer.send("call who").find("\"response\":\"bob:write\"") != std::string::npos);

    Client admin;
    REQUIRE(login(admin, "root", "r").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    REQUIRE(admin.send("call who").find("\"response\":\"root:admin\"") != std::string::npos);
}

/// About 20 ms of Lua. TSan makes it some 20 times slower, and more on a busy machine: a batch of them would outlast DRAIN_TIMEOUT.
#ifdef __SANITIZE_THREAD__
#define SLOW_LOOP "for i = 1, 400000 do end"
#else
#define SLOW_LOOP "for i = 1, 4000000 do end"
#endif

static size_t countOf(const std::string& text, const std::string& part) {
    size_t n = 0;
    for (size_t pos = text.find(part); pos != std::string::npos; pos = text.find(part, pos + part.size())) {
        n++;
    }
    return n;
}

TEST_CASE_METHOD(SessionFixture, "Stopping the server answers the request in progress before closing", "[session][shutdown]") {
    REQUIRE(db->loadScript("slow", "zest.register_function('slow', function(key) " SLOW_LOOP " zest.incr(key) return 'done' end)").code == ResultType::Code::Success);

    Client c;
    REQUIRE(login(c, "bob", "bob").find(codeOf(ResultType::Code::Success)) != std::string::npos);

    constexpr int calls = 10; // must end within DRAIN_TIMEOUT
    std::string payload;
    for (int i = 0; i < calls; i++) {
        const std::string cmd = R"(call slow "counter")";
        payload += be32(static_cast<uint32_t>(cmd.size())) + cmd;
    }
    // The replies of a batch are separated by "\r\n\r\n": read up to the final "}\n", not the first "\n"
    auto reply = std::async(std::launch::async, [&c, &payload] {
        asio::error_code ec;
        asio::write(c.sock, asio::buffer(be32(static_cast<uint32_t>(payload.size())) + payload), ec);
        asio::streambuf buf;
        asio::read_until(c.sock, buf, "}\n", ec);
        return std::string(asio::buffers_begin(buf.data()), asio::buffers_end(buf.data()));
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    db->stop();

    const std::string answers = reply.get();
    INFO(answers.substr(0, 300));
    REQUIRE(countOf(answers, codeOf(ResultType::Code::Success)) == calls);
    REQUIRE(c.send("g counter").empty());
}

TEST_CASE_METHOD(SessionFixture, "Stopping the server closes the sessions that are still busy after its wait", "[session][shutdown]") {
    REQUIRE(db->loadScript("slow", "zest.register_function('slow', function() " SLOW_LOOP " end)").code == ResultType::Code::Success);
    Client c;
    REQUIRE(login(c, "bob", "bob").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    std::string payload;
    for (int i = 0; i < 2000; i++) { // far more than 5 seconds
        payload += be32(9) + "call slow";
    }
    asio::write(c.sock, asio::buffer(be32(static_cast<uint32_t>(payload.size())) + payload));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    db->stop();
    REQUIRE(c.closedWithin(std::chrono::seconds(2)));
}

TEST_CASE_METHOD(SessionFixture, "A client can still read its last reply once the server has stopped", "[session][shutdown]") {
    Client c;
    REQUIRE(login(c, "bob", "bob").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    const std::string cmd = R"(set last "reply")";
    asio::write(c.sock, asio::buffer(be32(static_cast<uint32_t>(cmd.size()) + 4) + be32(static_cast<uint32_t>(cmd.size())) + cmd));
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    db->stop();

    asio::error_code ec;
    std::string reply;
    asio::read(c.sock, asio::dynamic_buffer(reply), ec);
    REQUIRE(reply.find(codeOf(ResultType::Code::Success)) != std::string::npos);
}

TEST_CASE_METHOD(SessionFixture, "Stopping the server closes idle sessions without waiting", "[session][shutdown]") {
    Client idle;
    REQUIRE(login(idle, "bob", "bob").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    Client unauthenticated;

    const auto start = std::chrono::steady_clock::now();
    db->stop();
    REQUIRE(std::chrono::steady_clock::now() - start < std::chrono::seconds(3));

    REQUIRE(idle.send("g k").empty());
    REQUIRE(unauthenticated.send("Authorization: bob." + sha256("bobbob")).empty());
}

TEST_CASE_METHOD(SessionFixture, "Stopping the server does not wait for the connections it is accepting", "[session][shutdown]") {
    REQUIRE(db->loadScript("slow", "zest.register_function('slow', function() " SLOW_LOOP " return 'done' end)").code == ResultType::Code::Success);
    Client first;
    REQUIRE(login(first, "bob", "bob").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    const auto busy = std::async(std::launch::async, [&first] { return first.sendBatch(std::vector<std::string>(10, "call slow")); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    Client next;
    asio::io_context io;
    std::vector<asio::ip::tcp::socket> waiting;
    for (int i = 0; i < 100; i++) {
        waiting.emplace_back(io).connect({ asio::ip::address_v4::loopback(), TEST_DB_PORT });
    }
    REQUIRE_FALSE(next.send("g k").empty()); // the server is now accepting those behind it

    const auto start = std::chrono::steady_clock::now();
    db->stop();
    REQUIRE(std::chrono::steady_clock::now() - start < std::chrono::seconds(4));
}

/// The threads take the clients in turn: the next one will be on the same thread as the last one.
static void skipOtherThreads() {
    for (unsigned int i = 1; i < std::max(1u, std::thread::hardware_concurrency()); i++) {
        REQUIRE_FALSE(Client().send("Authorization: nobody.").empty());
    }
}

TEST_CASE_METHOD(SessionFixture, "A slow command does not hold the other clients of its thread, nor the new ones", "[session]") {
    REQUIRE(db->loadScript("slow", R"lua(
        local function spin() )lua" SLOW_LOOP R"lua( return "done" end
        zest.register_function("slow", spin)
        zest.register_trigger{ name = "slow", phase = "after", event = "set", mode = "eq", pattern = "slow", fn = function(key, value)
            if value == "long" then spin() end
        end }
    )lua")
                .code == ResultType::Code::Success);
    Client first;
    REQUIRE(login(first, "bob", "bob").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    skipOtherThreads();
    Client second;
    REQUIRE(login(second, "bob", "bob").find(codeOf(ResultType::Code::Success)) != std::string::npos);

    auto busy = std::async(std::launch::async, [&first] { return first.sendBatch(std::vector<std::string>(20, "call slow")); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    REQUIRE_FALSE(second.send("g k").empty());
    REQUIRE(busy.wait_for(std::chrono::milliseconds(20)) == std::future_status::timeout);
    while (busy.wait_for(std::chrono::milliseconds(20)) == std::future_status::timeout) { // or IdleTimeout closes it
        REQUIRE_FALSE(second.send("g k").empty());
    }
    REQUIRE(Client::countOf(busy.get(), "\"response\":\"done\"") == 20);

    // The same with a slow trigger
    busy = std::async(std::launch::async, [&first] { return first.sendBatch(std::vector<std::string>(20, R"(s slow "long")")); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    REQUIRE_FALSE(second.send("g k").empty());
    REQUIRE(busy.wait_for(std::chrono::milliseconds(20)) == std::future_status::timeout);
    REQUIRE(Client::countOf(busy.get(), codeOf(ResultType::Code::Success)) == 20);

    // One that was quick runs on the thread of its client, which must not be the one that accepts the connections
    std::vector<std::string> alternate;
    for (int i = 0; i < 20; i++) {
        alternate.insert(alternate.end(), { R"(s slow "short")", R"(s slow "long")" });
    }
    busy = std::async(std::launch::async, [&first, &alternate] { return first.sendBatch(alternate); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    Client third;
    REQUIRE(login(third, "bob", "bob").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    REQUIRE(busy.wait_for(std::chrono::milliseconds(20)) == std::future_status::timeout);
    REQUIRE(Client::countOf(busy.get(), codeOf(ResultType::Code::Success)) == 40);
}

TEST_CASE_METHOD(SessionFixture, "Only the writes that fire a slow trigger leave the thread of their client", "[session]") {
    REQUIRE(db->loadScript("watch", R"lua(
        zest.register_trigger{ name = "w", phase = "before", event = "set", mode = "sw", pattern = "w:", fn = function(key, value)
            if value == "long" then )lua" SLOW_LOOP R"lua( end
            return value
        end }
    )lua")
                .code == ResultType::Code::Success);
    REQUIRE(db->runsAside(R"(SET w:1 "v")")); // it has not run yet
    REQUIRE(db->runsAside("incr w:1"));
    REQUIRE_FALSE(db->runsAside(R"(set other "v")"));
    REQUIRE_FALSE(db->runsAside("del w:1"));
    REQUIRE_FALSE(db->runsAside("get w:1"));
    REQUIRE(db->execCmd(R"(set w:1 "v")").code == ResultType::Code::Success);
    REQUIRE_FALSE(db->runsAside(R"(set w:1 "v")"));
    REQUIRE(db->execCmd(R"(set w:1 "long")").code == ResultType::Code::Success);
    REQUIRE(db->runsAside(R"(set w:1 "v")"));

    std::ofstream(testDir / "config.yaml", std::ios::app) << "fsyncOnWrite: false\n"; // with it, every `multi` leaves the thread
    REQUIRE(db->execCmd("reload").code == ResultType::Code::Success);
    REQUIRE(db->runsAside("multi\nset a \"1\"\nset w:1 \"v\""));
    REQUIRE_FALSE(db->runsAside("multi\nset a \"1\"\ndel w:1"));
}

TEST_CASE_METHOD(SessionFixture, "The first observe of the expiries does not hold the other clients of its thread", "[session][observe]") {
    Client first;
    REQUIRE(login(first, "bob", "bob").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    skipOtherThreads();
    Client second;
    REQUIRE(login(second, "bob", "bob").find(codeOf(ResultType::Code::Success)) != std::string::npos);

    std::unique_lock<std::mutex> hold(db->getReplicationLog().lock()); // the reading of the TTLs waits for it
    auto observing = std::async(std::launch::async, [&first] { return first.send("observe sw k on expire"); });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    auto read = std::async(std::launch::async, [&second] { return second.send("g k"); });
    const bool answered = read.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
    const bool waiting = observing.wait_for(std::chrono::seconds(0)) == std::future_status::timeout;
    hold.unlock();
    REQUIRE(answered);
    REQUIRE(waiting);
    REQUIRE(observing.get().find("historyId") != std::string::npos);
}

TEST_CASE_METHOD(SessionFixture, "The reply to an observe comes before the events of its batch", "[session][observe]") {
    Client c;
    REQUIRE(login(c, "bob", "bob").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    const std::string reply = c.sendBatch({ "observe sw a", R"(s a "1")", "observe sw b on expire" });
    INFO(reply);
    REQUIRE(reply.starts_with("{\"affectedRows\""));
}

TEST_CASE_METHOD(SessionFixture, "The full sync of a replica does not hold the other clients of its thread", "[session][replication]") {
    for (int i = 0; i < 20000; i++) {
        REQUIRE(db->execCmd(std::format(R"(s k{} "{}{}{}")", i, sha256(std::to_string(i)), sha256(std::to_string(-i)), sha256(std::to_string(i + 0.5))), Role::Write, false).code == ResultType::Code::Success);
    }
    Client replica;
    REQUIRE(login(replica, "repl", "p").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    skipOtherThreads();
    Client other;
    REQUIRE(login(other, "bob", "bob").find(codeOf(ResultType::Code::Success)) != std::string::npos);

    REQUIRE(replica.send("replicate - 0").find("fullsync") != std::string::npos);
    int reads = 0;
    for (; replica.sock.available() == 0 && reads < 100000; reads++) {
        REQUIRE_FALSE(other.send("g k1").empty());
    }
    REQUIRE(reads > 10);
}

TEST_CASE_METHOD(SessionFixture, "Session answers a batch in order, the slow commands included", "[session]") {
    REQUIRE(db->loadScript("quick", "zest.register_function('quick', function() return zest.get('a') end)").code == ResultType::Code::Success);
    REQUIRE(db->runsAside("call quick"));
    REQUIRE(db->runsAside(" GETBY sw a"));
    REQUIRE(db->runsAside("multi\nset a \"1\"")); // it waits for the disk
    REQUIRE_FALSE(db->runsAside("get a"));

    Client c;
    const std::string auth = "Authorization: bob." + sha256("bobbob");
    std::string reply = c.sendBatch({ auth, R"(s a "1")", "call quick", R"(s a "2")", "getby sw a", "call missing", R"(s a "3")", "call quick" });
    size_t pos = 0;
    for (const char* expected : { R"("code":0,"response":"")", R"("code":0,"response":"")", R"("response":"1")", R"("code":0,"response":"")", R"("response":[{"a":"2"}])", R"("code":602)", R"("code":0,"response":"")", R"("response":"3")" }) {
        INFO(reply);
        pos = reply.find(expected, pos);
        REQUIRE(pos != std::string::npos);
        pos++;
    }
    for (int i = 0; i < 10 && db->runsAside("call quick"); i++) { // the first call of a thread also loads the scripts
        c.send("call quick");
    }
    REQUIRE_FALSE(db->runsAside("call quick"));

    // The reply to `observe` comes before the events, even with a slow command after it
    reply = c.sendBatch({ "observe sw a", "count" });
    REQUIRE(reply.starts_with("{\"affectedRows\""));
    REQUIRE(reply.find("historyId") < reply.find(R"("response":"1")"));
}

TEST_CASE_METHOD(SessionFixture, "A request that only reads does not wait for the writes of the others", "[session][wal]") {
    const auto logged = [this] {
        std::uintmax_t size = 0;
        for (const auto& shard : fs::directory_iterator(testDir / "db" / "shards")) {
            if (fs::exists(shard.path() / "WAL")) {
                size += fs::file_size(shard.path() / "WAL");
            }
        }
        return size;
    };
    Client c;
    REQUIRE(login(c, "bob", "bob").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    const auto before = logged();
    REQUIRE(db->execCmd(R"(s k "v")", Role::Admin, false).code == ResultType::Code::Success); // not synced yet
    REQUIRE(c.send("g k").find(R"("response":"v")") != std::string::npos);
    REQUIRE(c.send("getby sw k").find(R"("k":"v")") != std::string::npos);
    REQUIRE(logged() == before);
    REQUIRE(c.send("del missing").find(codeOf(ResultType::Code::KeyNotFound)) != std::string::npos); // a write waits for all of them
    REQUIRE(logged() > before);
}

TEST_CASE_METHOD(SessionFixture, "Changing a password does not block the other commands", "[session]") {
    auto changed = std::async(std::launch::async, [this] { return db->execCmd("user passwd bob \"new\"").code; });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    int reads = 0;
    while (changed.wait_for(std::chrono::seconds(0)) == std::future_status::timeout) {
        db->execCmd("g k");
        reads++;
    }
    REQUIRE(changed.get() == ResultType::Code::Success);
    REQUIRE(reads > 10);
}

TEST_CASE_METHOD(SessionFixture, "Session runs the first commands of a batch that exceeds the rate limit and refuses the rest", "[session][ratelimit]") {
    Client c;
    REQUIRE(c.send("Authorization: limited." + sha256("limitedl")).find(codeOf(ResultType::Code::Success)) != std::string::npos);
    std::vector<std::string> cmds;
    for (int i = 0; i < 8; i++) {
        cmds.push_back(std::format(R"(s k{} "v")", i));
    }
    const std::string reply = c.sendBatch(cmds);
    REQUIRE(Client::countOf(reply, codeOf(ResultType::Code::Success)) == 5);
    REQUIRE(Client::countOf(reply, codeOf(ResultType::Code::RateLimited)) == 3);
    REQUIRE(reply.find(codeOf(ResultType::Code::RateLimited)) > reply.rfind(codeOf(ResultType::Code::Success)));
    REQUIRE(db->execCmd("exists k4").response == "true");
    REQUIRE(db->execCmd("exists k5").response == "false");

    REQUIRE(c.send("g k0").find(codeOf(ResultType::Code::RateLimited)) != std::string::npos);
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));
    REQUIRE(c.send("g k0").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    REQUIRE(db->limiterOf("limited")->refusedCommands() == 4);
}

TEST_CASE_METHOD(SessionFixture, "A multi counts for each of its commands in the rate limit", "[session][ratelimit][multi]") {
    Client c;
    REQUIRE(c.send("Authorization: limited." + sha256("limitedl")).find(codeOf(ResultType::Code::Success)) != std::string::npos);
    const std::string reply = c.sendBatch({ "multi\nset a \"1\"\nset b \"2\"\nset c \"3\"", " multi\nset d \"1\"\nset e \"2\"\nset f \"3\"" });
    REQUIRE(Client::countOf(reply, codeOf(ResultType::Code::RateLimited)) == 1);
    REQUIRE(db->execCmd("exists c").response == "true");
    REQUIRE(db->execCmd("exists d").response == "false");
}

TEST_CASE_METHOD(SessionFixture, "Session shares a user's rate limit between its connections", "[session][ratelimit]") {
    Client a;
    Client b;
    for (Client* c : { &a, &b }) {
        REQUIRE(c->send("Authorization: limited." + sha256("limitedl")).find(codeOf(ResultType::Code::Success)) != std::string::npos);
    }
    const std::string first = a.sendBatch({ "g x", "g x", "g x" });
    const std::string second = b.sendBatch({ "g x", "g x", "g x" });
    REQUIRE(Client::countOf(first + second, codeOf(ResultType::Code::RateLimited)) == 1);
}

TEST_CASE_METHOD(SessionFixture, "Session drops the requests that exceed the bandwidth limit", "[session][ratelimit]") {
    Client c;
    REQUIRE(c.send("Authorization: narrow." + sha256("narrown")).find(codeOf(ResultType::Code::Success)) != std::string::npos);
    // Larger than the 1 KB/s limit, but the bucket is full: it passes and leaves a debt
    REQUIRE(c.send(std::format(R"(s big "{}")", std::string(3000, 'x'))).find(codeOf(ResultType::Code::Success)) != std::string::npos);

    // While the debt lasts, every command of a request is refused, here over several 64 KB chunks
    std::vector<std::string> cmds;
    for (int i = 0; i < 200; i++) {
        cmds.push_back(std::format(R"(s n{} "{}")", i, std::string(1000, 'y')));
    }
    const std::string reply = c.sendBatch(cmds);
    REQUIRE(Client::countOf(reply, codeOf(ResultType::Code::RateLimited)) == 200);
    REQUIRE(db->execCmd("exists n0").response == "false");

    // The session is still in step with the protocol after the dropped request
    REQUIRE(c.send("g big").find(codeOf(ResultType::Code::RateLimited)) != std::string::npos);
    REQUIRE(db->limiterOf("narrow")->refusedCommands() == 201);
}

TEST_CASE_METHOD(SessionFixture, "Session answers MalformedBatch for a dropped request whose lengths do not add up", "[session][ratelimit]") {
    Client c;
    REQUIRE(c.send("Authorization: narrow." + sha256("narrown")).find(codeOf(ResultType::Code::Success)) != std::string::npos);
    REQUIRE(c.send(std::format(R"(s big "{}")", std::string(3000, 'x'))).find(codeOf(ResultType::Code::Success)) != std::string::npos);
    const std::string payload = be32(3) + "g a" + be32(50) + "short";
    const std::string reply = c.sendRaw(be32(static_cast<uint32_t>(payload.size())) + payload);
    REQUIRE(reply.find(codeOf(ResultType::Code::RateLimited)) != std::string::npos);
}

TEST_CASE_METHOD(SessionFixture, "Session does not limit a user without limits", "[session][ratelimit]") {
    REQUIRE(db->limiterOf("bob") == nullptr);
    Client c;
    REQUIRE(c.send("Authorization: bob." + sha256("bobbob")).find(codeOf(ResultType::Code::Success)) != std::string::npos);
    const std::string reply = c.sendBatch(std::vector<std::string>(500, "g x"));
    REQUIRE(Client::countOf(reply, codeOf(ResultType::Code::RateLimited)) == 0);
}

TEST_CASE_METHOD(SessionFixture, "Deleting a user closes its idle connections at once", "[session][users]") {
    Client c;
    REQUIRE(c.send("Authorization: bob." + sha256("bobbob")).find(codeOf(ResultType::Code::Success)) != std::string::npos);
    REQUIRE(db->execCmd("user del bob", Role::Admin).code == ResultType::Code::Success);
    REQUIRE(c.closedWithin(std::chrono::milliseconds(1000)));

    Client again;
    REQUIRE(again.send("Authorization: bob." + sha256("bobbob")).find(codeOf(ResultType::Code::AuthFailed)) != std::string::npos);
}

TEST_CASE_METHOD(SessionFixture, "Changing a password closes the user's connections and only the new one is accepted", "[session][users]") {
    Client c;
    REQUIRE(c.send("Authorization: bob." + sha256("bobbob")).find(codeOf(ResultType::Code::Success)) != std::string::npos);
    REQUIRE(db->execCmd(R"(user passwd bob "n3w")", Role::Admin).code == ResultType::Code::Success);
    REQUIRE(c.closedWithin(std::chrono::milliseconds(1000)));

    Client oldPassword;
    REQUIRE(oldPassword.send("Authorization: bob." + sha256("bobbob")).find(codeOf(ResultType::Code::AuthFailed)) != std::string::npos);
    Client newPassword;
    REQUIRE(newPassword.send("Authorization: bob." + sha256("bobn3w")).find(codeOf(ResultType::Code::Success)) != std::string::npos);
}

TEST_CASE_METHOD(SessionFixture, "A revoked session finishes its current command but not the rest of the batch", "[session][users]") {
    Client c;
    REQUIRE(c.send("Authorization: root." + sha256("rootr")).find(codeOf(ResultType::Code::Success)) != std::string::npos);
    std::string payload;
    for (const std::string cmd : { R"(s before "1")", R"(user passwd root "other")", R"(s after "1")", "g before" }) {
        payload += be32(static_cast<uint32_t>(cmd.size())) + cmd;
    }
    asio::write(c.sock, asio::buffer(be32(static_cast<uint32_t>(payload.size())) + payload));
    // The server answers the commands it ran, then closes the connection
    std::string reply;
    asio::error_code ec;
    while (!ec) {
        char buf[4096];
        reply.append(buf, c.sock.read_some(asio::buffer(buf), ec));
    }
    REQUIRE(ec == asio::error::eof);
    REQUIRE(Client::countOf(reply, "\"code\":") == 3);
    REQUIRE(Client::countOf(reply, codeOf(ResultType::Code::Success)) == 2);
    REQUIRE(reply.find(codeOf(ResultType::Code::SessionRevoked)) != std::string::npos);
    REQUIRE(db->execCmd("exists after").response == "false");
}

TEST_CASE_METHOD(SessionFixture, "A new role applies to an open session from its next command", "[session][users]") {
    Client c;
    REQUIRE(c.send("Authorization: bob." + sha256("bobbob")).find(codeOf(ResultType::Code::Success)) != std::string::npos);
    REQUIRE(c.send(R"(s k "v")").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    REQUIRE(db->execCmd("user role bob read", Role::Admin).code == ResultType::Code::Success);
    REQUIRE(c.send(R"(s k "w")").find(codeOf(ResultType::Code::PermissionDenied)) != std::string::npos);
    REQUIRE(c.send("g k").find(codeOf(ResultType::Code::Success)) != std::string::npos);
}

TEST_CASE_METHOD(SessionFixture, "A user added at runtime can log in", "[session][users]") {
    REQUIRE(db->execCmd(R"(user add carol "c4rol" read)", Role::Admin).code == ResultType::Code::Success);
    Client c;
    REQUIRE(c.send("Authorization: carol." + sha256("carolc4rol")).find(codeOf(ResultType::Code::Success)) != std::string::npos);
    REQUIRE(c.send(R"(s k "v")").find(codeOf(ResultType::Code::PermissionDenied)) != std::string::npos);
}

/// The JSON object a successful `replicate` answers with.
static nlohmann::json replicateReply(const std::string& reply) {
    auto outer = nlohmann::json::parse(reply);
    REQUIRE(outer["code"] == 0);
    return outer["response"];
}

TEST_CASE_METHOD(SessionFixture, "A replica gets a full sync, then a stream once it knows the history", "[session][replication]") {
    std::string historyId;
    uint64_t nextSeq = 0;
    {
        Client c;
        REQUIRE(c.send("Authorization: repl." + sha256("replp")).find(codeOf(ResultType::Code::Success)) != std::string::npos);
        auto first = replicateReply(c.send("replicate - 0"));
        REQUIRE(first["mode"] == "fullsync");
        historyId = first["historyId"];
        nextSeq = first["nextSeq"];
        REQUIRE(historyId == db->getHistoryId());
    }
    REQUIRE(db->getReplicationLog().active());
    REQUIRE(db->execCmd(R"(s k "v")").code == ResultType::Code::Success);

    Client again;
    REQUIRE(again.send("Authorization: repl." + sha256("replp")).find(codeOf(ResultType::Code::Success)) != std::string::npos);
    auto resumed = replicateReply(again.send(std::format("replicate {} {}", historyId, nextSeq)));
    REQUIRE(resumed["mode"] == "stream");
    REQUIRE(resumed["nextSeq"] == nextSeq + 1);

    // Another history, or a position the log does not hold: full sync
    Client other;
    REQUIRE(other.send("Authorization: repl." + sha256("replp")).find(codeOf(ResultType::Code::Success)) != std::string::npos);
    REQUIRE(replicateReply(other.send(std::format("replicate {} {}", historyId, nextSeq + 100)))["mode"] == "fullsync");
}

TEST_CASE_METHOD(SessionFixture, "Only the replica role may replicate, and it may do nothing else", "[session][replication]") {
    Client bob;
    REQUIRE(bob.send("Authorization: bob." + sha256("bobbob")).find(codeOf(ResultType::Code::Success)) != std::string::npos);
    REQUIRE(bob.send("replicate - 0").find(codeOf(ResultType::Code::PermissionDenied)) != std::string::npos);

    Client repl;
    REQUIRE(repl.send("Authorization: repl." + sha256("replp")).find(codeOf(ResultType::Code::Success)) != std::string::npos);
    REQUIRE(repl.send("g k").find(codeOf(ResultType::Code::PermissionDenied)) != std::string::npos);
    REQUIRE(repl.send("replicate abc").find(codeOf(ResultType::Code::InvalidValueFormat)) != std::string::npos);
    REQUIRE(repl.send("replicate - 1 2").find(codeOf(ResultType::Code::InvalidValueFormat)) != std::string::npos);
    REQUIRE_FALSE(db->getReplicationLog().active());
}

TEST_CASE_METHOD(SessionFixture, "A replication link is not closed by the idle timeout", "[session][replication]") {
    Client repl;
    REQUIRE(repl.send("Authorization: repl." + sha256("replp")).find(codeOf(ResultType::Code::Success)) != std::string::npos);
    replicateReply(repl.send("replicate - 0"));
    REQUIRE_FALSE(repl.closedWithin(std::chrono::milliseconds(3000))); // IdleTimeout is 2 s
}

/// A replica's end of the link: requests, then the frames of events the primary pushes.
class ReplicaClient {
public:
    asio::io_context ctx;
    asio::ip::tcp::socket sock{ ctx };
    std::string pending; // bytes received and not consumed yet

    ReplicaClient() {
        sock.connect({ asio::ip::make_address("127.0.0.1"), TEST_DB_PORT });
    }

    /// Sends one command and returns its reply line.
    std::string request(const std::string& cmd) {
        std::string payload = be32(static_cast<uint32_t>(cmd.size())) + cmd;
        asio::write(sock, asio::buffer(be32(static_cast<uint32_t>(payload.size())) + payload));
        while (pending.find('\n') == std::string::npos) {
            REQUIRE(fill(pending.size() + 1, std::chrono::seconds(5)));
        }
        std::string line = pending.substr(0, pending.find('\n') + 1);
        pending.erase(0, line.size());
        return line;
    }

    /// The events of the next frame (empty for a heartbeat), or nullopt if none came within `timeout` or the link closed.
    std::optional<std::vector<std::pair<uint64_t, std::string>>> nextFrame(std::chrono::milliseconds timeout) {
        if (!fill(4, timeout)) {
            return std::nullopt;
        }
        const uint32_t size = readBe32(0);
        if (!fill(4 + size, timeout)) {
            return std::nullopt;
        }
        std::vector<std::pair<uint64_t, std::string>> events;
        for (size_t pos = 4; pos < 4 + size;) {
            const uint32_t itemSize = readBe32(pos);
            const std::string item = pending.substr(pos + 4, itemSize);
            const size_t space = item.find(' ');
            events.emplace_back(std::stoull(item.substr(0, space)), item.substr(space + 1));
            pos += 4 + itemSize;
        }
        pending.erase(0, 4 + size);
        return events;
    }

    /// The next line an observer gets (empty for a heartbeat), or nullopt if none came within `timeout` or the link closed.
    std::optional<std::string> line(std::chrono::milliseconds timeout = std::chrono::seconds(5)) {
        while (pending.find('\n') == std::string::npos) {
            if (!fill(pending.size() + 1, timeout)) {
                return std::nullopt;
            }
        }
        std::string text = pending.substr(0, pending.find('\n'));
        pending.erase(0, text.size() + 1);
        return text;
    }

    /// The next event of an observer, skipping the heartbeats, which would hide an event that never comes.
    nlohmann::json event() {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        std::optional<std::string> text;
        do {
            REQUIRE(std::chrono::steady_clock::now() < deadline);
            text = line(std::chrono::seconds(20)); // a busy computer can take more than 5 s to prepare 16 MB of events
            REQUIRE(text.has_value());
        } while (text->empty());
        return nlohmann::json::parse(*text);
    }

    /// True once the server closes the link, whatever it sends before.
    bool closes() {
        for (int lines = 0; lines < 100000; lines++) {
            if (!line()) {
                return true;
            }
        }
        return false;
    }

    /// The next `n` raw bytes (the snapshot of a full sync).
    std::string raw(size_t n) {
        REQUIRE(fill(n, std::chrono::seconds(10)));
        std::string bytes = pending.substr(0, n);
        pending.erase(0, n);
        return bytes;
    }

    /// The next `count` events, skipping the heartbeats.
    std::vector<std::pair<uint64_t, std::string>> events(size_t count) {
        std::vector<std::pair<uint64_t, std::string>> all;
        while (all.size() < count) {
            auto frame = nextFrame(std::chrono::seconds(5));
            REQUIRE(frame.has_value());
            all.insert(all.end(), frame->begin(), frame->end());
        }
        return all;
    }

private:
    uint32_t readBe32(size_t pos) const {
        uint32_t v;
        std::memcpy(&v, pending.data() + pos, 4);
        return ntohl(v);
    }

    /// Reads until `pending` holds `n` bytes. @return false on timeout or when the link closes.
    bool fill(size_t n, std::chrono::milliseconds timeout) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (pending.size() < n) {
            char buf[65536];
            bool done = false;
            std::error_code error;
            size_t got = 0;
            sock.async_read_some(asio::buffer(buf), [&](std::error_code ec, std::size_t length) {
                done = true;
                error = ec;
                got = length;
            });
            ctx.restart();
            ctx.run_until(deadline);
            if (!done) {
                sock.cancel();
                ctx.restart();
                ctx.run();
                return false;
            }
            if (error) {
                return false;
            }
            pending.append(buf, got);
        }
        return true;
    }
};

/// A replica link streaming from the next write of the primary.
static void startStreaming(ZestDB& db, ReplicaClient& r, uint64_t fromSeq) {
    REQUIRE(r.request("Authorization: repl." + sha256("replp")).find(codeOf(ResultType::Code::Success)) != std::string::npos);
    auto reply = nlohmann::json::parse(r.request(std::format("replicate {} {}", db.getHistoryId(), fromSeq)));
    REQUIRE(reply["response"]["mode"] == "stream");
}

TEST_CASE_METHOD(SessionFixture, "The primary streams its writes to a replica, in order", "[session][replication]") {
    db->startReplicationLog();
    const uint64_t from = db->getReplicationLog().nextSeq();
    ReplicaClient r;
    startStreaming(*db, r, from);

    REQUIRE(db->execCmd(R"(s a "1")").code == ResultType::Code::Success);
    REQUIRE(db->execCmd("incr n 2").code == ResultType::Code::Success);
    REQUIRE(db->execCmd("d a").code == ResultType::Code::Success);

    auto events = r.events(3);
    REQUIRE(events.size() == 3);
    REQUIRE(events[0] == std::pair<uint64_t, std::string>{ from, R"(s a "1")" });
    REQUIRE(events[1] == std::pair<uint64_t, std::string>{ from + 1, R"(s n "2")" });
    REQUIRE(events[2] == std::pair<uint64_t, std::string>{ from + 2, "d a" });
}

TEST_CASE_METHOD(SessionFixture, "A replica that reconnects gets the writes it missed, over several frames", "[session][replication]") {
    db->startReplicationLog();
    const uint64_t from = db->getReplicationLog().nextSeq();
    for (int i = 0; i < 3000; i++) {
        REQUIRE(db->execCmd(std::format(R"(s k{} "v")", i), Role::Write, false).code == ResultType::Code::Success);
    }
    // Synced here, or the group commit of the next request would, within the client's timeout: slow on Windows runners
    REQUIRE(db->syncWAL());
    ReplicaClient r;
    startStreaming(*db, r, from);
    auto events = r.events(3000);
    REQUIRE(events.size() == 3000);
    for (size_t i = 0; i < events.size(); i++) {
        REQUIRE(events[i].first == from + i);
    }
    REQUIRE(events.back().second == R"(s k2999 "v")");
}

TEST_CASE_METHOD(SessionFixture, "An idle replication link gets heartbeats", "[session][replication]") {
    db->startReplicationLog();
    ReplicaClient r;
    startStreaming(*db, r, db->getReplicationLog().nextSeq());
    auto frame = r.nextFrame(std::chrono::milliseconds(2500));
    REQUIRE(frame.has_value());
    REQUIRE(frame->empty());

    // The replica sends nothing on its link: a request, even a second `replicate`, closes it
    const std::string cmd = "replicate - 0";
    asio::write(r.sock, asio::buffer(be32(static_cast<uint32_t>(cmd.size() + 4)) + be32(static_cast<uint32_t>(cmd.size())) + cmd));
    bool closed = false;
    for (int frames = 0; frames < 20 && !closed; frames++) {
        closed = !r.nextFrame(std::chrono::seconds(3)).has_value();
    }
    REQUIRE(closed);
}

TEST_CASE_METHOD(SessionFixture, "A replica that falls more than historySize writes behind is disconnected", "[session][replication]") {
    db->startReplicationLog();
    ReplicaClient r;
    startStreaming(*db, r, db->getReplicationLog().nextSeq());
    // The replica reads nothing meanwhile: its socket fills up, and the log (5000 events) moves past its cursor
    const std::string value(9000, 'x');
    for (int i = 0; i < 7000; i++) {
        REQUIRE(db->execCmd(std::format(R"(s big{} "{}")", i, value), Role::Write, false).code == ResultType::Code::Success);
    }
    bool closed = false;
    for (int frames = 0; frames < 10000 && !closed; frames++) {
        closed = !r.nextFrame(std::chrono::seconds(5)).has_value();
    }
    REQUIRE(closed);
}

TEST_CASE_METHOD(SessionFixture, "A new replica gets a snapshot, then the writes made after it", "[session][replication]") {
    REQUIRE(db->execCmd(R"(s before "1")").code == ResultType::Code::Success);
    ReplicaClient r;
    REQUIRE(r.request("Authorization: repl." + sha256("replp")).find(codeOf(ResultType::Code::Success)) != std::string::npos);
    REQUIRE(nlohmann::json::parse(r.request("replicate - 0"))["response"]["mode"] == "fullsync");

    auto header = r.nextFrame(std::chrono::seconds(10));
    REQUIRE(header.has_value());
    REQUIRE(header->size() == 1);
    const auto [seq, item] = header->front();
    REQUIRE(item.starts_with("snapshot "));
    const std::string zip = r.raw(std::stoull(item.substr(9)));

    const fs::path zipPath = testDir / "received.zip";
    std::ofstream(zipPath, std::ios::binary) << zip;
    libzippp::ZipArchive archive(zipPath.string());
    REQUIRE(archive.open(libzippp::ZipArchive::ReadOnly));
    size_t shardFiles = 0;
    for (const auto& entry : archive.getEntries()) {
        shardFiles += entry.getName().starts_with("shards/");
    }
    archive.close();
    REQUIRE(shardFiles > 0);

    // Then the stream, from the first write the snapshot does not hold
    REQUIRE(db->execCmd(R"(s after "2")").code == ResultType::Code::Success);
    auto events = r.events(1);
    REQUIRE(events.front() == std::pair<uint64_t, std::string>{ seq, R"(s after "2")" });
    REQUIRE(fs::is_empty(testDir / "archive" / ".replication"));
}

TEST_CASE_METHOD(SessionFixture, "A restore on the primary starts a new history and closes the replication links", "[session][replication]") {
    db->startReplicationLog();
    ReplicaClient r;
    startStreaming(*db, r, db->getReplicationLog().nextSeq());
    const std::string before = db->getHistoryId();

    REQUIRE(db->execCmd("save", Role::Admin).code == ResultType::Code::Success);
    const std::string zipname = nlohmann::json::parse(db->execCmd("lsaves", Role::Admin).response).at(0);
    REQUIRE(db->execCmd("restore " + zipname, Role::Admin).code == ResultType::Code::Success);
    REQUIRE(db->getHistoryId() != before);

    bool closed = false;
    for (int frames = 0; frames < 20 && !closed; frames++) {
        closed = !r.nextFrame(std::chrono::seconds(3)).has_value();
    }
    REQUIRE(closed);
}

/// A client logged in with the read role, observing `what`.
static void startObserving(ReplicaClient& c, const std::string& what) {
    REQUIRE(c.request("Authorization: reader." + sha256("readerr")).find(codeOf(ResultType::Code::Success)) != std::string::npos);
    REQUIRE(c.request("observe " + what).find(codeOf(ResultType::Code::Success)) != std::string::npos);
}

TEST_CASE_METHOD(SessionFixture, "An observer gets the writes of the matching keys, in order", "[session][observe]") {
    REQUIRE(db->execCmd(R"(s s:0 "before")").code == ResultType::Code::Success);
    ReplicaClient all;
    startObserving(all, "sw s:");
    ReplicaClient dels;
    startObserving(dels, "eq s:2 on del");

    for (const char* cmd : { R"(s s:1 "1")", R"(s other "x")", "incr s:1 4", R"(setex s:2 100 "b")", "expire s:1 50", R"(cas s:1 "5" "6")", R"(sb sw s:1 "z")", "db eq s:2", "d missing" }) {
        db->execCmd(cmd);
    }
    uint64_t last = 0;
    for (const auto& [key, value] : std::vector<std::pair<std::string, std::string>>{ { "s:1", "1" }, { "s:1", "5" }, { "s:2", "b" }, { "s:1", "6" }, { "s:1", "z" } }) {
        const auto e = all.event();
        REQUIRE(e["event"] == "set");
        REQUIRE(e["key"] == key);
        REQUIRE(e["value"] == value);
        REQUIRE(e["seq"] > last);
        last = e["seq"];
    }
    const auto deleted = all.event();
    db->execCmd("multi\nset s:3 \"3\"\nset other \"x\"\ndel s:3");
    const auto created = all.event();
    REQUIRE(created["key"] == "s:3");
    REQUIRE(created["value"] == "3");
    const auto gone = all.event();
    REQUIRE(gone["event"] == "del");
    REQUIRE(gone["seq"] == created["seq"]);
    REQUIRE(deleted["event"] == "del");
    REQUIRE(deleted["key"] == "s:2");
    REQUIRE_FALSE(deleted.contains("value"));
    REQUIRE(dels.event() == deleted);

    // Not replicas: `info` must not count them as such
    REQUIRE(nlohmann::json::parse(db->execCmd("info").response)["replication"]["replicas"] == 0);
}

TEST_CASE_METHOD(SessionFixture, "A connection is limited to its user's prefix, observe included", "[session][prefix]") {
    db->execCmd(R"(s app2:k "secret")");
    Client c;
    REQUIRE(login(c, "tenant", "t").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    REQUIRE(c.send("g app2:k").find(codeOf(ResultType::Code::PermissionDenied)) != std::string::npos);
    REQUIRE(c.send(R"(s app1:k "v")").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    REQUIRE(c.send("keys").find(R"(["app1:k"])") != std::string::npos);

    ReplicaClient observer;
    REQUIRE(observer.request("Authorization: tenant." + sha256("tenantt")).find(codeOf(ResultType::Code::Success)) != std::string::npos);
    REQUIRE(observer.request("observe re .*").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    db->execCmd("multi\nset app2:k \"secret2\"\nset app1:seen \"1\"\ndel app2:k");
    db->execCmd("d app1:seen");
    REQUIRE(observer.event()["key"] == "app1:seen");
    const auto deleted = observer.event();
    REQUIRE(deleted["event"] == "del");
    REQUIRE(deleted["key"] == "app1:seen");

    // New keys apply to every connection: those of the user are closed, the observer first of all
    writeConfig(true, "app3:");
    REQUIRE(db->execCmd("reload").code == ResultType::Code::Success);
    REQUIRE(observer.closes());
    Client again;
    REQUIRE(login(again, "tenant", "t").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    REQUIRE(again.send("g app1:k").find(codeOf(ResultType::Code::PermissionDenied)) != std::string::npos);
    REQUIRE(again.send("g app3:k").find(codeOf(ResultType::Code::KeyNotFound)) != std::string::npos);
}

TEST_CASE_METHOD(SessionFixture, "The audit log names the user and the address", "[session][audit]") {
    Client root;
    login(root, "root", "r");
    root.send("gcfg");
    Client bob;
    login(bob, "bob", "bob");
    bob.send("clients");
    std::ifstream in(testDir / "audit.log");
    std::string first;
    std::string second;
    std::getline(in, first);
    std::getline(in, second);
    REQUIRE(first.ends_with(R"("user":"root","ip":"127.0.0.1","command":"gcfg","code":0})"));
    REQUIRE(second.ends_with(R"("user":"bob","ip":"127.0.0.1","command":"clients","code":301})"));
}

TEST_CASE_METHOD(SessionFixture, "clients lists the connections and closes one", "[session][clients]") {
    const auto list = [&] { return nlohmann::json::parse(db->execCmd("clients").response); };
    const auto idOf = [&](const std::string& kind, const nlohmann::json& user) {
        for (const auto& client : list()) {
            if (client["kind"] == kind && client["user"] == user) {
                return client["id"].get<uint64_t>();
            }
        }
        return uint64_t{ 0 };
    };
    REQUIRE(list().empty());

    Client root;
    REQUIRE(login(root, "root", "r").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    ReplicaClient observer;
    startObserving(observer, "sw k");
    ReplicaClient replica;
    REQUIRE(replica.request("Authorization: repl." + sha256("replp")).find(codeOf(ResultType::Code::Success)) != std::string::npos);
    REQUIRE(replica.request("replicate - 0").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    Client anonymous;
    for (int i = 0; i < 100 && list().size() < 4; i++) { // the server may not have accepted it yet
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    REQUIRE(root.send("clients").find("\"user\":\"root\"") != std::string::npos);
    const auto open = list();
    REQUIRE(db->execCmd("clients").affectedRows == static_cast<long long>(open.size()));
    REQUIRE(open.size() == 4);
    REQUIRE(open[0]["ip"] == "127.0.0.1");
    REQUIRE(open[0]["port"] > 0);
    REQUIRE(open[0]["age"] >= 0);
    REQUIRE(open[0]["id"] < open[1]["id"]);
    REQUIRE(idOf("client", "root") > 0);
    REQUIRE(idOf("client", nullptr) > 0);
    REQUIRE(idOf("replica", "repl") > 0);

    REQUIRE(root.send(std::format("clients kill {}", idOf("observer", "reader"))).find(codeOf(ResultType::Code::Success)) != std::string::npos);
    REQUIRE(observer.closes());
    for (int i = 0; i < 100 && idOf("observer", "reader") != 0; i++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    REQUIRE(list().size() == 3);
    REQUIRE(root.send("g k").find(codeOf(ResultType::Code::KeyNotFound)) != std::string::npos);
    REQUIRE(db->execCmd(std::format("clients kill {}", idOf("client", "root"))).code == ResultType::Code::Success);
    REQUIRE(root.send("g k").empty());

    for (const auto& [cmd, code] : std::vector<std::pair<std::string, ResultType::Code>>{
             { "clients kill 999999", ResultType::Code::ClientNotFound },
             { "clients kill bob", ResultType::Code::ClientNotFound },
             { "clients kill", ResultType::Code::MissingArguments },
             { "clients close 1", ResultType::Code::UnknownCommand },
         }) {
        INFO(cmd);
        REQUIRE(db->execCmd(cmd).code == code);
    }
    REQUIRE(db->execCmd("clients", Role::Write).code == ResultType::Code::PermissionDenied);
}

TEST_CASE_METHOD(SessionFixture, "Listing and closing connections while others come and go", "[session][clients]") {
    std::atomic<bool> done{ false };
    std::vector<std::thread> admins;
    for (int t = 0; t < 2; t++) {
        admins.emplace_back([&] {
            Client admin;
            login(admin, "root", "r");
            while (!done) {
                const auto reply = nlohmann::json::parse(admin.send("clients"), nullptr, false);
                if (reply.is_discarded()) {
                    return;
                }
                for (const auto& client : reply["response"]) {
                    if (client["user"] == "bob") {
                        admin.send(std::format("clients kill {}", client["id"].get<uint64_t>()));
                    }
                }
            }
        });
    }
    for (int i = 0; i < 60; i++) {
        Client c;
        login(c, "bob", "bob");
        c.send("s k \"v\""); // may be cut at any point
        c.send("g k");
    }
    done = true;
    for (auto& admin : admins) {
        admin.join();
    }
    REQUIRE(db->execCmd("g k").code == ResultType::Code::Success);
}

TEST_CASE_METHOD(SessionFixture, "An observer finds its key among thousands of other writes", "[session][observe]") {
    ReplicaClient c;
    startObserving(c, "eq wanted");
    for (int i = 0; i < 4000; i++) {
        REQUIRE(db->execCmd(std::format(R"(s k{} "v")", i), Role::Write, false).code == ResultType::Code::Success);
    }
    REQUIRE(db->execCmd(R"(s wanted "v")", Role::Write, false).code == ResultType::Code::Success);
    REQUIRE(c.event()["key"] == "wanted");
}

TEST_CASE_METHOD(SessionFixture, "An idle observer gets empty lines, outlives IdleTimeout and may send nothing", "[session][observe]") {
    ReplicaClient c;
    startObserving(c, "sw k");
    for (int i = 0; i < 4; i++) { // IdleTimeout is 2 s
        REQUIRE(c.line() == "");
    }
    REQUIRE(db->execCmd(R"(s k "v")").code == ResultType::Code::Success);
    REQUIRE(c.event()["key"] == "k");
    asio::write(c.sock, asio::buffer(be32(7) + be32(3) + "g k"));
    REQUIRE(c.closes());
}

TEST_CASE_METHOD(SessionFixture, "observe is refused without a valid pattern, or for a replica", "[session][observe]") {
    Client reader;
    REQUIRE(reader.send("Authorization: reader." + sha256("readerr")).find(codeOf(ResultType::Code::Success)) != std::string::npos);
    REQUIRE(reader.send("observe").find(codeOf(ResultType::Code::MissingArguments)) != std::string::npos);
    REQUIRE(reader.send("observe re (").find(codeOf(ResultType::Code::InvalidRegex)) != std::string::npos);
    REQUIRE_FALSE(db->getReplicationLog().active());
    REQUIRE(reader.send("count").find(codeOf(ResultType::Code::Success)) != std::string::npos); // still an ordinary session
    Client repl;
    REQUIRE(repl.send("Authorization: repl." + sha256("replp")).find(codeOf(ResultType::Code::Success)) != std::string::npos);
    REQUIRE(repl.send("observe sw a").find(codeOf(ResultType::Code::PermissionDenied)) != std::string::npos);
}

/// The `response` of an `observe`, or of a refused one its code.
static nlohmann::json observeReply(ReplicaClient& c, const std::string& what) {
    const std::string cmd = "observe " + what;
    asio::write(c.sock, asio::buffer(be32(static_cast<uint32_t>(cmd.size() + 4)) + be32(static_cast<uint32_t>(cmd.size())) + cmd));
    std::string line;
    do { // the events and the heartbeats sent before it
        line = c.line().value();
    } while (line.find("\"code\"") == std::string::npos);
    const auto reply = nlohmann::json::parse(line);
    return reply["code"] == 0 ? reply["response"] : reply["code"];
}

static void loginReader(ReplicaClient& c) {
    REQUIRE(c.request("Authorization: reader." + sha256("readerr")).find(codeOf(ResultType::Code::Success)) != std::string::npos);
}

TEST_CASE_METHOD(SessionFixture, "An observer that asks for it is told when a key expires", "[session][observe]") {
    db->execCmd("setexat s:before " + std::to_string(nowMs() + 1500) + " \"v\"");
    auto c = std::make_unique<ReplicaClient>();
    startObserving(*c, "sw s: on set expire");
    db->execCmd("setexat s:after " + std::to_string(nowMs() + 1700) + " \"v\"");
    const auto created = c->event();
    REQUIRE(created["event"] == "set");
    const auto first = c->event();
    REQUIRE(first["event"] == "expire");
    REQUIRE(first["key"] == "s:before");
    REQUIRE_FALSE(first.contains("value"));
    REQUIRE(db->execCmd("exists s:before").response == "false");
    const auto second = c->event();
    REQUIRE(second["key"] == "s:after");
    REQUIRE(second["seq"] > first["seq"]);

    // A restore changes every date: the next observer has those of the restored data. The key must not expire before that
    // observer comes, and a busy machine can take more than 10 s until then: it starts over with more time
    for (uint64_t ttl = 8000;; ttl *= 2) {
        REQUIRE(ttl <= 32000);
        REQUIRE(db->execCmd("setexat s:saved " + std::to_string(nowMs() + ttl) + " \"v\"").code == ResultType::Code::Success);
        REQUIRE(db->execCmd("save", Role::Admin).code == ResultType::Code::Success);
        REQUIRE(db->execCmd("setexat s:lost " + std::to_string(nowMs() + 2000) + " \"v\"").code == ResultType::Code::Success);
        const std::string zipname = nlohmann::json::parse(db->execCmd("lsaves", Role::Admin).response).back();
        REQUIRE(db->execCmd("restore " + zipname, Role::Admin).code == ResultType::Code::Success);
        REQUIRE(c->closes());
        c = std::make_unique<ReplicaClient>();
        startObserving(*c, "sw s: on expire");
        if (db->execCmd("exists s:saved").response == "true") {
            break;
        }
    }
    REQUIRE(c->event()["key"] == "s:saved");
}

TEST_CASE_METHOD(SessionFixture, "A connection takes several observe, at once or later", "[session][observe]") {
    ReplicaClient c;
    loginReader(c);
    std::string payload;
    for (const std::string cmd : { "observe sw a", "observe ew z on del" }) {
        payload += be32(static_cast<uint32_t>(cmd.size())) + cmd;
    }
    asio::write(c.sock, asio::buffer(be32(static_cast<uint32_t>(payload.size())) + payload));
    REQUIRE(c.line()->find(codeOf(ResultType::Code::Success)) != std::string::npos);
    REQUIRE(c.line() == "\r");
    REQUIRE(c.line()->find(codeOf(ResultType::Code::Success)) != std::string::npos);

    for (const char* cmd : { R"(s az "1")", R"(s bz "2")", R"(s c "3")", "d bz", "d az" }) {
        REQUIRE(db->execCmd(cmd).code == ResultType::Code::Success);
    }
    REQUIRE(c.event()["key"] == "az");
    REQUIRE(c.event()["key"] == "bz");
    const auto both = c.event(); // both want it: sent once
    REQUIRE(both["key"] == "az");
    REQUIRE(both["event"] == "del");

    REQUIRE(observeReply(c, "re (") == static_cast<int>(ResultType::Code::InvalidRegex)); // refused, the others go on
    REQUIRE(observeReply(c, "eq c").contains("nextSeq"));
    REQUIRE(db->execCmd(R"(s c "4")").code == ResultType::Code::Success);
    REQUIRE(c.event()["value"] == "4");
    REQUIRE(db->execCmd(R"(s a "5")").code == ResultType::Code::Success);
    REQUIRE(c.event()["value"] == "5");

    for (int i = 3; i < 64; i++) {
        REQUIRE(observeReply(c, std::format("eq k{}", i)).contains("nextSeq"));
    }
    REQUIRE(observeReply(c, "eq k64") == static_cast<int>(ResultType::Code::PayloadTooLarge));
}

TEST_CASE_METHOD(SessionFixture, "An observer resumes from a sequence number", "[session][observe]") {
    std::string history;
    uint64_t next = 0;
    {
        ReplicaClient c;
        loginReader(c);
        const auto reply = observeReply(c, "sw k");
        history = reply["historyId"];
        next = reply["nextSeq"];
        REQUIRE(history == db->getHistoryId());
    }
    for (int i = 0; i < 4000; i++) { // historySize is 5000
        REQUIRE(db->execCmd(std::format(R"(s {}{} "v")", i % 2 == 0 ? "k" : "other", i), Role::Write, false).code == ResultType::Code::Success);
    }
    REQUIRE(db->syncWAL());

    ReplicaClient live; // keeps the hub of one of the threads at the end of the log
    startObserving(live, "sw k");
    std::vector<std::unique_ptr<ReplicaClient>> resumed;
    for (unsigned int i = 0; i < std::thread::hardware_concurrency() + 1; i++) { // one of them on the thread of `live`
        resumed.push_back(std::make_unique<ReplicaClient>());
        loginReader(*resumed.back());
        REQUIRE(observeReply(*resumed.back(), std::format("sw k from {} {}", history, next + 10)).contains("nextSeq"));
    }
    REQUIRE(db->execCmd(R"(s k-last "v")").code == ResultType::Code::Success);
    for (const auto& c : resumed) {
        for (int i = 10; i < 4000; i += 2) {
            const auto e = c->event();
            REQUIRE(e["key"] == std::format("k{}", i));
            REQUIRE(e["seq"] == next + static_cast<uint64_t>(i));
        }
        REQUIRE(c->event()["key"] == "k-last");
    }
    REQUIRE(live.event()["key"] == "k-last");

    // On an open link, the new `observe` gets the old events and the others only the new ones
    ReplicaClient& c = *resumed.front();
    REQUIRE(observeReply(c, std::format("eq other1 from {} {}", history, next)).contains("nextSeq"));
    REQUIRE(c.event()["key"] == "other1");
    REQUIRE(db->execCmd(R"(s k-again "v")").code == ResultType::Code::Success);
    REQUIRE(c.event()["key"] == "k-again");

    const int lost = static_cast<int>(ResultType::Code::HistoryLost);
    REQUIRE(observeReply(c, std::format("sw k from other {}", next)) == lost);
    REQUIRE(observeReply(c, std::format("sw k from {} {}", history, next + 100000)) == lost);
    REQUIRE(observeReply(c, std::format("sw k on expire from {} {}", history, next)) == lost); // nobody asked for the expiries then
    for (int i = 0; i < 2000; i++) {
        REQUIRE(db->execCmd(R"(s filler "v")", Role::Write, false).code == ResultType::Code::Success);
    }
    ReplicaClient late;
    loginReader(late);
    REQUIRE(observeReply(late, std::format("sw k from {} {}", history, next)) == lost);
    REQUIRE(late.request("count").find(codeOf(ResultType::Code::Success)) != std::string::npos); // still an ordinary session
}

TEST_CASE_METHOD(SessionFixture, "An observer that resumes gets more events than a client may leave unread", "[session][observe]") {
    db->startReplicationLog();
    const uint64_t next = db->getReplicationLog().nextSeq();
    const std::string value(9000, 'x');
    for (int i = 0; i < 4500; i++) { // 40 MB
        REQUIRE(db->execCmd(std::format(R"(s k{} "{}")", i, value), Role::Write, false).code == ResultType::Code::Success);
    }
    REQUIRE(db->syncWAL());
    ReplicaClient c;
    loginReader(c);
    REQUIRE(observeReply(c, std::format("sw k from {} {}", db->getHistoryId(), next)).contains("nextSeq"));
    std::this_thread::sleep_for(std::chrono::milliseconds(500)); // the client is slow to start reading
    for (int i = 0; i < 4500; i++) {
        REQUIRE(c.event()["seq"] == next + static_cast<uint64_t>(i));
    }
}

TEST_CASE_METHOD(SessionFixture, "An expiry only moves the position of a replica", "[session][replication]") {
    const uint64_t from = db->startExpiryEvents();
    ReplicaClient r;
    startStreaming(*db, r, from);
    REQUIRE(db->execCmd("setexat k " + std::to_string(nowMs() + 200) + " \"v\"").code == ResultType::Code::Success);
    REQUIRE(r.events(1).front().first == from);
    REQUIRE(r.events(1).front() == std::pair<uint64_t, std::string>{ from + 1, "exists k" });
}

TEST_CASE_METHOD(SessionFixture, "An observer that falls more than historySize writes behind is disconnected", "[session][observe]") {
    ReplicaClient c;
    startObserving(c, "sw big");
    const std::string value(9000, 'x');
    for (int i = 0; i < 7000; i++) {
        REQUIRE(db->execCmd(std::format(R"(s big{} "{}")", i, value), Role::Write, false).code == ResultType::Code::Success);
    }
    REQUIRE(c.closes());
}

TEST_CASE_METHOD(SessionFixture, "A restore and a deleted user close the observers", "[session][observe]") {
    ReplicaClient c;
    startObserving(c, "sw k");
    REQUIRE(db->execCmd("save", Role::Admin).code == ResultType::Code::Success);
    const std::string zipname = nlohmann::json::parse(db->execCmd("lsaves", Role::Admin).response).at(0);
    REQUIRE(db->execCmd("restore " + zipname, Role::Admin).code == ResultType::Code::Success);
    REQUIRE(c.closes());

    ReplicaClient again;
    startObserving(again, "sw k");
    REQUIRE(db->execCmd(R"(s k "v")").code == ResultType::Code::Success);
    REQUIRE(again.event()["key"] == "k");
    REQUIRE(db->execCmd("user del reader", Role::Admin).code == ResultType::Code::Success);
    REQUIRE(again.closes());
}

TEST_CASE_METHOD(SessionFixture, "A command length that overflows 32 bits is a malformed batch", "[session]") {
    Client c;
    REQUIRE(login(c, "reader", "r").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    // 4 + 0xFFFFFFFC wraps to 0: the session read the same command forever
    REQUIRE(c.sendRaw(be32(4) + be32(0xFFFFFFFC)).find(codeOf(ResultType::Code::MalformedBatch)) != std::string::npos);
    REQUIRE(c.send("exists k").find(codeOf(ResultType::Code::Success)) != std::string::npos);
}

TEST_CASE_METHOD(SessionFixture, "The failures of an unknown user name are not kept", "[session][auth]") {
    const std::string name(100000, 'x');
    for (int i = 0; i < 10; i++) {
        db->recordAuthResult(name, "10.0.0.1", false);
    }
    REQUIRE(db->authAllowed(name, "10.0.0.1")); // no entry: the memory it would take has no other bound than the attempts
}

TEST_CASE_METHOD(SessionFixture, "A client that does not read its replies stops being served, not remembered", "[session]") {
    constexpr int BATCHES = 12;
    REQUIRE(db->execCmd(std::format("s big \"{}\"", std::string(9000, 'x'))).code == ResultType::Code::Success);
    Client c;
    REQUIRE(login(c, "bob", "bob").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    std::string payload; // about 9 MB of replies
    for (int i = 0; i < 1000; i++) {
        payload += be32(5) + "g big";
    }
    payload += be32(6) + "incr n";
    for (int i = 0; i < BATCHES; i++) {
        asio::write(c.sock, asio::buffer(be32(static_cast<uint32_t>(payload.size())) + payload));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    REQUIRE(db->execCmd("g n").response != std::to_string(BATCHES)); // no value yet if the build is slow

    // Once it reads, it gets every reply
    std::string buf(1 << 20, '\0');
    for (std::ptrdiff_t lines = 0; lines < BATCHES * 2001;) { // two line breaks between two replies, one at the end of a batch
        const size_t got = c.sock.read_some(asio::buffer(buf));
        lines += std::count(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(got), '\n');
    }
    REQUIRE(db->execCmd("g n").response == std::to_string(BATCHES));
}

TEST_CASE_METHOD(SessionFixture, "A batch stops once its replies are too large", "[session]") {
    REQUIRE(db->execCmd(std::format("s big \"{}\"", std::string(9900, 'x'))).code == ResultType::Code::Success);
    Client c;
    REQUIRE(login(c, "bob", "bob").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    std::string payload;
    for (int i = 0; i < 8000; i++) { // 79 MB of replies
        payload += be32(5) + "g big";
    }
    payload += be32(10) + "s last \"1\"";
    asio::write(c.sock, asio::buffer(be32(static_cast<uint32_t>(payload.size())) + payload));
    std::string reply;
    std::string buf(1 << 20, '\0');
    while (!reply.ends_with("}\n")) { // "}\r\n\r\n" for every reply but the last
        reply.append(buf, 0, c.sock.read_some(asio::buffer(buf)));
    }
    // Before the checks, which are slow with the sanitizers: the server closes an idle session after 2 s
    REQUIRE(c.send("exists big").find("true") != std::string::npos);
    REQUIRE(reply.size() < 70'000'000);
    REQUIRE(Client::countOf(reply, "\"code\":") == 8001); // the clients wait for one reply per command
    REQUIRE(reply.ends_with(ZestDB::responseToJson({ ResultType::Code::PayloadTooLarge }) + "\n"));
    REQUIRE(db->execCmd("exists last").response == "false");
}

TEST_CASE_METHOD(SessionFixture, "A replica that loses its role loses its link", "[session][replication]") {
    Client c;
    REQUIRE(login(c, "repl", "p").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    REQUIRE(c.send("replicate - 0").find("fullsync") != std::string::npos);
    REQUIRE(db->execCmd("user role repl read").code == ResultType::Code::Success);
    std::string buf(1 << 20, '\0');
    std::error_code ec;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!ec && std::chrono::steady_clock::now() < deadline) {
        static_cast<void>(c.sock.read_some(asio::buffer(buf), ec)); // the snapshot, the heartbeats, then the end
    }
    REQUIRE(ec);
}

TEST_CASE_METHOD(SessionFixture, "The reply to a request sent in advance does not wait for the client", "[session]") {
    Client c;
    REQUIRE(login(c, "bob", "bob").find(codeOf(ResultType::Code::Success)) != std::string::npos);
    const std::string request = be32(7) + be32(3) + "g k";
    std::vector<std::chrono::steady_clock::duration> times;
    for (int i = 0; i < 41; i++) {
        const auto start = std::chrono::steady_clock::now();
        asio::write(c.sock, asio::buffer(request + request));
        std::string replies;
        while (std::ranges::count(replies, '\n') < 2) {
            char buf[1024];
            replies.append(buf, c.sock.read_some(asio::buffer(buf)));
        }
        times.push_back(std::chrono::steady_clock::now() - start);
    }
    std::ranges::sort(times);
    REQUIRE(times[20] < std::chrono::milliseconds(30)); // the delayed acknowledgement of the first one takes 40 ms on Linux
}

static void waitUntilNoClient(ZestDB& db) {
    for (int i = 0; i < 1000 && db.execCmd("clients", Role::Admin).response != "[]"; i++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

TEST_CASE_METHOD(SessionFixture, "The replication log stops once nobody has used it for long", "[session][observe]") {
    const std::string what = "sw k on set expire";
    uint64_t next = 0;
    {
        ReplicaClient c;
        loginReader(c);
        next = observeReply(c, what)["nextSeq"];
        db->stopIdleReplicationLog(std::chrono::seconds(0));
        REQUIRE(db->getReplicationLog().active()); // it is in use
    }
    waitUntilNoClient(*db);
    db->stopIdleReplicationLog(std::chrono::hours(1));
    REQUIRE(db->getReplicationLog().active());
    db->stopIdleReplicationLog(std::chrono::seconds(0));
    REQUIRE_FALSE(db->getReplicationLog().active());

    // It starts again with the next observer, which cannot resume even without a write: expiries may be missing
    ReplicaClient late;
    loginReader(late);
    REQUIRE(observeReply(late, std::format("{} from {} {}", what, db->getHistoryId(), next)) == 214);
    REQUIRE(observeReply(late, what)["nextSeq"] > next);
    REQUIRE(db->execCmd(R"(setex k:new 1 "v")").code == ResultType::Code::Success);
    REQUIRE(late.event()["event"] == "set");
    REQUIRE(late.event()["event"] == "expire");
}

TEST_CASE_METHOD(SessionFixture, "An observer follows the writes after the replication log stopped and started again", "[session][observe]") {
    {
        ReplicaClient first;
        loginReader(first);
        observeReply(first, "sw k");
        REQUIRE(db->execCmd(R"(s k1 "v")").code == ResultType::Code::Success);
        REQUIRE(first.event()["key"] == "k1");
        std::this_thread::sleep_for(std::chrono::milliseconds(50)); // so that its thread waits for a write when it leaves
    }
    waitUntilNoClient(*db);
    db->stopIdleReplicationLog(std::chrono::seconds(0));
    REQUIRE_FALSE(db->getReplicationLog().active());
    REQUIRE(db->execCmd("del k1").code == ResultType::Code::Success);

    skipOtherThreads(); // the thread of the first observer still follows the log from where it was
    ReplicaClient second;
    loginReader(second);
    observeReply(second, "sw k");
    REQUIRE(db->execCmd(R"(s k2 "v")").code == ResultType::Code::Success);
    REQUIRE(second.event()["key"] == "k2");
}
