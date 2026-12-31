#pragma once

#include <asio.hpp>
#include <asio/ssl.hpp>
#include <atomic>
#include <chrono>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <variant>
#include <vector>

#include "Settings.hpp"
#include "ThreadPool.hpp"

namespace Zest {

    using asio::ip::tcp;

    class ZestDB;
    struct KeyEvent;
    struct Observer;
    class UserLimiter;

    /// True if this host can listen on IPv6 and IPv4 with one socket (false where IPv6 is disabled, as in some containers).
    bool dualStackAvailable();
    /// Keeps every other program off the port that `socket` is about to listen on. On Linux and macOS, it can also listen again
    /// right after a restart.
    void claimPort(tcp::acceptor::native_handle_type socket);
    /// The address of a client as the logs and allow-lists show it: an IPv4 client of a dual-stack socket arrives as
    /// `::ffff:10.0.0.1`, which gives `10.0.0.1`. Other addresses are returned as is.
    std::string clientAddress(std::string address);

    /// A client connection, plain or TLS; the session code is written once for both through std::visit.
    using ZestStream = std::variant<tcp::socket, asio::ssl::stream<tcp::socket>>;

    class Session;

    /// An open connection, as `clients` lists it.
    struct ClientInfo {
        uint64_t id = 0;  // never reused while the server runs
        std::string user; // empty before the authentication
        std::string ip;
        uint16_t port = 0;
        std::string_view kind = "client"; // or "observer", "replica"
        std::chrono::steady_clock::time_point since;
    };

    /// The observers (`observe`) of one IO thread. It reads each write of the replication log once for all of them, and at
    /// most every MIN_INTERVAL: the writers then pay the same whatever the number of observers.
    ///
    /// Used on its IO thread only, except for the wake-up a writer posts.
    class ObserverHub : public std::enable_shared_from_this<ObserverHub> {
    public:
        ObserverHub(asio::io_context& io, ZestDB& db);
        ~ObserverHub();
        /// Sends to `session` the events it wants, from its cursor on. @return false if it is too far behind the other
        /// observers: it must first catch up on its own.
        bool add(const std::shared_ptr<Session>& session);
        /// Stops sending events to `session`.
        void remove(const std::shared_ptr<Session>& session);

        /// The sequence number of the next event to read: the observers got those before it.
        uint64_t position() const {
            return this->cursor_;
        }

    private:
        /// Hands the new events to the observers, then runs again until there is none left.
        void run();
        /// Posts a run(), unless one is running or scheduled.
        void wake();
        /// Stops following the log: no observer is left, or it dropped events the hub had not read.
        void unsubscribe();

        static constexpr size_t MAX_EVENTS_PER_RUN = 1024;
        static constexpr std::chrono::milliseconds MIN_INTERVAL{ 5 };

        ZestDB& db_;
        asio::steady_timer timer_;
        std::vector<std::weak_ptr<Session>> observers_;
        uint64_t subscription_ = 0;
        uint64_t cursor_ = 0;              // sequence number of the next event to read
        std::atomic<bool> awake_{ false }; // run() is running or scheduled: the writers need not wake it
    };

    /// One client connection. It reads length-prefixed batches, runs their commands with ZestDB::execCmd and writes back
    /// one JSON reply per command.
    ///
    /// A session lives on one IO thread: its handlers never run concurrently, so its members need no lock. Only the slow
    /// commands and the syncs run on other threads (see run_aside()). It keeps itself alive through the shared_ptr captured by each pending asynchronous operation, and is destroyed once none is left.
    class Session : public std::enable_shared_from_this<Session> {
    public:
        /// How long a client may stay silent: before authenticating, then once authenticated.
        struct Limits {
            std::chrono::seconds authTimeout;
            std::chrono::seconds idleTimeout;
        };

        /// The threads that do what would hold an IO thread, and so its other sessions. Apart, so that the writes do not wait for
        /// the slow commands.
        struct Aside {
            ThreadPool commands;
            ThreadPool syncs;
        };

        /// How many requests can wait for the disk at once: they share the syncs, so the more the better, and only sleep.
        static constexpr size_t SYNC_THREADS = 64;

