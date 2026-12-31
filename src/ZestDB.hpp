#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <shared_mutex>
#include <thread>
#include <unordered_map>

#include "ExpiryQueue.hpp"
#include "RateLimiter.hpp"
#include "ReplicationLog.hpp"
#include "Replicator.hpp"
#include "ScriptEngine.hpp"
#include "Server.hpp"
#include "Settings.hpp"
#include "ShardManager.hpp"
#include "WAL.hpp"

// lib/httplib.hpp takes seconds to compile: only the files that use the HTTP server include it
namespace httplib {
    class Server;
}

namespace Zest {

    class FolderLock;

    /// A change as the observers see it: a key got a value, was deleted, or expired.
    struct KeyEvent {
        enum class Type {
            Set,
            Del,
            Expire
        };
        uint64_t seq;
        Type type;
        std::string_view key;
        std::string_view rest; // what follows the key in the WAL record: the quoted value is in it

        /// The JSON line sent to the observers.
        std::string toJson() const;
    };

    /// What an `observe` command asked for.
    struct Observer {
        ValidationRule rule;
        bool onSet = true;
        bool onDel = true;
        bool onExpire = false;
        std::string historyId; // the history of `from` as the client gave it, empty without a `from`
        uint64_t from = 0;     // the first sequence number it wants

        bool wants(const KeyEvent& event) const {
            const bool typeWanted = event.type == KeyEvent::Type::Set ? this->onSet : event.type == KeyEvent::Type::Del ? this->onDel : this->onExpire;
            return typeWanted && event.seq >= this->from && this->rule.matches(event.key);
        }
    };

    /// A matching rule built from a mode and a pattern; `result` is false when the mode or the pattern is invalid.
    struct CreationValidationRuleResult {
        ValidationRule rule;
        bool result;
    };

    /// A user of config.yaml.
    struct UserEntry {
        std::string tokenHash; // sha256 of the token the client sends; empty until the first login if `savedHash` is a slow one
        Role role;
        UserLimits limits;          // already resolved against the top-level limits
        std::string keyPrefix = ""; // the only keys the user reaches start with it; empty for no limit
        std::string savedHash = ""; // the `tokenHash` of config.yaml: a slowHash(), or `tokenHash` itself; empty for a `password`
    };

    /// What a user may do.
    struct UserRights {
        Role role;
        std::string keyPrefix;
    };

    /// The database: parses commands, checks permissions and values, runs the triggers, writes the WAL and coordinates the shards.
    /// It also owns the TCP server, the HTTP stats server, the script engine and the background flush and archive threads.
    ///
    /// Locking: `writeMtx` protects the configuration and the shard manager's lifetime, not the data. execCmd holds it
    /// in shared mode for the whole command (exclusive for `reload` and `scfg`; `restore` and archiving take it exclusively
    /// for a moment). The public data methods below do not take it, which is why scripts can call them from inside a command.
    ///
    /// Each write method checks the value, runs the `before` triggers, writes to its shard, appends its effect to the WAL
    /// (buffered: execCmd syncs it once per command), then runs the `after` triggers. transact() logs and syncs its record
    /// before it changes the shards instead.
    class ZestDB {
    public:
        /// Reads config.yaml, opens the shards, loads the scripts, replays the WAL, starts the TCP server, then starts
        /// the flush and archive threads and prepares the HTTP stats server (main() makes it listen).
        ZestDB();
        /// Reads `config.yaml` from `configDir` instead of the current folder.
        explicit ZestDB(std::filesystem::path configDir);
        /// Stops the database if stop() was not called.
        ~ZestDB();

