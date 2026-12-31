#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <regex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Fixed at compile time: the shard of a key depends on it, so changing it makes an existing database unreadable
#define NUM_SHARDS 32

namespace Zest {

    /// Largest reply of a `getby`, a `keys` or a `multi`, which are refused past it. The rest of a batch is not run past it either.
    static constexpr size_t MAX_REPLY_SIZE = size_t{ 64 } * 1024 * 1024;

    /// Which keys a pattern command (getby, setby, delby, count, keys) or a trigger applies to.
    ///
    /// The range is what the index can go straight to; `func` is called on each key of the range.
    struct ValidationRule {
        std::function<bool(std::string_view)> func; // the key matches when it returns true; empty means every key of the range
        std::string from;                           // the first key of the range
        std::string to;                             // the first key after the range, empty for no end
        unsigned int limit = UINT_MAX;              // `lim <n>`, UINT_MAX without one
        bool reverse = false;                       // `rev`: the last keys first
        // Set by ShardManager during a command that returns the matching keys: the bytes every shard has added to the reply
        std::atomic<size_t>* replySize = nullptr;
        // With a regex only: nanoseconds it may still use, over all the threads. Each key brings TIME_PER_KEY, so that a large
        // database alone never uses it up. No key matches any more once it is spent.
        std::shared_ptr<std::atomic<int64_t>> timeLeft;
        static constexpr std::chrono::nanoseconds TIME_PER_KEY = std::chrono::microseconds(50);

        /// Also requires the key to start with `prefix`. An empty prefix changes nothing.
        void restrictTo(const std::string& prefix) {
            this->from = std::max(this->from, prefix);
            // The first key after all those with the prefix: its last byte plus one, without the 0xFF bytes that have no next one
            std::string end = prefix.substr(0, prefix.find_last_not_of('\xFF') + 1);
            if (!end.empty()) {
                end.back() = static_cast<char>(end.back() + 1);
                this->endBefore(std::move(end));
            }
        }

        /// Also requires the key to be `key`.
        void restrictToKey(const std::string& key) {
            this->from = std::max(this->from, key);
            this->endBefore(key + '\0');
        }

        /// Also requires the key to be between `first` and `last`, both included, in byte order.
        void restrictToRange(const std::string& first, const std::string& last) {
            this->from = std::max(this->from, first);
            this->endBefore(last + '\0');
        }

        /// Also requires the key to come after `key` (`after <key>`): in byte order, or before it with `reverse`.
        void startAfter(const std::string& key) {
            if (this->reverse) {
                this->endBefore(key);
            } else {
                this->from = std::max(this->from, key + '\0');
            }
        }

        /// True if `a` comes before `b` in the reply.
        bool isBefore(std::string_view a, std::string_view b) const {
            return this->reverse ? b < a : a < b;
        }

        bool matches(std::string_view key) const {
            return key >= this->from && !this->isPast(key) && (!this->func || this->func(key));
        }

        /// Counts `bytes` more in the reply. False once it is too large: the command will be refused, so its shards stop.
        bool fitsInReply(size_t bytes) const {
            return !this->replySize || this->replySize->fetch_add(bytes, std::memory_order_relaxed) + bytes <= MAX_REPLY_SIZE;
        }

        /// True if `key` and all those after it are out of the range.
        bool isPast(std::string_view key) const {
            return !this->to.empty() && key >= this->to;
        }

    private:
        void endBefore(std::string key) {
            if (this->to.empty() || key < this->to) {
                this->to = std::move(key);
            }
        }
    };

    /// Permission level of a user; each role can run the commands of the ones before it.
    enum class Role {
        Read,
        Write,
        Admin,
        Replica // only for the replication link of a replica: no ordinary command
    };

    /// The result of every command, sent to the client as `{"affectedRows":..,"code":..,"response":..}`.
    struct ResultType {
        /// Part of the protocol, never renumbered: every code is described in docs/return-codes.md, keep it in sync.
        enum class Code {
            Success = 0,

            NoCommand = 100,
            UnknownCommand = 101,
            MissingKey = 102,
            MissingValue = 103,
            MissingPattern = 104,
            MissingArguments = 105,
            InvalidMode = 106,
            InvalidRegex = 107,
            InvalidLimit = 108,
            InvalidTtl = 109,
            MalformedBatch = 110,
            PayloadTooLarge = 111,
            InvalidIncrement = 112,
            InvalidValueFormat = 113,
            InvalidPointer = 114,

            KeyNotFound = 200,
            InvalidKey = 201,
            InvalidValue = 202,
            EmptyValue = 203,
            JsonOnly = 204,
            NotAnInteger = 205,
            IntegerOverflow = 206,
            KeyExists = 207,
            ValueMismatch = 208,
            ArchiveNotFound = 209,
            InvalidArchive = 210,
            TransactionConflict = 211,
            NotJson = 212,
            PathNotFound = 213,
            HistoryLost = 214,
            IndexNotFound = 215,

