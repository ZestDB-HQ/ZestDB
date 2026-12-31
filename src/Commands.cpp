#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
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

#include "IndexManager.hpp"
#include "Logger.hpp"
#include "ZestDB.hpp"
#include "lib/json.hpp"

namespace Zest {

    namespace fs = std::filesystem;

    using json = nlohmann::json;

    static bool isRegexTooComplex(std::string_view pattern) {
        constexpr size_t maxLength = 1024;
        constexpr size_t maxDepth = 32;
        constexpr uint64_t maxStates = 2000;
        if (pattern.size() > maxLength) {
            return true;
        }

        std::vector<uint64_t> cost{ 0 };
        uint64_t lastAtom = 0;
        for (size_t i = 0; i < pattern.size(); i++) {
            const char c = pattern[i];
            if (c == '(') {
                if (cost.size() > maxDepth) {
                    return true;
                }
                cost.push_back(0);
                lastAtom = 0;
                continue;
            }

            if (c == ')' && cost.size() > 1) {
                lastAtom = cost.back() + 1;
                cost.pop_back();
                cost.back() += lastAtom;
            } else if (c == '{' && pattern.find('}', i) != std::string_view::npos) {
                const size_t close = pattern.find('}', i);
                uint64_t repeat = 0;
                for (std::string_view bounds = pattern.substr(i + 1, close - i - 1); !bounds.empty();) {
                    const size_t comma = bounds.find(',');
                    std::string_view part = bounds.substr(0, comma);
                    uint64_t value = 0;
                    if (!part.empty() && (std::from_chars(part.data(), part.data() + part.size(), value).ec != std::errc() || value > maxStates)) {
                        return true;
                    }
                    repeat = std::max(repeat, value);
                    bounds = comma == std::string_view::npos ? std::string_view() : bounds.substr(comma + 1);
                }
                cost.back() += lastAtom * (repeat > 0 ? repeat - 1 : 0);
                i = close;
            } else if (c == '[') {
                size_t j = i + 1;
                if (j < pattern.size() && pattern[j] == '^') {
                    j++;
                }
                if (j < pattern.size() && pattern[j] == ']') {
                    j++;
                }
                while (j < pattern.size() && pattern[j] != ']') {
                    j += pattern[j] == '\\' ? 2u : 1u;
                }
                i = j;
                lastAtom = 1;
                cost.back() += 1;
            } else {
                if (c == '\\') {
                    i++;
                }
                lastAtom = 1;
                cost.back() += 1;
            }

            if (cost.back() > maxStates) {
                return true;
            }
        }
        return false;
    }

    CreationValidationRuleResult ZestDB::createValidationRule(std::string_view mode, std::string_view pattern) const {
        ValidationRule valid;
        bool validMode = true;

        if (mode == "re") {
            try {
                std::string patStr(pattern);
                if (isRegexTooComplex(patStr) || std::regex_search(patStr, std::regex(R"(\\[1-9])"))) {
                    return { valid, false };
                }
#ifdef __GLIBCXX__
                std::regex keyRegex(patStr, std::regex::ECMAScript | std::regex_constants::__polynomial);
#else
                std::regex keyRegex(patStr, std::regex::ECMAScript);
#endif
                valid.timeLeft = std::make_shared<std::atomic<int64_t>>(INT64_MAX / 2);
                valid.func = [reg = std::move(keyRegex), left = valid.timeLeft](std::string_view key) {
                    if (left->load(std::memory_order_relaxed) <= 0) {
                        return false;
                    }
                    const auto start = std::chrono::steady_clock::now();
                    bool found = false;
                    try {
                        found = std::regex_match(std::string(key), reg);
                    } catch (const std::regex_error&) {
                        found = false;
                    }
                    left->fetch_add(std::chrono::nanoseconds(ValidationRule::TIME_PER_KEY - (std::chrono::steady_clock::now() - start)).count(), std::memory_order_relaxed);
                    return found;
                };
            } catch (const std::regex_error&) {
                validMode = false;
            }
        } else if (mode == "eq") {
            valid.restrictToKey(std::string(pattern));
        } else if (mode == "sw") {
            valid.restrictTo(std::string(pattern));
        } else if (mode == "ct") {
            valid.func = [pat = std::string(pattern)](std::string_view key) { return key.find(pat) != std::string_view::npos; };
        } else if (mode == "ew") {
            valid.func = [pat = std::string(pattern)](std::string_view key) { return key.ends_with(pat); };
        } else {
            validMode = false;
        }

        return { valid, validMode };
    }

    /// ASCII lowercase copy of `str` (command names and modes are case-insensitive).
    std::string toLowerStr(std::string_view str) {
        std::string result(str);
        std::transform(result.begin(), result.end(), result.begin(), [](unsigned char c) { return std::tolower(c); });
        return result;
    }

    /// Parses the whole of `str` as a number of type T; false on any extra character or overflow.
    template <typename T>
    static bool parseNumber(std::string_view str, T& out) {
        auto [end, ec] = std::from_chars(str.data(), str.data() + str.size(), out);
        return ec == std::errc() && end == str.data() + str.size();
    }

    /// Reads a quoted value starting at `pos` (spaces before it are skipped) into `out`, unescaping `\"` and `\\`.
    /// On success `pos` is moved past the closing quote. False if there is no opening quote or no closing one.
    static bool readQuoted(std::string_view sv, size_t& pos, std::string& out) {
        pos = sv.find_first_not_of(" \t", pos);
        if (pos == std::string_view::npos || sv[pos] != '"') {
            return false;
        }
        out.clear();
        for (size_t i = pos + 1; i < sv.size(); i++) {
            if (sv[i] == '\\' && i + 1 < sv.size() && (sv[i + 1] == '"' || sv[i + 1] == '\\')) {
                out += sv[++i];
            } else if (sv[i] == '"') {
                pos = i + 1;
                return true;
            } else {
                out += sv[i];
            }
        }
        return false;
    }

    /// True if nothing but spaces and tabs follows `pos`.
    static bool onlySpacesFrom(std::string_view sv, size_t pos) {
        return sv.find_first_not_of(" \t", pos) == std::string_view::npos;
    }

    /// Reads the quoted value that starts at `word` (a view into `sv`) and must end the command.
    static bool readLastValue(std::string_view sv, std::string_view word, std::string& out) {
        size_t pos = static_cast<size_t>(word.data() - sv.data());
        return readQuoted(sv, pos, out) && onlySpacesFrom(sv, pos);
    }

    /// Parses a TTL into an absolute expiry date in ms: `relative` reads seconds from now (`setex`, `expire`),
    /// otherwise a date in ms (`setexat`, `expireat`, the forms written to the WAL). Zero is refused.
    static bool parseTTL(std::string_view word, bool relative, uint64_t& expiresAt) {
        if (relative) {
            uint32_t seconds = 0;
            if (!parseNumber(word, seconds) || seconds == 0) {
                return false;
            }
            expiresAt = nowMs() + static_cast<uint64_t>(seconds) * 1000;
            return true;
        }
        return parseNumber(word, expiresAt) && expiresAt != 0;
    }

    /// Reads the pointer `word` (a view into `sv`), quoted for a field name with a space or for the whole document. `pos` is then
    /// after it.
    static bool readPointer(std::string_view sv, std::string_view word, size_t& pos, std::string& pointer) {
        pos = static_cast<size_t>(word.data() - sv.data());
        if (word.starts_with('"')) {
            return readQuoted(sv, pos, pointer);
        }
        pointer = word;
        pos += word.size();
        return true;
    }

    static bool isPageOption(std::string_view word) {
        const std::string option = toLowerStr(word);
        return option == "lim" || option == "after" || option == "between" || option == "rev";
    }

    /// Reads the `lim <n>`, `after <key>`, `between <a> <b>` and `rev`, in any order, that end the command from word `next` on.
    /// False on anything else.
    static bool parsePage(const std::vector<std::string_view>& words, size_t next, ValidationRule& rule) {
        std::optional<std::string> after; // applied last: `rev` changes its meaning
        while (next < words.size()) {
            const std::string option = toLowerStr(words[next]);
            const size_t left = words.size() - next - 1;
            if (option == "rev") {
                rule.reverse = true;
                next += 1;
            } else if (option == "between" && left >= 2) {
                rule.restrictToRange(std::string(words[next + 1]), std::string(words[next + 2]));
                next += 3;
            } else if (option == "after" && left >= 1) {
                after = words[next + 1];
                next += 2;
            } else if (option == "lim" && left >= 1 && parseNumber(words[next + 1], rule.limit)) {
                next += 2;
            } else {
                return false;
            }
        }
        if (after) {
            rule.startAfter(*after);
        }
        return true;
    }

