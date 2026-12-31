#include "Server.hpp"

#include <algorithm>
#include <cstring>
#include <format>
#include <future>
#include <istream>
#include <ranges>

#include "Logger.hpp"
#include "RateLimiter.hpp"
#include "ZestDB.hpp"

namespace Zest {

    namespace {
        /// The reply to a command refused by a rate limit, built once: refusing costs no more than copying it.
        const std::string& rateLimitedReply() {
            static const std::string reply = ZestDB::responseToJson({ ResultType::Code::RateLimited });
            return reply;
        }

        constexpr uint32_t DISCARD_CHUNK = 64 * 1024;
        constexpr uint32_t READ_CHUNK = 64 * 1024;
    } // namespace

    Session::Session(ZestStream stream, ZestDB& db, Limits limits, std::shared_ptr<std::atomic<size_t>> activeSessions, std::shared_ptr<ObserverHub> hub, Aside& aside)
        : stream_(std::move(stream)),
          timer_(std::visit([](auto& s) { return s.get_executor(); }, stream_)),
          heartbeat_(timer_.get_executor()),
          db_(db),
          limits_(limits),
          activeSessions_(std::move(activeSessions)),
          hub_(std::move(hub)),
          pools_(aside) {
        this->activeSessions_->fetch_add(1);
        static std::atomic<uint64_t> nextId{ 1 };
        this->info_.id = nextId.fetch_add(1);
        this->info_.since = std::chrono::steady_clock::now();
    }

    Session::~Session() {
        if (this->subscription_) {
            this->db_.getReplicationLog().unsubscribe(this->subscription_);
        }
        if (!this->snapshotPath_.empty()) {
            std::error_code ec;
            this->snapshot_.close();
            std::filesystem::remove(this->snapshotPath_, ec);
        }
        this->activeSessions_->fetch_sub(1);
    }

    void Session::start() {
        std::error_code endpointError;
        tcp::endpoint remote = std::visit([&endpointError](auto& s) { return s.lowest_layer().remote_endpoint(endpointError); }, stream_);
        if (endpointError) {
            ZestLog(LogLevel::Info, std::format("Session: client left before the session started: {}", endpointError.message()));
            this->close_stream();
            return;
        }
        this->remote_ip_ = clientAddress(remote.address().to_string());
        {
            std::lock_guard<std::mutex> lock(this->infoMtx_);
            this->info_.ip = this->remote_ip_;
            this->info_.port = remote.port();
        }

        if (!this->db_.isAddressAllowed(this->remote_ip_)) {
            ZestLog(LogLevel::Warning, std::format("Session: Unauthorized IP: {}", this->remote_ip_));
            this->queue_write("unauthorized", true);
            return;
        }

        ZestLog(LogLevel::Info, std::format("Session: client connected from {}:{}", this->remote_ip_, remote.port()));

        this->touch();
        this->watch_deadline();
        if (std::holds_alternative<asio::ssl::stream<tcp::socket>>(stream_)) {
            auto& ssl_stream = std::get<asio::ssl::stream<tcp::socket>>(stream_);
            this->waitingForRequest_ = true;
            ssl_stream.async_handshake(asio::ssl::stream_base::server, [self = this->shared_from_this()](std::error_code ec) {
                if (ec) {
                    self->close_stream();
                } else {
                    self->do_read_size();
                }
            });
        } else {
            this->do_read_size();
        }
    }

    void Session::touch() {
        if (this->pushOnly_) {
            this->deadline_ = std::chrono::steady_clock::time_point::max();
            return;
        }
        this->deadline_ = std::chrono::steady_clock::now() + (this->authenticated_ ? this->limits_.idleTimeout : this->limits_.authTimeout);
    }

    void Session::watch_deadline() {
        this->timer_.expires_at(this->deadline_);
        this->timer_.async_wait([self = this->shared_from_this()](std::error_code ec) {
            if (ec) {
                return;
            }
            if (self->aside_) {
                self->touch();
            }
            if (std::chrono::steady_clock::now() >= self->deadline_) {
                ZestLog(LogLevel::Info, std::format("Session: {} timed out", self->remote_ip_));
                self->close_stream();
            } else {
                self->watch_deadline();
            }
        });
    }

    void Session::drain() {
        this->draining_ = true;
        // A request is in progress: do_read_size() closes the session once it is answered
        if (!this->waitingForRequest_) {
            return;
        }
        if (this->write_queue_.empty()) {
            this->close_stream();
        } else {
            this->closing_ = true;
        }
    }

    void Session::closeIfStream() {
        if (this->pushOnly_) {
            this->close_stream();
        }
    }

    void Session::revokeIfUser(const std::string& username) {
        if (this->authenticated_ && this->username_ == username) {
            this->drain();
        }
    }

