#include "ZestDB.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <future>
#include <iostream>
#include <libzippp/libzippp.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <random>
#include <ranges>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>

#include "File.hpp"
#include "IndexManager.hpp"
#include "JsonPointer.hpp"
#include "Logger.hpp"
#include "lib/httplib.hpp"
#include "lib/json.hpp"

namespace Zest {

    namespace fs = std::filesystem;

    using json = nlohmann::json;

    /// Long enough for a replica or an observer to come back after a restart, and resume.
    static constexpr std::chrono::hours REPLICATION_IDLE(1);

    std::string ZestDB::responseToJson(const ResultType& resp) {
        std::string out;
        out.reserve(resp.response.size() + 64);
        out += "{\"affectedRows\":";
        out += std::to_string(resp.affectedRows);
        out += ",\"code\":";
        out += std::to_string(static_cast<int>(resp.code));
        out += ",\"response\":";
        const bool looksLikeJson = !resp.response.empty() && (resp.response.front() == '[' || resp.response.front() == '{');
        if (looksLikeJson && json::accept(resp.response)) {
            out += resp.response;
        } else if (resp.code != ResultType::Code::Success && resp.code != ResultType::Code::WalWriteFailed) { // a message
            appendJsonString(out, resp.response);
        } else if (!appendIfUtf8(out, resp.response)) {
            out += '"' + toBase64(resp.response) + "\",\"encoding\":\"base64\"";
        }
        out += '}';
        return out;
    }

    namespace {
        thread_local bool applyingReplicated = false; // this thread runs a write received from the primary
    } // namespace

    thread_local bool ZestDB::unsyncedWrites = false;

    ZestDB::ZestDB()
        : ZestDB(fs::current_path()) {
    }

    ZestDB::ZestDB(fs::path configFolder)
        : configDir(std::move(configFolder)),
          replaying(false) {
        ZestLog(LogLevel::Info, "Initializing ZestDB...");
        this->boot();

        this->shardManager = std::make_unique<ShardManager>(this->settings, NUM_SHARDS);
        this->scriptEngine = std::make_unique<ScriptEngine>(*this, this->settings.DbPath / "scripts");
        this->scriptEngine->loadAll();

        this->replayWAL();
        this->removeLeftovers();
        this->socket = std::make_unique<Server>(this->ioCtx, this->settings.DBPort, *this);
        if (this->settings.replication.replica) {
            this->replicator = std::make_unique<Replicator>(*this, this->settings);
        }

        ZestLog(LogLevel::Info, std::format("ZestDB initialized with {} shards", NUM_SHARDS));

        this->flushThread = std::jthread([this](const std::stop_token& stopToken) {
            std::unique_lock<std::mutex> lock(this->flushThreadMtx);

            while (this->isRunning() && !stopToken.stop_requested()) {
                unsigned int interval;
                {
                    std::shared_lock<std::shared_mutex> settingsLock(this->writeMtx);
                    interval = this->settings.FlushInterval;
                }
                this->threadCV.wait_for(lock, stopToken, std::chrono::seconds(interval), [this, stopToken] { return stopToken.stop_requested() || !this->isRunning(); });

                if (stopToken.stop_requested() || !this->isRunning()) {
                    break;
                }

                lock.unlock();
                this->flush();
                this->stopIdleReplicationLog(REPLICATION_IDLE);
                lock.lock();
            }
        });

        this->saveThread = std::jthread([this](const std::stop_token& stopToken) {
            std::unique_lock<std::mutex> lock(this->saveThreadMtx);

            // Copied under writeMtx: a `reload` may replace the settings while this thread starts
            unsigned int archiveCreationDelay;
            fs::path archiveDir;
            {
                std::shared_lock<std::shared_mutex> settingsLock(this->writeMtx);
                archiveCreationDelay = this->settings.ArchiveCreationDelay;
                archiveDir = this->settings.ArchiveStoragePath;
            }
            unsigned int delay = 0;
            std::optional<fs::file_time_type> most_recent_time;

            try {
                fs::create_directories(archiveDir);
                for (const auto& entry : fs::directory_iterator(archiveDir)) {
                    if (entry.is_regular_file() && entry.path().extension() == ".zip") {
                        try {
                            auto current_time = fs::last_write_time(entry.path());
                            if (!most_recent_time.has_value() || current_time > *most_recent_time) {
                                most_recent_time = current_time;
                            }
                        } catch (const fs::filesystem_error&) {
                            ZestLog(LogLevel::Warning, "Failed to get last write time for file: " + entry.path().string());
                        }
                    }
                }
            } catch (const fs::filesystem_error& e) { // the server works without archives
                ZestLog(LogLevel::Error, std::format("The archive folder cannot be used: {}", e.what()));
            }

            // After a restart, wait only for what is left of the delay since the most recent archive
            if (most_recent_time.has_value()) {
                auto most_recent_system = std::chrono::clock_cast<std::chrono::system_clock>(*most_recent_time);

                auto now = std::chrono::system_clock::now();
                auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - most_recent_system).count();

                if (elapsed >= 0 && static_cast<unsigned int>(elapsed) < archiveCreationDelay) {
                    delay = archiveCreationDelay - static_cast<unsigned int>(elapsed);
                }
            }

            while (this->isRunning() && !stopToken.stop_requested()) {

                this->threadCV.wait_for(lock, stopToken, std::chrono::seconds(delay), [this, stopToken] { return stopToken.stop_requested() || !this->isRunning(); });

                if (stopToken.stop_requested() || !this->isRunning()) {
                    break;
                }

                bool autoSave;
                {
                    std::shared_lock<std::shared_mutex> settingsLock(this->writeMtx);
                    autoSave = this->settings.AutoArchiveSaving;
                    delay = this->settings.ArchiveCreationDelay;
                }

                if (autoSave) {
                    lock.unlock();
                    ZestLog(LogLevel::Info, this->createArchive() ? "Autosave completed" : "An error occured during zip creation");
                    lock.lock();
                }
            }
        });