    ResultType::Code ZestDB::parseSelection(const std::vector<std::string_view>& words, ValidationRule& rule) const {
        size_t next = 1;
        if (words.size() > 1 && !isPageOption(words[1])) {
            if (words.size() < 3) {
                return ResultType::Code::MissingPattern;
            }
            CreationValidationRuleResult created = this->createValidationRule(toLowerStr(words[1]), words[2]);
            if (!created.result) {
                return ResultType::Code::InvalidRegex;
            }
            created.rule.limit = rule.limit; // the default of the command
            rule = std::move(created.rule);
            next = 3;
        }
        return parsePage(words, next, rule) ? ResultType::Code::Success : ResultType::Code::InvalidLimit;
    }

    bool ZestDB::parseCommand(const std::string& raw, Command& out) {
        std::string_view sv(raw);
        auto start = sv.find_first_not_of(" \t\r\n");
        if (start == std::string_view::npos) {
            return false;
        }
        sv.remove_prefix(start);
        sv.remove_suffix(sv.size() - 1 - sv.find_last_not_of("\r\n"));

        size_t pos = 0;
        while (pos < sv.size()) {
            size_t end = sv.find_first_of(" \t\r\n", pos);
            out.words.push_back(sv.substr(pos, end - pos));
            if (end == std::string_view::npos)
                break;
            pos = sv.find_first_not_of(" \t\r\n", end);
            if (pos == std::string_view::npos)
                break;
        }
        if (out.words.empty()) {
            return false;
        }
        out.line = sv;

        static const std::unordered_map<std::string_view, std::string_view> aliases = {
            { "get", "g" }, { "set", "s" }, { "del", "d" }, { "getby", "gb" }, { "setby", "sb" }, { "delby", "db" }, { "flush", "f" }, { "reload", "r" }, { "help", "h" }, { "stats", "info" },
        };
        out.name = toLowerStr(out.words[0]);
        if (auto it = aliases.find(out.name); it != aliases.end()) {
            out.name = it->second;
        }
        return true;
    }

    /// The commands of a `multi`, one per line. A line break inside a quoted value does not end its command.
    static std::vector<std::string_view> splitTransaction(std::string_view sv) {
        constexpr std::string_view BLANKS = " \t\r\n";
        std::vector<std::string_view> commands;
        size_t pos = std::min(sv.find_first_of(BLANKS), sv.size()); // after `multi`
        while ((pos = sv.find_first_not_of(BLANKS, pos)) != std::string_view::npos) {
            const size_t start = pos;
            // The name, then the key: a quote in a key does not open a value
            pos = std::min(sv.find_first_of(BLANKS, pos), sv.size());
            pos = std::min(sv.find_first_not_of(" \t", pos), sv.size());
            pos = std::min(sv.find_first_of(BLANKS, pos), sv.size());
            while (pos < sv.size() && sv[pos] != '\n') {
                if (sv[pos] != '"' || (sv[pos - 1] != ' ' && sv[pos - 1] != '\t')) {
                    pos++;
                } else if (std::string value; !readQuoted(sv, pos, value)) {
                    pos = sv.size();
                }
            }
            commands.push_back(sv.substr(start, pos - start));
        }
        return commands;
    }

    /// Removes the blanks before the first word of `command`, and returns this word.
    static std::string_view firstWord(std::string_view& command) {
        command.remove_prefix(std::min(command.find_first_not_of(" \t\r\n"), command.size()));
        return command.substr(0, command.find_first_of(" \t\r\n"));
    }

    bool ZestDB::runsAside(std::string_view command) {
        static const std::unordered_set<std::string_view> slow = { "getby", "gb", "setby", "sb", "delby", "db", "count", "keys", "take", "jfind", "flush", "f", "save", "restore", "user", "script" };
        const std::string name = toLowerStr(firstWord(command));
        if (name == "multi") {
            return this->waitsForDisk() || (this->scripted() && std::ranges::any_of(splitTransaction(command), [this](std::string_view c) { return this->firesSlowTrigger(c); })); // with fsyncOnWrite, it syncs its record itself
        }
        if (name != "call") {
            return slow.contains(name) || (this->scripted() && this->firesSlowTrigger(command));
        }
        command.remove_prefix(name.size());
        std::shared_lock<std::shared_mutex> lock(this->quickCallsMtx);
        return !this->quickCalls.contains(firstWord(command)); // the change of thread would slow down the quick ones
    }

    bool ZestDB::firesSlowTrigger(std::string_view command) const {
        using enum TriggerEvent;
        static const std::unordered_map<std::string_view, TriggerEvent> writes = {
            { "set", Set },  { "s", Set },    { "setex", Set }, { "setexat", Set }, { "setnx", Set }, { "cas", Set }, { "getset", Set }, { "incr", Set },
            { "decr", Set }, { "jset", Set }, { "jdel", Set },  { "jincr", Set },   { "del", Del },   { "d", Del },   { "delif", Del },  { "getdel", Del },
        };
        const std::string_view name = firstWord(command);
        const auto write = writes.find(toLowerStr(name));
        command.remove_prefix(name.size());
        return write != writes.end() && this->scriptEngine->maySlowDown(write->second, firstWord(command));
    }

    uint64_t ZestDB::commandCost(std::string_view command) {
        if (toLowerStr(firstWord(command)) != "multi") {
            return 1;
        }
        return std::max<uint64_t>(1, splitTransaction(command).size());
    }

    bool ZestDB::isObserve(std::string_view command) {
        const std::string head = toLowerStr(command.substr(0, 8));
        return head == "observe" || head == "observe ";
    }

    ResultType ZestDB::parseObserve(const std::string& command, Role role, Observer& out, const std::string& keyPrefix) const {
        if (role == Role::Replica) {
            return { ResultType::Code::PermissionDenied };
        }
        Command c;
        if (!parseCommand(command, c) || c.words.size() < 3) {
            return { ResultType::Code::MissingArguments };
        }
        auto [rule, valid] = this->createValidationRule(toLowerStr(c.words[1]), c.words[2]);
        if (!valid) {
            return { ResultType::Code::InvalidRegex };
        }
        out.rule = std::move(rule);
        out.rule.restrictTo(keyPrefix);
        size_t next = 3;
        if (next < c.words.size() && toLowerStr(c.words[next]) == "on") {
            const size_t first = ++next;
            out.onSet = out.onDel = false;
            for (; next < c.words.size(); next++) {
                const std::string event = toLowerStr(c.words[next]);
                if (event != "set" && event != "del" && event != "expire") {
                    break;
                }
                (event == "set" ? out.onSet : event == "del" ? out.onDel : out.onExpire) = true;
            }
            if (next == first) {
                return { ResultType::Code::InvalidMode };
            }
        }
        if (next + 3 == c.words.size() && toLowerStr(c.words[next]) == "from" && parseNumber(c.words[next + 2], out.from)) {
            out.historyId = c.words[next + 1];
            next += 3;
        }
        return { next == c.words.size() ? ResultType::Code::Success : ResultType::Code::InvalidMode };
    }

    /// Calls `visit(name, key, rest)` for each command of an event of the replication log: `s <key> "<value>"`,
    /// `setexat <key> <ms> "<value>"`, `d <key>`, `expireat <key> <ms>`, `persist <key>`, `expired <key>`, or a `multi` with several of the
    /// others.
    template <typename Visitor>
    static void forEachChange(std::string_view record, Visitor&& visit) {
        for (const std::string_view cmd : record.starts_with("multi\n") ? splitTransaction(record) : std::vector{ record }) {
            const size_t nameEnd = cmd.find(' ');
            if (nameEnd == std::string_view::npos) {
                continue;
            }
            const size_t keyEnd = std::min(cmd.find(' ', nameEnd + 1), cmd.size());
            visit(cmd.substr(0, nameEnd), cmd.substr(nameEnd + 1, keyEnd - nameEnd - 1), cmd.substr(keyEnd));
        }
    }

