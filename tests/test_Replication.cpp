#include <catch2/catch_all.hpp>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <memory>
#include <thread>
#include <vector>

#include "ZestDB.hpp"
#include "lib/httplib.hpp"
#include "lib/json.hpp"

using namespace Zest;
namespace fs = std::filesystem;

namespace {
    /// One instance with its own folder, which survives a restart.
    class Node {
    public:
        fs::path dir;
        std::unique_ptr<ZestDB> db;
        std::vector<std::thread> ioThreads;

        Node(const fs::path& folder, unsigned short port, const std::string& replication, const std::string& extra = "")
            : dir(folder) {
            fs::create_directories(dir);
            std::ofstream cfg(dir / "config.yaml");
            cfg << extra;
            cfg << "DbPath: " << (dir / "db").string() << "\n";
            cfg << "DBPort: " << port << "\n";
            cfg << "WebPort: " << port + 1 << "\n";
            cfg << "ArchiveStoragePath: " << (dir / "archive").string() << "\n";
            cfg << "AutoArchiveSaving: false\n";
            cfg << "users:\n";
            cfg << "  - user: repl\n";
            cfg << "    role: replica\n";
            cfg << "    password: p\n";
            cfg << "replication:\n" << replication;
        }

        ~Node() {
            this->stop();
        }

        void start() {
            this->db = std::make_unique<ZestDB>(this->dir);
            for (int i = 0; i < 2; i++) {
                this->ioThreads.emplace_back([this] { this->db->ioContext().run(); });
            }
        }

        void stop() {
            if (!this->db) {
                return;
            }
            this->db->stop();
            for (auto& t : this->ioThreads) {
                t.join();
            }
            this->ioThreads.clear();
            this->db.reset();
        }

        /// True once `get key` answers a response holding `value`, within 20 s.
        bool eventuallyHas(const std::string& key, const std::string& value) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
            while (std::chrono::steady_clock::now() < deadline) {
                const ResultType r = this->db->execCmd("g " + key);
                if (r.code == ResultType::Code::Success && r.response.find(value) != std::string::npos) {
                    return true;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            return false;
        }
    };
} // namespace

TEST_CASE("A replica follows its primary across restarts of both", "[replication][e2e]") {
    const fs::path root = fs::temp_directory_path() / "zestdb_test_replication";
    fs::remove_all(root);
    {
        Node primary(root / "primary", 29631, "  historySize: 1000\n");
        Node replica(root / "replica", 29633, "  role: replica\n  primary: 127.0.0.1:29631\n  user: repl\n  password: p\n");
        primary.start();
        replica.start();

        // Neither runs on a replica, which gets what they write from its primary
        REQUIRE(replica.db
                    ->loadScript("own", R"lua(
            zest.register_schedule("tick", 1, function() zest.set("own", "1") end)
            zest.register_trigger{ name = "gone", phase = "after", event = "expire", fn = function() zest.set("own", "1") end }
        )lua")
                    .code == ResultType::Code::Success);

        REQUIRE(primary.db->execCmd(R"(s a "one")").code == ResultType::Code::Success);
        CHECK(replica.eventuallyHas("a", "one"));
        REQUIRE(replica.db->getReplicator() != nullptr);
        CHECK(replica.db->getReplicator()->connected());

        std::thread http([&replica] { replica.db->httpServer().listen("127.0.0.1", 29634); });
        replica.db->httpServer().wait_until_ready();
        const auto ready = httplib::Client("127.0.0.1", 29634).Get("/ready");
        replica.db->httpServer().stop();
        http.join();
        REQUIRE(ready);
        CHECK(ready->status == 200);
        CHECK(ready->body == R"({"connected":true,"role":"replica","status":"ok"})");

        // A transaction arrives whole
        REQUIRE(primary.db->execCmd("multi\ncheck a \"one\"\nset m1 \"1\"\nsetex m2 100 \"x\ny\"\ndel a\nset a \"one\"").code == ResultType::Code::Success);
        CHECK(replica.eventuallyHas("m1", "1"));
        CHECK(replica.eventuallyHas("m2", "x\ny"));
        CHECK(replica.eventuallyHas("a", "one"));
        CHECK(replica.db->execCmd("multi\nset a \"two\"").code == ResultType::Code::ReplicaReadOnly);

        // The replica resumes from its saved position
        replica.stop();
        REQUIRE(primary.db->execCmd(R"(s b "two")").code == ResultType::Code::Success);
        replica.start();
        CHECK(replica.eventuallyHas("b", "two"));
        CHECK(replica.eventuallyHas("a", "one"));

        // A restarted primary has a new history: the replica gets a full sync
        primary.stop();
        primary.start();
        REQUIRE(primary.db->execCmd(R"(s c "three")").code == ResultType::Code::Success);
        CHECK(replica.eventuallyHas("c", "three"));
        CHECK(replica.eventuallyHas("a", "one"));
        CHECK(replica.eventuallyHas("b", "two"));

        // The writes a replica applies reach its own observers
        replica.db->startReplicationLog();
        const uint64_t from = replica.db->getReplicationLog().nextSeq();
        REQUIRE(primary.db->execCmd(R"(s observed "v")").code == ResultType::Code::Success);
        CHECK(replica.eventuallyHas("observed", "v"));
        std::vector<ReplicationEvent> events;
        // Readable a moment before it is logged
        for (int i = 0; i < 100 && events.empty(); i++) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            REQUIRE(replica.db->getReplicationLog().since(from, events, 10));
        }
        REQUIRE(events.size() == 1);
        CHECK(events[0].cmd == R"(s observed "v")");

        // It logs the expiries itself, and those of the primary do not make it look late
        primary.db->startExpiryEvents();
        const uint64_t since = replica.db->startExpiryEvents();
        REQUIRE(primary.db->execCmd("setexat session " + std::to_string(nowMs() + 1000) + " \"v\"").code == ResultType::Code::Success);
        events.clear();
        for (int i = 0; i < 500 && events.size() < 2; i++) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            events.clear();
            REQUIRE(replica.db->getReplicationLog().since(since, events, 10));
        }
        REQUIRE(events.size() == 2);
        CHECK(events[1].cmd == "expired session");
        for (int i = 0; i < 250 && replica.db->getReplicator()->nextSeq() != primary.db->primaryNextSeq(); i++) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        CHECK(replica.db->getReplicator()->nextSeq() == primary.db->primaryNextSeq());
        CHECK(replica.db->get("own").code == ResultType::Code::KeyNotFound);