        if (!this->replicator) { // a replica gets what they write from its primary
            this->scriptThread = std::jthread([this](const std::stop_token& stopToken) {
                constexpr std::chrono::milliseconds PERIOD(100); // less than the shortest TTL: no key expires unseen after a `script load`
                std::mutex mtx;
                std::unique_lock<std::mutex> lock(mtx);
                auto last = static_cast<int64_t>(nowMs() / 1000);
                while (!this->threadCV.wait_for(lock, stopToken, PERIOD, [this, &stopToken] { return stopToken.stop_requested() || !this->isRunning(); }) && this->isRunning()) {
                    try {
                        this->runDueScripts(last);
                    } catch (const std::exception& e) {
                        ZestLog(LogLevel::Error, std::format("Scripts: {}", e.what()));
                    }
                }
            });
        }

        if (this->settings.useSSL) {
            this->srv = std::make_unique<httplib::SSLServer>(this->settings.SSLCertPath.string().c_str(), this->settings.SSLKeyPath.string().c_str());
            ZestLog(LogLevel::Info, "Server mode: Encrypted");
        } else {
            this->srv = std::make_unique<httplib::Server>();
            ZestLog(LogLevel::Info, "Server mode: Plain");
        }

        this->srv->set_socket_options(claimPort); // the default lets two servers share the port on Linux
        this->srv->set_payload_max_length(1024);  // no request needs a body, and anyone may send one: no password here
        this->srv->set_pre_routing_handler([this](const httplib::Request& req, httplib::Response& res) {
            if (this->isAddressAllowed(clientAddress(req.remote_addr))) {
                return httplib::Server::HandlerResponse::Unhandled;
            }
            res.status = 403;
            return httplib::Server::HandlerResponse::Handled;
        });

        this->srv->Get("/", [this](const httplib::Request&, httplib::Response& res) {
            try {
                std::shared_lock<std::shared_mutex> lock(this->writeMtx);
                res.status = 200;

                json result = json::object();

                const auto& shards = this->shardManager->getShards();
                for (size_t i = 0; i < shards.size(); ++i) {
                    std::string shardKey = "shard" + std::to_string(i);
                    result["stats"][shardKey] = shards[i]->getPerfMonitoring().getPerformances();
                }

                res.set_content(result.dump(-1, ' ', false, json::error_handler_t::replace), "application/json");
            } catch (const std::exception& e) {
                ZestLog(LogLevel::Critical, e.what());
            }
        });

        // Two probes, as Kubernetes tells them apart: restarting a replica that lost its primary would not help it, but its
        // reads get old, so it should stop receiving some
        const auto probe = [this](httplib::Response& res, bool ready) {
            const bool linked = !this->replicator || this->replicator->connected();
            const bool ok = this->isRunning() && (linked || !ready);
            json body = { { "status", ok ? "ok" : "unavailable" }, { "role", this->replicator ? "replica" : "primary" } };
            if (this->replicator) {
                body["connected"] = linked;
            }
            res.status = ok ? 200 : 503;
            res.set_content(body.dump(), "application/json");
        };
        this->srv->Get("/health", [probe](const httplib::Request&, httplib::Response& res) { probe(res, false); });
        this->srv->Get("/ready", [probe](const httplib::Request&, httplib::Response& res) { probe(res, true); });