    std::vector<KeyEvent> ZestDB::keyEvents(const ReplicationEvent& event) {
        std::vector<KeyEvent> events;
        forEachChange(event.cmd, [&](std::string_view name, std::string_view key, std::string_view rest) {
            if (name == "s" || name == "setexat") {
                events.push_back({ event.seq, KeyEvent::Type::Set, key, rest });
            } else if (name == "d") {
                events.push_back({ event.seq, KeyEvent::Type::Del, key, rest });
            } else if (name == "expired") {
                events.push_back({ event.seq, KeyEvent::Type::Expire, key, rest });
            }
        });
        return events;
    }

    std::vector<std::pair<std::string, uint64_t>> ZestDB::followExpiries(const std::string& command) {
        const uint64_t now = nowMs();
        std::vector<std::pair<std::string, uint64_t>> before;
        forEachChange(command, [&](std::string_view name, std::string_view key, std::string_view rest) {
            const bool sets = name == "s" || name == "setexat";
            uint64_t expiresAt = 0;
            if (name == "setexat" || name == "expireat") {
                std::from_chars(rest.data() + 1, rest.data() + rest.size(), expiresAt);
            } else if (!sets && name != "d" && name != "persist") {
                return;
            }
            const std::string changed(key);
            uint64_t old = this->expiries.set(changed, expiresAt);
            // Only a new value can follow the expiry: a delete or a TTL change that succeeded found the key alive. So did a
            // write that kept the date, as `incr` does.
            if (sets && old != 0 && old <= now && old != expiresAt) {
                this->pushExpiry(changed);
                old = 0;
            }
            before.emplace_back(changed, old);
        });
        return before;
    }

    std::string KeyEvent::toJson() const {
        const char* const name = this->type == Type::Set ? "set" : this->type == Type::Del ? "del" : "expire";
        std::string out = std::format("{{\"event\":\"{}\",\"key\":", name);
        appendJsonString(out, this->key);
        out += std::format(",\"seq\":{}", this->seq);
        if (this->type == Type::Set) {
            size_t pos = this->rest.find('"');
            std::string value;
            readQuoted(this->rest, pos, value);
            out += ",\"value\":";
            appendJsonValue(out, value);
        }
        return out + "}\n";
    }

    const std::unordered_map<std::string_view, ZestDB::CommandSpec>& ZestDB::commandTable() {
        static const std::unordered_map<std::string_view, CommandSpec> table = {
            { "g", { &ZestDB::cmdGet, Access::Read, Locking::Shared, 2 } },
            { "s", { &ZestDB::cmdOneKey, Access::Write, Locking::Shared } },
            { "setex", { &ZestDB::cmdOneKey, Access::Write, Locking::Shared } },
            { "setexat", { &ZestDB::cmdOneKey, Access::Write, Locking::Shared } },
            { "expire", { &ZestDB::cmdOneKey, Access::Write, Locking::Shared, 3 } },
            { "expireat", { &ZestDB::cmdOneKey, Access::Write, Locking::Shared, 3 } },
            { "persist", { &ZestDB::cmdOneKey, Access::Write, Locking::Shared, 2 } },
            { "getex", { &ZestDB::cmdOneKey, Access::Write, Locking::Shared, 3 } },
            { "ttl", { &ZestDB::cmdTtl, Access::Read, Locking::Shared, 2 } },
            { "setnx", { &ZestDB::cmdOneKey, Access::Write, Locking::Shared } },
            { "cas", { &ZestDB::cmdOneKey, Access::Write, Locking::Shared } },
            { "delif", { &ZestDB::cmdOneKey, Access::Write, Locking::Shared } },
            { "multi", { &ZestDB::cmdMulti, Access::Write, Locking::Shared } },
            { "jget", { &ZestDB::cmdJget, Access::Read, Locking::Shared } },
            { "jset", { &ZestDB::cmdOneKey, Access::Write, Locking::Shared } },
            { "jincr", { &ZestDB::cmdOneKey, Access::Write, Locking::Shared } },
            { "jdel", { &ZestDB::cmdOneKey, Access::Write, Locking::Shared } },
            { "check", { &ZestDB::cmdOneKey, Access::Read, Locking::Shared } },
            { "getdel", { &ZestDB::cmdOneKey, Access::Write, Locking::Shared, 2 } },
            { "getset", { &ZestDB::cmdOneKey, Access::Write, Locking::Shared } },
            { "incr", { &ZestDB::cmdOneKey, Access::Write, Locking::Shared, 3 } },
            { "decr", { &ZestDB::cmdOneKey, Access::Write, Locking::Shared, 3 } },
            { "d", { &ZestDB::cmdOneKey, Access::Write, Locking::Shared, 2 } },
            { "gb", { &ZestDB::cmdGetBy, Access::Read, Locking::Shared } },
            { "jfind", { &ZestDB::cmdJfind, Access::Read, Locking::Shared } },
            { "take", { &ZestDB::cmdTake, Access::Write, Locking::Shared } },
            { "sb", { &ZestDB::cmdSetBy, Access::Write, Locking::Shared } },
            { "db", { &ZestDB::cmdDelBy, Access::Write, Locking::Shared } },
            { "exists", { &ZestDB::cmdExists, Access::Read, Locking::Shared, 2 } },
            { "count", { &ZestDB::cmdCount, Access::Read, Locking::Shared, 3 } },
            { "keys", { &ZestDB::cmdKeys, Access::Read, Locking::Shared } },
            { "h", { &ZestDB::cmdHelp, Access::Read, Locking::Shared } },
            { "info", { &ZestDB::cmdInfo, Access::Read, Locking::Shared, 1 } },
            { "user", { &ZestDB::cmdUser, Access::Admin, Locking::None } },
            { "slowlog", { &ZestDB::cmdSlowlog, Access::Admin, Locking::Shared } },
            { "clients", { &ZestDB::cmdClients, Access::Admin, Locking::Shared } },
            { "f", { &ZestDB::cmdFlush, Access::Admin, Locking::None, 1 } },
            { "r", { &ZestDB::cmdReload, Access::Admin, Locking::Exclusive, 1 } },
            { "scfg", { &ZestDB::cmdSetConfig, Access::Admin, Locking::Exclusive, 3 } },
            { "gcfg", { &ZestDB::cmdGetConfig, Access::Admin, Locking::Shared, 1 } },
            { "restore", { &ZestDB::cmdRestore, Access::Admin, Locking::None, 2 } },
            { "save", { &ZestDB::cmdSave, Access::Admin, Locking::None, 1 } },
            { "lsaves", { &ZestDB::cmdListSaves, Access::Admin, Locking::Shared, 1 } },
            { "script", { &ZestDB::cmdScript, Access::Admin, Locking::Shared } },
            { "call", { &ZestDB::cmdCall, Access::Write, Locking::Shared } },
        };
        return table;
    }

    /// Whether a setby / delby may have a `lim <n>`, which can touch the closing quote of the value. A value that holds the
    /// word counts too: its keys are then logged one by one for nothing, which is only slower.
    static bool hasLimitWord(const std::vector<std::string_view>& words) {
        for (size_t i = 3; i + 1 < words.size(); i++) {
            if (words[i].size() >= 3 && toLowerStr(words[i].substr(words[i].size() - 3)) == "lim") {
                return true;
            }
        }
        return false;
    }

    std::string ZestDB::logEntry(const Command& c, const std::string& user, const std::string& ip, ResultType::Code code, std::optional<double> ms) {
        const std::vector<std::string_view>& words = c.words;
        const std::string sub = words.size() > 1 ? toLowerStr(words[1]) : "";
        std::string text(c.line);
        if (c.name == "script" && words.size() > 2) {
            text = std::format("script {} {}", words[1], words[2]); // not the code
        } else if (c.name == "user" && words.size() > 2 && sub != "role" && sub != "prefix" && sub != "del") {
            // add, passwd or a mistyped one: no password may reach the log, however the command is written. What follows the
            // password is only known to be a role and a prefix once the command succeeded.
            text = std::format("user {} {}", words[1], words[2].starts_with('"') ? "***" : words[2]);
            if (words.size() > 3) {
                size_t pos = static_cast<size_t>(words[3].data() - c.line.data());
                std::string password;
                const bool known = code == ResultType::Code::Success && readQuoted(c.line, pos, password);
                text += " \"***\"" + (known ? std::string(c.line.substr(pos)) : "");
            }
        }
        if (text.size() > 500) {
            text = text.substr(0, 500) + "...";
        }
        const auto now = std::chrono::floor<std::chrono::milliseconds>(std::chrono::system_clock::now());
        nlohmann::ordered_json entry = {
            { "time", std::format("{:%FT%TZ}", now) }, { "user", user.empty() ? json(nullptr) : json(user) }, { "ip", ip.empty() ? json(nullptr) : json(ip) }, { "command", text }, { "code", static_cast<int>(code) },
        };
        if (ms) {
            entry["ms"] = std::round(*ms * 1000) / 1000;
        }
        return entry.dump(-1, ' ', false, json::error_handler_t::replace);
    }