        REQUIRE(primary.db->execCmd("d a").code == ResultType::Code::Success);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (replica.db->execCmd("g a").code != ResultType::Code::KeyNotFound && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        CHECK(replica.db->execCmd("g a").code == ResultType::Code::KeyNotFound);
    }
    fs::remove_all(root);
}

TEST_CASE("A replica refuses its clients' writes", "[replication][e2e]") {
    const fs::path root = fs::temp_directory_path() / "zestdb_test_replica_readonly";
    fs::remove_all(root);
    {
        // No primary listens on 29635: the replicator keeps retrying, and stop() must not wait for its backoff
        Node replica(root / "replica", 29637, "  role: replica\n  primary: 127.0.0.1:29635\n  user: repl\n  password: p\n");
        replica.start();
        CHECK(replica.db->execCmd(R"(s a "one")").code == ResultType::Code::ReplicaReadOnly);
        CHECK(replica.db->execCmd("d a").code == ResultType::Code::ReplicaReadOnly);
        CHECK(replica.db->execCmd(R"(sb "a.*" "x")").code == ResultType::Code::ReplicaReadOnly);
        CHECK(replica.db->execCmd("incr n").code == ResultType::Code::ReplicaReadOnly);
        CHECK(replica.db->execCmd("call f").code == ResultType::Code::ReplicaReadOnly);
        CHECK(replica.db->execCmd("restore x.zip").code == ResultType::Code::ReplicaReadOnly);
        CHECK(replica.db->execCmd("g a").code == ResultType::Code::KeyNotFound);
        CHECK(replica.db->execCmd("f").code == ResultType::Code::Success);
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        const auto before = std::chrono::steady_clock::now();
        replica.stop();
        CHECK(std::chrono::steady_clock::now() - before < std::chrono::seconds(1));
    }
    fs::remove_all(root);
}