    void Session::do_read_size() {
        if (this->draining_) {
            if (this->write_queue_.empty()) {
                this->close_stream();
            } else {
                this->closing_ = true;
            }
            return;
        }
        this->touch();
        if (this->unsent_ > MAX_UNSENT) {
            this->paused_ = true; // do_write() calls this again once the client has read enough
            return;
        }
        this->waitingForRequest_ = true;
        auto self(this->shared_from_this());
        std::visit(
            [this, self](auto& stream) {
                asio::async_read(stream, this->buffer_, asio::transfer_exactly(4), [this, self](std::error_code ec, std::size_t length) {
                    this->waitingForRequest_ = false;
                    if (!ec && this->pushOnly_ && this->observers_.empty()) {
                        ZestLog(LogLevel::Warning, std::format("Session: {} sent a request on its replication link, closing it", this->remote_ip_));
                        this->close_stream();
                        return;
                    }
                    if (!ec && length == 4) {
                        std::istream is(&this->buffer_);
                        uint32_t payload_size;
                        is.read(reinterpret_cast<char*>(&payload_size), 4);
                        payload_size = ntohl(payload_size);
                        // Checked before reading the payload, so a client cannot make the server allocate gigabytes
                        // (the limit is lower before authentication)
                        if (payload_size > (this->authenticated_ ? MAX_PAYLOAD_SIZE : MAX_UNAUTHENTICATED_PAYLOAD_SIZE)) {
                            ZestLog(LogLevel::Warning, std::format("Session: payload of {} bytes refused", payload_size));
                            this->queue_write(ZestDB::responseToJson({ ResultType::Code::PayloadTooLarge }) + "\n", true);
                            return;
                        }
                        // Looked up for each request, so a `reload` that changes the user's limits applies at once.
                        // The bandwidth is checked before the payload is read, let alone allocated.
                        this->limiter_ = this->authenticated_ ? this->db_.limiterOf(this->username_) : nullptr;
                        if (this->limiter_ && !this->limiter_->allowBytes(4ULL + payload_size)) {
                            this->discard_request(payload_size);
                            return;
                        }
                        this->do_read_command(payload_size);
                    } else {
                        if (ec != asio::error::operation_aborted) {
                            ZestLog(LogLevel::Info, "Client disconnected");
                        }
                        this->close_stream();
                    }
                });
            },
            stream_);
    }

    void Session::do_read_command(uint32_t payload_size) {
        auto self(this->shared_from_this());
        std::visit(
            [this, self, payload_size](auto& stream) {
                // Into the batch, which is freed after its reply: `buffer_` never shrinks. A piece at a time: the system only gives
                // the reserved memory once it is written, so a client cannot take it with a request that it does not send.
                this->batch_ = {};
                this->batch_.payload.reserve(payload_size);
                const auto nextPiece = [payload_size](const std::error_code& ec, std::size_t done) { return ec ? 0 : std::min<std::size_t>(payload_size - done, READ_CHUNK); };
                asio::async_read(stream, asio::dynamic_buffer(this->batch_.payload), this->touching(nextPiece), [this, self, payload_size](std::error_code ec, std::size_t length) {
                    if (ec || length != payload_size) {
                        this->close_stream();
                        return;
                    }

                    this->batch_.observing = this->pushOnly_;

                    // The tokens of the whole batch are taken at once: the first `allowed` commands run, the others are
                    // refused without being parsed. A batch sent before authentication is not limited, but it is capped
                    // at MAX_UNAUTHENTICATED_PAYLOAD_SIZE.
                    if (this->limiter_) {
                        const std::string& payload = this->batch_.payload;
                        uint64_t commands = 0;
                        for (uint32_t pos = 0; payload_size - pos >= 4;) {
                            uint32_t size;
                            std::memcpy(&size, &payload[pos], 4);
                            size = ntohl(size);
                            if (size > payload_size - pos - 4) {
                                break;
                            }
                            commands += ZestDB::commandCost(std::string_view(payload).substr(pos + 4, size));
                            pos += 4 + size;
                        }
                        this->batch_.allowed = this->limiter_->allowCommands(commands);
                        this->limiter_->addRefused(commands - this->batch_.allowed);
                    }
                    this->run_batch();
                });
            },
            stream_);
    }

    void Session::run_batch() {
        Batch& b = this->batch_;
        const auto addReply = [this](const std::string& reply) {
            this->batch_.reply += this->batch_.reply.empty() ? "" : "\r\n\r\n";
            this->batch_.reply += reply;
        };
        while (b.offset < b.payload.size() && !b.close) {
            uint32_t size = 0;
            const size_t left = b.payload.size() - b.offset;
            if (left >= 4) {
                std::memcpy(&size, &b.payload[b.offset], 4);
                size = ntohl(size);
            }
            if (left < 4 || size > left - 4) {
                addReply(ZestDB::responseToJson({ ResultType::Code::MalformedBatch }));
                break;
            }
            std::string command = b.payload.substr(b.offset + 4, size);
            b.offset += 4 + size_t{ size };

            if (b.observing && !ZestDB::isObserve(command)) {
                ZestLog(LogLevel::Warning, std::format("Session: {} sent another command than observe on its observe link, closing it", this->remote_ip_));
                this->close_stream();
                return;
            }
            b.used += this->limiter_ ? ZestDB::commandCost(command) : 1;
            if (b.reply.size() > MAX_REPLY_SIZE) {
                addReply(ZestDB::responseToJson({ ResultType::Code::PayloadTooLarge }));
                b.close = ++b.tooLarge >= MAX_REFUSALS;
            } else if (b.used > b.allowed) {
                addReply(rateLimitedReply());
            } else if (const bool expiries = this->observes_expiries(command); this->authenticated_ && (!this->pushOnly_ || b.reply.empty()) && (expiries || this->db_.runsAside(command))) {
                // Not after an `observe` of the same batch: its reply must leave before its events, which this thread would send meanwhile
                struct Run {
                    std::string command;
                    std::string reply;
                    bool close = false;
                };

                auto run = std::make_shared<Run>();
                run->command = std::move(command);
                // Of the session, the other thread only reads what no longer changes once it is authenticated
                const auto work = [this, run, expiries, unsynced = this->db_.takeUnsyncedWrites()] {
                    if (unsynced && !this->db_.syncWAL()) {
                        return false;
                    }
                    if (expiries) { // the long part of the command: the rest changes the session
                        this->db_.startExpiryEvents();
                        return true;
                    }
                    run->reply = this->handle_command(run->command, run->close);
                    return !this->db_.takeUnsyncedWrites() || this->db_.syncWAL();
                };
                this->run_aside(this->pools_.commands, work, [this, addReply, run, expiries] {
                    addReply(expiries ? this->handle_command(run->command, run->close) : run->reply);
                    this->batch_.close = run->close;
                    this->run_batch();
                });
                return;
            } else {
                addReply(this->handle_command(command, b.close));
            }
        }

        // Group commit: every command of the batch appended to the WAL, one sync makes them all durable.
        // A batch is never acknowledged before its writes are on disk.
        if (this->db_.takeUnsyncedWrites()) {
            if (this->db_.waitsForDisk() && !this->pushOnly_) { // the same after an `observe`
                this->run_aside(this->pools_.syncs, [this] { return this->db_.syncWAL(); }, [this] { this->finish_batch(); });
                return;
            }
            if (!this->db_.syncWAL()) {
                this->refuse_batch();
                return;
            }
        }
        this->finish_batch();
    }