        /// Value of `key`. KeyNotFound for a missing or expired key, InvalidKey for a key longer than MaxKeySize.
        ResultType get(const std::string& key);
        /// Success if the value of `key` equals `expected`, KeyNotFound or ValueMismatch otherwise. With a null `expected`,
        /// Success if the key does not exist, KeyExists otherwise.
        ResultType check(const std::string& key, const std::string* expected);
        /// The text of the JSON value at `pointer` (RFC 6901) in the value of `key`. PathNotFound if there is none, NotJson
        /// if the value of `key` is not JSON.
        ResultType jget(const std::string& key, std::string_view pointer);
        /// Replaces or adds the JSON `value` at `pointer`, without a value deletes what is there. The rest of the document
        /// and the TTL are kept. Written with cas, so another write is never lost: it starts over on a conflict.
        ResultType jset(const std::string& key, std::string_view pointer, const std::string* value);
        /// Adds `delta` to the integer at `pointer`, 0 if there is none, in the same way. The new number is the response.
        ResultType jincr(const std::string& key, std::string_view pointer, int64_t delta);
        /// Stores `value` (expiry date in ms, 0 for none), with validation, triggers and WAL.
        /// With `returnOld`, `response` holds the value it replaced, empty if there was none.
        ResultType set(const std::string& key, std::string value, uint64_t expiresAt = 0, bool returnOld = false);
        /// Deletes `key`, with the `del` triggers and WAL. With `expected`, only if its value equals it; ValueMismatch otherwise.
        /// With `returnOld`, `response` holds the deleted value.
        ResultType del(const std::string& key, const std::string* expected = nullptr, bool returnOld = false);

        /// Runs `ops` as one transaction, with validation, triggers and WAL: all of them are applied, or none.
        /// `results` receives one result per op when they are (Success, or WalWriteFailed). Otherwise its last one is the
        /// failure of the op that stopped the transaction, and it is empty when the server could not write.
        ResultType transact(std::vector<TransactionOp>& ops, std::vector<ResultType>& results);

        /// Sets (absolute date in ms) or removes (0) the expiry of an existing key. Logged in the WAL; runs no trigger.
        /// With `returnValue`, `response` holds its value.
        ResultType setTTL(const std::string& key, uint64_t expiresAt, bool returnValue = false);
        /// Seconds before `key` expires, `-1` without expiry, `-2` if it does not exist.
        ResultType getTTL(const std::string& key);

        /// The matching keys and their values as a JSON array of `{key: value}` objects; with a limit, the smallest keys, sorted.
        ResultType getBy(ValidationRule& valid);
        /// The entries that match `rule` and hold the JSON `value` at `pointer`, sorted, like getBy(). IndexNotFound unless
        /// `JsonIndexes` has this prefix and pointer.
        ResultType findJson(std::string_view prefix, std::string_view pointer, std::string_view value, ValidationRule rule);
        /// Deletes the first `rule.limit` matching keys in one transaction, and returns them like getBy(). Empty only if there is
        /// none left: it starts over when other clients took them all first. If an `after` trigger fails, the code is its error,
        /// but every value is there.
        ResultType take(ValidationRule rule);
        /// Writes `value` to every matching key. Goes key by key through set() while triggers are loaded.
        ResultType setBy(ValidationRule& valid, const std::string& value);
        /// Deletes every matching key. Goes key by key through del() while triggers are loaded.
        ResultType delBy(ValidationRule& valid);

        /// Adds `delta` to an integer value (a missing key counts as 0); the new value is the response. Runs the `after` triggers only.
        ResultType incr(const std::string& key, int64_t delta);
        /// Stores `value` (expiry date in ms, 0 for none) only if `key` does not exist; KeyExists otherwise.
        ResultType setnx(const std::string& key, std::string value, uint64_t expiresAt = 0);
        /// Replaces the value only if it equals `expected`; ValueMismatch otherwise. The expiry date is kept.
        /// `readAt`: see Shard::cas().
        ResultType cas(const std::string& key, const std::string& expected, std::string value, const IndexEntry* readAt = nullptr);