TEST_CASE("A replica keeps the primary's absolute expiry dates", "[replication][e2e]") {
    const fs::path root = fs::temp_directory_path() / "zestdb_test_replication_ttl";
    fs::remove_all(root);
    {
        Node primary(root / "primary", 29641, "  historySize: 1000\n");
        Node replica(root / "replica", 29643, "  role: replica\n  primary: 127.0.0.1:29641\n  user: repl\n  password: p\n");
        primary.start();
        // Arrives with the snapshot. The full sync can outlast a short TTL, so the other keys are written after it.
        REQUIRE(primary.db->execCmd(R"(setex first 1000 "x")").code == ResultType::Code::Success);
        replica.start();
        const auto ttl = [](Node& node, const std::string& key) { return std::stoll(node.db->execCmd("ttl " + key).response); };
        const auto eventually = [](const std::function<bool()>& done) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
            while (!done() && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            return done();
        };

        REQUIRE(replica.eventuallyHas("first", "x"));
        CHECK(std::abs(ttl(replica, "first") - ttl(primary, "first")) <= 1);

        REQUIRE(primary.db->execCmd(R"(setex short 5 "v")").code == ResultType::Code::Success);
        REQUIRE(primary.db->execCmd(R"(s long "w")").code == ResultType::Code::Success);
        REQUIRE(primary.db->execCmd("expire long 1000").code == ResultType::Code::Success);
        CHECK(replica.eventuallyHas("short", "v"));
        CHECK(eventually([&] { return ttl(replica, "long") > 5; }));
        CHECK(std::abs(ttl(replica, "long") - ttl(primary, "long")) <= 1);
        CHECK(ttl(replica, "short") <= 5);

        REQUIRE(primary.db->execCmd("persist long").code == ResultType::Code::Success);
        CHECK(eventually([&] { return ttl(replica, "long") == -1; }));

        // The key expires on the replica at the same date, without the primary sending anything
        CHECK(eventually([&] { return replica.db->execCmd("g short").code == ResultType::Code::KeyNotFound; }));
        CHECK(eventually([&] { return primary.db->execCmd("g short").code == ResultType::Code::KeyNotFound; }));
        CHECK(replica.eventuallyHas("long", "w"));
    }
    fs::remove_all(root);
}