    void ZestDB::audit(const Command& c, const std::string& user, const std::string& ip, ResultType::Code code) {
        const std::string entry = logEntry(c, user, ip, code);
        // Opened for each line, so the file can be moved or rotated while the server runs
        std::lock_guard<std::mutex> lock(this->auditMtx);
        std::ofstream out(this->auditPath, std::ios::app);
        out << entry << '\n';
        if (!out.flush()) {
            ZestLog(LogLevel::Error, std::format("Cannot write the audit log {}: {}", this->auditPath.string(), entry));
        }
    }

    ResultType ZestDB::execCmd(const std::string& command, Role role, bool syncWal, const std::string& user, const std::string& keyPrefix, const std::string& ip) {
        const auto start = std::chrono::steady_clock::now();
        ScriptEngine::CallerScope caller(user, role, keyPrefix);
        Command cmd;
        if (!parseCommand(command, cmd)) {
            return { ResultType::Code::NoCommand };
        }
        const auto& table = commandTable();
        const auto it = table.find(cmd.name);
        if (it == table.end()) {
            return { ResultType::Code::UnknownCommand };
        }
        const CommandSpec& spec = it->second;
        const bool audited = spec.access == Access::Admin && !this->auditPath.empty();
        if (role == Role::Replica || (spec.access == Access::Write && role == Role::Read) || (spec.access == Access::Admin && role != Role::Admin)) {
            if (audited) {
                this->audit(cmd, user, ip, ResultType::Code::PermissionDenied);
            }
            return { ResultType::Code::PermissionDenied };
        }
        // The size and activity of the whole instance are not the business of a user limited to some keys
        if (!keyPrefix.empty() && cmd.name == "info") {
            return { ResultType::Code::PermissionDenied };
        }
        // A replica takes its data from its primary only; `replicator` is set before any client connects
        if (this->replicator && !this->unchecked() && (spec.access == Access::Write || cmd.name == "restore")) {
            return { ResultType::Code::ReplicaReadOnly };
        }

        // `reload` and `scfg` replace the settings: no other command may run meanwhile. `flush`, `save`, `restore` and `user`
        // take writeMtx themselves, so they must not hold it already. Every other command shares it.
        std::shared_lock<std::shared_mutex> sharedLock(this->writeMtx, std::defer_lock);
        std::unique_lock<std::shared_mutex> uniqueLock;
        if (spec.locking == Locking::Exclusive) {
            uniqueLock = this->lockAlone();
        } else if (spec.locking == Locking::Shared) {
            sharedLock.lock();
        }

        // Without triggers or replicas, setby / delby are logged as one record: no other write may come between them
        // and it. Otherwise each key they touch is logged on its own (cmd.rowsLogged).
        const bool setOrDelBy = cmd.name == "sb" || cmd.name == "db";
        // With a `lim` too: replayed after a crash, the command would pick the keys that follow those already changed
        const bool limited = !this->replaying.load() && hasLimitWord(cmd.words);
        bool loggedAsOne = setOrDelBy && !limited && !this->logsRows();
        std::vector<std::unique_lock<std::mutex>> order;
        if (loggedAsOne) {
            order = this->shardManager->lockAllWrites();
            if (this->logsRows()) { // the replication log started meanwhile
                order.clear();
                loggedAsOne = false;
            }
        }
        cmd.rowsLogged = setOrDelBy && !loggedAsOne;

        ResultType result = { ResultType::Code::InternalError };
        try {
            // `del a b` must not pass for the deletion of both
            const bool tooLong = spec.maxWords > 0 && cmd.words.size() > spec.maxWords;
            result = tooLong ? ResultType{ ResultType::Code::InvalidValueFormat } : (this->*spec.handler)(cmd);
        } catch (...) {
            if (audited) {
                this->audit(cmd, user, ip, ResultType::Code::InternalError);
            }
            throw;
        }
        if (audited) {
            this->audit(cmd, user, ip, result.code);
        }

        if (!this->replaying.load() && spec.access == Access::Write) {
            bool walOk = true;
            if (result.code == ResultType::Code::Success && loggedAsOne) {
                walOk = this->appendToWAL(std::string(cmd.words[1]), command);
            }
            order.clear();
            if (syncWal) {
                walOk = this->shardManager->syncWAL() && walOk;
            } else {
                unsyncedWrites = true; // even if it changed nothing: it may confirm a write that is not on disk yet (`del` twice)
            }
            if (!walOk && result.code == ResultType::Code::Success) {
                result = { ResultType::Code::WalWriteFailed, "", result.affectedRows };
            }
        }

        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        if (const unsigned int threshold = this->slowLogThreshold; threshold > 0 && ms >= threshold && !this->unchecked()) {
            std::string entry = logEntry(cmd, user, ip, result.code, ms);
            std::lock_guard<std::mutex> lock(this->slowLogMtx);
            this->slowLog.push_front(std::move(entry));
            if (this->slowLog.size() > SLOW_LOG_SIZE) {
                this->slowLog.pop_back();
            }
        }
        return result;
    }

    ResultType ZestDB::cmdGet(Command& c) {
        const std::vector<std::string_view>& words = c.words;
        ResultType result = { ResultType::Code::InternalError };
        if (words.size() < 2) {
            result.code = ResultType::Code::MissingKey;
        } else {
            result = this->get(std::string(words[1]));
        }
        return result;
    }

    ResultType ZestDB::cmdOneKey(Command& c) {
        using Kind = TransactionOp::Kind;
        TransactionOp op;
        if (const ResultType::Code parsed = parseTransactionOp(c, op); parsed != ResultType::Code::Success) {
            return { parsed };
        }
        switch (op.kind) {
        case Kind::Check:
            return this->check(op.key, &op.expected);
        case Kind::CheckAbsent:
            return this->check(op.key, nullptr);
        case Kind::Set:
        case Kind::GetSet:
            return this->set(op.key, std::move(op.value), op.expiresAt, op.kind == Kind::GetSet);
        case Kind::SetNx:
            return this->setnx(op.key, std::move(op.value), op.expiresAt);
        case Kind::Cas:
            return this->cas(op.key, op.expected, std::move(op.value));
        case Kind::Incr:
            return this->incr(op.key, op.delta);
        case Kind::JsonSet:
        case Kind::JsonDel:
        case Kind::JsonIncr:
            return this->changeJson(std::move(op));
        case Kind::Expire:
        case Kind::GetEx:
            return this->setTTL(op.key, op.expiresAt, op.kind == Kind::GetEx);
        case Kind::Del:
        case Kind::GetDel:
        case Kind::DelIf:
            return this->del(op.key, op.kind == Kind::DelIf ? &op.expected : nullptr, op.kind == Kind::GetDel);
        }
        return { ResultType::Code::InternalError };
    }

    ResultType ZestDB::cmdTtl(Command& c) {
        const std::vector<std::string_view>& words = c.words;
        ResultType result = { ResultType::Code::InternalError };
        if (words.size() < 2) {
            result.code = ResultType::Code::MissingKey;
        } else {
            result = this->getTTL(std::string(words[1]));
        }
        return result;
    }

    ResultType ZestDB::cmdJget(Command& c) {
        if (c.words.size() < 2) {
            return { ResultType::Code::MissingKey };
        }
        if (c.words.size() < 3) {
            return { ResultType::Code::MissingArguments };
        }
        std::string pointer;
        size_t pos = 0;
        if (!readPointer(c.line, c.words[2], pos, pointer) || !onlySpacesFrom(c.line, pos)) {
            return { ResultType::Code::InvalidValueFormat };
        }
        return this->jget(std::string(c.words[1]), pointer);
    }