    void Session::run_aside(ThreadPool& pool, std::function<bool()> work, std::function<void()> next) {
        this->aside_ = true;
        // `self` keeps the session, and `busy` the IO thread, which could otherwise end before the reply when the server stops
        pool.enqueue([self = this->shared_from_this(), work = std::move(work), next = std::move(next), busy = asio::make_work_guard(this->executor())]() mutable {
            bool synced = false;
            try {
                synced = work();
            } catch (const std::exception& e) {
                ZestLog(LogLevel::Error, std::format("Session: {}", e.what()));
            }
            asio::post(busy.get_executor(), [self = std::move(self), next = std::move(next), synced] {
                self->aside_ = false;
                if (synced) {
                    next();
                } else {
                    self->refuse_batch();
                }
            });
        });
    }

    bool Session::observes_expiries(const std::string& command) const {
        if (!this->authenticated_ || !ZestDB::isObserve(command)) {
            return false;
        }
        const std::optional<UserRights> rights = this->db_.rightsOf(this->username_, this->tokenHash_);
        Observer observer;
        return rights && this->db_.parseObserve(command, rights->role, observer, rights->keyPrefix).code == ResultType::Code::Success && observer.onExpire;
    }

    void Session::finish_batch() {
        const Batch batch = std::exchange(this->batch_, {});
        this->queue_write(batch.reply + '\n', batch.close);
        if (!batch.close) {
            this->do_read_size();
        }
    }

    void Session::refuse_batch() {
        ZestLog(LogLevel::Error, "Session: the WAL could not be written, closing without acknowledging the batch");
        this->close_stream();
    }

    void Session::discard_request(uint32_t size) {
        this->discard_ = { .left = size };
        this->discard_next_chunk();
    }

    void Session::discard_next_chunk() {
        Discard& d = this->discard_;
        if (d.left == 0) {
            const bool malformed = d.malformed || d.header != 0 || d.skip != 0;
            this->limiter_->addRefused(d.commands);
            std::string reply;
            const bool tooMany = d.commands > MAX_REFUSALS;
            for (uint64_t i = 0; i < std::min(d.commands, MAX_REFUSALS); i++) {
                reply += (reply.empty() ? "" : "\r\n\r\n") + rateLimitedReply();
            }
            if (malformed) {
                reply += (reply.empty() ? "" : "\r\n\r\n") + ZestDB::responseToJson({ ResultType::Code::MalformedBatch });
            }
            this->queue_write(reply + '\n', tooMany);
            if (!tooMany) {
                this->do_read_size();
            }
            return;
        }

        const uint32_t chunk = std::min(d.left, DISCARD_CHUNK);
        auto self(this->shared_from_this());
        std::visit(
            [this, self, chunk](auto& stream) {
                asio::async_read(stream, this->buffer_, this->touching(asio::transfer_exactly(chunk)), [this, self, chunk](std::error_code ec, std::size_t length) {
                    if (ec || length != chunk) {
                        this->close_stream();
                        return;
                    }
                    Discard& state = this->discard_;
                    const auto* bytes = static_cast<const unsigned char*>(this->buffer_.data().data());
                    for (uint32_t i = 0; i < chunk;) {
                        if (state.skip > 0) {
                            const uint32_t n = std::min(state.skip, chunk - i);
                            state.skip -= n;
                            i += n;
                            continue;
                        }
                        state.length = (state.length << 8) | bytes[i++];
                        if (++state.header < 4) {
                            continue;
                        }
                        // The command's length is complete: the bytes after it in the request are what is left of this chunk
                        // and the chunks still to read
                        const uint32_t after = (chunk - i) + (state.left - chunk);
                        state.header = 0;
                        if (state.length > after || state.malformed) {
                            state.malformed = true;
                            state.skip = after;
                        } else {
                            state.commands++;
                            state.skip = state.length;
                        }
                        state.length = 0;
                    }
                    this->buffer_.consume(chunk);
                    state.left -= chunk;
                    this->discard_next_chunk();
                });
            },
            stream_);
    }