TEST_CASE("info and /metrics show the replication state", "[replication][e2e]") {
    const fs::path root = fs::temp_directory_path() / "zestdb_test_replication_info";
    fs::remove_all(root);
    {
        Node primary(root / "primary", 29651, "  historySize: 1000\n");
        Node replica(root / "replica", 29653, "  role: replica\n  primary: 127.0.0.1:29651\n  user: repl\n  password: p\n");
        primary.start();
        replica.start();
        const auto info = [](Node& node) { return nlohmann::json::parse(node.db->execCmd("info").response).at("replication"); };

        REQUIRE(primary.db->execCmd(R"(s a "one")").code == ResultType::Code::Success);
        CHECK(replica.eventuallyHas("a", "one"));
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (info(primary).at("replicas") != 1 && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        // Streamed, not in the snapshot: the replica logs it in its own WAL, whose counter both nodes share in this process
        REQUIRE(primary.db->execCmd(R"(s b "two")").code == ResultType::Code::Success);
        CHECK(replica.eventuallyHas("b", "two"));
        // The replica saves its position just after it applies the write
        while (info(replica).at("nextSeq") != info(primary).at("nextSeq") && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }

        const auto p = info(primary);
        CHECK(p.at("role") == "primary");
        CHECK(p.at("replicas") == 1);
        CHECK(p.at("historyId").get<std::string>().size() == 32);
        const auto r = info(replica);
        CHECK(r.at("role") == "replica");
        CHECK(r.at("primary") == "127.0.0.1:29651");
        CHECK(r.at("connected") == true);
        CHECK(r.at("nextSeq") == p.at("nextSeq"));

        const std::string seq = std::format("zestdb_replication_next_seq {}\n", p.at("nextSeq").get<uint64_t>());
        const std::string primaryMetrics = primary.db->prometheusMetrics();
        CHECK(primaryMetrics.find(seq) != std::string::npos);
        CHECK(primaryMetrics.find("zestdb_replicas 1\n") != std::string::npos);
        const std::string replicaMetrics = replica.db->prometheusMetrics();
        CHECK(replicaMetrics.find(seq) != std::string::npos);
        CHECK(replicaMetrics.find("zestdb_replication_connected 1\n") != std::string::npos);
    }
    fs::remove_all(root);
}

TEST_CASE("A replica that fell out of the primary's history gets a full sync", "[replication][e2e]") {
    const fs::path root = fs::temp_directory_path() / "zestdb_test_replication_behind";
    fs::remove_all(root);
    {
        Node primary(root / "primary", 29671, "  historySize: 5\n");
        Node replica(root / "replica", 29673, "  role: replica\n  primary: 127.0.0.1:29671\n  user: repl\n  password: p\n");
        primary.start();
        replica.start();
        REQUIRE(primary.db->execCmd(R"(s k0 "v0")").code == ResultType::Code::Success);
        CHECK(replica.eventuallyHas("k0", "v0"));

        replica.stop();
        for (int i = 1; i <= 20; i++) {
            REQUIRE(primary.db->execCmd(std::format(R"(s k{} "v{}")", i, i)).code == ResultType::Code::Success);
        }
        replica.start();
        for (int i = 0; i <= 20; i++) {
            CHECK(replica.eventuallyHas(std::format("k{}", i), std::format("v{}", i)));
        }
    }
    fs::remove_all(root);
}

TEST_CASE("Replication over TLS checks the primary's certificate", "[replication][e2e]") {
    const fs::path root = fs::temp_directory_path() / "zestdb_test_replication_tls";
    fs::remove_all(root);
    fs::create_directories(root);
    const auto makeCert = [&](const std::string& name) {
        const std::string cmd =
            std::format(R"(openssl req -x509 -newkey rsa:2048 -nodes -days 1 -subj /CN=127.0.0.1 -addext subjectAltName=IP:127.0.0.1 -keyout "{}" -out "{}" > /dev/null 2>&1)", (root / (name + ".key")).string(), (root / (name + ".pem")).string());
        return std::system(cmd.c_str()) == 0;
    };
    if (!makeCert("primary") || !makeCert("other")) {
        fs::remove_all(root);
        SKIP("the openssl command is needed to make the test certificates");
    }
    {
        const std::string tls = std::format("useSSL: true\nSSLCertPath: {}\nSSLKeyPath: {}\n", (root / "primary.pem").string(), (root / "primary.key").string());
        const std::string link = "  role: replica\n  primary: 127.0.0.1:29661\n  user: repl\n  password: p\n";
        Node primary(root / "primary", 29661, "  historySize: 1000\n", tls);
        Node trusting(root / "trusting", 29663, link + "  primaryCA: " + (root / "primary.pem").string() + "\n", tls);
        Node wary(root / "wary", 29665, link + "  primaryCA: " + (root / "other.pem").string() + "\n", tls);
        primary.start();
        trusting.start();
        wary.start();

        REQUIRE(primary.db->execCmd(R"(s a "one")").code == ResultType::Code::Success);
        CHECK(trusting.eventuallyHas("a", "one"));
        CHECK(trusting.db->getReplicator()->connected());
        // A certificate its CA did not sign: the handshake fails, and nothing is replicated
        CHECK_FALSE(wary.db->getReplicator()->connected());
        CHECK(wary.db->execCmd("g a").code == ResultType::Code::KeyNotFound);

        // A client that never starts its handshake does not hold the stop
        asio::io_context io;
        asio::ip::tcp::socket silent(io);
        silent.connect({ asio::ip::address_v4::loopback(), 29661 });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        const auto start = std::chrono::steady_clock::now();
        primary.stop();
        CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(3));
    }
    fs::remove_all(root);
}