    ResultType::Code ZestDB::parseTransactionOp(const Command& c, TransactionOp& op) {
        using Kind = TransactionOp::Kind;
        using Code = ResultType::Code;
        static const std::unordered_map<std::string_view, Kind> kinds = {
            { "check", Kind::Check },    { "s", Kind::Set },       { "setex", Kind::Set },    { "setexat", Kind::Set },   { "getset", Kind::GetSet },  { "setnx", Kind::SetNx },   { "cas", Kind::Cas },
            { "incr", Kind::Incr },      { "decr", Kind::Incr },   { "jset", Kind::JsonSet }, { "jdel", Kind::JsonDel },  { "jincr", Kind::JsonIncr }, { "expire", Kind::Expire }, { "expireat", Kind::Expire },
            { "persist", Kind::Expire }, { "getex", Kind::GetEx }, { "d", Kind::Del },        { "getdel", Kind::GetDel }, { "delif", Kind::DelIf },
        };
        const std::vector<std::string_view>& words = c.words;
        const std::string_view sv = c.line;
        const auto kind = kinds.find(c.name);
        if (kind == kinds.end()) {
            return Code::UnknownCommand;
        }
        op.kind = kind->second;
        if (const size_t most = commandTable().at(c.name).maxWords; most > 0 && words.size() > most) {
            return Code::InvalidValueFormat;
        }
        const bool withTTL = c.name == "expire" || c.name == "expireat" || c.name == "getex";
        if (withTTL && words.size() < 3) {
            return Code::MissingArguments;
        }
        if (words.size() < 2) {
            return Code::MissingKey;
        }
        op.key = words[1];

        switch (op.kind) {
        case Kind::Del:
        case Kind::GetDel:
            return Code::Success;
        case Kind::Expire:
        case Kind::GetEx:
            return !withTTL || parseTTL(words[2], c.name != "expireat", op.expiresAt) ? Code::Success : Code::InvalidTtl;
        case Kind::Incr:
            if (words.size() > 2 && !parseNumber(words[2], op.delta)) {
                return Code::InvalidIncrement;
            }
            if (c.name == "decr") {
                if (op.delta == INT64_MIN) {
                    return Code::IntegerOverflow;
                }
                op.delta = -op.delta;
            }
            return Code::Success;
        case Kind::JsonSet:
        case Kind::JsonDel:
        case Kind::JsonIncr: {
            if (words.size() < 3) {
                return Code::MissingArguments;
            }
            std::string pointer;
            size_t pos = 0;
            if (!readPointer(sv, words[2], pos, pointer)) {
                return Code::InvalidValueFormat;
            }
            const bool ended = onlySpacesFrom(sv, pos);
            if (op.kind == Kind::JsonIncr) {
                if (!ended && (words.back().data() != sv.data() + sv.find_first_not_of(" \t", pos) || !parseNumber(words.back(), op.delta))) {
                    return Code::InvalidIncrement;
                }
            } else if (op.kind == Kind::JsonSet && ended) {
                return Code::MissingValue;
            } else if (op.kind == Kind::JsonSet ? !readQuoted(sv, pos, op.part) || !onlySpacesFrom(sv, pos) : !ended) {
                return Code::InvalidValueFormat;
            }
            return setPointer(op, pointer);
        }
        case Kind::Cas: {
            if (words.size() < 3) {
                return Code::MissingArguments;
            }
            size_t pos = static_cast<size_t>(words[2].data() - sv.data());
            const bool expectedOk = readQuoted(sv, pos, op.expected);
            if (expectedOk && onlySpacesFrom(sv, pos)) {
                return Code::MissingValue;
            }
            return expectedOk && readQuoted(sv, pos, op.value) && onlySpacesFrom(sv, pos) ? Code::Success : Code::InvalidValueFormat;
        }
        case Kind::SetNx: {
            if (words.size() < 3) {
                return Code::MissingValue;
            }
            size_t pos = static_cast<size_t>(words[2].data() - sv.data());
            if (!readQuoted(sv, pos, op.value)) {
                return Code::InvalidValueFormat;
            }
            if (onlySpacesFrom(sv, pos)) {
                return Code::Success;
            }
            // `ex <seconds>` must be the only two words after the value, which may itself hold several words
            const std::string_view option = words[words.size() - 2];
            if (option.data() != sv.data() + sv.find_first_not_of(" \t", pos) || toLowerStr(option) != "ex") {
                return Code::InvalidValueFormat;
            }
            return parseTTL(words.back(), true, op.expiresAt) ? Code::Success : Code::InvalidTtl;
        }
        case Kind::Check:
        case Kind::CheckAbsent:
        case Kind::DelIf:
        case Kind::Set:
        case Kind::GetSet:
            break;
        }

        const bool isSetex = c.name.starts_with("setex");
        const size_t valueWord = isSetex ? 3 : 2;
        if (words.size() <= valueWord) {
            return Code::MissingValue;
        }
        if (isSetex && !parseTTL(words[2], c.name == "setex", op.expiresAt)) {
            return Code::InvalidTtl;
        }
        if (op.kind == Kind::Check && words.size() == 3 && toLowerStr(words[2]) == "absent") {
            op.kind = Kind::CheckAbsent;
            return Code::Success;
        }
        return readLastValue(sv, words[valueWord], op.writesValue() ? op.value : op.expected) ? Code::Success : Code::InvalidValueFormat;
    }

    ResultType ZestDB::cmdMulti(Command& c) {
        const std::vector<std::string_view> commands = splitTransaction(c.line);
        if (commands.empty()) {
            return { ResultType::Code::MissingArguments };
        }
        std::vector<TransactionOp> ops(commands.size());
        for (size_t i = 0; i < commands.size(); i++) {
            const std::string line(commands[i]);
            Command command;
            parseCommand(line, command);
            const ResultType::Code parsed = parseTransactionOp(command, ops[i]);
            if (parsed != ResultType::Code::Success) {
                return transactionError(parsed, i, { parsed });
            }
        }
        std::vector<ResultType> results;
        ResultType result = this->transact(ops, results);
        if (result.code != ResultType::Code::Success && result.code != ResultType::Code::WalWriteFailed) {
            return results.empty() ? result : transactionError(result.code, results.size() - 1, results.back());
        }
        for (const ResultType& r : results) {
            result.response += (result.response.empty() ? "[" : ",") + responseToJson(r);
        }
        result.response += "]";
        return result;
    }

    ResultType ZestDB::cmdGetBy(Command& c) {
        if (c.words.size() < 3) {
            return { ResultType::Code::MissingArguments };
        }
        ValidationRule rule;
        const ResultType::Code parsed = this->parseSelection(c.words, rule);
        return parsed == ResultType::Code::Success ? this->getBy(rule) : ResultType{ parsed };
    }

    ResultType ZestDB::cmdJfind(Command& c) {
        const std::vector<std::string_view>& words = c.words;
        if (words.size() < 4) {
            return { ResultType::Code::MissingArguments };
        }
        std::string pointer;
        std::string value;
        size_t pos = 0;
        if (!readPointer(c.line, words[2], pos, pointer) || !readQuoted(c.line, pos, value)) {
            return { ResultType::Code::InvalidValueFormat };
        }
        // The value may hold several words
        const char* const end = c.line.data() + pos;
        const auto next = std::ranges::find_if(words, [end](std::string_view word) { return word.data() + word.size() > end; });
        ValidationRule rule;
        if (!parsePage(words, static_cast<size_t>(next - words.begin()), rule)) {
            return { ResultType::Code::InvalidLimit };
        }
        return this->findJson(words[1], pointer, value, std::move(rule));
    }

    ResultType ZestDB::cmdTake(Command& c) {
        if (c.words.size() < 3) {
            return { ResultType::Code::MissingArguments };
        }
        ValidationRule rule;
        rule.limit = 1;
        const ResultType::Code parsed = this->parseSelection(c.words, rule);
        return parsed == ResultType::Code::Success ? this->take(std::move(rule)) : ResultType{ parsed };
    }