        this->srv->Get("/metrics", [this](const httplib::Request&, httplib::Response& res) {
            try {
                res.set_content(this->prometheusMetrics(), "text/plain; version=0.0.4; charset=utf-8");
            } catch (const std::exception& e) {
                res.status = 500;
                ZestLog(LogLevel::Critical, e.what());
            }
        });
    }

    ZestDB::~ZestDB() {
        if (this->isRunning())
            this->stop();
    }

    bool ZestDB::isRunning() const {
        return this->running.load();
    }

    void ZestDB::stop() {
        if (!this->running.exchange(false)) {
            return;
        }
        ZestLog(LogLevel::Info, "Exiting ZestDB...");

        this->ioCtx.stop();
        if (this->replicator) {
            this->replicator->stop();
        }
        if (this->socket)
            this->socket->stop();
        if (this->srv)
            this->srv->stop();

        {
            std::unique_lock<std::shared_mutex> lock(this->writeMtx);
            this->shardManager->stop();
        }

        this->threadCV.notify_all();
    }

    void ZestDB::boot() {
        this->settings = this->loadConfig(this->users);
        this->replaceFastHashes();
        this->slowLogThreshold = this->settings.SlowLogThreshold;
        this->auditPath = this->settings.AuditLogPath;
        if (!this->auditPath.empty()) {
            if (this->auditPath.has_parent_path()) {
                fs::create_directories(this->auditPath.parent_path());
            }
            if (!std::ofstream(this->auditPath, std::ios::app)) {
                throw std::runtime_error("cannot write the audit log " + this->auditPath.string());
            }
        }
        this->replicationLog = std::make_unique<ReplicationLog>(this->settings.replication.historySize);
        // A new id for each run: the sequence numbers restart once the WAL was cleared, so a replica's position in the
        // previous run means nothing in this one
        this->newHistory();
        {
            std::unique_lock<std::shared_mutex> usersLock(this->usersMtx);
            this->rebuildLimiters();
        }
        setLoggerDebugMode(this->settings.isDebug);

        if (!this->settings.useSSL && !this->users.empty()) {
            ZestLog(LogLevel::Warning, "useSSL is false: authentication tokens and data travel in clear and a captured token can be replayed. Enable useSSL outside a trusted network.");
        }

        ZestLog(LogLevel::Debug, std::format("Boot config: path={}, cache={}, segSize={}, dbPort={}, webPort={}", this->settings.DbPath.string(), this->settings.CacheSize, this->settings.SegSize, this->settings.DBPort, this->settings.WebPort));

        if (!fs::exists(this->settings.DbPath)) {
            fs::create_directories(this->settings.DbPath);
        }
        this->folderLock = std::make_unique<FolderLock>(this->settings.DbPath); // before anything reads or moves its files
        // A crash between the two renames of a restore: the data is only there
        const fs::path previous = this->settings.DbPath / ".restore-previous";
        if (fs::exists(previous) && !fs::exists(this->settings.DbPath / "shards")) {
            ZestLog(LogLevel::Warning, "A restore was interrupted, going back to the data before it");
            fs::rename(previous, this->settings.DbPath / "shards");
        }
    }

    ResultType ZestDB::loadScript(const std::string& name, const std::string& code) {
        return this->scriptEngine->load(name, code);
    }

    ResultType ZestDB::dropScript(const std::string& name) {
        return this->scriptEngine->drop(name);
    }

    ResultType ZestDB::reloadScript(const std::string& name) {
        return this->scriptEngine->reloadFile(name);
    }

    ResultType ZestDB::reloadScripts() {
        return this->scriptEngine->loadAll();
    }

    ResultType ZestDB::listScripts() const {
        return this->scriptEngine->list();
    }

    ResultType ZestDB::call(const std::string& name, const std::vector<std::string>& args) {
        return this->scriptEngine->call(name, args);
    }

    ResultType::Code ZestDB::checkKey(std::string_view key) const {
        if (!key.starts_with(ScriptEngine::callerPrefix())) {
            return ResultType::Code::PermissionDenied;
        }
        return this->validateKey(key) ? ResultType::Code::Success : ResultType::Code::InvalidKey;
    }

    bool ZestDB::validateKey(std::string_view key) const {
        if (key.size() > this->settings.MaxKeySize) {
            ZestLog(LogLevel::Error, std::format("ZestDB::validateKey - The key is too long ! MaxKeySize : {}", this->settings.MaxKeySize));
            return false;
        }
        // Only a script can send one: the WAL and the replicas would read another command back
        return !key.empty() && key.find_first_of(" \t\r\n") == std::string_view::npos;
    }

    bool ZestDB::validateValue(std::string_view value) const {
        if (value.size() > this->settings.MaxValueSize) {
            ZestLog(LogLevel::Error, std::format("ZestDB::validateValue - The value is too long ! MaxValueSize : {}", this->settings.MaxValueSize));
            return false;
        }
        return true;
    }

    bool ZestDB::isJsonValid(std::string_view value) const {
        return nlohmann::json::accept(value);
    }

    ResultType ZestDB::get(const std::string& key) {
        if (const ResultType::Code code = this->checkKey(key); code != ResultType::Code::Success) {
            return { code };
        }

        return this->shardManager->get(key);
    }

    ResultType ZestDB::check(const std::string& key, const std::string* expected) {
        if (const ResultType::Code code = this->checkKey(key); code != ResultType::Code::Success) {
            return { code };
        }
        return ShardManager::compare(this->shardManager->peek(key), expected);
    }

    ResultType ZestDB::jget(const std::string& key, std::string_view pointer) {
        const auto path = parseJsonPointer(pointer);
        if (!path) {
            return { ResultType::Code::InvalidPointer };
        }
        ResultType stored = this->get(key);
        if (stored.code != ResultType::Code::Success) {
            return stored;
        }
        if (!json::accept(stored.response)) {
            return { ResultType::Code::NotJson };
        }
        std::optional<std::string> found = jsonGet(stored.response, *path);
        if (!found) {
            return { ResultType::Code::PathNotFound };
        }
        return { ResultType::Code::Success, std::move(*found), 1 };
    }

    ResultType ZestDB::jset(const std::string& key, std::string_view pointer, const std::string* value) {
        TransactionOp op{ .kind = value ? TransactionOp::Kind::JsonSet : TransactionOp::Kind::JsonDel, .key = key, .part = value ? *value : "" };
        const ResultType::Code valid = setPointer(op, pointer);
        return valid == ResultType::Code::Success ? this->changeJson(std::move(op)) : ResultType{ valid };
    }

    ResultType ZestDB::jincr(const std::string& key, std::string_view pointer, int64_t delta) {
        TransactionOp op{ .kind = TransactionOp::Kind::JsonIncr, .key = key, .delta = delta };
        const ResultType::Code valid = setPointer(op, pointer);
        return valid == ResultType::Code::Success ? this->changeJson(std::move(op)) : ResultType{ valid };
    }

    ResultType ZestDB::changeJson(TransactionOp op) {
        if (const ResultType::Code code = this->checkKey(op.key); code != ResultType::Code::Success) {
            return { code };
        }
        while (true) {
            IndexEntry readAt{ "", INVALID_OFFSET, INVALID_SEGMENT_ID, 0, false };
            ResultType stored = this->shardManager->peek(op.key, &readAt);
            if (stored.code != ResultType::Code::Success) {
                return stored;
            }
            ResultType edited = editJson(stored.response, op);
            if (edited.code != ResultType::Code::Success) {
                return edited;
            }
            ResultType result = this->cas(op.key, stored.response, std::move(op.value), &readAt);
            if (result.code == ResultType::Code::Success && op.kind == TransactionOp::Kind::JsonIncr) {
                result.response = op.part;
            }
            if (result.code != ResultType::Code::ValueMismatch) {
                return result;
            }
        }
    }

    ResultType ZestDB::checkWrite(const std::string& key, const std::string& value) const {
        const bool enforce = !this->unchecked();

        if (enforce && this->settings.readOnly) {
            return { ResultType::Code::ReadOnly };
        }

        if (const ResultType::Code code = enforce ? this->checkKey(key) : ResultType::Code::Success; code != ResultType::Code::Success) {
            return { code };
        }

        if (enforce && !this->validateValue(value)) {
            return { ResultType::Code::InvalidValue };
        }

        if (enforce && this->settings.jsonOnly) {
            if (!this->isJsonValid(value)) {
                return { ResultType::Code::JsonOnly };
            }
        }

        if (enforce && !this->shardManager->hasRoom(key)) {
            return { ResultType::Code::IndexFull };
        }

        return { ResultType::Code::Success };
    }

    bool ZestDB::scripted() const {
        return !this->unchecked() && this->scriptEngine && this->scriptEngine->hasTriggers();
    }

    bool ZestDB::unchecked() const {
        return this->replaying.load() || applyingReplicated;
    }

    ResultType ZestDB::applyReplicated(const std::string& command) {
        applyingReplicated = true;
        ResultType result;
        try {
            result = this->execCmd(command, Role::Admin, false);
        } catch (...) {
            applyingReplicated = false;
            throw;
        }
        applyingReplicated = false;
        return result;
    }

    bool ZestDB::logsRows() const {
        return this->scripted() || !ScriptEngine::callerPrefix().empty() || (!this->replaying.load() && this->replicationLog && this->replicationLog->active());
    }

    void ZestDB::newHistory() {
        std::random_device rd;
        {
            std::lock_guard<std::mutex> lock(this->historyMtx);
            this->historyId = std::format("{:08x}{:08x}{:08x}{:08x}", rd(), rd(), rd(), rd());
        }
        if (this->socket) {
            this->socket->closeStreams();
        }
    }

    ResultType ZestDB::replicationHandshake(const std::string& remoteIp, const std::string& knownHistoryId, uint64_t fromSeq, bool* streamOut) {
        {
            std::shared_lock<std::shared_mutex> lock(this->writeMtx); // a `reload` replaces the settings
            if (this->settings.replication.replica) {
                return { ResultType::Code::NotPrimary };
            }
            if (!std::regex_match(remoteIp, this->settings.AllowedReplicas)) {
                ZestLog(LogLevel::Warning, std::format("Replication: {} is not in allowedReplicas", remoteIp));
                return { ResultType::Code::ReplicaNotAllowed };
            }
        }
        this->startReplicationLog();
        std::vector<ReplicationEvent> none;
        const std::string current = this->getHistoryId();
        const bool stream = knownHistoryId == current && this->replicationLog->since(fromSeq, none, 0);
        if (streamOut) {
            *streamOut = stream;
        }
        json reply = { { "mode", stream ? "stream" : "fullsync" }, { "historyId", current }, { "nextSeq", this->replicationLog->nextSeq() } };
        ZestLog(LogLevel::Info, std::format("Replication: {} connected, {}", remoteIp, stream ? std::format("streaming from {}", fromSeq) : "full sync needed"));
        return { ResultType::Code::Success, reply.dump(), 1 };
    }

    bool ZestDB::serveHttp() {
        // httplib's IPv6 socket also accepts IPv4 clients (IPV6_V6ONLY off)
        return this->srv->listen(dualStackAvailable() ? "::" : "0.0.0.0", this->settings.WebPort);
    }

    void ZestDB::waitForHttp() {
        this->srv->wait_until_ready();
    }

    void ZestDB::startReplicationLog() {
        std::lock_guard<std::mutex> use(this->replicationUseMtx);
        this->replicationUsed = std::chrono::steady_clock::now();
        if (this->replicationLog->active()) {
            return;
        }
        // With every write order lock held, no write is between its change and its WAL record: the log misses none
        std::shared_lock<std::shared_mutex> lock(this->writeMtx);
        auto order = this->shardManager->lockAllWrites();
        this->replicationLog->activate(WAL::nextSequence());
    }

    void ZestDB::stopIdleReplicationLog(std::chrono::seconds idle) {
        std::lock_guard<std::mutex> use(this->replicationUseMtx);
        if (!this->replicationLog->active()) {
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        if (std::ranges::any_of(this->socket->clients(), [](const ClientInfo& client) { return client.kind != "client"; })) {
            this->replicationUsed = now;
            return;
        }
        if (now - this->replicationUsed < idle) {
            return;
        }
        std::deque<ReplicationEvent> events; // freed after the lock, like the dates
        ExpiryQueue dates;
        {
            const std::unique_lock<std::shared_mutex> lock = this->lockAlone();
            events = this->replicationLog->deactivate();
            if (std::exchange(this->followsExpiries, false)) {
                std::swap(dates, this->expiries);
                this->expiriesSince.reset();
                WAL::takeSequence(); // or an observer could resume from the next number, without the expiries missed meanwhile
            }
        }
        ZestLog(LogLevel::Info, "Replication: no replica nor observer for a while, the writes are no longer kept in memory");
    }

    uint64_t ZestDB::startExpiryEvents() {
        this->startReplicationLog();
        std::lock_guard<std::mutex> turn(this->expiryStartMtx);
        std::shared_lock<std::shared_mutex> lock(this->writeMtx);
        if (this->expiriesSince) {
            return *this->expiriesSince;
        }
        // The writes are followed first: a date that changes after its shard was read is then not missed
        {
            std::lock_guard<std::mutex> logLock(this->replicationLog->lock());
            this->followsExpiries = true;
        }
        for (const auto& shard : this->shardManager->getShards()) {
            shard->forEachExpiry([this](const std::string& key, uint64_t expiresAt) {
                std::lock_guard<std::mutex> logLock(this->replicationLog->lock());
                this->expiries.set(key, expiresAt);
            });
        }
        this->expiriesSince = this->replicationLog->nextSeq();
        if (!this->expiryThread.joinable()) {
            this->expiryThread = std::jthread([this](const std::stop_token& stopToken) {
                constexpr std::chrono::milliseconds PERIOD(50);
                std::mutex mtx;
                std::condition_variable_any cv;
                std::unique_lock<std::mutex> sleep(mtx);
                while (!cv.wait_for(sleep, stopToken, PERIOD, [&stopToken] { return stopToken.stop_requested(); }) && this->isRunning()) {
                    this->logExpiries();
                }
            });
        }
        return *this->expiriesSince;
    }

    void ZestDB::pushExpiry(const std::string& key) {
        this->replicationLog->push(WAL::takeSequence(), std::string(EXPIRED) + key);
        // shortcut: no limit on the keys that wait, to bound if triggers slower than the expiries ever fill the memory
        if (!this->replicator && this->scriptEngine->hasExpiryTriggers()) {
            this->expiredKeys.push_back(key);
        }
    }

    void ZestDB::runDueScripts(int64_t& last) {
        if (this->scriptEngine->hasExpiryTriggers()) {
            this->startExpiryEvents(); // each time: it keeps them on, and a restore stops them
        }
        std::vector<std::string> expired;
        {
            std::lock_guard<std::mutex> logLock(this->replicationLog->lock());
            expired.swap(this->expiredKeys);
        }
        const auto now = static_cast<int64_t>(nowMs() / 1000);
        const std::vector<std::string> due = this->scriptEngine->due(std::exchange(last, now), now);

        // One hold of writeMtx for each, as for a command. stop() clears `running` before it takes the lock to stop the shards
        const auto run = [this](std::string_view what, const std::string& name, const auto& script) {
            std::shared_lock<std::shared_mutex> lock(this->writeMtx);
            if (!this->isRunning()) {
                return;
            }
            const ResultType result = script();
            if (result.code != ResultType::Code::Success) {
                ZestLog(LogLevel::Error, std::format("Scripts: {} {} failed with code {}: {}", what, name, static_cast<int>(result.code), result.response));
            }
        };
        for (const std::string& key : expired) {
            run("the expire trigger of", key, [&] { return this->scriptEngine->after(TriggerEvent::Expire, key, ""); });
        }
        for (const std::string& name : due) {
            run("the scheduled function", name, [&] { return this->scriptEngine->call(name, {}); });
        }
        if (!expired.empty() || !due.empty()) {
            run("the WAL sync of", "the scripts", [this] { return ResultType{ this->shardManager->syncWAL() ? ResultType::Code::Success : ResultType::Code::WalWriteFailed }; });
        }
    }

    void ZestDB::logExpiries() {
        constexpr size_t MAX_KEYS = 1000; // under one hold of writeMtx
        size_t found = MAX_KEYS;
        while (found == MAX_KEYS) {
            std::shared_lock<std::shared_mutex> lock(this->writeMtx);
            std::vector<std::string> due;
            {
                std::lock_guard<std::mutex> logLock(this->replicationLog->lock());
                due = this->expiries.due(nowMs(), MAX_KEYS);
            }
            found = due.size();
            for (const std::string& key : due) {
                // With the write order lock, no write of the key is between its change and its WAL record: the date is the current one
                const std::unique_lock<std::mutex> order = this->shardManager->lockWrites(key);
                std::lock_guard<std::mutex> logLock(this->replicationLog->lock());
                const uint64_t date = this->expiries.dateOf(key);
                if (date != 0 && date <= nowMs()) {
                    this->expiries.set(key, 0);
                    this->pushExpiry(key);
                }
            }
            if (found > 0) {
                this->replicationLog->notify();
            }
        }
    }

    ResultType ZestDB::beforeWrite(const std::string& key, std::string& value) {
        if (!this->scripted()) {
            return { ResultType::Code::Success };
        }
        ResultType before = this->scriptEngine->before(TriggerEvent::Set, key, value);
        if (before.code != ResultType::Code::Success) {
            return before;
        }
        return this->checkWrite(key, value);
    }

    ResultType ZestDB::logWrite(const std::string& key, const std::string& walCommand, ResultType result) {
        if (result.code == ResultType::Code::Success && !this->appendToWAL(key, walCommand)) {
            return { ResultType::Code::WalWriteFailed, result.response, result.affectedRows }; // getdel: the only copy left of the value
        }
        return result;
    }

    ResultType ZestDB::afterWrite(TriggerEvent event, const std::string& key, const std::string& value, ResultType result) {
        if (result.code != ResultType::Code::Success) {
            return result;
        }
        if (this->scripted()) {
            ResultType after = this->scriptEngine->after(event, key, value);
            if (after.code != ResultType::Code::Success) {
                return after;
            }
        }
        return result;
    }

    ResultType ZestDB::set(const std::string& key, std::string value, uint64_t expiresAt, bool returnOld) {
        ResultType check = this->checkWrite(key, value);
        if (check.code != ResultType::Code::Success) {
            return check;
        }
        ResultType before = this->beforeWrite(key, value);
        if (before.code != ResultType::Code::Success) {
            return before;
        }
        std::unique_lock<std::mutex> order = this->shardManager->lockWrites(key);
        ResultType result = this->shardManager->set(key, value, expiresAt, returnOld);
        result = this->logWrite(key, setCommand(key, value, expiresAt), result);
        order.unlock();
        return this->afterWrite(TriggerEvent::Set, key, value, result);
    }

    ResultType ZestDB::replace(const std::string& key, std::string value) {
        ResultType check = this->checkWrite(key, value);
        if (check.code != ResultType::Code::Success) {
            return check;
        }
        ResultType before = this->beforeWrite(key, value);
        if (before.code != ResultType::Code::Success) {
            return before;
        }
        uint64_t expiresAt = 0;
        std::unique_lock<std::mutex> order = this->shardManager->lockWrites(key);
        ResultType result = this->shardManager->replace(key, value, expiresAt);
        result = this->logWrite(key, setCommand(key, value, expiresAt), result);
        order.unlock();
        return this->afterWrite(TriggerEvent::Set, key, value, result);
    }

    ResultType ZestDB::setnx(const std::string& key, std::string value, uint64_t expiresAt) {
        ResultType check = this->checkWrite(key, value);
        if (check.code != ResultType::Code::Success) {
            return check;
        }
        ResultType before = this->beforeWrite(key, value);
        if (before.code != ResultType::Code::Success) {
            return before;
        }
        std::unique_lock<std::mutex> order = this->shardManager->lockWrites(key);
        ResultType result = this->shardManager->setnx(key, value, expiresAt);
        result = this->logWrite(key, setCommand(key, value, expiresAt), result);
        order.unlock();
        return this->afterWrite(TriggerEvent::Set, key, value, result);
    }

    ResultType ZestDB::cas(const std::string& key, const std::string& expected, std::string value, const IndexEntry* readAt) {
        ResultType check = this->checkWrite(key, value);
        if (check.code != ResultType::Code::Success) {
            return check;
        }
        ResultType before = this->beforeWrite(key, value);
        if (before.code != ResultType::Code::Success) {
            return before;
        }
        uint64_t expiresAt = 0;
        std::unique_lock<std::mutex> order = this->shardManager->lockWrites(key);
        ResultType result = this->shardManager->cas(key, expected, value, expiresAt, readAt);
        result = this->logWrite(key, setCommand(key, value, expiresAt), result);
        order.unlock();
        return this->afterWrite(TriggerEvent::Set, key, value, result);
    }

    ResultType ZestDB::setTTL(const std::string& key, uint64_t expiresAt, bool returnValue) {
        const bool enforce = !this->unchecked();

        if (enforce && this->settings.readOnly) {
            return { ResultType::Code::ReadOnly };
        }

        if (const ResultType::Code code = enforce ? this->checkKey(key) : ResultType::Code::Success; code != ResultType::Code::Success) {
            return { code };
        }

        std::unique_lock<std::mutex> order = this->shardManager->lockWrites(key);
        ResultType result = this->shardManager->setTTL(key, expiresAt, returnValue);
        return this->logWrite(key, ttlCommand(key, expiresAt), result);
    }

    ResultType ZestDB::getTTL(const std::string& key) {
        if (const ResultType::Code code = this->checkKey(key); code != ResultType::Code::Success) {
            return { code };
        }

        return this->shardManager->getTTL(key);
    }

    ResultType ZestDB::checkDel(const std::string& key) const {
        const bool enforce = !this->unchecked();

        if (enforce && this->settings.readOnly) {
            return { ResultType::Code::ReadOnly };
        }

        if (const ResultType::Code code = enforce ? this->checkKey(key) : ResultType::Code::Success; code != ResultType::Code::Success) {
            return { code };
        }
        return { ResultType::Code::Success };
    }

    ResultType ZestDB::beforeDel(const std::string& key) {
        if (!this->scripted()) {
            return { ResultType::Code::Success };
        }
        std::string unused;
        return this->scriptEngine->before(TriggerEvent::Del, key, unused);
    }

    ResultType ZestDB::del(const std::string& key, const std::string* expected, bool returnOld) {
        ResultType check = this->checkDel(key);
        if (check.code != ResultType::Code::Success) {
            return check;
        }
        ResultType before = this->beforeDel(key);
        if (before.code != ResultType::Code::Success) {
            return before;
        }
        std::unique_lock<std::mutex> order = this->shardManager->lockWrites(key);
        ResultType result = this->shardManager->del(key, expected, returnOld);
        result = this->logWrite(key, std::format("d {}", key), result);
        order.unlock();
        return this->afterWrite(TriggerEvent::Del, key, "", result);
    }

    ResultType ZestDB::transactionError(ResultType::Code code, size_t index, const ResultType& cause) {
        json where = { { "index", index }, { "code", static_cast<int>(cause.code) } };
        if (!cause.response.empty()) {
            where["message"] = cause.response;
        }
        return { code, where.dump(-1, ' ', false, json::error_handler_t::replace) };
    }

    ResultType ZestDB::transact(std::vector<TransactionOp>& ops, std::vector<ResultType>& results) {
        const auto stoppedAt = [&results](size_t i, const ResultType& cause) -> ResultType {
            results.assign(i, { ResultType::Code::Success });
            results.push_back(cause);
            return { cause.code };
        };

        // Every command is checked before the first trigger runs: what a trigger writes itself is not undone
        for (size_t i = 0; i < ops.size(); i++) {
            const TransactionOp& op = ops[i];
            ResultType check = { ResultType::Code::Success };
            if (op.kind == TransactionOp::Kind::Incr) {
                check = this->checkWrite(op.key, "0");
            } else if (op.writesValue() && !op.editsJson()) {
                check = this->checkWrite(op.key, op.value);
            } else if (op.editsJson() || op.changesTTL() || op.deletes()) {
                check = this->checkDel(op.key);
            } else {
                check.code = this->checkKey(op.key);
            }
            if (check.code != ResultType::Code::Success) {
                return stoppedAt(i, check);
            }
        }
        for (size_t i = 0; i < ops.size(); i++) {
            TransactionOp& op = ops[i];
            ResultType before = { ResultType::Code::Success };
            if (op.writesValue() && op.kind != TransactionOp::Kind::Incr && !op.editsJson()) {
                before = this->beforeWrite(op.key, op.value);
            } else if (op.deletes()) {
                before = this->beforeDel(op.key);
            }
            if (before.code != ResultType::Code::Success) {
                return stoppedAt(i, before);
            }
        }

        const auto log = [this](const std::string& key, const std::string& record) {
            if (!this->appendToWAL(key, record)) {
                return ResultType::Code::WriteFailed;
            }
            // On disk before the first change: the other shards do not sync this WAL before they write their index, so a crash
            // could otherwise keep a part of the transaction without the record that completes it
            return this->replaying.load() || this->shardManager->syncWAL(key) ? ResultType::Code::Success : ResultType::Code::WalWriteFailed;
        };
        const auto check = [this](const TransactionOp& op) { return this->checkWrite(op.key, op.value); };
        ResultType::Code code = ResultType::Code::ValueMismatch;
        while (code == ResultType::Code::ValueMismatch) { // the triggers have not seen the last version of a JSON document
            for (size_t i = 0; i < ops.size(); i++) {
                if (std::exchange(ops[i].isNew, false)) {
                    ResultType before = this->beforeWrite(ops[i].key, ops[i].value);
                    if (before.code != ResultType::Code::Success) {
                        return stoppedAt(i, before);
                    }
                }
            }
            results.clear();
            code = this->shardManager->transact(ops, log, results, check, this->scripted());
        }
        if (code == ResultType::Code::WriteFailed) {
            results.clear();
        }
        if (code != ResultType::Code::Success && code != ResultType::Code::WalWriteFailed) {
            return { code };
        }

        long long affectedRows = 0;
        for (size_t i = 0; i < ops.size(); i++) {
            affectedRows += results[i].affectedRows;
            if (ops[i].writesValue()) {
                results[i] = this->afterWrite(TriggerEvent::Set, ops[i].key, ops[i].value, results[i]);
            } else if (ops[i].deletes()) {
                ops[i].value = results[i].response; // the only copy left, for take(): the error of a trigger replaces the response
                results[i] = this->afterWrite(TriggerEvent::Del, ops[i].key, "", results[i]);
            }
        }
        return { code, "", affectedRows };
    }

    /// Runs `read`, which goes through the keys of `rule`, or gives InvalidRegex if its regex is too slow to finish.
    static ResultType withinTime(const ValidationRule& rule, const std::function<ResultType()>& read) {
        constexpr std::chrono::nanoseconds REGEX_TIME = std::chrono::seconds(10);
        if (!rule.timeLeft) {
            return read();
        }
        rule.timeLeft->store(REGEX_TIME.count());
        ResultType result = read();
        return rule.timeLeft->load() > 0 ? result : ResultType{ ResultType::Code::InvalidRegex };
    }

    ResultType ZestDB::getBy(ValidationRule& valid) {
        valid.restrictTo(ScriptEngine::callerPrefix());
        return withinTime(valid, [&] { return this->shardManager->getBy(valid); });
    }

    ResultType ZestDB::findJson(std::string_view prefix, std::string_view pointer, std::string_view value, ValidationRule rule) {
        const auto& indexes = this->settings.JsonIndexes;
        const auto index = std::ranges::find_if(indexes, [&](const JsonIndexSettings& def) { return def.prefix == prefix && def.pointer == pointer; });
        if (index == indexes.end()) {
            return { ResultType::Code::IndexNotFound };
        }
        const std::optional<std::string> wanted = JsonIndex::normalize(value);
        if (!wanted) {
            return { ResultType::Code::JsonOnly };
        }
        rule.restrictTo(ScriptEngine::callerPrefix());
        return this->shardManager->findJson(*index, *wanted, rule);
    }

    ResultType ZestDB::take(ValidationRule rule) {
        if (this->settings.readOnly) {
            return { ResultType::Code::ReadOnly };
        }
        rule.restrictTo(ScriptEngine::callerPrefix());
        while (true) {
            std::vector<TransactionOp> ops;
            ResultType found = withinTime(rule, [&] {
                for (std::string& key : this->shardManager->firstMatchingKeys(rule)) {
                    ops.push_back({ .kind = TransactionOp::Kind::GetDel, .key = std::move(key) });
                }
                return ResultType{ ResultType::Code::Success, "[]" };
            });
            if (found.code != ResultType::Code::Success || ops.empty()) {
                return found;
            }
            std::vector<ResultType> results;
            ResultType reply = this->transact(ops, results);
            if (reply.code == ResultType::Code::ReadFailed) {
                return { reply.code, ops[results.size() - 1].key }; // this one blocks the others until it is deleted
            }
            if (reply.code != ResultType::Code::Success && reply.code != ResultType::Code::WalWriteFailed) {
                return { reply.code, results.empty() ? "" : results.back().response };
            }
            reply.response = "[";
            reply.affectedRows = 0;
            for (size_t i = 0; i < ops.size(); i++) {
                if (results[i].code == ResultType::Code::KeyNotFound) {
                    continue; // another client took it
                }
                if (results[i].code != ResultType::Code::Success) {
                    reply.code = results[i].code;
                }
                Shard::addRow(reply, ops[i].key, ops[i].value, rule);
            }
            if (reply.affectedRows > 0) {
                reply.response += ']';
                return reply;
            }
        }
    }

    /// Counts one row of setby / delby in `result`, which keeps the code of a row that did not reach the disk.
    static void addRow(ResultType& result, ResultType::Code row) {
        result.affectedRows += row == ResultType::Code::Success;
        if (row == ResultType::Code::WriteFailed || row == ResultType::Code::WalWriteFailed) {
            result.code = row;
        }
    }

    ResultType ZestDB::chooseKeys(ValidationRule& rule, bool perRow, std::vector<std::string>& keys) {
        if (!perRow && (!rule.timeLeft || this->unchecked())) {
            return { ResultType::Code::Success };
        }
        const auto choose = [&] {
            keys = this->shardManager->firstMatchingKeys(rule);
            return ResultType{ ResultType::Code::Success };
        };
        const ResultType chosen = this->unchecked() ? choose() : withinTime(rule, choose); // a confirmed write is replayed, however slow
        if (rule.timeLeft) {
            rule.func = [&keys](std::string_view key) { return std::ranges::binary_search(keys, key); };
        }
        return chosen;
    }

    ResultType ZestDB::setBy(ValidationRule& valid, const std::string& value) {
        return this->setBy(valid, value, valid.limit != UINT_MAX || this->logsRows());
    }

    ResultType ZestDB::setBy(ValidationRule& valid, const std::string& value, bool perRow) {
        const bool enforce = !this->unchecked();

        if (enforce && this->settings.readOnly) {
            return { ResultType::Code::ReadOnly };
        }

        if (enforce && !this->validateValue(value)) {
            return { ResultType::Code::InvalidValue };
        }

        if (enforce && this->settings.jsonOnly) {
            if (!this->isJsonValid(value)) {
                return { ResultType::Code::JsonOnly };
            }
        }

        ValidationRule rule = valid;
        rule.restrictTo(ScriptEngine::callerPrefix());
        std::vector<std::string> keys;
        ResultType result = this->chooseKeys(rule, perRow, keys);
        if (result.code != ResultType::Code::Success) {
            return result;
        }
        if (!perRow) {
            return this->shardManager->setBy(rule, value);
        }
        for (const std::string& key : keys) {
            addRow(result, this->replace(key, value).code);
        }
        return result;
    }

    ResultType ZestDB::delBy(ValidationRule& valid) {
        return this->delBy(valid, valid.limit != UINT_MAX || this->logsRows());
    }

    ResultType ZestDB::delBy(ValidationRule& valid, bool perRow) {
        if (!this->unchecked() && this->settings.readOnly) {
            return { ResultType::Code::ReadOnly };
        }

        ValidationRule rule = valid;
        rule.restrictTo(ScriptEngine::callerPrefix());
        std::vector<std::string> keys;
        ResultType result = this->chooseKeys(rule, perRow, keys);
        if (result.code != ResultType::Code::Success) {
            return result;
        }
        if (!perRow) {
            return this->shardManager->delBy(rule);
        }
        for (const std::string& key : keys) {
            addRow(result, this->del(key).code);
        }
        return result;
    }

    ResultType ZestDB::incr(const std::string& key, int64_t delta) {
        uint64_t expiresAt = 0;
        return this->incrBy(key, delta, expiresAt);
    }

    ResultType ZestDB::incrBy(const std::string& key, int64_t delta, uint64_t& expiresAt) {
        if (this->settings.readOnly) {
            return { ResultType::Code::ReadOnly };
        }

        if (const ResultType::Code code = this->checkKey(key); code != ResultType::Code::Success) {
            return { code };
        }

        if (!this->unchecked() && !this->shardManager->hasRoom(key)) {
            return { ResultType::Code::IndexFull };
        }

        std::unique_lock<std::mutex> order = this->shardManager->lockWrites(key);
        ResultType result = this->shardManager->incr(key, delta, expiresAt);
        result = this->logWrite(key, setCommand(key, result.response, expiresAt), result);
        order.unlock();
        return this->afterWrite(TriggerEvent::Set, key, result.response, result);
    }

    ResultType ZestDB::exists(const std::string& key) {
        if (const ResultType::Code code = this->checkKey(key); code != ResultType::Code::Success) {
            return { code };
        }

        return this->shardManager->exists(key);
    }

    ResultType ZestDB::count(const ValidationRule& valid) {
        ValidationRule reachable = valid;
        reachable.restrictTo(ScriptEngine::callerPrefix());
        return withinTime(reachable, [&] { return this->shardManager->count(reachable); });
    }

    ResultType ZestDB::keys(const ValidationRule& valid) {
        ValidationRule reachable = valid;
        reachable.restrictTo(ScriptEngine::callerPrefix());
        return withinTime(reachable, [&] { return this->shardManager->keys(reachable); });
    }

    bool ZestDB::appendToWAL(const std::string& key, const std::string& command) {
        if (this->replaying.load()) {
            return true;
        }
        // Every caller holds a write order lock, which startReplicationLog() takes too: `active` cannot change here
        if (!this->replicationLog->active()) {
            return this->shardManager->appendToWAL(key, command);
        }
        bool logged = false;
        {
            // The log's lock spans the numbering of the record and its push, so the log stays in sequence order
            std::lock_guard<std::mutex> lock(this->replicationLog->lock());
            std::vector<std::pair<std::string, uint64_t>> before;
            if (this->followsExpiries) {
                before = this->followExpiries(command);
            }
            uint64_t seq = 0;
            logged = this->shardManager->appendToWAL(key, command, &seq);
            if (logged) {
                this->replicationLog->push(seq, command);
            } else if (command.starts_with("multi\n")) { // applied only once logged, unlike the other writes
                for (const auto& [changed, date] : before | std::views::reverse) {
                    this->expiries.set(changed, date);
                }
            }
        }
        this->replicationLog->notify();
        return logged;
    }

    bool ZestDB::syncWAL() {
        std::shared_lock<std::shared_mutex> lock(this->writeMtx);
        return this->shardManager->syncWAL();
    }

    bool ZestDB::takeUnsyncedWrites() {
        if (!std::exchange(unsyncedWrites, false)) {
            return false;
        }
        std::shared_lock<std::shared_mutex> lock(this->writeMtx);
        return std::ranges::any_of(this->shardManager->getShards(), [](const auto& shard) { return shard->getWAL().needsSync(); });
    }

    bool ZestDB::waitsForDisk() {
        std::shared_lock<std::shared_mutex> lock(this->writeMtx);
        return this->settings.fsyncOnWrite;
    }

    std::unique_lock<std::shared_mutex> ZestDB::lockAlone() {
        std::lock_guard<std::mutex> turn(this->flushTurn);
        return std::unique_lock<std::shared_mutex>(this->writeMtx);
    }

    void ZestDB::flush() {
        std::lock_guard<std::mutex> turn(this->flushTurn);
        std::shared_lock<std::shared_mutex> lock(this->writeMtx);
        this->flushLocked();
    }

    bool ZestDB::flushLocked() {
        ZestLog(LogLevel::Debug, "Flushing all shards...");
        return this->shardManager->flush();
    }

    void ZestDB::replayWAL() {
        ZestLog(LogLevel::Info, "Replaying WAL...");
        this->replaying.store(true);
        this->shardManager->replayAllWAL([this](const std::string& cmd) {
            auto resp = this->execCmd(cmd);
            if (resp.code == ResultType::Code::WriteFailed) { // going on would delete the only copy of a confirmed write
                throw std::runtime_error("the WAL cannot be replayed, a value could not be written (disk full?). Nothing is lost: free some space, then start again");
            }
            if (resp.code != ResultType::Code::Success) {
                ZestLog(LogLevel::Warning, std::format("WAL replay: '{}' failed with code {}", cmd, static_cast<int>(resp.code)));
            }
            return responseToJson(resp);
        });
        this->replaying.store(false);
    }

} // namespace Zest