        /// `activeSessions` counts the open sessions for MaxConnections; this session adds itself and removes itself.
        Session(ZestStream stream, ZestDB& db, Limits limits, std::shared_ptr<std::atomic<size_t>> activeSessions, std::shared_ptr<ObserverHub> hub, Aside& aside);
        ~Session();
        /// Checks the client's address, starts the inactivity timer, runs the TLS handshake if needed, then reads.
        void start();
        /// Server shutdown: an idle session closes now; a session processing a request finishes it, sends the reply,
        /// then closes instead of reading the next one. Must run on the session's executor.
        void drain();
        /// Closes the session like drain() if it is authenticated as `username` (deleted user, or new password).
        /// Must run on the session's executor.
        void revokeIfUser(const std::string& username);
        /// Closes the session if it is the link of a replica or an observer. Must run on the session's executor.
        void closeIfStream();

        /// Closes the connection at once, whatever it is doing. Must run on the session's executor, or once no thread runs it.
        void kill() {
            this->close_stream();
        }

        /// What `clients` shows of the session. The only method safe from any thread, with executor().
        ClientInfo info() const {
            std::lock_guard<std::mutex> lock(this->infoMtx_);
            return this->info_;
        }

        /// The executor (IO thread) the session runs on.
        asio::any_io_executor executor() {
            return this->timer_.get_executor();
        }

    private:
        friend class ObserverHub;

        /// Reads the 4-byte length of the next request (or closes the session while draining). Waits first until the client
        /// has read enough of the earlier replies (MAX_UNSENT).
        void do_read_size();
        /// Reads a request of `size` bytes, then runs it with run_batch().
        void do_read_command(uint32_t size);
        /// Runs the commands left in `batch_`, syncs the WAL once, then calls finish_batch(). Stops at a slow command, and goes on
        /// once it has run on another thread.
        void run_batch();
        /// True if `command` is an `observe … on expire` that the user may run: reading the TTL of every key takes long the first time.
        bool observes_expiries(const std::string& command) const;
        /// Runs `work` in `pool`, then `next` on the IO thread. Closes the session without acknowledging the batch if `work`
        /// throws, or returns false: its writes could not be synced.
        void run_aside(ThreadPool& pool, std::function<bool()> work, std::function<void()> next);
        /// Sends the replies of the batch, then reads the next request.
        void finish_batch();
        /// Closes the session, for a batch whose writes could not be synced.
        void refuse_batch();
        /// Reads and drops a request of `size` bytes that the bandwidth limit refused, a chunk at a time without
        /// allocating it, then answers `RateLimited` to each of its commands.
        void discard_request(uint32_t size);
        /// Reads the next chunk of the request being discarded and counts the commands it holds.
        void discard_next_chunk();
        /// Runs one command. Before authentication, only `Authorization: <user>.<token>` is accepted. `should_close` is
        /// set when the connection must be closed after the reply (failed authentication, revoked user).
        std::string handle_command(const std::string& cmd, bool& should_close);
        /// `replicate <historyId> <fromSeq>`, for the `replica` role only, once per session (see ZestDB::replicationHandshake).
        ResultType handle_replicate(const std::string& cmd, Role role);
        /// `observe <mode> <pattern> [on <set|del|expire>...] [from <historyId> <seq>]`: from the reply on, the session only
        /// sends events, and only takes more `observe`. The response is `{"historyId":..,"nextSeq":..}`.
        ResultType handle_observe(const std::string& cmd, Role role, const std::string& keyPrefix);
        /// Sends events to an observer, or closes its link if it does not read them fast enough (MAX_UNSENT).
        void push_events(const std::string& lines);
        /// Hands an observer over to the hub, or sends it the next events of the log if it is too far behind. The end of each
        /// write calls it again, so an observer that resumes gets the old events as fast as it reads them.
        void catch_up();
        /// True if one of the `observe` of the session asked for `event`.
        bool wants(const KeyEvent& event) const;
        /// Turns the session into the sender of a replica: from `fromSeq` on, every write of the replication log is
        /// sent to it, and a heartbeat when there is none.
        void start_stream(uint64_t fromSeq);
        /// Full sync: archives the database on another thread, then calls send_snapshot().
        void start_fullsync();
        /// Sends the header item `<seq> snapshot <bytes>` and the archive's bytes, then streams from `<seq>`.
        void send_snapshot();
        /// Sends the next chunk of the snapshot, or starts the stream once it is all sent.
        void send_snapshot_chunk();
        /// Sends the events after the cursor, MAX_EVENTS_PER_FRAME at most, unless a write is in progress (its end
        /// calls it again). Closes the link if the log no longer holds the cursor: the replica then needs a full sync.
        void send_events();
        /// Sends an empty frame (an empty line to an observer) every HEARTBEAT_INTERVAL while nothing else is being sent.
        void schedule_heartbeat();

