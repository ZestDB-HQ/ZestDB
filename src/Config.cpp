#include <algorithm>
#include <cctype>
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
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>

#ifndef _WIN32
#include <sys/stat.h>
#endif

#include "File.hpp"
#include "IndexManager.hpp"
#include "JsonPointer.hpp"
#include "Logger.hpp"
#include "ZestDB.hpp"
#include "lib/json.hpp"
#include "lib/node.hpp"

namespace Zest {

    namespace fs = std::filesystem;

    using json = nlohmann::json;

    /// Value of `key` in the YAML node, or `def` when it is absent or null.
    template <typename T>
    static T getOr(fkyaml::node& node, const std::string& key, T def) {
        return node.contains(key) && !node[key].is_null() ? node[key].get_value<T>() : std::move(def);
    }

    /// A byte count: a positive integer, or a string with a `KB`, `MB` or `GB` suffix (powers of 1024), such as `10MB`.
    static uint64_t parseSize(const fkyaml::node& value, const std::string& where, const std::string& key) {
        if (value.is_integer()) {
            const auto bytes = value.get_value<int64_t>();
            if (bytes <= 0) {
                throw std::runtime_error(std::format("{}: {} must be positive", where, key));
            }
            return static_cast<uint64_t>(bytes);
        }
        const std::string text = value.is_string() ? value.get_value<std::string>() : "";
        uint64_t number = 0;
        const auto [end, ec] = std::from_chars(text.data(), text.data() + text.size(), number);
        std::string unit(end, text.data() + text.size());
        std::erase(unit, ' ');
        std::ranges::transform(unit, unit.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
        const std::pair<const char*, uint64_t> units[] = { { "", 1 }, { "B", 1 }, { "KB", 1ULL << 10 }, { "MB", 1ULL << 20 }, { "GB", 1ULL << 30 } };
        const auto* found = std::ranges::find_if(units, [&unit](const auto& u) { return unit == u.first; });
        if (ec != std::errc() || end == text.data() || number == 0 || found == std::end(units) || number > UINT64_MAX / found->second) {
            throw std::runtime_error(std::format("{}: invalid {} '{}' (use a byte count or a KB, MB or GB suffix)", where, key, text));
        }
        return number * found->second;
    }

    /// Warns about the settings of `node` that are not in `known`: a typo would otherwise leave the default without a word.
    static void warnUnknown(const fkyaml::node& node, const std::string& where, const std::vector<std::string>& known) {
        if (!node.is_mapping()) {
            return;
        }
        for (const auto& [key, value] : node.as_map()) {
            const std::string name = key.is_string() ? key.get_value<std::string>() : fkyaml::node::serialize(key);
            if (std::ranges::find(known, name) == known.end()) {
                ZestLog(LogLevel::Warning, std::format("{}: unknown setting '{}', ignored", where, name));
            }
        }
    }

    /// The rateLimit, burst and bandwidthLimit set in `node` (the top level, or one user), each absent when not set.
    static UserLimits parseLimits(const fkyaml::node& node, const std::string& where) {
        const auto number = [&](const char* key) -> std::optional<double> {
            if (!node.contains(key) || node[key].is_null()) {
                return std::nullopt;
            }
            const fkyaml::node& value = node[key];
            double n = 0;
            if (value.is_integer()) {
                n = static_cast<double>(value.get_value<int64_t>());
            } else if (value.is_float_number()) {
                n = value.get_value<double>();
            } else {
                throw std::runtime_error(std::format("{}: {} must be a number", where, key));
            }
            if (!(n > 0)) {
                throw std::runtime_error(std::format("{}: {} must be positive", where, key));
            }
            return n;
        };
        UserLimits limits;
        limits.rateLimit = number("rateLimit");
        limits.burst = number("burst");
        if (limits.burst && *limits.burst < 1) {
            throw std::runtime_error(std::format("{}: burst must be at least 1", where));
        }
        if (node.contains("bandwidthLimit") && !node["bandwidthLimit"].is_null()) {
            limits.bandwidthLimit = parseSize(node["bandwidthLimit"], where, "bandwidthLimit");
        }
        return limits;
    }

    /// `read`, `write` or `admin` as a Role, nullopt for anything else.
    static std::optional<Role> parseRole(const std::string& name) {
        if (name == "read") {
            return Role::Read;
        }
        if (name == "write") {
            return Role::Write;
        }
        if (name == "admin") {
            return Role::Admin;
        }
        if (name == "replica") {
            return Role::Replica;
        }
        return std::nullopt;
    }

    /// The `replication` block; a replica must name its primary (`host:port`, `[v6]:port`), a user and its password.
    static ReplicationSettings parseReplication(fkyaml::node& node) {
        ReplicationSettings r;
        if (!node.contains("replication") || node["replication"].is_null()) {
            return r;
        }
        fkyaml::node& block = node["replication"];
        warnUnknown(block, "replication", { "role", "allowedReplicas", "historySize", "primary", "primaryCA", "user", "password" });
        const std::string role = getOr<std::string>(block, "role", "primary");
        if (role != "primary" && role != "replica") {
            throw std::runtime_error(std::format("replication: unknown role '{}' (use primary or replica)", role));
        }
        r.replica = role == "replica";
        r.allowedReplicasStr = getOr<std::string>(block, "allowedReplicas", r.allowedReplicasStr);
        const auto historySize = getOr<int64_t>(block, "historySize", static_cast<int64_t>(r.historySize));
        if (historySize < 1) {
            throw std::runtime_error("replication: historySize must be at least 1");
        }
        r.historySize = static_cast<size_t>(historySize);
        if (!r.replica) {
            return r;
        }

        const std::string primary = getOr<std::string>(block, "primary", "");
        const size_t colon = primary.rfind(':');
        int port = 0;
        if (colon != std::string::npos) {
            auto [end, ec] = std::from_chars(primary.data() + colon + 1, primary.data() + primary.size(), port);
            if (ec != std::errc() || end != primary.data() + primary.size()) {
                port = 0;
            }
        }
        r.primaryHost = colon == std::string::npos ? "" : primary.substr(0, colon);
        if (r.primaryHost.size() > 2 && r.primaryHost.front() == '[' && r.primaryHost.back() == ']') {
            r.primaryHost = r.primaryHost.substr(1, r.primaryHost.size() - 2);
        }
        if (r.primaryHost.empty() || port < 1 || port > 65535) {
            throw std::runtime_error(std::format("replication: primary must be host:port, not '{}'", primary));
        }
        r.primaryPort = static_cast<uint16_t>(port);
        r.primaryCA = getOr<std::string>(block, "primaryCA", "");
        r.user = getOr<std::string>(block, "user", "");
        r.password = getOr<std::string>(block, "password", "");
        if (r.user.empty() || r.password.empty()) {
            throw std::runtime_error("replication: a replica needs the user and password it logs in to the primary with");
        }
        return r;
    }

    /// The name of a role in config.yaml.
    static const char* roleName(Role role) {
        switch (role) {
        case Role::Read:
            return "read";
        case Role::Admin:
            return "admin";
        case Role::Replica:
            return "replica";
        default:
            return "write";
        }
    }

    /// `value` on one line of YAML.
    static std::string yamlScalar(const fkyaml::node& value) {
        if (value.is_sequence() || value.is_mapping()) {
            return value.is_sequence() ? "[]" : "{}"; // only called for the empty ones
        }
        if (value.is_string()) {
            const auto text = value.get_value<std::string>();
            if (text.starts_with('-') || !std::ranges::all_of(text, [](unsigned char c) { return std::isalnum(c) || c == '_' || c == '.' || c == '/' || c == '-'; })) {
                return json(text).dump(-1, ' ', false, json::error_handler_t::replace); // a JSON string is a YAML one too
            }
        }
        std::string text = fkyaml::node::serialize(value);
        text.erase(text.find_last_not_of('\n') + 1);
        return text;
    }

    /// Appends `node`, a mapping or a sequence, to `out`. The library's own serializer writes strings such as `app1:` or
    /// `[::1]:7321` without quotes, and they are then read back as something else.
    static void writeYaml(std::string& out, const fkyaml::node& node, size_t indent = 0) {
        const auto isBlock = [](const fkyaml::node& value) { return (value.is_sequence() || value.is_mapping()) && !value.empty(); };
        if (node.is_mapping()) {
            for (const auto& [key, value] : node.as_map()) {
                out += std::string(indent, ' ') + yamlScalar(key) + ":";
                if (isBlock(value)) {
                    out += '\n';
                    writeYaml(out, value, indent + 2);
                } else {
                    out += " " + yamlScalar(value) + "\n";
                }
            }
            return;
        }
        for (const auto& item : node.as_seq()) {
            std::string text = yamlScalar(item) + "\n";
            if (isBlock(item)) {
                text.clear();
                writeYaml(text, item, indent + 2);
                text.erase(0, indent + 2); // its first line follows the dash
            }
            out += std::string(indent, ' ') + "- " + text;
        }
    }

    /// Replaces config.yaml by `yaml` through a synced temporary file, so that a crash leaves the old file or the new one. The
    /// permissions stay the same: the file holds password hashes.
    static void replaceConfig(const fs::path& configPath, const std::string& yaml) {
        const fs::path target = fs::canonical(configPath);
        const fs::path tmp = target.string() + ".tmp";
        const auto write = [&yaml](const fs::path& path) {
            std::ofstream out(path, std::ios::trunc);
            out << yaml;
            if (!out.flush()) {
                throw std::runtime_error("cannot write " + path.string());
            }
        };
        std::error_code ec;
        try {
            std::ofstream(tmp, std::ios::trunc).close();
#ifndef _WIN32
            // A server that runs as root would otherwise take the file from its owner
            if (struct stat owner{}; ::stat(target.c_str(), &owner) == 0 && ::chown(tmp.c_str(), owner.st_uid, owner.st_gid) != 0) {
                ZestLog(LogLevel::Warning, std::format("{} now belongs to the user that runs the server", target.string()));
            }
#endif
            fs::permissions(tmp, fs::status(target).permissions()); // before it holds anything
            write(tmp);
            if (!sync_to_disk(tmp)) {
                throw std::runtime_error("cannot sync " + tmp.string());
            }
        } catch (...) {
            fs::remove(tmp, ec);
            throw;
        }
        fs::rename(tmp, target, ec);
        if (ec) { // a file mounted alone in a container cannot be replaced, only written
            write(target);
            if (sync_to_disk(target)) { // the copy stays otherwise: a power cut may leave an empty file
                fs::remove(tmp, ec);
            }
        }
    }

    /// The text of config.yaml. Throws if it cannot be read, rather than let the caller write back an empty one.
    static std::string readConfig(const fs::path& configPath) {
        std::ifstream in(configPath);
        std::stringstream buffer;
        if (!in || !(buffer << in.rdbuf())) {
            throw std::runtime_error("cannot read " + configPath.string());
        }
        return buffer.str();
    }

    /// A name usable in `Authorization: <user>.<token>`: 1 to 64 printable characters, without `.` (it ends the name
    /// in that line), spaces, quotes or backslashes.
    static bool validUserName(const std::string& name) {
        return !name.empty() && name.size() <= 64 && std::ranges::all_of(name, [](char c) { return c > ' ' && c < 127 && c != '.' && c != '"' && c != '\\'; });
    }

    /// Whether a user with `role` can be limited to a key prefix: an admin reaches everything anyway, by its scripts and
    /// archives, and a replica needs every key.
    static bool allowsPrefix(Role role) {
        return role == Role::Read || role == Role::Write;
    }

    /// The number of admins in `users`.
    static size_t adminCount(const std::unordered_map<std::string, UserEntry>& users) {
        return static_cast<size_t>(std::ranges::count_if(users, [](const auto& entry) { return entry.second.role == Role::Admin; }));
    }

    Settings ZestDB::loadConfig(std::unordered_map<std::string, UserEntry>& usersOut) {
        Settings result;
        std::unordered_map<std::string, UserEntry> parsedUsers;

        const fs::path current_path = this->configDir;
        const std::string configName = "config.yaml";

        fs::path configPath = current_path / configName;

        if (!fs::exists(configPath)) {
            ZestLog(LogLevel::Critical, configName + " doesn't exist !");
            throw std::runtime_error(configName + " doesn't exist !");
        }

        ZestLog(LogLevel::Info, "Reading " + configName);

        try {
            std::ifstream configFile(configPath);
            std::stringstream buffer;
            buffer << configFile.rdbuf();

            auto node = fkyaml::node::deserialize(buffer.str());

            std::vector<std::string> known = { "users", "replication", "rateLimit", "burst", "bandwidthLimit" };
            const json settable = json::parse(this->getConfig());
            for (const auto& [name, value] : settable.items()) {
                known.push_back(name);
            }
            warnUnknown(node, configName, known);

            const Settings defaults;
            result.DbPath = getOr<std::string>(node, "DbPath", current_path.string());
            result.SegSize = getOr<unsigned long>(node, "SegSize", defaults.SegSize);
            result.MaxKeySize = getOr<unsigned int>(node, "MaxKeySize", defaults.MaxKeySize);
            result.MaxValueSize = getOr<unsigned int>(node, "MaxValueSize", defaults.MaxValueSize);
            result.CacheSize = getOr<unsigned int>(node, "CacheSize", defaults.CacheSize);
            if (node.contains("CacheMemory") && !node["CacheMemory"].is_null()) {
                result.CacheMemory = parseSize(node["CacheMemory"], "config", "CacheMemory");
            }
            // 0, the default, is how scfg writes "no limit" back
            if (node.contains("IndexMemory") && !node["IndexMemory"].is_null() && !(node["IndexMemory"].is_integer() && node["IndexMemory"].get_value<int64_t>() == 0)) {
                result.IndexMemory = parseSize(node["IndexMemory"], "config", "IndexMemory");
            }
            result.CompactingInterval = getOr<unsigned int>(node, "CompactingInterval", defaults.CompactingInterval);
            result.FlushInterval = getOr<unsigned int>(node, "FlushInterval", defaults.FlushInterval);
            int dbPort = getOr<int>(node, "DBPort", defaults.DBPort);
            int webPort = getOr<int>(node, "WebPort", defaults.WebPort);
            if (dbPort < 1 || dbPort > 65535 || webPort < 1 || webPort > 65535) {
                ZestLog(LogLevel::Critical, "DBPort and WebPort must be between 1 and 65535");
                throw std::runtime_error("Port out of range");
            }
            result.DBPort = static_cast<uint16_t>(dbPort);
            result.WebPort = static_cast<uint16_t>(webPort);

            result.NetworkValidationStr = getOr<std::string>(node, "NetworkValidation", defaults.NetworkValidationStr);
            if (result.NetworkValidationStr.empty()) {
                result.NetworkValidationStr = ".*";
            }

            result.isDebug = getOr<bool>(node, "isDebug", defaults.isDebug);
            result.jsonOnly = getOr<bool>(node, "jsonOnly", defaults.jsonOnly);
            result.readOnly = getOr<bool>(node, "readOnly", defaults.readOnly);
            result.fsyncOnWrite = getOr<bool>(node, "fsyncOnWrite", defaults.fsyncOnWrite);

            result.useSSL = getOr<bool>(node, "useSSL", defaults.useSSL);
            result.SSLCertPath = getOr<std::string>(node, "SSLCertPath", "");
            result.SSLKeyPath = getOr<std::string>(node, "SSLKeyPath", "");
            result.AuditLogPath = getOr<std::string>(node, "AuditLogPath", "");
            result.SlowLogThreshold = getOr<unsigned int>(node, "SlowLogThreshold", defaults.SlowLogThreshold);

            result.ArchiveStoragePath = getOr<std::string>(node, "ArchiveStoragePath", (current_path / "archive/").string());
            result.ArchiveCreationDelay = getOr<unsigned int>(node, "ArchiveCreationDelay", defaults.ArchiveCreationDelay);
            result.AutoArchiveSaving = getOr<bool>(node, "AutoArchiveSaving", defaults.AutoArchiveSaving);
            result.ArchiveRetention = getOr<unsigned int>(node, "ArchiveRetention", defaults.ArchiveRetention);

            result.MaxConnections = getOr<unsigned int>(node, "MaxConnections", defaults.MaxConnections);
            result.AuthTimeout = getOr<unsigned int>(node, "AuthTimeout", defaults.AuthTimeout);
            result.IdleTimeout = getOr<unsigned int>(node, "IdleTimeout", defaults.IdleTimeout);

            if (result.useSSL && (result.SSLCertPath == "" || result.SSLKeyPath == "")) {
                ZestLog(LogLevel::Critical, "SSL enabled and not certificate or key path provided !");
                throw std::runtime_error("SSL with no cert or key");
            }

            if (!result.NetworkValidationStr.empty()) {
                try {
                    result.NetworkValidation = std::regex(result.NetworkValidationStr);
                } catch (const std::regex_error& e) {
                    ZestLog(LogLevel::Critical, "Invalid NetworkValidation regex: " + std::string(e.what()));
                    throw std::runtime_error("Invalid NetworkValidation regex");
                }
            }

            if (node.contains("JsonIndexes") && !node["JsonIndexes"].is_null()) {
                for (auto& entry : node["JsonIndexes"]) {
                    warnUnknown(entry, "JsonIndexes", { "prefix", "pointer" });
                    const JsonIndexSettings def{ getOr<std::string>(entry, "prefix", ""), getOr<std::string>(entry, "pointer", "") };
                    if (def.prefix.empty() || def.prefix.find_first_of(" \t\r\n") != std::string::npos) {
                        throw std::runtime_error("JsonIndexes: prefix must be a non-empty string without spaces");
                    }
                    if (def.pointer.empty() || !parseJsonPointer(def.pointer)) {
                        throw std::runtime_error(std::format("JsonIndexes: '{}' is not a JSON Pointer to a field, such as /city", def.pointer));
                    }
                    if (std::ranges::find(result.JsonIndexes, def) == result.JsonIndexes.end()) {
                        result.JsonIndexes.push_back(def);
                    }
                }
            }

            result.defaultLimits = parseLimits(node, "config");
            result.replication = parseReplication(node);
            try {
                result.AllowedReplicas = std::regex(result.replication.allowedReplicasStr);
            } catch (const std::regex_error& e) {
                throw std::runtime_error("replication: invalid allowedReplicas regex: " + std::string(e.what()));
            }

            if (node.contains("users") && node["users"].is_sequence()) {
                for (const auto& user_node : node["users"]) {
                    std::string username = user_node["user"].get_value<std::string>();
                    warnUnknown(user_node, "user " + username, { "user", "role", "password", "tokenHash", "keyPrefix", "rateLimit", "burst", "bandwidthLimit" });
                    std::string roleName = user_node.contains("role") ? user_node["role"].get_value<std::string>() : "write";
                    std::optional<Role> role = parseRole(roleName);
                    if (!role) {
                        throw std::runtime_error(std::format("user {}: unknown role '{}' (use read, write, admin or replica)", username, roleName));
                    }
                    const std::string keyPrefix = user_node.contains("keyPrefix") ? user_node["keyPrefix"].get_value<std::string>() : "";
                    if (user_node.contains("keyPrefix") && (keyPrefix.empty() || keyPrefix.find_first_of(" \t\r\n") != std::string::npos)) {
                        throw std::runtime_error(std::format("user {}: keyPrefix must be a non-empty string without spaces", username));
                    }
                    if (!keyPrefix.empty() && !allowsPrefix(*role)) {
                        throw std::runtime_error(std::format("user {}: keyPrefix only applies to the read and write roles", username));
                    }
                    const std::string saved = user_node.contains("tokenHash") ? user_node["tokenHash"].get_value<std::string>() : "";
                    std::string tokenHash = user_node.contains("tokenHash") ? saved : sha256(sha256(username + user_node["password"].get_value<std::string>()));
                    if (saved.starts_with(SLOW_HASH)) {
                        tokenHash.clear();
                    }
                    // Each limit the user does not set falls back to the top-level one, then to unlimited. The top-level
                    // burst goes with the top-level rateLimit: a user who sets a rateLimit without a burst gets a burst
                    // equal to that rateLimit.
                    const UserLimits own = parseLimits(user_node, "user " + username);
                    const UserLimits& top = result.defaultLimits;
                    const std::optional<double> burst = own.burst ? own.burst : (own.rateLimit ? std::nullopt : top.burst);
                    const UserLimits limits{ own.rateLimit ? own.rateLimit : top.rateLimit, burst, own.bandwidthLimit ? own.bandwidthLimit : top.bandwidthLimit };
                    parsedUsers[username] = { std::move(tokenHash), *role, limits, keyPrefix, saved };
                }
            }
        } catch (const std::exception& e) {
            ZestLog(LogLevel::Error, "Failed to parse config : " + std::string(e.what()));
            throw std::runtime_error("Failed to parse config: " + std::string(e.what()));
        }

        if (result.MaxValueSize >= result.SegSize) {
            ZestLog(LogLevel::Critical, std::format("MaxValueSize is higher than SegSize ! "
                                                    "MaxValueSize : {} | SegSize : {}",
                                                    result.MaxValueSize, result.SegSize));
            throw std::runtime_error("MaxValueSize >= SegSize");
        }

        if (result.MaxKeySize > MAX_KEY_SIZE) {
            ZestLog(LogLevel::Warning, std::format("MaxKeySize ({}) exceeds internal limit ({}), clamping...", result.MaxKeySize, MAX_KEY_SIZE));
            result.MaxKeySize = MAX_KEY_SIZE;
        }

        if (result.FlushInterval == 0 || result.CompactingInterval == 0 || result.ArchiveCreationDelay == 0 || result.AuthTimeout == 0 || result.IdleTimeout == 0 || result.MaxConnections == 0 || result.MaxKeySize == 0 || result.MaxValueSize == 0) {
            ZestLog(LogLevel::Critical, "FlushInterval, CompactingInterval, ArchiveCreationDelay, AuthTimeout, IdleTimeout, MaxConnections, MaxKeySize and MaxValueSize must be at least 1");
            throw std::runtime_error("Setting of 0");
        }

        if (result.DBPort == result.WebPort) {
            ZestLog(LogLevel::Critical, "DBPort and WebPort cannot be the same");
            throw std::runtime_error("DBPort == WebPort");
        }

        usersOut = std::move(parsedUsers);
        return result;
    }

    ResultType ZestDB::reloadConfig() {
        try {
            Settings oldSettings = this->settings;
            std::unordered_map<std::string, UserEntry> newUsers;
            Settings s = this->loadConfig(newUsers);

            if (s.DbPath != oldSettings.DbPath || s.ArchiveStoragePath != oldSettings.ArchiveStoragePath || s.IndexPath != oldSettings.IndexPath || s.WalPath != oldSettings.WalPath || s.SSLCertPath != oldSettings.SSLCertPath ||
                s.SSLKeyPath != oldSettings.SSLKeyPath || s.AuditLogPath != oldSettings.AuditLogPath) {
                ZestLog(LogLevel::Error, "Cannot change path settings during "
                                         "hot-reload. Paths are immutable.");
                return { ResultType::Code::ConfigNotReloadable };
            }

            if (s.useSSL != oldSettings.useSSL || s.DBPort != oldSettings.DBPort || s.WebPort != oldSettings.WebPort || s.MaxConnections != oldSettings.MaxConnections || s.AuthTimeout != oldSettings.AuthTimeout ||
                s.IdleTimeout != oldSettings.IdleTimeout || s.replication != oldSettings.replication) {
                ZestLog(LogLevel::Error, "Cannot change the ports, SSL, connection limits or replication during hot-reload.");
                return { ResultType::Code::ConfigNotReloadable };
            }

            this->settings = std::move(s);
            this->slowLogThreshold = this->settings.SlowLogThreshold;
            std::vector<std::string> revoked;
            {
                std::unique_lock<std::shared_mutex> usersLock(this->usersMtx);
                for (auto& [name, user] : newUsers) {
                    const auto it = this->users.find(name);
                    if (it != this->users.end() && !user.savedHash.empty() && user.savedHash == it->second.savedHash) {
                        user.tokenHash = it->second.tokenHash; // which its first login gave
                    }
                }
                // The sessions of a user that is gone, or whose password or keys changed, are closed below: an observer
                // only checks its keys when it starts, and a replica its role
                for (const auto& [name, user] : this->users) {
                    auto it = newUsers.find(name);
                    if (it == newUsers.end() || it->second.tokenHash != user.tokenHash || it->second.keyPrefix != user.keyPrefix || (user.role == Role::Replica && it->second.role != Role::Replica)) {
                        revoked.push_back(name);
                    }
                }
                this->users = std::move(newUsers);
                this->rebuildLimiters();
            }
            if (this->socket) {
                for (const std::string& name : revoked) {
                    this->socket->revokeUser(name);
                }
            }
            setLoggerDebugMode(this->settings.isDebug);
            this->shardManager->reloadSettings(this->settings);
            this->scriptEngine->reload();
            this->threadCV.notify_all();

            return { ResultType::Code::Success };
        } catch (const std::exception& e) {
            ZestLog(LogLevel::Error, std::format("An error occured during the reload of the "
                                                 "configuration : {}. Aborting...",
                                                 e.what()));
        }
        return { ResultType::Code::ReloadFailed };
    }

    ResultType ZestDB::changeUsers(const std::string& name, bool revoke, const std::function<ResultType(std::unordered_map<std::string, UserEntry>&)>& change) {
        {
            const std::unique_lock<std::shared_mutex> alone = this->lockAlone(); // `reload` and `scfg` use config.yaml too
            std::unique_lock<std::shared_mutex> usersLock(this->usersMtx);
            std::unordered_map<std::string, UserEntry> updated = this->users;
            ResultType result = change(updated);
            if (result.code != ResultType::Code::Success) {
                return result;
            }
            if (!this->writeUsers(updated)) {
                return { ResultType::Code::WriteFailed };
            }
            this->users = std::move(updated);
            this->rebuildLimiters();
        }
        if (revoke) {
            {
                std::lock_guard<std::mutex> lock(this->authFailuresMtx);
                std::erase_if(this->authFailures, [&name](const auto& entry) { return entry.first.first == name; });
            }
            if (this->socket) {
                this->socket->revokeUser(name);
            }
        }
        return { ResultType::Code::Success, "", 1 };
    }

    ResultType ZestDB::addUser(const std::string& name, const std::string& password, const std::string& role, const std::string& keyPrefix) {
        if (!validUserName(name)) {
            return { ResultType::Code::InvalidUserName };
        }
        const std::optional<Role> parsed = role.empty() ? std::optional<Role>(Role::Write) : parseRole(role);
        if (!parsed || (!keyPrefix.empty() && !allowsPrefix(*parsed))) {
            return { ResultType::Code::InvalidRole };
        }
        const std::string tokenHash = sha256(sha256(name + password));
        const std::string saved = slowHash(tokenHash); // before changeUsers() takes the lock
        return this->changeUsers(name, false, [&](auto& list) -> ResultType {
            if (list.contains(name)) {
                return { ResultType::Code::UserExists };
            }
            // A new user has no limit of its own: the top-level ones apply, as for a user of config.yaml
            list[name] = { tokenHash, *parsed, this->settings.defaultLimits, keyPrefix, saved };
            return { ResultType::Code::Success };
        });
    }

    ResultType ZestDB::setUserPassword(const std::string& name, const std::string& password) {
        const std::string tokenHash = sha256(sha256(name + password));
        const std::string saved = slowHash(tokenHash);
        return this->changeUsers(name, true, [&](auto& list) -> ResultType {
            auto it = list.find(name);
            if (it == list.end()) {
                return { ResultType::Code::UserNotFound };
            }
            it->second.tokenHash = tokenHash;
            it->second.savedHash = saved;
            return { ResultType::Code::Success };
        });
    }

    ResultType ZestDB::setUserRole(const std::string& name, const std::string& role) {
        const std::optional<Role> parsed = parseRole(role);
        if (!parsed) {
            return { ResultType::Code::InvalidRole };
        }
        const bool wasReplica = this->roleOf(name) == Role::Replica && *parsed != Role::Replica; // its link checks its role only once
        return this->changeUsers(name, wasReplica, [&](auto& list) -> ResultType {
            auto it = list.find(name);
            if (it == list.end()) {
                return { ResultType::Code::UserNotFound };
            }
            if (it->second.role == Role::Admin && *parsed != Role::Admin && adminCount(list) == 1) {
                return { ResultType::Code::LastAdmin };
            }
            if (!it->second.keyPrefix.empty() && !allowsPrefix(*parsed)) {
                return { ResultType::Code::InvalidRole };
            }
            it->second.role = *parsed;
            return { ResultType::Code::Success };
        });
    }

    ResultType ZestDB::setUserPrefix(const std::string& name, const std::string& keyPrefix) {
        return this->changeUsers(name, true, [&](auto& list) -> ResultType {
            auto it = list.find(name);
            if (it == list.end()) {
                return { ResultType::Code::UserNotFound };
            }
            if (!allowsPrefix(it->second.role)) {
                return { ResultType::Code::InvalidRole };
            }
            it->second.keyPrefix = keyPrefix;
            return { ResultType::Code::Success };
        });
    }

    ResultType ZestDB::deleteUser(const std::string& name) {
        return this->changeUsers(name, true, [&](auto& list) -> ResultType {
            auto it = list.find(name);
            if (it == list.end()) {
                return { ResultType::Code::UserNotFound };
            }
            if (it->second.role == Role::Admin && adminCount(list) == 1) {
                return { ResultType::Code::LastAdmin };
            }
            list.erase(it);
            return { ResultType::Code::Success };
        });
    }

    ResultType ZestDB::listClients() {
        const std::vector<ClientInfo> open = this->socket ? this->socket->clients() : std::vector<ClientInfo>{};
        const auto now = std::chrono::steady_clock::now();
        json out = json::array();
        for (const ClientInfo& client : open) {
            out.push_back({ { "id", client.id },
                            { "user", client.user.empty() ? json(nullptr) : json(client.user) },
                            { "ip", client.ip },
                            { "port", client.port },
                            { "kind", client.kind },
                            { "age", std::chrono::duration_cast<std::chrono::seconds>(now - client.since).count() } });
        }
        return { ResultType::Code::Success, out.dump(-1, ' ', false, json::error_handler_t::replace), static_cast<long long>(open.size()) };
    }

    ResultType ZestDB::closeClient(uint64_t id) {
        if (!this->socket || !this->socket->closeClient(id)) {
            return { ResultType::Code::ClientNotFound };
        }
        return { ResultType::Code::Success, "", 1 };
    }

    ResultType ZestDB::listUsers() const {
        std::shared_lock<std::shared_mutex> lock(this->usersMtx);
        const std::map<std::string, UserEntry> sorted(this->users.begin(), this->users.end());
        json out = json::array();
        for (const auto& [name, user] : sorted) {
            json entry = { { "user", name }, { "role", roleName(user.role) } };
            if (!user.keyPrefix.empty()) {
                entry["keyPrefix"] = user.keyPrefix;
            }
            out.push_back(std::move(entry));
        }
        return { ResultType::Code::Success, out.dump(-1, ' ', false, json::error_handler_t::replace), static_cast<long long>(sorted.size()) };
    }

    void ZestDB::replaceFastHashes() try {
        const auto isFast = [](const auto& entry) {
            const std::string& saved = entry.second.savedHash;
            return saved.size() == 64 && saved.find_first_not_of("0123456789abcdef") == std::string::npos;
        };
        if (std::ranges::none_of(this->users, isFast)) {
            return;
        }
        const fs::path configPath = this->configDir / "config.yaml";
        if (!std::ofstream(configPath, std::ios::app)) {
            throw std::runtime_error("the file is read-only");
        }
        std::string yaml = readConfig(configPath);
        std::unordered_map<std::string, UserEntry> updated = this->users;
        for (auto& entry : updated) {
            if (!isFast(entry)) {
                continue;
            }
            const std::string slow = slowHash(entry.second.tokenHash);
            const std::string fast = std::exchange(entry.second.savedHash, slow);
            for (size_t at = yaml.find(fast); at != std::string::npos; at = yaml.find(fast)) {
                yaml.replace(at, fast.size(), slow);
            }
        }
        replaceConfig(configPath, yaml);
        this->users = std::move(updated);
        ZestLog(LogLevel::Info, "The password hashes of config.yaml are now slow ones, which a version older than this one cannot read");
    } catch (const std::exception& e) {

        ZestLog(LogLevel::Warning, std::format("The password hashes of config.yaml are fast to attack if the file leaks, and cannot be replaced: {}", e.what()));
    }

    bool ZestDB::writeUsers(const std::unordered_map<std::string, UserEntry>& updated) {
        const fs::path configPath = this->configDir / "config.yaml";
        // A `password` gets its slow hash at the next start only: computing it here would block every command meanwhile
        const auto hashOf = [](const UserEntry& user) { return user.savedHash.empty() ? user.tokenHash : user.savedHash; };
        try {
            auto node = fkyaml::node::deserialize(readConfig(configPath));

            // The entries of the users still there keep their place and their other fields (limits); a `password`
            // field gives way to the tokenHash
            fkyaml::node list = fkyaml::node::sequence();
            std::unordered_set<std::string> written;
            if (node.contains("users") && node["users"].is_sequence()) {
                for (const auto& entry : node["users"]) {
                    const std::string name = entry["user"].get_value<std::string>();
                    auto it = updated.find(name);
                    if (it == updated.end() || !written.insert(name).second) {
                        continue;
                    }
                    fkyaml::node kept = entry;
                    kept.as_map().erase(fkyaml::node("password"));
                    kept["role"] = std::string(roleName(it->second.role));
                    kept["tokenHash"] = hashOf(it->second);
                    kept.as_map().erase(fkyaml::node("keyPrefix"));
                    if (!it->second.keyPrefix.empty()) {
                        kept["keyPrefix"] = it->second.keyPrefix;
                    }
                    list.as_seq().push_back(std::move(kept));
                }
            }
            std::vector<std::string> added;
            for (const auto& [name, user] : updated) {
                if (!written.contains(name)) {
                    added.push_back(name);
                }
            }
            std::ranges::sort(added);
            for (const std::string& name : added) {
                fkyaml::node entry = fkyaml::node::mapping();
                entry["user"] = name;
                entry["role"] = std::string(roleName(updated.at(name).role));
                entry["tokenHash"] = hashOf(updated.at(name));
                if (!updated.at(name).keyPrefix.empty()) {
                    entry["keyPrefix"] = updated.at(name).keyPrefix;
                }
                list.as_seq().push_back(std::move(entry));
            }
            node["users"] = std::move(list);

            std::string yaml;
            writeYaml(yaml, node);
            replaceConfig(configPath, yaml);
            return true;
        } catch (const std::exception& e) {
            ZestLog(LogLevel::Error, std::format("Cannot save the users to config.yaml: {}", e.what()));
            return false;
        }
    }

    bool ZestDB::setConfig() try {
        const fs::path configPath = this->configDir / "config.yaml";
        auto node = fkyaml::node::deserialize(readConfig(configPath));

        node["DbPath"] = this->settings.DbPath.string();
        node["ArchiveStoragePath"] = this->settings.ArchiveStoragePath.string();
        node["SegSize"] = this->settings.SegSize;
        node["MaxKeySize"] = this->settings.MaxKeySize;
        node["MaxValueSize"] = this->settings.MaxValueSize;
        node["CacheSize"] = this->settings.CacheSize;
        node["CacheMemory"] = this->settings.CacheMemory;
        node["IndexMemory"] = this->settings.IndexMemory;
        node["CompactingInterval"] = this->settings.CompactingInterval;
        node["FlushInterval"] = this->settings.FlushInterval;
        node["DBPort"] = static_cast<int>(this->settings.DBPort);
        node["WebPort"] = static_cast<int>(this->settings.WebPort);
        node["NetworkValidation"] = this->settings.NetworkValidationStr;
        node["isDebug"] = this->settings.isDebug;
        node["jsonOnly"] = this->settings.jsonOnly;
        node["readOnly"] = this->settings.readOnly;
        node["fsyncOnWrite"] = this->settings.fsyncOnWrite;
        node["useSSL"] = this->settings.useSSL;
        node["SSLCertPath"] = this->settings.SSLCertPath.string();
        node["SSLKeyPath"] = this->settings.SSLKeyPath.string();
        node["ArchiveCreationDelay"] = this->settings.ArchiveCreationDelay;
        node["AutoArchiveSaving"] = this->settings.AutoArchiveSaving;
        node["ArchiveRetention"] = this->settings.ArchiveRetention;
        node["MaxConnections"] = this->settings.MaxConnections;
        node["AuthTimeout"] = this->settings.AuthTimeout;
        node["IdleTimeout"] = this->settings.IdleTimeout;

        std::string yaml;
        writeYaml(yaml, node);
        replaceConfig(configPath, yaml);

        ZestLog(LogLevel::Info, "Configuration saved to config.yaml");
        return true;
    } catch (const std::exception& e) {

        ZestLog(LogLevel::Error, std::format("Cannot save the settings to config.yaml: {}", e.what()));
        return false;
    }

    std::string ZestDB::getConfig() const {
        json j;
        j["DbPath"] = this->settings.DbPath.string();
        j["ArchiveStoragePath"] = this->settings.ArchiveStoragePath.string();
        j["SegSize"] = this->settings.SegSize;
        j["MaxKeySize"] = this->settings.MaxKeySize;
        j["MaxValueSize"] = this->settings.MaxValueSize;
        j["CacheSize"] = this->settings.CacheSize;
        j["CacheMemory"] = this->settings.CacheMemory;
        j["IndexMemory"] = this->settings.IndexMemory;
        j["CompactingInterval"] = this->settings.CompactingInterval;
        j["FlushInterval"] = this->settings.FlushInterval;
        j["DBPort"] = this->settings.DBPort;
        j["WebPort"] = this->settings.WebPort;
        j["NetworkValidation"] = this->settings.NetworkValidationStr;
        j["isDebug"] = this->settings.isDebug;
        j["jsonOnly"] = this->settings.jsonOnly;
        j["readOnly"] = this->settings.readOnly;
        j["fsyncOnWrite"] = this->settings.fsyncOnWrite;
        j["useSSL"] = this->settings.useSSL;
        j["SSLCertPath"] = this->settings.SSLCertPath.string();
        j["SSLKeyPath"] = this->settings.SSLKeyPath.string();
        j["AuditLogPath"] = this->settings.AuditLogPath.string();
        j["SlowLogThreshold"] = this->settings.SlowLogThreshold;
        j["ArchiveCreationDelay"] = this->settings.ArchiveCreationDelay;
        j["AutoArchiveSaving"] = this->settings.AutoArchiveSaving;
        j["ArchiveRetention"] = this->settings.ArchiveRetention;
        j["MaxConnections"] = this->settings.MaxConnections;
        j["AuthTimeout"] = this->settings.AuthTimeout;
        j["IdleTimeout"] = this->settings.IdleTimeout;
        j["JsonIndexes"] = json::array();
        for (const JsonIndexSettings& index : this->settings.JsonIndexes) {
            j["JsonIndexes"].push_back({ { "prefix", index.prefix }, { "pointer", index.pointer } });
        }
        return j.dump(-1, ' ', false, json::error_handler_t::replace);
    }

} // namespace Zest