    std::string Session::handle_command(const std::string& cmd, bool& should_close) try {
        if (!this->authenticated_) {
            const std::string authPrefix = "Authorization: ";
            const size_t dotPos = cmd.find('.', authPrefix.size());
            should_close = true;
            if (!cmd.starts_with(authPrefix) || dotPos == std::string::npos) {
                return ZestDB::responseToJson({ ResultType::Code::AuthFailed });
            }

            std::string username = cmd.substr(authPrefix.size(), dotPos - authPrefix.size());
            if (!this->db_.authAllowed(username, this->remote_ip_)) {
                ZestLog(LogLevel::Warning, std::format("Session: user {} is locked out from {} after too many failed authentications", username, this->remote_ip_));
                return ZestDB::responseToJson({ ResultType::Code::AuthFailed });
            }
            const std::string token = cmd.substr(dotPos + 1);
            if (!this->db_.authenticate(username, token)) {
                this->db_.recordAuthResult(username, this->remote_ip_, false);
                return ZestDB::responseToJson({ ResultType::Code::AuthFailed });
            }
            this->tokenHash_ = sha256(token);

            this->db_.recordAuthResult(username, this->remote_ip_, true);
            this->authenticated_ = true;
            this->username_ = std::move(username);
            {
                std::lock_guard<std::mutex> lock(this->infoMtx_);
                this->info_.user = this->username_;
            }
            should_close = false;
            return ZestDB::responseToJson({ ResultType::Code::Success });
        }

        // The role is looked up on every command rather than kept from the login, so a `reload` that removes the user or
        // changes its rights applies to the open session at once
        const std::optional<UserRights> rights = this->db_.rightsOf(this->username_, this->tokenHash_);
        if (!rights) {
            should_close = true;
            return ZestDB::responseToJson({ ResultType::Code::SessionRevoked });
        }

        if (cmd == "replicate" || cmd.starts_with("replicate ")) {
            return ZestDB::responseToJson(this->handle_replicate(cmd, rights->role));
        }
        if (ZestDB::isObserve(cmd)) {
            return ZestDB::responseToJson(this->handle_observe(cmd, rights->role, rights->keyPrefix));
        }

        return ZestDB::responseToJson(this->db_.execCmd(cmd, rights->role, false, this->username_, rights->keyPrefix, this->remote_ip_));
    } catch (const std::exception& e) {

        ZestLog(LogLevel::Error, std::format("Session: command failed with an exception: {}", e.what()));
        return ZestDB::responseToJson({ ResultType::Code::InternalError });
    }

    ResultType Session::handle_replicate(const std::string& cmd, Role role) {
        if (role != Role::Replica || this->pushOnly_) {
            return { ResultType::Code::PermissionDenied };
        }
        std::istringstream in(cmd.substr(std::string_view("replicate").size()));
        std::string historyId;
        uint64_t fromSeq = 0;
        if (!(in >> historyId >> fromSeq) || !(in >> std::ws).eof()) {
            return { ResultType::Code::InvalidValueFormat };
        }
        bool stream = false;
        ResultType result = this->db_.replicationHandshake(this->remote_ip_, historyId, fromSeq, &stream);
        if (result.code == ResultType::Code::Success) {
            this->pushOnly_ = true;
            {
                std::lock_guard<std::mutex> lock(this->infoMtx_);
                this->info_.kind = "replica";
            }
            this->touch();
            // Posted, so what follows goes after the handshake reply, which is queued once the batch is done
            if (stream) {
                asio::post(this->executor(), [self = this->shared_from_this(), fromSeq] { self->start_stream(fromSeq); });
            } else {
                asio::post(this->executor(), [self = this->shared_from_this()] { self->start_fullsync(); });
            }
        }
        return result;
    }

    ResultType Session::handle_observe(const std::string& cmd, Role role, const std::string& keyPrefix) {
        const bool first = this->observers_.empty();
        if (first && this->pushOnly_) {
            return { ResultType::Code::PermissionDenied };
        }
        Observer observer;
        ResultType result = this->db_.parseObserve(cmd, role, observer, keyPrefix);
        if (result.code != ResultType::Code::Success) {
            return result;
        }
        if (this->observers_.size() >= MAX_OBSERVERS) {
            return { ResultType::Code::PayloadTooLarge };
        }
        this->db_.startReplicationLog();
        ReplicationLog& log = this->db_.getReplicationLog();
        const uint64_t expiriesFrom = observer.onExpire ? this->db_.startExpiryEvents() : 0;
        const std::string historyId = this->db_.getHistoryId();
        const uint64_t nextSeq = log.nextSeq();
        if (observer.historyId.empty()) {
            observer.from = nextSeq;
        } else if (std::vector<ReplicationEvent> none; observer.historyId != historyId || observer.from < expiriesFrom || !log.since(observer.from, none, 0)) {
            return { ResultType::Code::HistoryLost };
        }

        // Its reply is queued before any event: the hub runs later on this thread, and catch_up() at the end of a write
        const uint64_t position = this->catchingUp_ ? this->cursor_ : std::max(this->cursor_, this->hub_->position());
        const bool goBack = !first && observer.from < position;
        if (goBack) {
            // The log is read again from there: the others have already got its events up to `position`
            for (Observer& other : this->observers_) {
                other.from = std::max(other.from, position);
            }
            this->hub_->remove(this->shared_from_this());
        }
        if (first || goBack) {
            this->cursor_ = observer.from;
        }
        this->observers_.push_back(std::move(observer));
        if (first || goBack) {
            this->catchingUp_ = !this->hub_->add(this->shared_from_this());
        }
        if (first) {
            this->pushOnly_ = true;
            {
                std::lock_guard<std::mutex> lock(this->infoMtx_);
                this->info_.kind = "observer";
            }
            this->touch();
            this->schedule_heartbeat();
        }
        return { ResultType::Code::Success, std::format("{{\"historyId\":\"{}\",\"nextSeq\":{}}}", historyId, nextSeq) };
    }