        /// Replaces the data with an archive of ArchiveStoragePath (a file name, not a path). The archive is extracted
        /// first; commands are blocked only while the shards are swapped. The previous data is kept if anything fails.
        ResultType restore(const std::string& zipname);
        /// The archives of ArchiveStoragePath as a sorted JSON array.
        ResultType listSaves() const;
        /// `user add`: creates `name` with `password` and `roleName` (`write` when empty), in memory and in config.yaml.
        /// With `keyPrefix`, the user only reaches the keys that start with it.
        ResultType addUser(const std::string& name, const std::string& password, const std::string& roleName, const std::string& keyPrefix = "");
        /// `user passwd`: sets a new password and closes the user's open sessions.
        ResultType setUserPassword(const std::string& name, const std::string& password);
        /// `user role`: changes the role; open sessions get it from their next command.
        ResultType setUserRole(const std::string& name, const std::string& roleName);
        /// `user prefix`: limits a user to the keys that start with `keyPrefix`, or lifts the limit when it is empty, and
        /// closes the user's open sessions (an observer only checks its keys when it starts).
        ResultType setUserPrefix(const std::string& name, const std::string& keyPrefix);
        /// `user del`: removes the user and closes its open sessions.
        ResultType deleteUser(const std::string& name);
        /// `user ls`: the users and their roles as a JSON array, sorted by name.
        ResultType listUsers() const;

        /// `clients`: the open connections as a JSON array, the oldest first.
        ResultType listClients();
        /// `clients kill`: closes a connection at once. ClientNotFound if it is not open.
        ResultType closeClient(uint64_t id);

        /// `info` / `stats`: the number of keys, the size of DbPath on disk, the cache hit ratio of the reads and the most
        /// recent archive, as a JSON object. The caller holds `writeMtx`.
        ResultType info() const;

        /// `"true"` or `"false"`, from the index only.
        ResultType exists(const std::string& key);
        /// Number of live keys matching `valid`.
        ResultType count(const ValidationRule& valid);
        /// Sorted live keys matching `valid` as a JSON array.
        ResultType keys(const ValidationRule& valid);

        /// Validates and saves a Lua script, then registers its functions and triggers (see ScriptEngine::load).
        ResultType loadScript(const std::string& name, const std::string& code);
        /// Deletes a script with its functions and triggers.
        ResultType dropScript(const std::string& name);
        /// Reloads `<DbPath>/scripts/<name>.lua` after it was edited on disk.
        ResultType reloadScript(const std::string& name);
        /// Reloads the whole scripts folder; the response lists the scripts loaded and those that failed.
        ResultType reloadScripts();
        /// The scripts, functions and triggers as JSON.
        ResultType listScripts() const;
        /// Runs a function registered by a script; its return value is the response.
        ResultType call(const std::string& name, const std::vector<std::string>& args);

        /// Builds the key matcher of a mode (`eq`, `sw`, `ct`, `ew`, `re`) and a pattern. A regex is refused when it is invalid,
        /// uses back-references or looks too expensive (see isRegexTooComplex in ZestDB.cpp).
        CreationValidationRuleResult createValidationRule(std::string_view mode, std::string_view pattern) const;

        /// Parses `observe <mode> <pattern> [on <set|del|expire>...] [from <historyId> <seq>]` into `out`. Only a Session runs this command: it needs a
        /// connection to push the events on.
        static bool isObserve(std::string_view command);
        ResultType parseObserve(const std::string& command, Role role, Observer& out, const std::string& keyPrefix = "") const;
        /// What a write of the replication log changed: nothing for a TTL change, several keys for a transaction. The
        /// events point into `event`.
        static std::vector<KeyEvent> keyEvents(const ReplicationEvent& event);
        /// How many commands `command` counts for in the rate limit: those of the transaction for `multi`, 1 otherwise.
        static uint64_t commandCost(std::string_view command);