        /// Pushes the inactivity deadline back (AuthTimeout before authentication, IdleTimeout after).
        void touch();

        /// `condition`, the completion condition of a transfer, which also calls touch() at each piece while more are left:
        /// a client that still sends or receives is not idle. Not before authentication, as AuthTimeout covers the whole
        /// request, nor once the session must end.
        auto touching(auto condition) {
            return [this, condition](const std::error_code& ec, std::size_t done) mutable {
                const std::size_t next = condition(ec, done);
                if (done > 0 && (next > 0 || this->write_queue_.size() > 1) && this->authenticated_ && !this->draining_) {
                    this->touch();
                }
                return next;
            };
        }

        /// Closes the session once the deadline passes; re-arms itself when touch() moved the deadline.
        void watch_deadline();
        /// Queues a reply and starts writing if no write is in progress (asio allows one write at a time per stream).
        /// `closeAfter` closes the connection once everything queued has been sent.
        void queue_write(std::string message, bool closeAfter = false);
        /// Writes the first queued reply, then the next ones in turn.
        void do_write();

        /// Cancels the timer and closes the socket, which aborts the pending reads and writes.
        void close_stream();

        static constexpr uint32_t MAX_UNAUTHENTICATED_PAYLOAD_SIZE = 1024 * 1024;
        static constexpr uint32_t MAX_PAYLOAD_SIZE = 64 * 1024 * 1024;
        static constexpr size_t MAX_EVENTS_PER_FRAME = 1024;             // fewer once they take 16 MiB, see ReplicationLog::since()
        static constexpr size_t MAX_UNSENT = size_t{ 16 } * 1024 * 1024; // bytes waiting for a client that does not read them
        static constexpr size_t MAX_OBSERVERS = 64;                      // `observe` commands of one session
        static constexpr uint64_t MAX_REFUSALS = 1'000'000;              // replies to commands not run, before closing the connection
        static constexpr std::chrono::seconds HEARTBEAT_INTERVAL{ 1 };
        static constexpr size_t SNAPSHOT_CHUNK = size_t{ 1024 } * 1024;

        ZestStream stream_;
        asio::steady_timer timer_;
        asio::steady_timer heartbeat_;
        std::chrono::steady_clock::time_point deadline_;
        asio::streambuf buffer_;
        ZestDB& db_;
        Limits limits_;
        std::shared_ptr<std::atomic<size_t>> activeSessions_;

        mutable std::mutex infoMtx_;
        ClientInfo info_;
        std::string remote_ip_;
        std::string username_;
        std::string tokenHash_; // of the token the session logged in with: a new password makes it stale
        bool authenticated_ = false;
        bool pushOnly_ = false;            // past a `replicate` or `observe`: takes no other request, never idle-timed out
        std::vector<Observer> observers_;  // not empty on an observer's link while it is open
        bool catchingUp_ = false;          // an observer that catch_up() serves, not the hub
        std::shared_ptr<ObserverHub> hub_; // of the session's IO thread
        bool streaming_ = false;           // sending the replication log from cursor_
        uint64_t cursor_ = 0;              // sequence number of the next event to send
        uint64_t subscription_ = 0;
        std::atomic<bool> wakePending_{ false }; // a send_events() is already posted for the new events
        std::filesystem::path snapshotPath_;     // the full sync's archive, deleted with the session
        std::ifstream snapshot_;                 // open while its bytes are being sent
        uint64_t snapshotSeq_ = 0;
        std::shared_ptr<UserLimiter> limiter_; // the user's limits, looked up for each request (null: unlimited)