    bool Session::wants(const KeyEvent& event) const {
        return std::ranges::any_of(this->observers_, [&event](const Observer& observer) { return observer.wants(event); });
    }

    void Session::catch_up() {
        if (this->hub_->add(this->shared_from_this())) {
            this->catchingUp_ = false;
            return;
        }
        std::vector<ReplicationEvent> events;
        if (!this->db_.getReplicationLog().since(this->cursor_, events, MAX_EVENTS_PER_FRAME) || events.empty()) {
            ZestLog(LogLevel::Warning, std::format("Observe: {} fell more than historySize writes behind, closing its link", this->remote_ip_));
            this->close_stream();
            return;
        }
        std::string lines;
        for (const ReplicationEvent& e : events) {
            for (const KeyEvent& event : ZestDB::keyEvents(e)) {
                if (this->wants(event)) {
                    lines += event.toJson();
                }
            }
        }
        this->cursor_ = events.back().seq + 1;
        this->queue_write(lines.empty() ? "\n" : std::move(lines)); // a heartbeat rather than nothing: its end goes on with the next events
    }

    void Session::push_events(const std::string& lines) {
        if (this->draining_) {
            return;
        }
        if (this->unsent_ > MAX_UNSENT) {
            ZestLog(LogLevel::Warning, std::format("Observe: {} reads its events too slowly, closing its link", this->remote_ip_));
            this->close_stream();
            return;
        }
        this->queue_write(lines);
    }

    ObserverHub::ObserverHub(asio::io_context& io, ZestDB& db)
        : db_(db),
          timer_(io) {
    }

    ObserverHub::~ObserverHub() {
        this->unsubscribe();
    }

    bool ObserverHub::add(const std::shared_ptr<Session>& session) {
        ReplicationLog& log = this->db_.getReplicationLog();
        // run() only sees at the next write that the last observer has left, and the log may have been stopped since
        if (std::ranges::all_of(this->observers_, [](const auto& weak) {
                const auto other = weak.lock();
                return !other || other->observers_.empty();
            })) {
            this->unsubscribe();
        }
        if (this->subscription_ != 0 ? session->cursor_ < this->cursor_ : log.nextSeq() - session->cursor_ > MAX_EVENTS_PER_RUN) {
            return false;
        }
        if (this->subscription_ == 0) {
            this->cursor_ = session->cursor_;
            // Called by every write: one post at most until run() has caught up
            this->subscription_ = log.subscribe(
                [weak = this->weak_from_this()] {
                    if (auto hub = weak.lock()) {
                        hub->wake();
                    }
                },
                false);
        }
        this->observers_.push_back(session);
        if (log.nextSeq() != this->cursor_) {
            this->wake(); // for the events from before the subscription
        }
        return true;
    }

    void ObserverHub::remove(const std::shared_ptr<Session>& session) {
        std::erase_if(this->observers_, [&session](const std::weak_ptr<Session>& weak) { return weak.lock() == session; });
    }

    void ObserverHub::wake() {
        if (!this->awake_.exchange(true)) {
            asio::post(this->timer_.get_executor(), [self = this->shared_from_this()] { self->run(); });
        }
    }

    void ObserverHub::unsubscribe() {
        if (this->subscription_ != 0) {
            this->db_.getReplicationLog().unsubscribe(this->subscription_);
            this->subscription_ = 0;
        }
        this->observers_.clear();
    }

    void ObserverHub::run() {
        std::vector<std::pair<std::shared_ptr<Session>, std::string>> open; // with the events to send to each
        for (const auto& weak : this->observers_) {
            if (auto session = weak.lock(); session && !session->observers_.empty()) {
                open.emplace_back(std::move(session), "");
            }
        }
        if (open.empty()) {
            this->unsubscribe();
            this->awake_ = false;
            return;
        }
        if (open.size() < this->observers_.size()) {
            this->observers_.assign(std::views::keys(open).begin(), std::views::keys(open).end());
        }

        ReplicationLog& log = this->db_.getReplicationLog();
        std::vector<ReplicationEvent> events;
        if (!log.since(this->cursor_, events, MAX_EVENTS_PER_RUN)) {
            ZestLog(LogLevel::Warning, std::format("Observe: more than historySize writes behind, closing {} observers", open.size()));
            for (auto& [session, lines] : open) {
                session->close_stream();
            }
            this->unsubscribe();
            this->awake_ = false;
            return;
        }
        if (events.empty()) {
            this->awake_ = false;
            // A write may have come after since() and found the hub awake
            if (log.nextSeq() != this->cursor_) {
                this->wake();
            }
            return;
        }

        for (const ReplicationEvent& e : events) {
            for (const KeyEvent& event : ZestDB::keyEvents(e)) {
                std::string line; // built once, for the first observer that wants it
                for (auto& [session, lines] : open) {
                    if (e.seq >= session->cursor_ && session->wants(event)) {
                        if (line.empty()) {
                            line = event.toJson();
                        }
                        lines += line;
                    }
                }
            }
        }
        this->cursor_ = events.back().seq + 1;
        for (auto& [session, lines] : open) {
            if (!lines.empty()) {
                session->push_events(lines);
            }
        }

        if (events.size() == MAX_EVENTS_PER_RUN) {
            // More may wait; the sessions of this thread go first
            asio::post(this->timer_.get_executor(), [self = this->shared_from_this()] { self->run(); });
            return;
        }
        this->timer_.expires_after(MIN_INTERVAL);
        this->timer_.async_wait([self = this->shared_from_this()](std::error_code) { self->run(); });
    }