        /// Parses and runs one command line, after checking that `role` allows it.
        /// @param syncWal  sync the WAL before returning; the server passes false and syncs once per batch (group commit).
        /// @param user     the authenticated user, visible to scripts through `zest.caller()`.
        /// @param keyPrefix  the keys the user is limited to (see checkKey()), empty for no limit.
        /// @param ip       the client's address for the audit log, empty for the console.
        ResultType execCmd(const std::string& command, Role role = Role::Admin, bool syncWal = true, const std::string& user = "", const std::string& keyPrefix = "", const std::string& ip = "");
        /// Syncs the WAL of every shard. @return false if one failed, in which case the batch must not be acknowledged.
        bool syncWAL();
        /// True if execCmd() ran a write command on this thread since the last call, and a WAL is not synced: syncWAL() must then
        /// run before the reply. A request that only reads does not wait for the disk. A write waits for every shard, not only
        /// its own: it may depend on a value that it has read.
        bool takeUnsyncedWrites();
        /// The fsyncOnWrite setting: true if syncWAL() waits for the disk.
        bool waitsForDisk();
        /// True if `command` can take long: a Session runs it on another thread than its IO thread, which serves other clients.
        bool runsAside(std::string_view command);
        /// True if `command`, alone or in a `multi`, writes a key whose triggers may be slow.
        bool firesSlowTrigger(std::string_view command) const;
        /// True if `token` is valid for `username`.
        bool validateToken(const std::string& username, const std::string& token);
        /// The role of `username` if `token` is valid (compared in constant time), nullopt otherwise. The first login of a user
        /// since the start checks its slowHash(), the next ones its sha256 kept in memory.
        std::optional<Role> authenticate(const std::string& username, const std::string& token);
        /// The current role of `username`, nullopt if the user was removed (checked on every command, so a reload applies at once).
        std::optional<Role> roleOf(const std::string& username) const;
        /// The current rights of `username`, nullopt if it was removed or its password changed: `tokenHash` is the one the
        /// session logged in with.
        std::optional<UserRights> rightsOf(const std::string& username, const std::string& tokenHash) const;
        /// The rate limiter of `username`, shared by all of its sessions; null when the user has no limit.
        std::shared_ptr<UserLimiter> limiterOf(const std::string& username) const;
        /// False while `username` is locked out from `ip` after too many failed authentications.
        bool authAllowed(const std::string& username, const std::string& ip);
        /// Counts a failed authentication, or forgets the failures after a success. 5 failures in a row lock the user out
        /// for 60 s from that address only, so nobody can lock a known user out for everyone.
        void recordAuthResult(const std::string& username, const std::string& ip, bool success);
        /// True if `ip` matches the `NetworkValidation` regex.
        bool isAddressAllowed(const std::string& ip);
        bool isRunning() const;
        /// Stops the servers (letting each session send the reply of the request in progress), then flushes and stops
        /// the shards. Does nothing the second time.
        void stop();

        /// Starts keeping the writes for the replicas and the observers (see ReplicationLog), from the next one on.
        /// Does nothing if it already does.
        void startReplicationLog();

        /// Stops it, and the expiry events, if no replica nor observer has been connected for `idle`: it takes memory, and makes
        /// `setby` and `delby` slower. One that comes back later cannot resume.
        void stopIdleReplicationLog(std::chrono::seconds idle);

        /// Also adds an event to the replication log when a key expires, until a restore. It first reads the expiry dates of
        /// every key, unless it is already on. @return the sequence number from which the log has every expiry.
        uint64_t startExpiryEvents();

        ReplicationLog& getReplicationLog() {
            return *this->replicationLog;
        }

        /// On a primary, the sequence number of its next write, as its replicas count it. The WAL's own counter is only
        /// right until the log starts: it also counts failed WAL writes, and any other ZestDB of the same process.
        uint64_t primaryNextSeq() const {
            return this->replicationLog->active() ? this->replicationLog->nextSeq() : WAL::nextSequence();
        }

        /// Random id of the current history of writes: sequence numbers only mean something within one history id.
        /// A new one is drawn at startup and by a `restore`.
        std::string getHistoryId() const {
            std::lock_guard<std::mutex> lock(this->historyMtx);
            return this->historyId;
        }

        /// `replicate <historyId> <fromSeq>` from a replica at `remoteIp`: checks it may replicate, starts the
        /// replication log, then answers `{"mode":"stream"|"fullsync","historyId":..,"nextSeq":..}`. `stream` when the
        /// log still holds every write from `fromSeq` of the same history, `fullsync` otherwise. `knownHistoryId` is this
        /// primary's id as the replica got it at its last handshake (`-` for none).
        ResultType replicationHandshake(const std::string& remoteIp, const std::string& knownHistoryId, uint64_t fromSeq, bool* streamOut = nullptr);
        /// For a full sync: an archive of the database in `<ArchiveStoragePath>/.replication/`, and the sequence number
        /// of the first write it does not hold, from which the replica streams. The caller deletes the file.
        /// @return false if another archive or a restore is in progress, or the archive could not be written.
        bool createReplicaSnapshot(std::filesystem::path& zipPath, uint64_t& seq);
        /// On a replica: runs one write received from the primary, like the WAL replay does (no trigger, no check of
        /// the value or of read-only mode), but logged in the local WAL.
        ResultType applyReplicated(const std::string& command);
        /// Replaces the database with the archive at `archivePath` (`restore` takes it from ArchiveStoragePath).
        ResultType restoreArchive(const std::filesystem::path& archivePath);