    ResultType ZestDB::cmdSetBy(Command& c) {
        const std::vector<std::string_view>& words = c.words;
        const std::string_view sv = c.line;
        ResultType result = { ResultType::Code::InternalError };
        if (words.size() < 4) {
            result.code = ResultType::Code::MissingValue;
        } else {
            std::string mode = toLowerStr(words[1]);
            std::string_view pattern = words[2];
            unsigned int limit = UINT_MAX;
            std::string value;
            size_t valuePos = static_cast<size_t>(words[3].data() - sv.data());

            const bool valueOk = readQuoted(sv, valuePos, value);
            std::string_view rest;
            if (valueOk && !onlySpacesFrom(sv, valuePos)) {
                rest = sv.substr(sv.find_first_not_of(" \t", valuePos));
                rest = rest.substr(0, rest.find_last_not_of(" \t") + 1);
            }
            const bool hasLimit = rest.size() > 3 && toLowerStr(rest.substr(0, 3)) == "lim" && (rest[3] == ' ' || rest[3] == '\t');

            if (!valueOk || (!rest.empty() && !hasLimit)) {
                result.code = ResultType::Code::InvalidValueFormat;
            } else if (hasLimit && !parseNumber(rest.substr(rest.find_first_not_of(" \t", 3)), limit)) {
                result.code = ResultType::Code::InvalidLimit;
            } else {
                auto [valid, validMode] = this->createValidationRule(mode, pattern);
                if (!validMode) {
                    result.code = ResultType::Code::InvalidRegex;
                } else {
                    valid.limit = limit;
                    result = this->setBy(valid, value, c.rowsLogged);
                }
            }
        }
        return result;
    }

    ResultType ZestDB::cmdDelBy(Command& c) {
        const std::vector<std::string_view>& words = c.words;
        ResultType result = { ResultType::Code::InternalError };
        if (words.size() < 3) {
            result.code = ResultType::Code::MissingPattern;
        } else {
            std::string mode = toLowerStr(words[1]);
            std::string_view pattern = words[2];
            unsigned int limit = UINT_MAX;
            const bool limitOk = words.size() == 3 || (words.size() == 5 && toLowerStr(words[3]) == "lim" && parseNumber(words[4], limit));
            auto [valid, validMode] = this->createValidationRule(mode, pattern);
            if (!limitOk) {
                result.code = ResultType::Code::InvalidLimit;
            } else if (!validMode) {
                result.code = ResultType::Code::InvalidMode;
            } else {
                valid.limit = limit;
                result = this->delBy(valid, c.rowsLogged);
            }
        }
        return result;
    }

    ResultType ZestDB::cmdExists(Command& c) {
        const std::vector<std::string_view>& words = c.words;
        ResultType result = { ResultType::Code::InternalError };
        if (words.size() < 2) {
            result.code = ResultType::Code::MissingKey;
        } else {
            result = this->exists(std::string(words[1]));
        }
        return result;
    }

    ResultType ZestDB::cmdCount(Command& c) {
        const std::vector<std::string_view>& words = c.words;
        ResultType result = { ResultType::Code::InternalError };
        if (words.size() == 1) {
            result = this->count(ValidationRule{});
        } else if (words.size() == 2) {
            result.code = ResultType::Code::MissingPattern;
        } else {
            auto [valid, validMode] = this->createValidationRule(toLowerStr(words[1]), words[2]);
            if (!validMode) {
                result.code = ResultType::Code::InvalidRegex;
            } else {
                result = this->count(valid);
            }
        }
        return result;
    }

    ResultType ZestDB::cmdKeys(Command& c) {
        ValidationRule rule;
        const ResultType::Code parsed = this->parseSelection(c.words, rule);
        return parsed == ResultType::Code::Success ? this->keys(rule) : ResultType{ parsed };
    }

    ResultType ZestDB::cmdHelp(Command& c) {
        (void)c;
        ResultType result = { ResultType::Code::InternalError };
        result.code = ResultType::Code::Success;
        result.response = this->help();
        return result;
    }

    ResultType ZestDB::cmdSlowlog(Command& c) {
        std::lock_guard<std::mutex> lock(this->slowLogMtx);
        const auto count = static_cast<long long>(this->slowLog.size());
        if (c.words.size() == 1) {
            std::string all;
            for (const std::string& entry : this->slowLog) {
                all += (all.empty() ? "[" : ",") + entry;
            }
            return { ResultType::Code::Success, all.empty() ? "[]" : all + "]", count };
        }
        if (c.words.size() != 2 || toLowerStr(c.words[1]) != "clear") {
            return { ResultType::Code::UnknownCommand };
        }
        this->slowLog.clear();
        return { ResultType::Code::Success, "", count };
    }

    ResultType ZestDB::cmdClients(Command& c) {
        const std::vector<std::string_view>& words = c.words;
        if (words.size() == 1) {
            return this->listClients();
        }
        if (toLowerStr(words[1]) != "kill") {
            return { ResultType::Code::UnknownCommand };
        }
        if (words.size() != 3) {
            return { ResultType::Code::MissingArguments };
        }
        uint64_t id = 0;
        return parseNumber(words[2], id) ? this->closeClient(id) : ResultType{ ResultType::Code::ClientNotFound };
    }

    ResultType ZestDB::cmdUser(Command& c) {
        const std::vector<std::string_view>& words = c.words;
        const std::string_view sv = c.line;
        if (words.size() < 2) {
            return { ResultType::Code::MissingArguments };
        }
        const std::string sub = toLowerStr(words[1]);
        if (sub == "ls" && words.size() == 2) {
            return this->listUsers();
        }
        if (sub != "add" && sub != "passwd" && sub != "role" && sub != "prefix" && sub != "del") {
            return { ResultType::Code::UnknownCommand };
        }
        if (words.size() < 3 || (sub != "del" && sub != "prefix" && words.size() < 4)) {
            return { ResultType::Code::MissingArguments };
        }
        const std::string name(words[2]);
        if (sub == "del") {
            return words.size() == 3 ? this->deleteUser(name) : ResultType{ ResultType::Code::InvalidUserName };
        }
        if (sub == "prefix") {
            return words.size() <= 4 ? this->setUserPrefix(name, words.size() == 4 ? std::string(words[3]) : "") : ResultType{ ResultType::Code::InvalidUserName };
        }
        if (sub == "role") {
            return words.size() == 4 ? this->setUserRole(name, std::string(words[3])) : ResultType{ ResultType::Code::InvalidRole };
        }

        // add / passwd: a quoted password, then for add an optional role and an optional key prefix
        auto pos = static_cast<size_t>(words[3].data() - sv.data());
        std::string password;
        if (!readQuoted(sv, pos, password)) {
            return { ResultType::Code::InvalidValueFormat };
        }
        if (password.empty()) {
            return { ResultType::Code::EmptyValue };
        }
        std::string_view rest = sv.substr(pos);
        const size_t first = rest.find_first_not_of(" \t");
        rest = first == std::string_view::npos ? std::string_view{} : rest.substr(first, rest.find_last_not_of(" \t") - first + 1);
        if (sub == "passwd") {
            return rest.empty() ? this->setUserPassword(name, password) : ResultType{ ResultType::Code::InvalidValueFormat };
        }
        const size_t roleEnd = std::min(rest.find_first_of(" \t"), rest.size());
        const size_t prefixStart = std::min(rest.find_first_not_of(" \t", roleEnd), rest.size());
        const std::string keyPrefix(rest.substr(prefixStart));
        if (keyPrefix.find_first_of(" \t") != std::string::npos) {
            return { ResultType::Code::InvalidValueFormat };
        }
        return this->addUser(name, password, std::string(rest.substr(0, roleEnd)), keyPrefix);
    }

    ResultType ZestDB::cmdInfo(Command& c) {
        (void)c;
        return this->info();
    }

    ResultType ZestDB::cmdFlush(Command& c) {
        (void)c;
        ResultType result = { ResultType::Code::InternalError };
        this->flush();
        result.code = ResultType::Code::Success;
        return result;
    }

    ResultType ZestDB::cmdReload(Command& c) {
        (void)c;
        ResultType result = { ResultType::Code::InternalError };
        result = this->reloadConfig();
        return result;
    }