    void Session::start_stream(uint64_t fromSeq) {
        this->cursor_ = fromSeq;
        this->streaming_ = true;
        std::weak_ptr<Session> weak = this->shared_from_this();
        // Called by every write: one post at most until the session has sent what is pending
        this->subscription_ = this->db_.getReplicationLog().subscribe([weak] {
            if (auto session = weak.lock(); session && !session->wakePending_.exchange(true)) {
                asio::post(session->executor(), [session] {
                    session->wakePending_ = false;
                    session->send_events();
                });
            }
        });
        this->send_events();
        this->schedule_heartbeat();
    }

    void Session::start_fullsync() {
        // Nothing else uses these members meanwhile, and the archive is deleted with the session even if it is closed
        const auto archive = [this] {
            if (!this->db_.createReplicaSnapshot(this->snapshotPath_, this->snapshotSeq_)) {
                this->snapshotPath_.clear();
            }
            return true;
        };
        this->run_aside(this->pools_.commands, archive, [this] { this->send_snapshot(); });
    }

    void Session::send_snapshot() {
        if (this->snapshotPath_.empty()) {
            this->close_stream();
            return;
        }
        const std::filesystem::path& zip = this->snapshotPath_;
        std::error_code ec;
        const auto bytes = std::filesystem::file_size(zip, ec);
        this->snapshot_.open(zip, std::ios::binary);
        if (ec || !this->snapshot_) {
            ZestLog(LogLevel::Error, std::format("Replication: cannot read the snapshot {}", zip.string()));
            this->close_stream();
            return;
        }
        ZestLog(LogLevel::Info, std::format("Replication: sending a snapshot of {} bytes to {}, then the writes from {}", bytes, this->remote_ip_, this->snapshotSeq_));
        const std::string item = std::format("{} snapshot {}", this->snapshotSeq_, bytes);
        const uint32_t itemSize = htonl(static_cast<uint32_t>(item.size()));
        const uint32_t frameSize = htonl(static_cast<uint32_t>(item.size() + 4));
        std::string frame(reinterpret_cast<const char*>(&frameSize), 4);
        frame.append(reinterpret_cast<const char*>(&itemSize), 4);
        frame += item;
        this->queue_write(frame);
    }

    void Session::send_snapshot_chunk() {
        std::string chunk(SNAPSHOT_CHUNK, '\0');
        this->snapshot_.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
        chunk.resize(static_cast<size_t>(this->snapshot_.gcount()));
        if (!chunk.empty()) {
            this->queue_write(chunk);
            return;
        }
        this->snapshot_.close();
        std::error_code ec;
        std::filesystem::remove(this->snapshotPath_, ec);
        this->snapshotPath_.clear();
        this->start_stream(this->snapshotSeq_);
    }

    void Session::send_events() {
        if (!this->streaming_ || !this->write_queue_.empty()) {
            return;
        }
        std::vector<ReplicationEvent> events;
        if (!this->db_.getReplicationLog().since(this->cursor_, events, MAX_EVENTS_PER_FRAME)) {
            ZestLog(LogLevel::Warning, std::format("Replication: {} fell more than historySize writes behind, closing its link (it will need a full sync)", this->remote_ip_));
            this->close_stream();
            return;
        }
        if (events.empty()) {
            return;
        }
        // Same framing as a request: a frame of length-prefixed items, each item `<seq> <command>`
        std::string frame(4, '\0');
        for (const ReplicationEvent& e : events) {
            // A replica expires its keys itself: an expiry only moves its position, with a command that changes nothing
            const bool expired = e.cmd.starts_with(EXPIRED);
            const std::string item = std::format("{} {}{}", e.seq, expired ? "exists " : "", std::string_view(e.cmd).substr(expired ? EXPIRED.size() : 0));
            const uint32_t size = htonl(static_cast<uint32_t>(item.size()));
            frame.append(reinterpret_cast<const char*>(&size), 4);
            frame += item;
        }
        const uint32_t total = htonl(static_cast<uint32_t>(frame.size() - 4));
        std::memcpy(frame.data(), &total, 4);
        this->cursor_ = events.back().seq + 1;
        this->queue_write(frame);
    }

    void Session::schedule_heartbeat() {
        this->heartbeat_.expires_after(HEARTBEAT_INTERVAL);
        this->heartbeat_.async_wait([self = this->shared_from_this()](std::error_code ec) {
            if (ec || (!self->streaming_ && self->observers_.empty())) {
                return;
            }
            if (self->write_queue_.empty()) {
                self->queue_write(self->observers_.empty() ? std::string(4, '\0') : "\n");
            }
            self->schedule_heartbeat();
        });
    }

    void Session::queue_write(std::string message, bool closeAfter) {
        bool write_in_progress = !write_queue_.empty();
        unsent_ += message.size();
        write_queue_.push_back(std::move(message));
        closing_ = closeAfter;

        if (!write_in_progress) {
            this->do_write();
        }
    }

    void Session::do_write() {
        auto self(this->shared_from_this());
        std::visit(
            [this, self](auto& stream) {
                asio::async_write(stream, asio::buffer(write_queue_.front()), this->touching(asio::transfer_all()), [this, self](std::error_code ec, std::size_t) {
                    if (!ec) {
                        unsent_ -= write_queue_.front().size();
                        write_queue_.pop_front();
                        if (!write_queue_.empty()) {
                            this->do_write();
                        } else if (closing_) {
                            this->close_stream();
                        } else if (this->snapshot_.is_open()) {
                            this->send_snapshot_chunk();
                        } else if (this->streaming_) {
                            this->send_events();
                        } else if (this->catchingUp_) {
                            this->catch_up();
                        }
                        if (this->paused_ && this->unsent_ <= MAX_UNSENT) {
                            this->paused_ = false;
                            this->do_read_size();
                        }
                    } else {
                        this->close_stream();
                    }
                });
            },
            stream_);
    }