        /// The replica's link to its primary, or null on a primary.
        const Replicator* getReplicator() const {
            return this->replicator.get();
        }

        /// The active configuration. Read-only from outside: it changes through `scfg` and `reload`.
        const Settings& getSettings() const {
            return this->settings;
        }

        /// The context main() runs the signal handler on.
        asio::io_context& ioContext() {
            return this->ioCtx;
        }

        /// The HTTP stats server, prepared by the constructor; main() runs it with serveHttp().
        httplib::Server& httpServer() {
            return *this->srv;
        }

        /// Runs the HTTP stats server on `WebPort` until stop(). @return false if it cannot listen.
        bool serveHttp();
        /// Blocks until the HTTP server listens, or has failed to.
        void waitForHttp();

        /// Every statistic in the Prometheus text format, served at `/metrics` by the HTTP server.
        std::string prometheusMetrics();

        /// Serialises a result as `{"affectedRows":..,"code":..,"response":..}`. A response that is valid JSON (array or
        /// object) is embedded as is, anything else becomes a JSON string, in base64 with `"encoding":"base64"` if it is not UTF-8.
        static std::string responseToJson(const ResultType& resp);

    private:
        /// A command line split into words, handed to the handler of its command.
        struct Command {
            std::string_view line; // the command without its surrounding blanks
            std::vector<std::string_view> words;
            std::string name;        // the first word, lowercased, with its alias resolved (`get` -> `g`)
            bool rowsLogged = false; // setby / delby logged each row themselves, not the command
        };

        /// The role a command needs.
        enum class Access {
            Read,
            Write, // also makes execCmd sync the WAL after it
            Admin
        };

        /// How a command holds `writeMtx`: shared by most, exclusive to replace the settings, not at all for the
        /// commands that take it themselves (flush, save, restore, user).
        enum class Locking {
            Shared,
            Exclusive,
            None
        };

        using Handler = ResultType (ZestDB::*)(Command&);

        struct CommandSpec {
            Handler handler;
            Access access;
            Locking locking;
            size_t maxWords = 0; // its name included, 0 if the handler checks them itself
        };

        /// The JSON object that the audit and slow logs keep for a command, without the passwords and the code of the scripts.
        static std::string logEntry(const Command& c, const std::string& user, const std::string& ip, ResultType::Code code, std::optional<double> ms = std::nullopt);
        /// Appends an admin command, its result and who sent it to the audit log. A failure to write is only logged: it must
        /// not stop an admin from repairing the server.
        void audit(const Command& c, const std::string& user, const std::string& ip, ResultType::Code code);

        /// Every command name (short forms, after alias resolution) and how execCmd runs it.
        static const std::unordered_map<std::string_view, CommandSpec>& commandTable();
        /// Trims `raw`, splits it into words and resolves the command name. False for a blank line.
        static bool parseCommand(const std::string& raw, Command& out);

        // One handler per command (Commands.cpp): parse the arguments, call the method, return its result