    ResultType ZestDB::cmdSetConfig(Command& c) {
        const std::vector<std::string_view>& words = c.words;
        ResultType result = { ResultType::Code::InternalError };
        if (words.size() < 3) {
            result.code = ResultType::Code::MissingArguments;
            return result;
        }

        std::string param = toLowerStr(words[1]);
        std::string_view valueStr = words[2];

        bool valueSet = false;

        unsigned long ulongVal = 0;
        unsigned int uintVal = 0;

        if (param == "segsize") {
            if (!parseNumber(valueStr, ulongVal)) {
                result.code = ResultType::Code::InvalidConfigValue;
                return result;
            }
            if (ulongVal <= this->settings.MaxValueSize || std::cmp_greater(ulongVal, INT64_MAX)) { // read back from config.yaml as a signed integer
                result.code = ResultType::Code::InvalidConfigValue;
                return result;
            }
            this->settings.SegSize = ulongVal;
            valueSet = true;
        } else if (param == "maxkeysize") {
            if (!parseNumber(valueStr, uintVal)) {
                result.code = ResultType::Code::InvalidConfigValue;
                return result;
            }
            if (uintVal == 0 || uintVal > MAX_KEY_SIZE) {
                result.code = ResultType::Code::InvalidConfigValue;
                return result;
            }
            this->settings.MaxKeySize = uintVal;
            valueSet = true;
        } else if (param == "maxvaluesize") {
            if (!parseNumber(valueStr, uintVal)) {
                result.code = ResultType::Code::InvalidConfigValue;
                return result;
            }
            if (uintVal == 0 || uintVal >= this->settings.SegSize) {
                result.code = ResultType::Code::InvalidConfigValue;
                return result;
            }
            this->settings.MaxValueSize = uintVal;
            valueSet = true;
        } else if (param == "cachesize") {
            if (!parseNumber(valueStr, uintVal)) {
                result.code = ResultType::Code::InvalidConfigValue;
                return result;
            }
            this->settings.CacheSize = uintVal;
            valueSet = true;
        } else if (param == "cachememory" || param == "indexmemory") {
            // Read back from config.yaml as a signed integer
            uint64_t bytes = 0;
            if (!parseNumber(valueStr, bytes) || (bytes == 0 && param == "cachememory") || bytes > INT64_MAX) {
                result.code = ResultType::Code::InvalidConfigValue;
                return result;
            }
            (param == "cachememory" ? this->settings.CacheMemory : this->settings.IndexMemory) = bytes;
            valueSet = true;
        } else if (param == "compactinginterval") {
            if (!parseNumber(valueStr, uintVal) || uintVal == 0) {
                result.code = ResultType::Code::InvalidConfigValue;
                return result;
            }
            this->settings.CompactingInterval = uintVal;
            valueSet = true;
        } else if (param == "flushinterval") {
            if (!parseNumber(valueStr, uintVal) || uintVal == 0) {
                result.code = ResultType::Code::InvalidConfigValue;
                return result;
            }
            this->settings.FlushInterval = uintVal;
            valueSet = true;
        } else if (param == "networkvalidationstr") {
            try {
                std::string valueStrStr(valueStr);
                std::regex testRegex(valueStrStr);
                this->settings.NetworkValidationStr = std::move(valueStrStr);
                this->settings.NetworkValidation = std::move(testRegex);
                valueSet = true;
            } catch (const std::regex_error&) {
                result.code = ResultType::Code::InvalidConfigValue;
                return result;
            }
        } else if (param == "isdebug") {
            if (valueStr == "true" || valueStr == "1") {
                this->settings.isDebug = true;
                valueSet = true;
            } else if (valueStr == "false" || valueStr == "0") {
                this->settings.isDebug = false;
                valueSet = true;
            } else {
                result.code = ResultType::Code::InvalidConfigValue;
                return result;
            }
            setLoggerDebugMode(this->settings.isDebug);
        } else if (param == "usessl") {
            result.code = ResultType::Code::ConfigNotReloadable;
            return result;
        } else if (param == "jsononly") {
            if (valueStr == "true" || valueStr == "1") {
                this->settings.jsonOnly = true;
                valueSet = true;
            } else if (valueStr == "false" || valueStr == "0") {
                this->settings.jsonOnly = false;
                valueSet = true;
            } else {
                result.code = ResultType::Code::InvalidConfigValue;
                return result;
            }
        } else if (param == "readonly") {
            if (valueStr == "true" || valueStr == "1") {
                this->settings.readOnly = true;
                valueSet = true;
            } else if (valueStr == "false" || valueStr == "0") {
                this->settings.readOnly = false;
                valueSet = true;
            } else {
                result.code = ResultType::Code::InvalidConfigValue;
                return result;
            }
        } else if (param == "archivecreationdelay") {
            if (!parseNumber(valueStr, uintVal) || uintVal == 0) {
                result.code = ResultType::Code::InvalidConfigValue;
                return result;
            }
            this->settings.ArchiveCreationDelay = uintVal;
            valueSet = true;
        } else if (param == "autoarchivesaving") {
            if (valueStr == "true" || valueStr == "1") {
                this->settings.AutoArchiveSaving = true;
                valueSet = true;
            } else if (valueStr == "false" || valueStr == "0") {
                this->settings.AutoArchiveSaving = false;
                valueSet = true;
            } else {
                result.code = ResultType::Code::InvalidConfigValue;
                return result;
            }
        } else {
            result.code = ResultType::Code::UnknownConfigParam;
            return result;
        }

        if (valueSet) {
            result.code = this->setConfig() ? ResultType::Code::Success : ResultType::Code::WriteFailed;
            this->shardManager->reloadSettings(this->settings);
        }
        return result;
    }

    ResultType ZestDB::cmdGetConfig(Command& c) {
        (void)c;
        ResultType result = { ResultType::Code::InternalError };
        result.code = ResultType::Code::Success;
        result.response = this->getConfig();
        return result;
    }

    ResultType ZestDB::cmdRestore(Command& c) {
        const std::vector<std::string_view>& words = c.words;
        ResultType result = { ResultType::Code::InternalError };
        if (words.size() < 2) {
            result.code = ResultType::Code::MissingArguments;
        } else {
            result = this->restore(std::string(words[1]));
        }
        return result;
    }

    ResultType ZestDB::cmdSave(Command& c) {
        (void)c;
        ResultType result = { ResultType::Code::InternalError };
        if (this->createArchive()) {
            result.code = ResultType::Code::Success;
        } else {
            result.code = ResultType::Code::ArchiveFailed;
            return result;
        }
        return result;
    }

    ResultType ZestDB::cmdListSaves(Command& c) {
        (void)c;
        ResultType result = { ResultType::Code::InternalError };
        result = this->listSaves();
        return result;
    }

    ResultType ZestDB::cmdScript(Command& c) {
        const std::vector<std::string_view>& words = c.words;
        const std::string_view sv = c.line;
        ResultType result = { ResultType::Code::InternalError };
        const std::string sub = words.size() > 1 ? toLowerStr(words[1]) : "";
        std::string code;
        if (sub == "ls" && words.size() == 2) {
            result = this->listScripts();
        } else if (sub == "reload" && words.size() == 2) {
            result = this->reloadScripts();
        } else if ((sub != "load" && sub != "del" && sub != "reload") || words.size() < 3) {
            result.code = words.size() < 2 || sub == "load" || sub == "del" || sub == "reload" ? ResultType::Code::MissingArguments : ResultType::Code::UnknownCommand;
        } else if (sub == "del" && words.size() == 3) {
            result = this->dropScript(std::string(words[2]));
        } else if (sub == "reload" && words.size() == 3) {
            result = this->reloadScript(std::string(words[2]));
        } else if (words.size() < 4) {
            result.code = ResultType::Code::MissingValue;
        } else if (sub != "load" || !readLastValue(sv, words[3], code)) {
            result.code = ResultType::Code::InvalidValueFormat;
        } else {
            result = this->loadScript(std::string(words[2]), code);
        }
        return result;
    }

    ResultType ZestDB::cmdCall(Command& c) {
        const std::vector<std::string_view>& words = c.words;
        const std::string_view sv = c.line;
        ResultType result = { ResultType::Code::InternalError };
        if (words.size() < 2) {
            result.code = ResultType::Code::MissingArguments;
        } else {
            std::vector<std::string> args;
            size_t argPos = static_cast<size_t>(words[1].data() - sv.data()) + words[1].size();
            bool argsOk = true;
            while (argsOk && !onlySpacesFrom(sv, argPos)) {
                std::string arg;
                argsOk = readQuoted(sv, argPos, arg);
                args.push_back(std::move(arg));
            }
            if (!argsOk) {
                return { ResultType::Code::InvalidValueFormat };
            }
            const std::string name(words[1]);
            const auto start = std::chrono::steady_clock::now();
            result = this->call(name, args);
            const bool quick = std::chrono::steady_clock::now() - start < ScriptEngine::QUICK_RUN;
            std::shared_lock<std::shared_mutex> known(this->quickCallsMtx);
            if (result.code != ResultType::Code::FunctionNotFound && quick != this->quickCalls.contains(name)) {
                known.unlock();
                std::unique_lock<std::shared_mutex> lock(this->quickCallsMtx);
                if (quick) {
                    this->quickCalls.insert(name);
                } else {
                    this->quickCalls.erase(name);
                }
            }
        }
        return result;
    }