    void Session::close_stream() {
        this->streaming_ = false;
        this->observers_.clear();
        this->catchingUp_ = false;
        this->timer_.cancel();
        this->heartbeat_.cancel();
        std::visit(
            [](auto& s) {
                std::error_code ec;
                s.lowest_layer().shutdown(tcp::socket::shutdown_send, ec); // or Windows drops what the client has not read yet
                s.lowest_layer().close(ec);
            },
            this->stream_);
    }

    void Server::closeStreams() {
        std::lock_guard<std::mutex> lock(this->sessionsMtx_);
        for (auto& weak : this->sessions_) {
            if (auto session = weak.lock()) {
                asio::post(session->executor(), [session] { session->closeIfStream(); });
            }
        }
    }

    std::vector<ClientInfo> Server::clients() {
        std::vector<ClientInfo> open;
        std::lock_guard<std::mutex> lock(this->sessionsMtx_);
        open.reserve(this->sessions_.size());
        for (auto& weak : this->sessions_) {
            if (auto session = weak.lock()) {
                open.push_back(session->info());
            }
        }
        return open;
    }

    bool Server::closeClient(uint64_t id) {
        std::lock_guard<std::mutex> lock(this->sessionsMtx_);
        for (auto& weak : this->sessions_) {
            if (auto session = weak.lock(); session && session->info().id == id) {
                asio::post(session->executor(), [session] { session->kill(); });
                return true;
            }
        }
        return false;
    }

    void Server::revokeUser(const std::string& username) {
        std::lock_guard<std::mutex> lock(this->sessionsMtx_);
        for (auto& weak : this->sessions_) {
            if (auto session = weak.lock()) {
                // The session checks its user on its own thread, where its members may be read
                asio::post(session->executor(), [session, username] { session->revokeIfUser(username); });
            }
        }
    }

    bool dualStackAvailable() {
        asio::io_context io;
        tcp::acceptor probe(io);
        std::error_code ec;
        static_cast<void>(probe.open(tcp::v6(), ec));
        if (!ec) {
            static_cast<void>(probe.set_option(asio::ip::v6_only(false), ec));
        }
        if (!ec) {
            static_cast<void>(probe.bind(tcp::endpoint(asio::ip::address_v6::any(), 0), ec));
        }
        return !ec;
    }

    void claimPort(tcp::acceptor::native_handle_type socket) {
#ifdef _WIN32
        constexpr int option = SO_EXCLUSIVEADDRUSE; // SO_REUSEADDR lets two servers share the port there
#else
        constexpr int option = SO_REUSEADDR;
#endif
        const int on = 1;
        if (::setsockopt(socket, SOL_SOCKET, option, reinterpret_cast<const char*>(&on), sizeof(on)) != 0) {
            ZestLog(LogLevel::Warning, "Server: cannot keep the port for this server only");
        }
    }

    std::string clientAddress(std::string address) {
        constexpr std::string_view mapped = "::ffff:";
        if (address.starts_with(mapped) && address.find('.') != std::string::npos) {
            address.erase(0, mapped.size());
        }
        return address;
    }

    tcp::acceptor Server::listenOn(asio::io_context& io, uint16_t port) {
        const bool dualStack = dualStackAvailable();
        if (!dualStack) {
            ZestLog(LogLevel::Warning, "Server: IPv6 is not available on this host, listening on IPv4 only");
        }
        const tcp::endpoint endpoint(dualStack ? tcp::v6() : tcp::v4(), port);
        tcp::acceptor acceptor(io);
        acceptor.open(endpoint.protocol());
        if (dualStack) {
            // Off by default on Windows: without it, an IPv6 socket refuses IPv4 clients
            acceptor.set_option(asio::ip::v6_only(false));
        }
        claimPort(acceptor.native_handle());
        acceptor.bind(endpoint);
        acceptor.listen();
        return acceptor;
    }

    std::vector<std::unique_ptr<asio::io_context>> Server::makeWorkers() {
        std::vector<std::unique_ptr<asio::io_context>> workers;
        const unsigned int threads = std::max(1u, std::thread::hardware_concurrency());
        workers.reserve(threads + size_t{ 1 });
        for (unsigned int i = 0; i <= threads; i++) {
            workers.push_back(std::make_unique<asio::io_context>(1));
        }
        return workers;
    }

    std::vector<std::shared_ptr<ObserverHub>> Server::makeHubs(const std::vector<std::unique_ptr<asio::io_context>>& workers, ZestDB& db) {
        std::vector<std::shared_ptr<ObserverHub>> hubs;
        for (size_t i = 0; i + 1 < workers.size(); i++) {
            hubs.push_back(std::make_shared<ObserverHub>(*workers[i], db));
        }
        return hubs;
    }