        ResultType cmdGet(Command& c);
        ResultType cmdOneKey(Command& c); // `check` and every write of one key
        ResultType cmdJget(Command& c);
        ResultType cmdTake(Command& c);
        ResultType cmdJfind(Command& c);
        ResultType cmdTtl(Command& c);
        ResultType cmdMulti(Command& c);
        ResultType cmdGetBy(Command& c);
        ResultType cmdSetBy(Command& c);
        ResultType cmdDelBy(Command& c);
        ResultType cmdExists(Command& c);
        ResultType cmdCount(Command& c);
        ResultType cmdKeys(Command& c);
        ResultType cmdHelp(Command& c);
        ResultType cmdInfo(Command& c);
        ResultType cmdUser(Command& c);
        ResultType cmdClients(Command& c);
        ResultType cmdSlowlog(Command& c);
        ResultType cmdFlush(Command& c);
        ResultType cmdReload(Command& c);
        ResultType cmdSetConfig(Command& c);
        ResultType cmdGetConfig(Command& c);
        ResultType cmdRestore(Command& c);
        ResultType cmdSave(Command& c);
        ResultType cmdListSaves(Command& c);
        ResultType cmdScript(Command& c);
        ResultType cmdCall(Command& c);

        /// Parses `check` or a write of one key. UnknownCommand for another command, which a transaction cannot hold.
        static ResultType::Code parseTransactionOp(const Command& c, TransactionOp& op);
        /// Parses the `[<mode> <pattern>] [between <a> <b>] [lim <n>] [after <key>] [rev]` of `keys`, `getby` and `take`.
        ResultType::Code parseSelection(const std::vector<std::string_view>& words, ValidationRule& rule) const;
        /// Applies `op`, one of the Json kinds, with cas: it starts over on a conflict.
        ResultType changeJson(TransactionOp op);
        /// The result of a `multi` that was not applied: which command stopped it, and why.
        static ResultType transactionError(ResultType::Code code, size_t index, const ResultType& cause);

        /// True when triggers must run: some are loaded and the WAL is not being replayed.
        bool scripted() const;
        /// True while the WAL is replayed or a replicated write runs: the values were checked when first written.
        bool unchecked() const;
        /// True when setby / delby must log each key they touch, not the command: for the triggers, for the replicas, or for
        /// a user limited to a prefix (replayed as is, the command would touch every key). With a `lim`, they always do.
        bool logsRows() const;
        /// The keys that a setby / delby writes one by one, in `keys`. A regex runs on every key here, whatever `perRow`, and
        /// `rule` then only matches `keys`, which must outlive it: InvalidRegex if it is too slow, before anything is written.
        ResultType chooseKeys(ValidationRule& rule, bool perRow, std::vector<std::string>& keys);
        /// Runs the `before set` triggers on `value` (which they may change), then checks the new value again.
        ResultType beforeWrite(const std::string& key, std::string& value);
        /// Checks a delete: read-only mode and key size.
        ResultType checkDel(const std::string& key) const;
        /// Runs the `before del` triggers.
        ResultType beforeDel(const std::string& key);
        /// After a successful write: appends `walCommand` to the WAL. Called under the shard's write order lock, so the
        /// records are numbered in the order the writes were applied. Returns `result`, or WalWriteFailed.
        ResultType logWrite(const std::string& key, const std::string& walCommand, ResultType result);
        /// After a successful, logged write: runs the `after` triggers, without the write order lock (they may write).
        /// Returns `result`, or the trigger error (the write itself stays done).
        ResultType afterWrite(TriggerEvent event, const std::string& key, const std::string& value, ResultType result);
        /// setBy with an explicit choice: `perRow` goes key by key through set(), so triggers run and each row is logged.
        ResultType setBy(ValidationRule& valid, const std::string& value, bool perRow);
        /// delBy with an explicit choice, like setBy.
        ResultType delBy(ValidationRule& valid, bool perRow);
        /// One row of setBy when triggers are loaded: set() for an existing key, keeping its expiry date (also logged).
        ResultType replace(const std::string& key, std::string value);
        /// incr that also returns the key's expiry date, needed to log the new value with it.
        ResultType incrBy(const std::string& key, int64_t delta, uint64_t& expiresAt);
        /// Checks a write: read-only mode, key and value sizes, jsonOnly. Most checks are skipped during the
        /// WAL replay, so a stricter configuration does not drop data that was accepted before.
        ResultType checkWrite(const std::string& key, const std::string& value) const;
        /// Loads config.yaml, then creates DbPath and locks it. Throws if another server uses it.
        void boot();
        /// Every method that takes a key calls it, so the limit of a user holds for the commands and for the scripts it
        /// calls: PermissionDenied for a key outside the caller's prefix, InvalidKey for a key longer than MaxKeySize.
        ResultType::Code checkKey(std::string_view key) const;
        bool validateKey(std::string_view key) const;
        bool validateValue(std::string_view value) const;
        bool isJsonValid(std::string_view value) const;
        /// Takes `writeMtx` for the caller alone, once no flush runs: asked for during one, the lock would also keep the other
        /// commands waiting on Windows.
        std::unique_lock<std::shared_mutex> lockAlone();
        /// Flushes every shard while the commands go on, under `writeMtx` in shared mode.
        void flush();
        /// Flushes every shard; the caller holds `writeMtx`. @return false if one of them failed.
        bool flushLocked();
        /// Replays the WAL left by the previous run, with the checks and triggers off, then flushes.
        void replayWAL();
        /// The text of the `help` command.
        std::string help() const;
        /// Appends a record to the WAL of `key`'s shard; does nothing during the replay.
        bool appendToWAL(const std::string& key, const std::string& command);
        /// Follows the expiry dates that `command`, a WAL record about to be numbered, changes. Adds the expiry of a key that
        /// it writes after its date. The caller holds the log's lock and the write order lock of the keys.
        /// @return the changed keys and the dates they had, to put back if the record cannot be written.
        std::vector<std::pair<std::string, uint64_t>> followExpiries(const std::string& command);
        /// Adds the expiry of `key` to the replication log, and to `expiredKeys` for the triggers; the caller holds the log's lock.
        void pushExpiry(const std::string& key);
        /// Adds the expiry of every key whose date has passed to the replication log.
        void logExpiries();
        /// Runs the `expire` triggers of the keys that expired since the last call, then the scheduled functions due since `last`
        /// (in seconds since the epoch), which becomes now.
        void runDueScripts(int64_t& last);