    std::string ZestDB::help() const {
        std::ostringstream oss;
        oss << "ZestDB Commands:" << "\n";
        oss << "---------------" << "\n";
        oss << "get <key>                              - Get value by key"
            << "\n";
        oss << "set <key> \"<value>\"                    - Set key-value pair"
            << "\n";
        oss << "del <key>                              - Delete key" << "\n";
        oss << "setex <key> <seconds> \"<value>\"        - Set a value that expires after <seconds>" << "\n";
        oss << "expire <key> <seconds>                 - Make an existing key expire after <seconds>" << "\n";
        oss << "setexat <key> <ms> \"<value>\", expireat <key> <ms> - Same with an absolute date, in ms since the Unix epoch" << "\n";
        oss << "ttl <key>                              - Seconds before expiry (-1: no TTL, -2: no key)" << "\n";
        oss << "getex <key> <seconds>                  - Get a value and make its key expire after <seconds>" << "\n";
        oss << "exists <key>                           - true if the key exists and has not expired, false otherwise" << "\n";
        oss << "count [<mode> <pattern>]               - Number of live keys, or of those matching the pattern" << "\n";
        oss << "keys [<mode> <pattern>] [between <a> <b>] [lim <n>] [after <key>] [rev] - Sorted live keys, or those matching the pattern; lim keeps the n smallest" << "\n";
        oss << "persist <key>                          - Remove the TTL of a key" << "\n";
        oss << "incr <key> [n]                         - Add n (default 1) to an integer value, 0 if absent" << "\n";
        oss << "decr <key> [n]                         - Subtract n (default 1) from an integer value" << "\n";
        oss << "cas <key> \"<expected>\" \"<new>\"         - Replace the value only if it equals <expected>" << "\n";
        oss << "setnx <key> \"<value>\" [ex <seconds>]   - Set the value only if the key does not exist, with an optional TTL" << "\n";
        oss << "jget <key> <pointer>                   - Part of a JSON value, by JSON Pointer (/address/city, /tags/0)" << "\n";
        oss << "jset <key> <pointer> \"<json>\"          - Replace or add a part of a JSON value (/tags/- appends)" << "\n";
        oss << "jincr <key> <pointer> [n]              - Add n (default 1) to an integer of a JSON value, 0 if absent" << "\n";
        oss << "jdel <key> <pointer>                   - Delete a part of a JSON value" << "\n";
        oss << "check <key> \"<expected>\"               - Succeed only if the value equals <expected>" << "\n";
        oss << "check <key> absent                     - Succeed only if the key does not exist" << "\n";
        oss << "multi, then one command per line       - Apply several writes together, or none if a check fails" << "\n";
        oss << "delif <key> \"<expected>\"               - Delete the key only if its value equals <expected>" << "\n";
        oss << "getdel <key>                           - Delete a key and return the value it had" << "\n";
        oss << "getset <key> \"<value>\"                 - Set the value and return the previous one, empty if there was none" << "\n";
        oss << "getby <mode> <pattern> [between <a> <b>] [lim <n>] [after <key>] [rev] - Get keys matching pattern" << "\n";
        oss << "take <mode> <pattern> [lim <n>]        - Delete the first matching keys (1 by default) and return them with their values" << "\n";
        oss << "jfind <prefix> <pointer> \"<json>\" [lim <n>] [after <key>] - Get the keys whose JSON holds a value, with an index of JsonIndexes" << "\n";
        oss << "setby <mode> <pattern> \"<val>\" [lim <n>] - Set value for keys "
               "matching pattern"
            << "\n";
        oss << "Values are written between double quotes; use \\\" for a quote and \\\\ for a backslash inside them" << "\n";
        oss << "delby <mode> <pattern> [lim <n>]       - Delete keys matching "
               "pattern"
            << "\n";
        oss << "observe <mode> <pattern> [on <set|del|expire>...] [from <historyId> <seq>] - Push every change of the matching keys to the client (TCP connections only)" << "\n";
        oss << "flush                                  - Flush all data in "
               "memory "
               "to the disk"
            << "\n";
        oss << "reload                                 - Reload configuration "
               "from "
               "config.yaml"
            << "\n";
        oss << "gcfg                                   - Active configuration as JSON" << "\n";
        oss << "scfg <param> <value>                   - Set config parameter"
            << "\n";
        oss << "save                                   - Create a zip archive of the database" << "\n";
        oss << "restore <archive.zip>                  - Replace the database with an archive of ArchiveStoragePath" << "\n";
        oss << "lsaves                                 - List the archives of ArchiveStoragePath, oldest first" << "\n";
        oss << "info (or stats)                        - Number of keys, size on disk, cache hit ratio, last archive" << "\n";
        oss << "user add <name> \"<password>\" [role [prefix]] - Create a user (role: read, write (default), admin or replica), limited to a key prefix" << "\n";
        oss << "user prefix <name> [<prefix>]          - Limit a user to the keys that start with a prefix, or lift the limit" << "\n";
        oss << "user passwd <name> \"<password>\"        - Change a password and close the user's connections" << "\n";
        oss << "user role <name> <role>                - Change the role of a user" << "\n";
        oss << "user del <name>                        - Delete a user and close its connections" << "\n";
        oss << "user ls                                - List the users and their roles" << "\n";
        oss << "slowlog [clear]                        - List (or forget) the latest slow commands" << "\n";
        oss << "clients                                - List the open connections (id, user, address, age, kind)" << "\n";
        oss << "clients kill <id>                      - Close a connection" << "\n";
        oss << "script load <name> \"<lua code>\"        - Save a Lua script and register its functions and triggers" << "\n";
        oss << "script del <name>                      - Remove a script with its functions and triggers" << "\n";
        oss << "script reload <name>                   - Reload DbPath/scripts/<name>.lua after editing it on disk" << "\n";
        oss << "script reload                          - Reload every script of DbPath/scripts (removed files are unloaded)" << "\n";
        oss << "script ls                              - List the scripts, functions and triggers" << "\n";
        oss << "call <function> [\"<arg>\" ...]          - Run a function registered by a script" << "\n";
        oss << "help                                   - Show this help"
            << "\n";
        oss << "\n";
        oss << "Config Parameters:" << "\n";
        oss << "  SegSize(int), MaxKeySize(int), MaxValueSize(int), "
               "CacheSize(int), CacheMemory(int), IndexMemory(int), CompactingInterval(int), FlushInterval(int), "
               "isDebug(bool), jsonOnly(bool), readOnly(bool), "
               "NetworkValidationStr(string), ArchiveCreationDelay(int), "
               "AutoArchiveSaving(bool)"
            << "\n";
        oss << "\n";
        oss << "Modes:" << "\n";
        oss << "  re  - regex" << "\n";
        oss << "  eq  - exact key" << "\n";
        oss << "  sw  - starts with" << "\n";
        oss << "  ct  - contains" << "\n";
        oss << "  ew  - ends with" << "\n";
        oss << "  lim - limit (optional)" << "\n";
        oss << "  after - only the keys after this one, for the next page: the last key received (optional)" << "\n";
        oss << "  between - only the keys from <a> to <b>, both included, in byte order (optional)" << "\n";
        oss << "  rev - the last keys first (optional)" << "\n";
        oss << "\n";
        oss << "Examples:" << "\n";
        oss << "  gb re .* lim 10                      - Get keys matching "
               "regex "
               "'.*' with limit 10"
            << "\n";
        oss << "  gb sw ca lim 20                      - Get keys starting "
               "with "
               "'ca' with limit 20"
            << "\n";
        oss << "  gb ct ac lim 1                       - Get keys containing "
               "'ac' "
               "with limit 1"
            << "\n";
        oss << "  gb ew ca                             - Get keys ending with "
               "'ca' "
               "(no limit)"
            << "\n";
        oss << "\n";
        oss << "Shortcuts: g=get, s=set, d=del, gb=getby, sb=setby, db=delby, "
               "f=flush, r=reload, h=help"
            << "\n";
        return oss.str();
    }

} // namespace Zest