    Server::Server(asio::io_context&, uint16_t port, ZestDB& db)
        : workers_(makeWorkers()),
          hubs_(makeHubs(workers_, db)),
          ssl_context_(asio::ssl::context::tls_server),
          acceptor_(listenOn(*workers_.back(), port)),
          accept_retry_timer_(*workers_.back()),
          db_(db),
          useSSL_(db.getSettings().useSSL),
          maxConnections_(db.getSettings().MaxConnections),
          limits_{ std::chrono::seconds(db.getSettings().AuthTimeout), std::chrono::seconds(db.getSettings().IdleTimeout) } {
        for (auto& worker : this->workers_) {
            this->workGuards_.push_back(asio::make_work_guard(*worker));
        }
        ZestLog(LogLevel::Info, std::format("Server: listening on port {} with {} IO threads", port, this->hubs_.size()));
        if (this->useSSL_) {
            ssl_context_.set_options(asio::ssl::context::default_workarounds | asio::ssl::context::no_sslv2 | asio::ssl::context::no_sslv3 | asio::ssl::context::no_tlsv1 | asio::ssl::context::no_tlsv1_1 | asio::ssl::context::single_dh_use);
            ssl_context_.use_certificate_chain_file(this->db_.getSettings().SSLCertPath.string());
            ssl_context_.use_private_key_file(this->db_.getSettings().SSLKeyPath.string(), asio::ssl::context::pem);
        }
        this->do_accept();
        for (auto& worker : this->workers_) {
            std::promise<void> finished;
            this->workersDone_.push_back(finished.get_future());
            this->workerThreads_.emplace_back([&worker, done = std::move(finished)]() mutable {
                worker->run();
                done.set_value();
            });
        }
    }

    Server::~Server() {
        try {
            this->stop();
        } catch (const std::exception& e) {
            ZestLog(LogLevel::Error, std::format("Server: stop failed while destroying the server: {}", e.what()));
        }
    }

    void Server::stop() {
        if (this->stopped_.exchange(true)) {
            return;
        }
        std::promise<void> closed;
        asio::post(this->acceptor_.get_executor(), [this, &closed] {
            std::error_code ec;
            static_cast<void>(this->acceptor_.close(ec));
            if (ec) {
                ZestLog(LogLevel::Error, std::format("Server: stop failed while destroying the server: {}", ec.message()));
            }
            this->accept_retry_timer_.cancel();
            closed.set_value();
        });
        closed.get_future().wait();

        // Ask every session to finish its current request and close. Resetting the work guards lets each worker's run()
        // return once its sessions are closed, which is what the futures below wait for.
        size_t open = 0;
        {
            std::lock_guard<std::mutex> lock(this->sessionsMtx_);
            for (auto& weak : this->sessions_) {
                if (auto session = weak.lock()) {
                    open++;
                    asio::post(session->executor(), [session] { session->drain(); });
                }
            }
        }
        for (auto& guard : this->workGuards_) {
            guard.reset();
        }
        if (open > 0) {
            ZestLog(LogLevel::Info, std::format("Server: waiting for {} sessions to send their last reply", open));
        }
        const auto deadline = std::chrono::steady_clock::now() + DRAIN_TIMEOUT;
        bool drained = true;
        for (auto& done : this->workersDone_) {
            drained = done.wait_until(deadline) == std::future_status::ready && drained;
        }
        if (!drained) {
            ZestLog(LogLevel::Warning, std::format("Server: sessions still busy after {}s, closing them", DRAIN_TIMEOUT.count()));
        }
        for (auto& worker : this->workers_) {
            worker->stop();
        }
        for (auto& t : this->workerThreads_) {
            if (t.joinable() && t.get_id() != std::this_thread::get_id()) {
                t.join();
            }
        }
        this->aside_.commands.waitAll(); // they use the database, which stops next
        this->aside_.syncs.waitAll();
        // The sessions still busy: no thread runs them any more
        const std::lock_guard<std::mutex> lock(this->sessionsMtx_);
        for (auto& weak : this->sessions_) {
            if (auto session = weak.lock()) {
                session->kill();
            }
        }
    }

    void Server::do_accept() {
        const size_t index = this->nextWorker_++ % this->hubs_.size();
        this->acceptor_.async_accept(this->workers_[index]->get_executor(), [this, index](std::error_code ec, tcp::socket socket) {
            if (ec == asio::error::operation_aborted || this->stopped_) { // stop() would not drain this session
                return;
            }
            if (ec) {
                ZestLog(LogLevel::Warning, std::format("Server: accept failed: {}", ec.message()));
                this->accept_retry_timer_.expires_after(std::chrono::milliseconds(100));
                this->accept_retry_timer_.async_wait([this](std::error_code timerError) {
                    if (!timerError) {
                        this->do_accept();
                    }
                });
                return;
            }

            if (this->activeSessions_->load() >= this->maxConnections_) {
                ZestLog(LogLevel::Warning, std::format("Server: refusing a connection, {} sessions already open", this->maxConnections_));
                std::error_code ignored;
                static_cast<void>(socket.close(ignored));
            } else {
                // Or a reply waits for the client to acknowledge the one before, up to 40 ms on Linux
                std::error_code ignored;
                static_cast<void>(socket.set_option(tcp::no_delay(true), ignored));
                auto executor = socket.get_executor();
                std::shared_ptr<Session> session;
                if (this->useSSL_) {
                    session = std::make_shared<Session>(asio::ssl::stream<tcp::socket>(std::move(socket), this->ssl_context_), this->db_, this->limits_, this->activeSessions_, this->hubs_[index], this->aside_);
                } else {
                    session = std::make_shared<Session>(std::move(socket), this->db_, this->limits_, this->activeSessions_, this->hubs_[index], this->aside_);
                }
                {
                    // Pruned on each connection, so the list does not keep growing with closed sessions
                    std::lock_guard<std::mutex> lock(this->sessionsMtx_);
                    std::erase_if(this->sessions_, [](const std::weak_ptr<Session>& weak) { return weak.expired(); });
                    this->sessions_.push_back(session);
                }
                asio::dispatch(executor, [session] { session->start(); });
            }
            this->do_accept();
        });
    }

} // namespace Zest