        /// Deletes what a crash during an archive or a restore left. Only once the database is open: `.restore-previous` may be
        /// the only good copy until then.
        void removeLeftovers() const;

        /// Parses config.yaml into Settings and fills `usersOut`; throws on a missing file or an invalid setting.
        Settings loadConfig(std::unordered_map<std::string, UserEntry>& usersOut);
        /// `reload`: rereads config.yaml. Refuses changes to the paths, ports, SSL and connection limits.
        ResultType reloadConfig();
        /// Writes the current settings back to config.yaml (after `scfg`). @return false if it could not.
        bool setConfig();
        /// The current settings as JSON (`gcfg`).
        std::string getConfig() const;

        /// Zips the shards and scripts of DbPath into ArchiveStoragePath, then applies ArchiveRetention.
        /// Commands are blocked only while the shards are flushed and the file sizes recorded; the zip then holds the files up to
        /// those sizes. It reads hard links to them, in `<DbPath>/.snapshot`, so that the compactions go on.
        bool createArchive();
        /// Flushes, then zips the database to `<ArchiveStoragePath>/<subfolder>/<name>` (see createArchive()). `seq`, if
        /// not null, receives the sequence number of the first write the archive does not hold. The caller holds the
        /// `archiving` flag.
        /// It stops as soon as the server does.
        bool writeArchive(const std::filesystem::path& subfolder, const std::string& name, std::filesystem::path& written, uint64_t* seq);

        // Declared first so they are built before, and destroyed after, everything that uses them
        Settings settings;
        std::unique_ptr<FolderLock> folderLock; // on DbPath
        asio::io_context ioCtx;
        std::unique_ptr<httplib::Server> srv;

        std::unordered_map<std::string, UserEntry> users;
        mutable std::shared_mutex usersMtx;
        std::unordered_map<std::string, std::shared_ptr<UserLimiter>> limiters; // users with a limit; guarded by usersMtx

        /// Makes `limiters` match `users`, keeping the buckets of the users still limited; the caller holds usersMtx exclusively.
        void rebuildLimiters();