        /// Where the parsing of a discarded request stands.
        struct Discard {
            uint32_t left = 0;      // bytes of the request not read yet
            uint32_t skip = 0;      // bytes left of the current command
            uint32_t header = 0;    // bytes of the current command's length read so far
            uint32_t length = 0;    // that length, decoded from its big-endian bytes read so far
            uint64_t commands = 0;  // commands found
            bool malformed = false; // a command length goes past the end of the request
        } discard_;

        /// The request being run.
        struct Batch {
            std::string payload;
            size_t offset = 0; // of the next command
            std::string reply;
            uint64_t allowed = UINT64_MAX; // commands within the rate limit
            uint64_t used = 0;
            uint64_t tooLarge = 0;  // commands not run because of the size of the replies before them
            bool observing = false; // since an earlier request
            bool close = false;     // after the reply
        } batch_;

        Aside& pools_;
        bool aside_ = false; // the batch, or the archive of a full sync, goes on in another thread

        std::deque<std::string> write_queue_;
        size_t unsent_ = 0;              // bytes of write_queue_
        bool closing_ = false;           // close once the queue is written
        bool waitingForRequest_ = false; // idle: waiting for the TLS handshake, or for the length of the next request
        bool paused_ = false;            // no request is read until the queue gets shorter
        bool draining_ = false;          // the server is stopping, or the user was revoked
    };

    /// The TCP server of `DBPort`. It runs one io_context per CPU core, each on its own thread; every new connection is
    /// given to the next one in turn and stays on it. One more thread only accepts the connections.
    class Server {
    public:
        /// Binds the port, loads the TLS certificate when `useSSL` is set, then starts accepting on the IO threads.
        Server(asio::io_context& io_context, uint16_t port, ZestDB& db);
        ~Server();
        /// Stops accepting, lets every session answer the request it is processing (DRAIN_TIMEOUT at most), closes the
        /// rest and joins the IO threads. Does nothing the second time.
        void stop();

        /// Closes every session of `username`: an idle one at once, a busy one once its current command is answered.
        void revokeUser(const std::string& username);
        /// The open connections, by id.
        std::vector<ClientInfo> clients();
        /// Closes the connection `id` at once. @return false if it is not open.
        bool closeClient(uint64_t id);
        /// Closes the link of every replica and observer (after a `restore`: the data changed without any event).
        void closeStreams();

        /// Number of open client sessions, authenticated or not.
        size_t connections() const {
            return this->activeSessions_->load();
        }

    private:
        /// Accepts the next connection on the next IO thread, refusing it above MaxConnections; retries after an error.
        void do_accept();
        /// One io_context per hardware thread, then the one that accepts the connections.
        static std::vector<std::unique_ptr<asio::io_context>> makeWorkers();
        /// One hub for each of `workers` that serves sessions.
        static std::vector<std::shared_ptr<ObserverHub>> makeHubs(const std::vector<std::unique_ptr<asio::io_context>>& workers, ZestDB& db);
        /// Listens on `port` for IPv6 and IPv4 clients, or IPv4 only where dualStackAvailable() is false.
        static tcp::acceptor listenOn(asio::io_context& io, uint16_t port);

        static constexpr std::chrono::seconds DRAIN_TIMEOUT{ 5 };

        std::vector<std::unique_ptr<asio::io_context>> workers_;
        std::vector<std::shared_ptr<ObserverHub>> hubs_; // one per worker, except the last one
        std::vector<asio::executor_work_guard<asio::io_context::executor_type>> workGuards_;
        std::vector<std::thread> workerThreads_;
        std::vector<std::future<void>> workersDone_; // ready once a worker's run() returned
        std::mutex sessionsMtx_;
        std::vector<std::weak_ptr<Session>> sessions_; // to drain them on stop; weak so they still die on their own
        size_t nextWorker_ = 0;
        std::atomic<bool> stopped_ = false;

        asio::ssl::context ssl_context_;
        tcp::acceptor acceptor_;
        asio::steady_timer accept_retry_timer_;
        ZestDB& db_;

        bool useSSL_;
        size_t maxConnections_;
        Session::Limits limits_;
        std::shared_ptr<std::atomic<size_t>> activeSessions_ = std::make_shared<std::atomic<size_t>>(0);
        Session::Aside aside_{ ThreadPool(hubs_.size()), ThreadPool(Session::SYNC_THREADS) };
    };

} // namespace Zest