            AuthFailed = 300,
            PermissionDenied = 301,
            SessionRevoked = 302,
            ReadOnly = 303,
            RateLimited = 304,
            UserExists = 305,
            UserNotFound = 306,
            InvalidUserName = 307,
            InvalidRole = 308,
            LastAdmin = 309,
            ReplicaNotAllowed = 310,
            NotPrimary = 311,
            ReplicaReadOnly = 312,
            ClientNotFound = 313,

            UnknownConfigParam = 400,
            InvalidConfigValue = 401,
            ConfigNotReloadable = 402,
            ReloadFailed = 403,

            InternalError = 500,
            ReadFailed = 501,
            WriteFailed = 502,
            WalWriteFailed = 503,
            ArchiveFailed = 504,
            RestoreFailed = 505,
            IndexFull = 506,

            ScriptError = 600,
            ScriptNotFound = 601,
            FunctionNotFound = 602,
            TriggerRejected = 603,
            ScriptLimitExceeded = 604
        };
        Code code;
        std::string response = "";  // the data returned, the message of a script error or what stopped a `multi`; empty otherwise
        long long affectedRows = 0; // entries read or modified
    };

    /// Rate limits of a user; an absent limit means unlimited.
    struct UserLimits {
        std::optional<double> rateLimit;        // commands per second
        std::optional<double> burst;            // commands allowed at once; rateLimit when absent
        std::optional<uint64_t> bandwidthLimit; // request bytes per second

        bool unlimited() const {
            return !rateLimit && !bandwidthLimit;
        }
    };

    /// The `replication` block of config.yaml. Read at startup only: a reload cannot change it.
    struct ReplicationSettings {
        bool replica = false; // `role: replica`; every instance is a primary by default
        // Replica side: the primary's address and the user (with the `replica` role there) to log in with
        std::string primaryHost;
        uint16_t primaryPort = 0;
        std::string user;
        std::string password;
        std::string primaryCA; // with useSSL: the CA file the primary's certificate is checked against (unchecked if empty)
        // Primary side: the addresses allowed to replicate (a regex) and the number of events kept for a replica to catch up
        std::string allowedReplicasStr = ".*";
        size_t historySize = 100000;

        bool operator==(const ReplicationSettings&) const = default;
    };

    /// An entry of `JsonIndexes`: finds the keys that start with `prefix` by the value at `pointer` in their JSON.
    struct JsonIndexSettings {
        std::string prefix;
        std::string pointer;

        bool operator==(const JsonIndexSettings&) const = default;
    };

    /// The configuration read from config.yaml (see docs/configuration.md for each field).
    /// Each shard keeps a copy in which DbPath, IndexPath and WalPath point to its own files.
    /// The initial values are the defaults of a field missing from config.yaml (loadConfig reads them from here).
    struct Settings {
        std::filesystem::path DbPath;
        std::filesystem::path IndexPath;
        std::filesystem::path WalPath;
        std::filesystem::path SSLCertPath;
        std::filesystem::path SSLKeyPath;
        std::filesystem::path AuditLogPath;  // empty: no audit log
        unsigned int SlowLogThreshold = 100; // in ms; 0: no slow log
        std::filesystem::path ArchiveStoragePath;

        unsigned long SegSize = 64UL * 1024 * 1024;
        unsigned int MaxKeySize = 64;
        unsigned int MaxValueSize = 10000;
        unsigned int CacheSize = 1000;               // in keys, for each shard
        uint64_t CacheMemory = 256ULL * 1024 * 1024; // in bytes, for all the shards
        uint64_t IndexMemory = 0;                    // in bytes, for all the shards; 0: no limit
        unsigned int CompactingInterval = 3600;
        unsigned int FlushInterval = 120;
        uint16_t DBPort = 7321;
        uint16_t WebPort = 1237;

        std::regex NetworkValidation;
        std::string NetworkValidationStr = ".*";

        unsigned int ArchiveCreationDelay = 3600;
        unsigned int ArchiveRetention = 10;

        unsigned int MaxConnections = 1024;
        unsigned int AuthTimeout = 10;
        unsigned int IdleTimeout = 300;

        bool AutoArchiveSaving = true;
        bool isDebug = false;
        bool useSSL = false;
        bool jsonOnly = false;
        bool readOnly = false;
        bool fsyncOnWrite = true;

        std::vector<JsonIndexSettings> JsonIndexes;

        UserLimits defaultLimits; // the top-level rateLimit, burst and bandwidthLimit, for the users that set none

        ReplicationSettings replication;
        std::regex AllowedReplicas{ ".*" };
    };

} // namespace Zest