        /// Applies `change` to a copy of the users, writes it to config.yaml, then makes it the active list. When `revoke`
        /// is set, the open sessions of `name` are closed afterwards. Nothing changes if `change` or the write fails. Takes
        /// `writeMtx` alone.
        ResultType changeUsers(const std::string& name, bool revoke, const std::function<ResultType(std::unordered_map<std::string, UserEntry>&)>& change);
        /// Rewrites the `users` list of config.yaml from `updated`, keeping the other fields of each entry (its limits),
        /// through a temporary file and a rename. @return false if the file could not be written.
        bool writeUsers(const std::unordered_map<std::string, UserEntry>& updated);
        /// Replaces the sha256 that older versions wrote in config.yaml by slowHash(). The rest of the file stays as it is.
        void replaceFastHashes();

        std::filesystem::path auditPath; // AuditLogPath, which a reload cannot change; empty for no audit log
        std::mutex auditMtx;

        static constexpr size_t SLOW_LOG_SIZE = 128;
        std::atomic<unsigned int> slowLogThreshold{ 0 }; // the setting, readable without writeMtx
        std::mutex slowLogMtx;
        std::deque<std::string> slowLog; // the latest slow commands (see logEntry()), the newest first

        static thread_local bool unsyncedWrites; // see takeUnsyncedWrites()

        std::shared_mutex quickCallsMtx;
        std::set<std::string, std::less<>> quickCalls; // the functions whose last `call` took less than ScriptEngine::QUICK_RUN

        std::mutex authFailuresMtx;
        std::map<std::pair<std::string, std::string>, std::pair<unsigned int, std::chrono::steady_clock::time_point>> authFailures; // (user, address) -> failures, locked until

        std::atomic<bool> running{ true };
        std::atomic<bool> archiving{ false }; // an archive or a restore is in progress: only one at a time
        std::unique_ptr<ShardManager> shardManager;
        std::unique_ptr<ReplicationLog> replicationLog;
        std::mutex replicationUseMtx;                          // held while the replication log starts or stops; taken before writeMtx
        std::chrono::steady_clock::time_point replicationUsed; // when a replica or an observer was last seen; guarded by replicationUseMtx
        ExpiryQueue expiries;                                  // guarded by the replication log's lock, like the next one
        bool followsExpiries = false;                          // `expiries` follows the writes
        std::mutex expiryStartMtx;                             // held by a whole startExpiryEvents()
        std::optional<uint64_t> expiriesSince;                 // what startExpiryEvents() returned; guarded by expiryStartMtx or an exclusive writeMtx
        std::vector<std::string> expiredKeys;                  // whose `expire` triggers must run; guarded by the replication log's lock
        std::unique_ptr<Replicator> replicator;                // on a replica only
        std::filesystem::path configDir;
        std::string historyId;
        mutable std::mutex historyMtx;
        /// Draws a new historyId and closes the replication and observer links: the data changed without numbered writes (restore).
        void newHistory();
        std::unique_ptr<ScriptEngine> scriptEngine; // declared after shardManager, so it is destroyed first
        std::unique_ptr<Server> socket;

        std::atomic<bool> replaying; // the WAL is being replayed: no new WAL records, no checks, no triggers

        std::shared_mutex writeMtx;
        std::mutex flushTurn; // held during a flush, always taken before writeMtx

        std::mutex flushThreadMtx;
        std::mutex saveThreadMtx;
        std::condition_variable_any threadCV; // wakes the flush and archive threads on stop() or a configuration change

        std::jthread flushThread;
        std::jthread saveThread;
        std::jthread expiryThread; // runs logExpiries(), from the first startExpiryEvents() on
        std::jthread scriptThread; // runs runDueScripts(), except on a replica
    };

    /// Hex-encoded SHA-256 of `str`.
    std::string sha256(const std::string& str);

    /// How config.yaml keeps the sha256 of a token: `scrypt-<salt>-<hash>`, slow to compute so that a leaked file does not give
    /// away the weak passwords. Uses the salt of `saved`, or a new one. Throws if OpenSSL fails, for lack of memory.
    std::string slowHash(const std::string& tokenHash, const std::string& saved = "");
    static constexpr std::string_view SLOW_HASH = "scrypt-";

} // namespace Zest