TEST_CASE("A replica keeps a write it could not store for later", "[replication][e2e]") {
    const fs::path root = fs::temp_directory_path() / "zestdb_test_replica_full";
    fs::remove_all(root);
    const std::string replication = "  role: replica\n  primary: 127.0.0.1:29741\n  user: repl\n  password: p\n";
    const std::string big(2000, 'v');
    {
        Node primary(root / "primary", 29741, "  historySize: 1000\n");
        primary.start();
        {
            // Segments too small for the value: its write fails, as on a full disk
            Node replica(root / "replica", 29743, replication, "SegSize: 1000\nMaxValueSize: 100\n");
            replica.start();
            REQUIRE(primary.db->execCmd("s a \"1\"").code == ResultType::Code::Success);
            REQUIRE(replica.eventuallyHas("a", "1"));
            REQUIRE(primary.db->execCmd("s big \"" + big + "\"").code == ResultType::Code::Success);
            REQUIRE(primary.db->execCmd("s after \"1\"").code == ResultType::Code::Success);
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
        Node replica(root / "replica", 29743, replication);
        replica.start();
        CHECK(replica.eventuallyHas("after", "1"));
        CHECK(replica.db->execCmd("g big").response == big);
    }
    fs::remove_all(root);
}

TEST_CASE("A full sync that is cut keeps the replica's old position and history together", "[replication][e2e]") {
    const fs::path root = fs::temp_directory_path() / "zestdb_test_replica_cut";
    fs::remove_all(root);
    {
        Node replica(root / "replica", 29745, "  role: replica\n  primary: 127.0.0.1:29747\n  user: repl\n  password: p\n");
        fs::create_directories(replica.dir / "db");
        std::ofstream(replica.dir / "db" / "replication.state") << "OLD 5000\n";

        // A primary that starts a full sync of the history NEW, and dies before its end
        asio::io_context ctx;
        asio::ip::tcp::acceptor acceptor(ctx, { asio::ip::make_address("127.0.0.1"), 29747 });
        const auto frame = [](asio::ip::tcp::socket& from) {
            uint32_t size = 0;
            asio::read(from, asio::buffer(&size, 4));
            std::string bytes(ntohl(size), '\0');
            asio::read(from, asio::buffer(bytes));
            return bytes.substr(4);
        };
        const auto item = [](const std::string& text) {
            const auto be32 = [](size_t n) {
                const uint32_t v = htonl(static_cast<uint32_t>(n));
                return std::string(reinterpret_cast<const char*>(&v), 4);
            };
            return be32(text.size() + 4) + be32(text.size()) + text;
        };
        replica.start();
        for (int i = 0; i < 2; i++) {
            asio::ip::tcp::socket link(ctx);
            acceptor.accept(link);
            frame(link);
            asio::write(link, asio::buffer(std::string(R"({"affectedRows":0,"code":0,"response":""})") + "\n"));
            CHECK(frame(link) == "replicate OLD 5000");
            asio::write(link, asio::buffer(std::string(R"({"affectedRows":0,"code":0,"response":{"mode":"fullsync","historyId":"NEW","nextSeq":9}})") + "\n" + item("9 snapshot 1000")));
        }
    }
    fs::remove_all(root);
}

TEST_CASE("A heartbeat right behind a write does not hold the position of a replica", "[replication][e2e]") {
    const fs::path root = fs::temp_directory_path() / "zestdb_test_replica_heartbeat";
    fs::remove_all(root);
    {
        asio::io_context ctx;
        asio::ip::tcp::acceptor acceptor(ctx, { asio::ip::make_address("127.0.0.1"), 29749 });
        Node replica(root / "replica", 29751, "  role: replica\n  primary: 127.0.0.1:29749\n  user: repl\n  password: p\n");
        fs::create_directories(replica.dir / "db");
        std::ofstream(replica.dir / "db" / "replication.state") << "HISTORY 41\n";
        replica.start();

        const auto be32 = [](size_t n) { return std::string{ static_cast<char>(n >> 24), static_cast<char>(n >> 16), static_cast<char>(n >> 8), static_cast<char>(n) }; };
        asio::ip::tcp::socket link = acceptor.accept();
        for (const std::string reply : { R"({"code":0,"response":"ok"})", R"({"code":0,"response":{"mode":"stream","historyId":"HISTORY","nextSeq":41}})" }) {
            uint32_t size = 0;
            asio::read(link, asio::buffer(&size, sizeof(size)));
            std::string request(ntohl(size), '\0');
            asio::read(link, asio::buffer(request));
            asio::write(link, asio::buffer(reply + "\n"));
        }
        const std::string item = "41 s k \"v\"";
        const std::string heartbeat(4, '\0');
        asio::write(link, asio::buffer(be32(item.size() + 4) + be32(item.size()) + item + heartbeat));
        CHECK(replica.eventuallyHas("k", "v"));

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3); // before the link times out
        while (replica.db->getReplicator()->nextSeq() != 42 && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK(replica.db->getReplicator()->nextSeq() == 42);
    }
    fs::remove_all(root);
}
