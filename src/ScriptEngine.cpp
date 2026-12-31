#include "ScriptEngine.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <format>
#include <fstream>
#include <sol/sol.hpp>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <utility>

#include "Logger.hpp"
#include "ZestDB.hpp"
#include "lib/json.hpp"

namespace Zest {

    namespace fs = std::filesystem;

    namespace {

        constexpr uint64_t MAX_INSTRUCTIONS = 20'000'000; // per command, nested scripts included
        constexpr int HOOK_STEP = 1000;                   // the instruction hook runs every HOOK_STEP instructions
        constexpr size_t MAX_MEMORY = size_t{ 64 } << 20; // per Lua state, so per server thread
        constexpr int MAX_DEPTH = 16;                     // scripts and triggers nested in one another
        constexpr size_t MAX_JSON_DEPTH = 200;            // arrays and objects nested in one another
        constexpr const char* JSON_ARRAY = "zest.array";  // metatable of the decoded arrays: an empty one stays an array
        // Starts every limit message. It is also how a limit is recognised after crossing Lua frames: a nested call
        // fails, its message becomes a Lua error, and the outer call finds the mark in it.
        constexpr const char* LIMIT_MARK = "script limit reached";

        std::atomic<uint64_t> nextEngineId{ 1 };

        // The client of the command running on this thread (see ScriptEngine::CallerScope)
        thread_local std::optional<ScriptEngine::Caller> currentCaller;

        /// Lifts the caller's key prefix while triggers run (see ScriptEngine::callerPrefix).
        class TriggerScope {
        public:
            TriggerScope() {
                if (currentCaller) {
                    this->saved = std::exchange(currentCaller->keyPrefix, {});
                }
            }

            ~TriggerScope() {
                if (currentCaller) {
                    currentCaller->keyPrefix = std::move(this->saved);
                }
            }

            TriggerScope(const TriggerScope&) = delete;
            TriggerScope& operator=(const TriggerScope&) = delete;

        private:
            std::string saved;
        };

        /// Name of a role as scripts see it in `zest.caller().role`.
        const char* roleName(Role role) {
            switch (role) {
            case Role::Read:
                return "read";
            case Role::Write:
                return "write";
            case Role::Admin:
                return "admin";
            case Role::Replica:
                return "replica";
            }
            return "unknown";
        }

        /// Usage of one Lua state, checked against the limits.
        struct Limits {
            uint64_t instructions = 0; // since the start of the current command
            size_t memory = 0;         // bytes allocated by the state
            std::chrono::steady_clock::time_point deadline;

            /// The message of the error to raise once the command used maxTime, null before.
            const char* late() const {
                return std::chrono::steady_clock::now() > this->deadline ? "too much time" : nullptr;
            }
        };

        /// Lua allocator (lua_Alloc) that refuses to grow the state past MAX_MEMORY: Lua then raises a memory error,
        /// which stops the script instead of the server. `ud` is the state's Limits.
        /// When `ptr` is null, `osize` is not a size but the type of object being created, hence `old = 0`.
        void* limitedAlloc(void* ud, void* ptr, size_t osize, size_t nsize) {
            auto* limits = static_cast<Limits*>(ud);
            const size_t old = ptr != nullptr ? osize : 0;
            if (nsize == 0) {
                std::free(ptr);
                limits->memory -= old;
                return nullptr;
            }
            if (nsize > old && limits->memory - old + nsize > MAX_MEMORY) {
                return nullptr;
            }
            void* block = std::realloc(ptr, nsize);
            if (block != nullptr) {
                limits->memory = limits->memory - old + nsize;
            }
            return block;
        }

        void countHook(lua_State* L, lua_Debug*);

        /// Raises a Lua error once the command used MAX_INSTRUCTIONS. From then on each instruction raises it again: a script
        /// that calls pcall in a loop would otherwise catch it and go on.
        void countSteps(lua_State* L, uint64_t steps) {
            Limits* limits = *static_cast<Limits**>(lua_getextraspace(L));
            limits->instructions += steps;
            if (limits->instructions > MAX_INSTRUCTIONS) {
                lua_sethook(L, &countHook, LUA_MASKCOUNT, 1);
                luaL_error(L, "%s: too many instructions", LIMIT_MARK);
            }
        }

        /// Count hook called every HOOK_STEP instructions: raises a Lua error once the command used MAX_INSTRUCTIONS or maxTime,
        /// which ends an infinite loop. The state's Limits pointer is stored in the state's extra space.
        void countHook(lua_State* L, lua_Debug*) {
            countSteps(L, static_cast<uint64_t>(lua_gethookcount(L)));
            if (const char* late = (*static_cast<Limits**>(lua_getextraspace(L)))->late()) {
                lua_sethook(L, &countHook, LUA_MASKCOUNT, 1);
                luaL_error(L, "%s: %s", LIMIT_MARK, late);
            }
        }

        /// Turns the failed result of a ZestDB call made by a script into a Lua error (sol2 converts the exception).
        /// A limit keeps its message, so the outer call still reports ScriptLimitExceeded.
        void fail(const ResultType& result) {
            if (result.code == ResultType::Code::ScriptLimitExceeded) {
                throw std::runtime_error(result.response.empty() ? std::string(LIMIT_MARK) : result.response);
            }
            throw std::runtime_error(std::format("the command failed with code {}{}", static_cast<int>(result.code), result.response.empty() ? "" : ": " + result.response));
        }

        /// The ResultType of a failed Lua call: ScriptLimitExceeded for a limit, `fallback` otherwise, with the Lua error
        /// message as the response (without the stack trace sol2 appends, which only goes to the debug log).
        ResultType failure(sol::protected_function_result& result, ResultType::Code fallback, std::string_view what) {
            const bool outOfMemory = result.status() == sol::call_status::memory;
            // Free what the failed script left behind, or the next command of this thread would start out of memory
            if (outOfMemory) {
                lua_gc(result.lua_state(), LUA_GCCOLLECT);
            }
            const sol::error err = result.get<sol::error>();
            const std::string full = outOfMemory ? std::format("{}: not enough memory", LIMIT_MARK) : err.what();
            ZestLog(LogLevel::Debug, std::format("Script {}: {}", what, full));
            const std::string message = full.substr(0, full.find("\nstack traceback:"));
            return { outOfMemory || message.find(LIMIT_MARK) != std::string::npos ? ResultType::Code::ScriptLimitExceeded : fallback, message };
        }

        /// Builds the Lua value of a JSON text on the stack while nlohmann parses it: only Lua, which has a memory limit, holds it.
        struct JsonReader {
            lua_State* L;
            std::vector<lua_Integer> open = {}; // the open arrays, with their size so far, and objects, with -1
            std::string error = "";

            /// Puts the value on top of the stack in the open array or object.
            bool add() {
                if (!this->open.empty() && this->open.back() < 0) {
                    lua_rawset(this->L, -3);
                } else if (!this->open.empty()) {
                    lua_rawseti(this->L, -2, ++this->open.back());
                }
                return true;
            }

            bool null() {
                lua_pushlightuserdata(this->L, nullptr);
                return this->add();
            }

            bool boolean(bool value) {
                lua_pushboolean(this->L, value);
                return this->add();
            }

            bool number_integer(int64_t value) {
                lua_pushinteger(this->L, value);
                return this->add();
            }

            bool number_unsigned(uint64_t value) {
                return value <= INT64_MAX ? this->number_integer(static_cast<int64_t>(value)) : this->number_float(static_cast<double>(value), "");
            }

            bool number_float(double value, const std::string&) {
                lua_pushnumber(this->L, value);
                return this->add();
            }

            bool string(const std::string& value) {
                lua_pushlstring(this->L, value.data(), value.size());
                return this->add();
            }

            bool binary(const nlohmann::json::binary_t&) {
                return false; // JSON text has none
            }

            bool start_object(size_t) {
                return this->start(-1);
            }

            bool start_array(size_t) {
                return this->start(0) && luaL_newmetatable(this->L, JSON_ARRAY) >= 0 && lua_setmetatable(this->L, -2) != 0;
            }

            bool key(const std::string& name) {
                lua_pushlstring(this->L, name.data(), name.size());
                return true;
            }

            bool end_object() {
                this->open.pop_back();
                return this->add();
            }

            bool end_array() {
                return this->end_object();
            }

            bool parse_error(size_t, const std::string&, const nlohmann::json::exception& e) {
                this->error = e.what();
                return false;
            }

        private:
            bool start(lua_Integer size) {
                if (this->open.size() == MAX_JSON_DEPTH) {
                    this->error = std::format("nested more than {} levels", MAX_JSON_DEPTH);
                    return false;
                }
                luaL_checkstack(this->L, 5, "JSON");
                lua_newtable(this->L);
                this->open.push_back(size);
                return true;
            }
        };

        /// The JSON of the Lua value on top of the stack, which stays there. `room` is the memory it may still take: a table
        /// that holds the same one several times can be far larger in JSON than in Lua.
        nlohmann::json toJson(lua_State* L, size_t& room, size_t depth = 0) {
            const int type = lua_type(L, -1);
            const size_t size = 64 + (type == LUA_TSTRING ? lua_rawlen(L, -1) : 0);
            if (size > room) {
                throw std::runtime_error(std::format("{}: not enough memory", LIMIT_MARK));
            }
            room -= size;
            switch (type) {
            case LUA_TNIL:
            case LUA_TLIGHTUSERDATA: // zest.null, the only one that scripts see
                return nullptr;
            case LUA_TBOOLEAN:
                return lua_toboolean(L, -1) != 0;
            case LUA_TSTRING:
                return std::string(lua_tostring(L, -1), lua_rawlen(L, -1));
            case LUA_TNUMBER:
                if (lua_isinteger(L, -1)) {
                    return static_cast<int64_t>(lua_tointeger(L, -1));
                }
                if (!std::isfinite(lua_tonumber(L, -1))) {
                    throw std::runtime_error("zest.json_encode: JSON has no infinite number nor NaN");
                }
                return lua_tonumber(L, -1);
            case LUA_TTABLE:
                break;
            default:
                throw std::runtime_error(std::format("zest.json_encode: JSON has no {}", lua_typename(L, type)));
            }
            if (depth == MAX_JSON_DEPTH) {
                throw std::runtime_error(std::format("zest.json_encode: nested more than {} levels", MAX_JSON_DEPTH));
            }
            luaL_checkstack(L, 5, "JSON");

            const auto count = static_cast<lua_Integer>(lua_rawlen(L, -1));
            const bool isArray = count > 0 || luaL_getmetafield(L, -1, "__name") != LUA_TNIL;
            if (isArray && count == 0) {
                lua_pop(L, 1);
            }
            nlohmann::json out = isArray ? nlohmann::json::array() : nlohmann::json::object();
            lua_Integer fields = 0;
            for (lua_pushnil(L); lua_next(L, -2) != 0; lua_pop(L, 1)) {
                fields++;
                if (!isArray && lua_type(L, -2) == LUA_TSTRING) {
                    std::string name(lua_tostring(L, -2), lua_rawlen(L, -2));
                    room -= std::min(room, name.size());
                    out.emplace(std::move(name), toJson(L, room, depth + 1));
                } else if (!isArray || fields > count) {
                    throw std::runtime_error("zest.json_encode: a table must be a list, without nil, or have strings as keys");
                }
            }
            for (lua_Integer i = 1; isArray && i <= count; i++, lua_pop(L, 1)) {
                if (lua_rawgeti(L, -1, i) == LUA_TNIL) {
                    throw std::runtime_error("zest.json_encode: a table must be a list, without nil, or have strings as keys");
                }
                out.push_back(toJson(L, room, depth + 1));
            }
            return out;
        }

        /// True if a name of `added` is already in `taken`.
        bool conflicts(const std::vector<std::string>& taken, const std::vector<std::string>& added) {
            return std::any_of(added.begin(), added.end(), [&taken](const std::string& name) { return std::find(taken.begin(), taken.end(), name) != taken.end(); });
        }

    } // namespace

    /// A Lua state, its limits, and the functions and triggers its scripts registered.
    struct ScriptEngine::LuaContext {
        /// Load: the scripts' top-level code runs, only `zest.register_*` is allowed. Run: functions and triggers run,
        /// with the data API.
        enum class Mode {
            Load,
            Run
        };

        /// One level of script nesting for the lifetime of the scope; `ok` is false past MAX_DEPTH.
        struct Scope {
            LuaContext& ctx;
            bool ok;

            explicit Scope(LuaContext& c)
                : ctx(c),
                  ok(c.enter()) {
            }

            ~Scope() {
                this->ctx.depth--;
            }
        };

        Limits limits; // declared before `lua`, which allocates through it
        sol::state lua{ sol::default_at_panic, &limitedAlloc, &limits };
        Mode mode = Mode::Load;
        std::string script;           // the script whose top-level code is running, recorded with what it registers
        Registry* registry = nullptr; // set while validating: register_* also record the definitions there
        std::unordered_map<std::string, sol::protected_function> functions;
        std::unordered_map<std::string, sol::protected_function> triggers;
        sol::protected_function tostring; // the original tostring, which a script cannot replace for call()
        int depth = 0;

        void restartLimits() {
            this->limits.instructions = 0;
            this->limits.deadline = std::chrono::steady_clock::now() + maxTime;
            lua_sethook(this->lua.lua_state(), &countHook, LUA_MASKCOUNT, HOOK_STEP);
        }

        /// Opens one nesting level; the instructions and the time restart with each top-level command. False past MAX_DEPTH.
        bool enter() {
            if (this->depth == 0) {
                this->restartLimits();
            }
            return ++this->depth <= MAX_DEPTH;
        }

        /// Runs a script's top-level code (text only, never bytecode), named `<name>.lua` in error messages.
        sol::protected_function_result run(const std::string& name, const std::string& code) {
            this->script = name;
            this->restartLimits();
            return this->lua.safe_script(code, sol::script_pass_on_error, "@" + name + ".lua", sol::load_mode::text);
        }
    };

    /// One thread's Lua state and the registry generation it was built from.
    struct ScriptEngine::ThreadState {
        uint64_t generation = 0;
        std::unique_ptr<LuaContext> ctx;
    };

    ScriptEngine::CallerScope::CallerScope(const std::string& user, Role role, const std::string& keyPrefix)
        : previous(currentCaller) {
        currentCaller = Caller{ user, role, keyPrefix };
    }

    const std::string& ScriptEngine::callerPrefix() {
        static const std::string none;
        return currentCaller ? currentCaller->keyPrefix : none;
    }

    ScriptEngine::CallerScope::~CallerScope() {
        currentCaller = this->previous;
    }

    ScriptEngine::ScriptEngine(ZestDB& database, std::filesystem::path dir)
        : db(database),
          id(nextEngineId.fetch_add(1)),
          scriptsDir(std::move(dir)) {
        std::error_code ec;
        fs::create_directories(this->scriptsDir, ec);
        if (ec) {
            ZestLog(LogLevel::Warning, std::format("Scripts: cannot create {}: {}", this->scriptsDir.string(), ec.message()));
        }
    }

    ScriptEngine::~ScriptEngine() = default;

    /// Names of the functions, except those of the script `except`.
    static std::vector<std::string> names(const std::vector<ScriptFunction>& functions, const std::string& except = "") {
        std::vector<std::string> out;
        for (const auto& f : functions) {
            if (f.script != except) {
                out.push_back(f.name);
            }
        }
        return out;
    }

    /// Names of the triggers, except those of the script `except`.
    static std::vector<std::string> names(const std::vector<Trigger>& triggers, const std::string& except = "") {
        std::vector<std::string> out;
        for (const auto& t : triggers) {
            if (t.script != except) {
                out.push_back(t.name);
            }
        }
        return out;
    }

    ResultType ScriptEngine::loadAll() {
        std::vector<fs::path> files;
        std::error_code ec;
        for (auto it = fs::directory_iterator(this->scriptsDir, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
            if (it->is_regular_file(ec) && it->path().extension() == ".lua") {
                files.push_back(it->path());
            }
        }
        std::sort(files.begin(), files.end());

        Registry fresh;
        std::vector<std::string> failed;
        for (const fs::path& file : files) {
            const std::string name = file.stem().string();
            std::ifstream in(file, std::ios::binary);
            std::stringstream code;
            code << in.rdbuf();

            Registry one;
            if (!isValidName(name) || this->validate(name, code.str(), one).code != ResultType::Code::Success) {
                ZestLog(LogLevel::Error, std::format("Scripts: {} is invalid and was not loaded", file.string()));
                failed.push_back(name);
                continue;
            }
            if (conflicts(names(fresh.functions), names(one.functions)) || conflicts(names(fresh.triggers), names(one.triggers))) {
                ZestLog(LogLevel::Error, std::format("Scripts: {} registers a name another script already uses, it was not loaded", file.string()));
                failed.push_back(name);
                continue;
            }
            fresh.scripts.merge(one.scripts);
            std::move(one.functions.begin(), one.functions.end(), std::back_inserter(fresh.functions));
            std::move(one.triggers.begin(), one.triggers.end(), std::back_inserter(fresh.triggers));
        }

        std::vector<std::string> loaded;
        loaded.reserve(fresh.scripts.size());
        for (const auto& [name, code] : fresh.scripts) {
            loaded.push_back(name);
        }

        std::unique_lock<std::shared_mutex> lock(this->registryMtx);
        this->registry = std::move(fresh);
        this->registryChanged();
        ZestLog(LogLevel::Info, std::format("Scripts: {} loaded, {} failed", loaded.size(), failed.size()));

        nlohmann::json j = { { "loaded", loaded }, { "failed", failed } };
        return { ResultType::Code::Success, j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), static_cast<long long>(loaded.size()) };
    }

    ResultType ScriptEngine::load(const std::string& name, const std::string& code) {
        if (!isValidName(name)) {
            return { ResultType::Code::ScriptError, "invalid script name: use 1 to 64 letters, digits, _ or -" };
        }
        return this->install(name, code, true);
    }

    ResultType ScriptEngine::reloadFile(const std::string& name) {
        if (!isValidName(name)) {
            return { ResultType::Code::ScriptError, "invalid script name: use 1 to 64 letters, digits, _ or -" };
        }
        std::ifstream in(this->scriptsDir / (name + ".lua"), std::ios::binary);
        if (!in) {
            return { ResultType::Code::ScriptNotFound };
        }
        std::stringstream code;
        code << in.rdbuf();
        return this->install(name, code.str(), false);
    }

    ResultType ScriptEngine::install(const std::string& name, const std::string& code, bool writeFile) {
        Registry added;
        ResultType validated = this->validate(name, code, added);
        if (validated.code != ResultType::Code::Success) {
            return validated;
        }

        // The checks, the file write and the swap happen under one lock, so two concurrent loads cannot both take a name
        std::unique_lock<std::shared_mutex> lock(this->registryMtx);
        if (conflicts(names(this->registry.functions, name), names(added.functions)) || conflicts(names(this->registry.triggers, name), names(added.triggers))) {
            return { ResultType::Code::ScriptError, std::format("{} registers a function or trigger name another script already uses", name) };
        }

        if (writeFile) {
            std::error_code ec;
            fs::create_directories(this->scriptsDir, ec);
            const fs::path target = this->scriptsDir / (name + ".lua");
            const fs::path tmp = this->scriptsDir / (name + ".lua.tmp");
            {
                std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
                if (!(out << code) || !out.flush()) {
                    fs::remove(tmp, ec);
                    return { ResultType::Code::WriteFailed };
                }
            }
            fs::rename(tmp, target, ec);
            if (ec) {
                fs::remove(tmp, ec);
                return { ResultType::Code::WriteFailed };
            }
        }

        std::erase_if(this->registry.functions, [&name](const ScriptFunction& f) { return f.script == name; });
        std::erase_if(this->registry.triggers, [&name](const Trigger& t) { return t.script == name; });
        std::move(added.functions.begin(), added.functions.end(), std::back_inserter(this->registry.functions));
        std::move(added.triggers.begin(), added.triggers.end(), std::back_inserter(this->registry.triggers));
        this->registry.scripts[name] = code;
        this->registryChanged();
        return { ResultType::Code::Success };
    }

    ResultType ScriptEngine::drop(const std::string& name) {
        std::unique_lock<std::shared_mutex> lock(this->registryMtx);
        if (!this->registry.scripts.contains(name)) {
            return { ResultType::Code::ScriptNotFound };
        }

        std::error_code ec;
        fs::remove(this->scriptsDir / (name + ".lua"), ec);
        if (ec) {
            return { ResultType::Code::WriteFailed };
        }

        this->registry.scripts.erase(name);
        std::erase_if(this->registry.functions, [&name](const ScriptFunction& f) { return f.script == name; });
        std::erase_if(this->registry.triggers, [&name](const Trigger& t) { return t.script == name; });
        this->registryChanged();
        return { ResultType::Code::Success };
    }

    ResultType ScriptEngine::list() const {
        std::shared_lock<std::shared_mutex> lock(this->registryMtx);
        std::vector<std::string> scripts;
        scripts.reserve(this->registry.scripts.size());
        for (const auto& [name, code] : this->registry.scripts) {
            scripts.push_back(name);
        }
        std::vector<std::string> functions = names(this->registry.functions);
        std::vector<std::string> triggers = names(this->registry.triggers);
        std::sort(functions.begin(), functions.end());
        std::sort(triggers.begin(), triggers.end());

        nlohmann::json j = { { "scripts", scripts }, { "functions", functions }, { "triggers", triggers } };
        return { ResultType::Code::Success, j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace), static_cast<long long>(scripts.size()) };
    }

    void ScriptEngine::reload() {
        this->generation++;
    }

    void ScriptEngine::registryChanged() {
        this->anyTrigger = !this->registry.triggers.empty();
        this->anyExpiryTrigger = std::ranges::any_of(this->registry.triggers, [](const Trigger& t) { return t.event == TriggerEvent::Expire; });
        this->generation++;
    }

    bool ScriptEngine::hasTriggers() const {
        return this->anyTrigger.load(std::memory_order_relaxed);
    }

    bool ScriptEngine::hasExpiryTriggers() const {
        return this->anyExpiryTrigger.load(std::memory_order_relaxed);
    }

    std::vector<std::string> ScriptEngine::due(int64_t last, int64_t now) const {
        std::shared_lock<std::shared_mutex> lock(this->registryMtx);
        std::vector<std::string> due;
        for (const ScriptFunction& f : this->registry.functions) {
            if (f.every > 0 && now / f.every > last / f.every) {
                due.push_back(f.name);
            }
        }
        return due;
    }

    bool ScriptEngine::maySlowDown(TriggerEvent event, std::string_view key) const {
        std::shared_lock<std::shared_mutex> lock(this->registryMtx);
        return std::ranges::any_of(this->registry.triggers, [&](const Trigger& t) { return !t.quick && t.event == event && t.rule.matches(key); });
    }

    /// Calls `fn` with `args`, which are copied into Lua inside the protected call: too many or too large, they fail the call.
    /// sol2 would copy them before it, where a Lua error ends the server.
    static sol::protected_function_result callWith(const sol::protected_function& fn, const std::vector<std::string_view>& args) {
        lua_State* L = fn.lua_state();
        const int handler = lua_gettop(L) + 1;
        lua_pushcfunction(L, &sol::default_traceback_error_handler);
        lua_pushcfunction(L, [](lua_State* state) {
            const auto& values = *static_cast<const std::vector<std::string_view>*>(lua_touserdata(state, 2));
            lua_settop(state, 1);
            const int count = static_cast<int>(std::min<size_t>(values.size(), INT_MAX));
            luaL_checkstack(state, count, "too many arguments");
            for (const std::string_view value : values) {
                lua_pushlstring(state, value.data(), value.size());
            }
            lua_call(state, count, LUA_MULTRET);
            return lua_gettop(state);
        });
        fn.push(L);
        lua_pushlightuserdata(L, const_cast<std::vector<std::string_view>*>(&args));
        const int status = lua_pcall(L, 2, LUA_MULTRET, handler);
        lua_remove(L, handler);
        const int returned = lua_gettop(L) - handler + 1;
        return { L, handler, returned, returned, static_cast<sol::call_status>(status) };
    }

    ResultType ScriptEngine::before(TriggerEvent event, const std::string& key, std::string& value) {
        if (!this->hasTriggers()) {
            return { ResultType::Code::Success };
        }
        LuaContext& ctx = *this->stateForThisThread().ctx;
        const auto matching = this->matchingTriggers(TriggerPhase::Before, event, key);
        if (matching.empty()) {
            return { ResultType::Code::Success };
        }

        const TriggerScope rights;
        LuaContext::Scope scope(ctx);
        if (!scope.ok) {
            return { ResultType::Code::ScriptLimitExceeded, std::format("{}: scripts nested more than {} levels", LIMIT_MARK, MAX_DEPTH) };
        }
        for (const auto& [name, quick] : matching) {
            auto it = ctx.triggers.find(name);
            if (it == ctx.triggers.end()) {
                return { ResultType::Code::ScriptError, std::format("trigger {} is not loaded", name) };
            }
            const auto start = std::chrono::steady_clock::now();
            if (event == TriggerEvent::Del) {
                sol::protected_function_result result = callWith(it->second, { key });
                this->recordRun(name, quick, start);
                if (!result.valid()) {
                    return failure(result, ResultType::Code::TriggerRejected, name);
                }
                continue;
            }
            sol::protected_function_result result = callWith(it->second, { key, value });
            this->recordRun(name, quick, start);
            if (!result.valid()) {
                return failure(result, ResultType::Code::TriggerRejected, name);
            }
            if (result.get_type() != sol::type::string) {
                return { ResultType::Code::ScriptError, std::format("trigger {} must return the value to write", name) };
            }
            value = result.get<std::string>();
        }
        return { ResultType::Code::Success };
    }

    ResultType ScriptEngine::after(TriggerEvent event, const std::string& key, const std::string& value) {
        if (!this->hasTriggers()) {
            return { ResultType::Code::Success };
        }
        LuaContext& ctx = *this->stateForThisThread().ctx;
        const auto matching = this->matchingTriggers(TriggerPhase::After, event, key);
        if (matching.empty()) {
            return { ResultType::Code::Success };
        }

        const TriggerScope rights;
        LuaContext::Scope scope(ctx);
        if (!scope.ok) {
            return { ResultType::Code::ScriptLimitExceeded, std::format("{}: scripts nested more than {} levels", LIMIT_MARK, MAX_DEPTH) };
        }
        for (const auto& [name, quick] : matching) {
            auto it = ctx.triggers.find(name);
            if (it == ctx.triggers.end()) {
                return { ResultType::Code::ScriptError, std::format("trigger {} is not loaded", name) };
            }
            const auto start = std::chrono::steady_clock::now();
            sol::protected_function_result result = event == TriggerEvent::Set ? callWith(it->second, { key, value }) : callWith(it->second, { key });
            this->recordRun(name, quick, start);
            if (!result.valid()) {
                return failure(result, ResultType::Code::ScriptError, name);
            }
        }
        return { ResultType::Code::Success };
    }

    ResultType ScriptEngine::call(const std::string& name, const std::vector<std::string>& args) {
        LuaContext& ctx = *this->stateForThisThread().ctx;
        auto it = ctx.functions.find(name);
        if (it == ctx.functions.end()) {
            return { ResultType::Code::FunctionNotFound };
        }

        LuaContext::Scope scope(ctx);
        if (!scope.ok) {
            return { ResultType::Code::ScriptLimitExceeded, std::format("{}: scripts nested more than {} levels", LIMIT_MARK, MAX_DEPTH) };
        }
        sol::protected_function_result result = callWith(it->second, { args.begin(), args.end() });
        if (!result.valid()) {
            return failure(result, ResultType::Code::ScriptError, name);
        }

        std::string response;
        if (result.return_count() > 0 && result.get_type() != sol::type::lua_nil && result.get_type() != sol::type::none) {
            sol::object first = result.get<sol::object>();
            sol::protected_function_result text = ctx.tostring(first);
            if (text.valid() && text.get_type() == sol::type::string) {
                response = text.get<std::string>();
            }
        }
        return { ResultType::Code::Success, response };
    }

    ScriptEngine::ThreadState& ScriptEngine::stateForThisThread() {
        // shortcut: the states of a destroyed engine stay in each thread that used it until the thread exits; fine with
        // one engine per server
        thread_local std::unordered_map<uint64_t, ThreadState> states;
        ThreadState& state = states[this->id];

        // Never rebuild under a running script: its state is on the stack. A nested call keeps the old version.
        if (state.ctx && (state.ctx->depth > 0 || state.generation == this->generation.load())) {
            return state;
        }

        std::map<std::string, std::string> sources;
        uint64_t gen = 0;
        {
            std::shared_lock<std::shared_mutex> lock(this->registryMtx);
            sources = this->registry.scripts;
            gen = this->generation.load();
        }

        auto ctx = std::make_unique<LuaContext>();
        this->setupState(*ctx);
        for (const auto& [name, code] : sources) {
            sol::protected_function_result result = ctx->run(name, code);
            if (!result.valid()) {
                static_cast<void>(failure(result, ResultType::Code::ScriptError, name));
            }
        }
        ctx->mode = LuaContext::Mode::Run;
        state.ctx = std::move(ctx);
        state.generation = gen;
        return state;
    }

    ResultType ScriptEngine::validate(const std::string& name, const std::string& code, Registry& out) const {
        LuaContext ctx;
        ctx.registry = &out;
        this->setupState(ctx);

        sol::protected_function_result result = ctx.run(name, code);
        if (!result.valid()) {
            return failure(result, ResultType::Code::ScriptError, name);
        }
        out.scripts[name] = code;
        return { ResultType::Code::Success };
    }

    void ScriptEngine::setupState(LuaContext& ctx) const {
        sol::state& lua = ctx.lua;
        lua_State* L = lua.lua_state();
        // The hook is a plain function: it finds this state's limits through the extra space Lua reserves per state
        *static_cast<Limits**>(lua_getextraspace(L)) = &ctx.limits;

        // Sandbox: no io, os, package, debug or coroutine library, no file loading, and `load` limited to text chunks,
        // since precompiled bytecode can crash the VM
        lua.open_libraries(sol::lib::base, sol::lib::string, sol::lib::table, sol::lib::math, sol::lib::utf8);
        for (const char* removed : { "dofile", "loadfile", "collectgarbage" }) {
            lua[removed] = sol::lua_nil;
        }
        lua["string"]["dump"] = sol::lua_nil;
        static_cast<void>(lua.safe_script(R"lua(
            local rawload = load
            load = function(chunk, chunkname, _, env)
                if env == nil then return rawload(chunk, chunkname, "t") end
                return rawload(chunk, chunkname, "t", env)
            end
        )lua",
                                          sol::script_pass_on_error));
        ctx.tostring = lua["tostring"];

        // print() goes to the server log instead of stdout; each argument goes through tostring, like Lua's own print
        lua.set_function("print", [](sol::variadic_args args, sol::this_state ts) {
            std::string line;
            bool first = true;
            for (const auto& arg : args) {
                size_t len = 0;
                const char* text = luaL_tolstring(ts, arg.stack_index(), &len);
                if (!first) {
                    line += '\t';
                }
                first = false;
                line.append(text, len);
                lua_pop(ts, 1);
            }
            ZestLog(LogLevel::Info, "Lua: " + line);
        });

        // The top-level code of a script runs once per thread and on every reload: it may register, never touch data.
        // Once loaded, a script may no longer register, since that would only reach this thread's state.
        auto requireLoad = [&ctx](const char* what) {
            if (ctx.mode != LuaContext::Mode::Load) {
                throw std::runtime_error(std::format("zest.{} can only be called while the script loads", what));
            }
        };
        // The count hook checks the time too, but a few slow calls take long before it runs again
        auto requireTime = [&ctx] {
            if (const char* late = ctx.limits.late()) {
                throw std::runtime_error(std::format("{}: {}", LIMIT_MARK, late));
            }
        };
        auto requireRun = [&ctx, requireTime](const char* what) {
            if (ctx.mode != LuaContext::Mode::Run) {
                throw std::runtime_error(std::format("zest.{} cannot be called while the script loads", what));
            }
            requireTime();
        };
        // An optional TTL in seconds as an absolute date, 0 without one
        auto expiryOf = [](const char* what, const sol::optional<int64_t>& ttl) -> uint64_t {
            if (!ttl) {
                return 0;
            }
            if (*ttl <= 0 || *ttl > UINT32_MAX) { // as in `setex`: a larger one could overflow the date
                throw std::runtime_error(std::format("zest.{}: the ttl must be a positive number of seconds, up to {}", what, UINT32_MAX));
            }
            return nowMs() + static_cast<uint64_t>(*ttl) * 1000;
        };
        // A key filter from an optional mode and pattern, as register_trigger, zest.count and zest.keys take them
        auto ruleFrom = [this](const sol::optional<std::string>& mode, const sol::optional<std::string>& pattern) {
            if (mode.has_value() != pattern.has_value()) {
                throw std::runtime_error("mode and pattern go together");
            }
            if (!mode) {
                return ValidationRule{};
            }
            CreationValidationRuleResult created = this->db.createValidationRule(*mode, *pattern);
            if (!created.result) {
                throw std::runtime_error("invalid mode or pattern");
            }
            return std::move(created.rule);
        };

        sol::table zest = lua.create_named_table("zest");

        zest.set_function("log", [](const std::string& message, const sol::optional<std::string>& level) {
            static const std::unordered_map<std::string, LogLevel> levels = { { "debug", LogLevel::Debug }, { "info", LogLevel::Info }, { "warning", LogLevel::Warning }, { "error", LogLevel::Error } };
            auto it = levels.find(level.value_or("info"));
            if (it == levels.end()) {
                throw std::runtime_error("zest.log: the level must be debug, info, warning or error");
            }
            ZestLog(it->second, "Lua: " + message);
        });

        zest.set_function("now", [] { return static_cast<int64_t>(nowMs()); });

        zest["null"] = sol::lightuserdata_value(nullptr);

        zest.set_function("json_decode", [requireTime](sol::this_state ts, const std::string& text) {
            requireTime();
            JsonReader reader{ ts };
            if (!nlohmann::json::sax_parse(text, &reader)) {
                throw std::runtime_error("zest.json_decode: " + reader.error);
            }
            return sol::stack_object(ts, -1);
        });

        zest.set_function("json_encode", [requireTime](const sol::object& value, sol::this_state ts) {
            requireTime();
            value.push(ts);
            size_t room = MAX_MEMORY;
            return toJson(ts, room).dump();
        });

        const auto addFunction = [&ctx, requireLoad](const char* what, const std::string& name, sol::protected_function fn, int64_t every) {
            requireLoad(what);
            if (name.empty() || !ctx.functions.emplace(name, std::move(fn)).second) {
                throw std::runtime_error(std::format("{}: invalid or duplicate name '{}'", what, name));
            }
            if (ctx.registry) {
                ctx.registry->functions.push_back({ name, ctx.script, every });
            }
        };

        zest.set_function("register_function", [addFunction](const std::string& name, sol::protected_function fn) { addFunction("register_function", name, std::move(fn), 0); });

        zest.set_function("register_schedule", [addFunction](const std::string& name, int64_t seconds, sol::protected_function fn) {
            if (seconds <= 0) {
                throw std::runtime_error("register_schedule: the period must be a positive number of seconds");
            }
            addFunction("register_schedule", name, std::move(fn), seconds);
        });

        zest.set_function("register_trigger", [&ctx, requireLoad, ruleFrom](const sol::table& def) {
            requireLoad("register_trigger");
            const auto name = def.get<sol::optional<std::string>>("name");
            const auto phase = def.get<sol::optional<std::string>>("phase");
            const auto event = def.get<sol::optional<std::string>>("event");
            const auto fn = def.get<sol::object>("fn");
            if (!name || name->empty()) {
                throw std::runtime_error("register_trigger: name is required");
            }
            if (!phase || (*phase != "before" && *phase != "after")) {
                throw std::runtime_error("register_trigger: phase must be \"before\" or \"after\"");
            }
            static const std::unordered_map<std::string, TriggerEvent> events = { { "set", TriggerEvent::Set }, { "del", TriggerEvent::Del }, { "expire", TriggerEvent::Expire } };
            const auto watched = events.find(event.value_or(""));
            if (watched == events.end()) {
                throw std::runtime_error("register_trigger: event must be \"set\", \"del\" or \"expire\"");
            }
            if (watched->second == TriggerEvent::Expire && *phase != "after") {
                throw std::runtime_error("register_trigger: phase must be \"after\" for the event \"expire\"");
            }
            if (fn.get_type() != sol::type::function) {
                throw std::runtime_error("register_trigger: fn must be a function");
            }
            ValidationRule rule = ruleFrom(def.get<sol::optional<std::string>>("mode"), def.get<sol::optional<std::string>>("pattern"));
            if (!ctx.triggers.emplace(*name, fn.as<sol::protected_function>()).second) {
                throw std::runtime_error(std::format("register_trigger: duplicate name '{}'", *name));
            }
            if (ctx.registry) {
                ctx.registry->triggers.push_back({ *name, ctx.script, *phase == "before" ? TriggerPhase::Before : TriggerPhase::After, watched->second, std::move(rule) });
            }
        });

        zest.set_function("caller", [requireRun](sol::this_state ts) -> sol::object {
            requireRun("caller");
            if (!currentCaller) {
                return sol::make_object(ts, sol::lua_nil);
            }
            sol::table caller = sol::state_view(ts).create_table();
            if (!currentCaller->user.empty()) {
                caller["user"] = currentCaller->user;
            }
            caller["role"] = roleName(currentCaller->role);
            return sol::make_object(ts, caller);
        });

        zest.set_function("get", [this, requireRun](const std::string& key, sol::this_state ts) -> sol::object {
            requireRun("get");
            ResultType r = this->db.get(key);
            if (r.code == ResultType::Code::KeyNotFound) {
                return sol::make_object(ts, sol::lua_nil);
            }
            if (r.code != ResultType::Code::Success) {
                fail(r);
            }
            return sol::make_object(ts, r.response);
        });

        zest.set_function("set", [this, requireRun, expiryOf](const std::string& key, const std::string& value, const sol::optional<int64_t>& ttl) {
            requireRun("set");
            ResultType r = this->db.set(key, value, expiryOf("set", ttl));
            if (r.code != ResultType::Code::Success) {
                fail(r);
            }
        });

        zest.set_function("del", [this, requireRun](const std::string& key) {
            requireRun("del");
            ResultType r = this->db.del(key);
            if (r.code != ResultType::Code::Success && r.code != ResultType::Code::KeyNotFound) {
                fail(r);
            }
            return r.code == ResultType::Code::Success;
        });

        zest.set_function("exists", [this, requireRun](const std::string& key) {
            requireRun("exists");
            ResultType r = this->db.exists(key);
            if (r.code != ResultType::Code::Success) {
                fail(r);
            }
            return r.response == "true";
        });

        zest.set_function("ttl", [this, requireRun](const std::string& key) {
            requireRun("ttl");
            ResultType r = this->db.getTTL(key);
            if (r.code != ResultType::Code::Success) {
                fail(r);
            }
            return std::stoll(r.response);
        });

        zest.set_function("expire", [this, requireRun, expiryOf](const std::string& key, int64_t seconds) {
            requireRun("expire");
            ResultType r = this->db.setTTL(key, expiryOf("expire", seconds));
            if (r.code != ResultType::Code::Success && r.code != ResultType::Code::KeyNotFound) {
                fail(r);
            }
            return r.code == ResultType::Code::Success;
        });

        zest.set_function("persist", [this, requireRun](const std::string& key) {
            requireRun("persist");
            ResultType r = this->db.setTTL(key, 0);
            if (r.code != ResultType::Code::Success && r.code != ResultType::Code::KeyNotFound) {
                fail(r);
            }
            return r.code == ResultType::Code::Success;
        });

        zest.set_function("incr", [this, requireRun](const std::string& key, sol::optional<int64_t> delta) {
            requireRun("incr");
            ResultType r = this->db.incr(key, delta.value_or(1));
            if (r.code != ResultType::Code::Success) {
                fail(r);
            }
            return std::stoll(r.response);
        });

        zest.set_function("setnx", [this, requireRun, expiryOf](const std::string& key, const std::string& value, const sol::optional<int64_t>& ttl) {
            requireRun("setnx");
            ResultType r = this->db.setnx(key, value, expiryOf("setnx", ttl));
            if (r.code != ResultType::Code::Success && r.code != ResultType::Code::KeyExists) {
                fail(r);
            }
            return r.code == ResultType::Code::Success;
        });

        zest.set_function("cas", [this, requireRun](const std::string& key, const std::string& expected, const std::string& value) {
            requireRun("cas");
            ResultType r = this->db.cas(key, expected, value);
            if (r.code != ResultType::Code::Success && r.code != ResultType::Code::ValueMismatch && r.code != ResultType::Code::KeyNotFound) {
                fail(r);
            }
            return r.code == ResultType::Code::Success;
        });

        zest.set_function("delif", [this, requireRun](const std::string& key, const std::string& expected) {
            requireRun("delif");
            ResultType r = this->db.del(key, &expected);
            if (r.code != ResultType::Code::Success && r.code != ResultType::Code::ValueMismatch && r.code != ResultType::Code::KeyNotFound) {
                fail(r);
            }
            return r.code == ResultType::Code::Success;
        });

        const auto notThere = [](const ResultType& r) { return r.code == ResultType::Code::KeyNotFound || r.code == ResultType::Code::PathNotFound; };
        zest.set_function("jget", [this, requireRun, notThere](sol::this_state ts, const std::string& key, const std::string& pointer) {
            requireRun("jget");
            ResultType r = this->db.jget(key, pointer);
            if (notThere(r)) {
                return sol::make_object(ts, sol::lua_nil);
            }
            if (r.code != ResultType::Code::Success) {
                fail(r);
            }
            return sol::make_object(ts, r.response);
        });

        zest.set_function("jset", [this, requireRun, notThere](const std::string& key, const std::string& pointer, const std::string& value) {
            requireRun("jset");
            ResultType r = this->db.jset(key, pointer, &value);
            if (r.code != ResultType::Code::Success && !notThere(r)) {
                fail(r);
            }
            return r.code == ResultType::Code::Success;
        });

        zest.set_function("jdel", [this, requireRun, notThere](const std::string& key, const std::string& pointer) {
            requireRun("jdel");
            ResultType r = this->db.jset(key, pointer, nullptr);
            if (r.code != ResultType::Code::Success && !notThere(r)) {
                fail(r);
            }
            return r.code == ResultType::Code::Success;
        });

        zest.set_function("jincr", [this, requireRun](const std::string& key, const std::string& pointer, sol::optional<int64_t> delta) {
            requireRun("jincr");
            ResultType r = this->db.jincr(key, pointer, delta.value_or(1));
            if (r.code != ResultType::Code::Success) {
                fail(r);
            }
            return std::stoll(r.response);
        });

        zest.set_function("getex", [this, requireRun, expiryOf](sol::this_state ts, const std::string& key, int64_t seconds) {
            requireRun("getex");
            ResultType r = this->db.setTTL(key, expiryOf("getex", seconds), true);
            if (r.code == ResultType::Code::KeyNotFound) {
                return sol::make_object(ts, sol::lua_nil);
            }
            if (r.code != ResultType::Code::Success) {
                fail(r);
            }
            return sol::make_object(ts, r.response);
        });

        zest.set_function("getdel", [this, requireRun](sol::this_state ts, const std::string& key) {
            requireRun("getdel");
            ResultType r = this->db.del(key, nullptr, true);
            if (r.code == ResultType::Code::KeyNotFound) {
                return sol::make_object(ts, sol::lua_nil);
            }
            if (r.code != ResultType::Code::Success) {
                fail(r);
            }
            return sol::make_object(ts, r.response);
        });

        zest.set_function("getset", [this, requireRun, expiryOf](sol::this_state ts, const std::string& key, const std::string& value, const sol::optional<int64_t>& ttl) {
            requireRun("getset");
            ResultType r = this->db.set(key, value, expiryOf("getset", ttl), true);
            if (r.code != ResultType::Code::Success) {
                fail(r);
            }
            return r.response.empty() ? sol::make_object(ts, sol::lua_nil) : sol::make_object(ts, r.response);
        });

        zest.set_function("multi", [this, requireRun, expiryOf](sol::this_state ts, const sol::table& commands) -> sol::object {
            requireRun("multi");
            using Kind = TransactionOp::Kind;
            static const std::unordered_map<std::string, Kind> kinds = {
                { "check", Kind::Check },    { "set", Kind::Set },       { "getset", Kind::GetSet },  { "setnx", Kind::SetNx }, { "cas", Kind::Cas }, { "incr", Kind::Incr },     { "jset", Kind::JsonSet }, { "jdel", Kind::JsonDel },
                { "jincr", Kind::JsonIncr }, { "expire", Kind::Expire }, { "persist", Kind::Expire }, { "getex", Kind::GetEx }, { "del", Kind::Del }, { "getdel", Kind::GetDel }, { "delif", Kind::DelIf },
            };
            std::vector<TransactionOp> ops(commands.size());
            // With a nil in the list, the size of a Lua table may leave out the commands after it
            if (ops.empty() || static_cast<size_t>(std::distance(commands.begin(), commands.end())) != ops.size()) {
                throw std::runtime_error("zest.multi: a list of commands is expected, without nil");
            }
            for (size_t i = 0; i < ops.size(); i++) {
                TransactionOp& op = ops[i];
                const auto refuse = [i](std::string_view why) { throw std::runtime_error(std::format("zest.multi: command {}: {}", i + 1, why)); };
                const sol::object item = commands[i + 1];
                if (!item.is<sol::table>()) {
                    refuse("a table is expected, like { \"set\", key, value }");
                }
                const sol::table command = item;
                const auto text = [&](int index, const char* what) -> std::string {
                    const sol::object field = command[index];
                    if (field.get_type() != sol::type::string) {
                        refuse(std::format("the {} must be a string", what));
                    }
                    return field.as<std::string>();
                };
                const std::string name = text(1, "name");
                const auto kind = kinds.find(name);
                if (kind == kinds.end()) {
                    refuse(std::format("unknown command '{}'", name));
                }
                op.kind = kind->second;
                op.key = text(2, "key");
                const auto isNil = [&command](int index) { return sol::object(command[index]).get_type() == sol::type::lua_nil; };
                const auto number = [&](int index, const char* what) -> int64_t {
                    const sol::object field = command[index];
                    if (!field.is<int64_t>()) {
                        refuse(std::format("the {} must be a whole number", what));
                    }
                    return field.as<int64_t>();
                };
                switch (op.kind) {
                case Kind::Check:
                    if (isNil(3)) {
                        op.kind = Kind::CheckAbsent;
                    } else {
                        op.expected = text(3, "value");
                    }
                    break;
                case Kind::DelIf:
                    op.expected = text(3, "value");
                    break;
                case Kind::Cas:
                    op.expected = text(3, "expected value");
                    op.value = text(4, "value");
                    break;
                case Kind::Set:
                case Kind::GetSet:
                case Kind::SetNx:
                    op.value = text(3, "value");
                    if (!isNil(4)) {
                        op.expiresAt = expiryOf("multi", number(4, "ttl"));
                    }
                    break;
                case Kind::Expire:
                case Kind::GetEx:
                    if (name != "persist") {
                        op.expiresAt = expiryOf("multi", number(3, "ttl"));
                    }
                    break;
                case Kind::JsonSet:
                case Kind::JsonDel:
                case Kind::JsonIncr:
                    if (op.kind == Kind::JsonSet) {
                        op.part = text(4, "value");
                    }
                    if (const ResultType::Code valid = setPointer(op, text(3, "pointer")); valid != ResultType::Code::Success) {
                        fail({ valid, std::format("command {} of zest.multi", i + 1) });
                    }
                    if (op.kind == Kind::JsonIncr && !isNil(4)) {
                        op.delta = number(4, "increment");
                    }
                    break;
                case Kind::Incr:
                    if (!isNil(3)) {
                        op.delta = number(3, "increment");
                    }
                    break;
                default:
                    break;
                }
            }

            std::vector<ResultType> results;
            const ResultType r = this->db.transact(ops, results);
            if (r.code == ResultType::Code::TransactionConflict) {
                return sol::make_object(ts, sol::lua_nil);
            }
            if (r.code == ResultType::Code::WalWriteFailed || results.empty()) {
                fail(r);
            }
            sol::table out = sol::state_view(ts).create_table(static_cast<int>(ops.size()));
            for (size_t i = 0; i < results.size(); i++) {
                ResultType& result = results[i];
                const bool missing = result.code == ResultType::Code::KeyNotFound;
                if (result.code != ResultType::Code::Success && !missing) {
                    if (result.code != ResultType::Code::ScriptLimitExceeded) {
                        result.response = std::format("command {} of zest.multi{}{}", i + 1, result.response.empty() ? "" : ": ", result.response);
                    }
                    fail(result);
                }
                switch (ops[i].kind) {
                case Kind::GetSet:
                    if (!result.response.empty()) {
                        out[i + 1] = result.response;
                    }
                    break;
                case Kind::GetDel:
                case Kind::GetEx:
                    if (!missing) {
                        out[i + 1] = result.response;
                    }
                    break;
                case Kind::Incr:
                case Kind::JsonIncr:
                    out[i + 1] = std::stoll(result.response);
                    break;
                default:
                    out[i + 1] = !missing;
                }
            }
            return out;
        });

        zest.set_function("count", [this, requireRun, ruleFrom](const sol::optional<std::string>& mode, const sol::optional<std::string>& pattern) {
            requireRun("count");
            ResultType r = this->db.count(ruleFrom(mode, pattern));
            if (r.code != ResultType::Code::Success) {
                fail(r);
            }
            return static_cast<int64_t>(r.affectedRows);
        });

        const auto setLimit = [](const char* name, ValidationRule& rule, sol::optional<int64_t> lim) {
            if (lim) {
                if (*lim <= 0) {
                    throw std::runtime_error(std::format("zest.{}: lim must be positive", name));
                }
                rule.limit = static_cast<unsigned int>(std::min<int64_t>(*lim, UINT_MAX));
            }
        };

        zest.set_function("keys", [this, requireRun, ruleFrom, setLimit](const sol::optional<std::string>& mode, const sol::optional<std::string>& pattern, sol::optional<int64_t> lim) {
            requireRun("keys");
            ValidationRule rule = ruleFrom(mode, pattern);
            setLimit("keys", rule, lim);
            ResultType r = this->db.keys(rule);
            if (r.code != ResultType::Code::Success) {
                fail(r);
            }
            return sol::as_table(nlohmann::json::parse(r.response).get<std::vector<std::string>>());
        });

        // The rows of take() and findJson(), as a list of { key = ..., value = ... }
        const auto rowsOf = [](sol::this_state ts, const ResultType& r) {
            if (r.code != ResultType::Code::Success) {
                fail(r);
            }
            sol::state_view state(ts);
            sol::table rows = state.create_table();
            for (const auto& row : nlohmann::json::parse(r.response)) {
                const auto& value = row.front();
                rows.add(state.create_table_with("key", row.begin().key(), "value", value.is_string() ? value.get<std::string>() : fromBase64(value["base64"].get<std::string>())));
            }
            return rows;
        };

        zest.set_function("take", [this, requireRun, ruleFrom, setLimit, rowsOf](sol::this_state ts, const std::string& mode, const std::string& pattern, sol::optional<int64_t> lim) {
            requireRun("take");
            ValidationRule rule = ruleFrom(mode, pattern);
            rule.limit = 1;
            setLimit("take", rule, lim);
            return rowsOf(ts, this->db.take(std::move(rule)));
        });

        zest.set_function("jfind", [this, requireRun, setLimit, rowsOf](sol::this_state ts, const std::string& prefix, const std::string& pointer, const std::string& value, sol::optional<int64_t> lim) {
            requireRun("jfind");
            ValidationRule rule;
            setLimit("jfind", rule, lim);
            return rowsOf(ts, this->db.findJson(prefix, pointer, value, std::move(rule)));
        });

        zest.set_function("call", [this, &ctx, requireRun](const std::string& name, sol::variadic_args va) {
            requireRun("call");
            std::vector<std::string> args;
            for (const auto& arg : va) {
                args.push_back(ctx.tostring(arg).get<std::string>());
            }
            ResultType r = this->db.call(name, args);
            if (r.code != ResultType::Code::Success) {
                fail(r);
            }
            return r.response;
        });
    }

    std::vector<std::pair<std::string, bool>> ScriptEngine::matchingTriggers(TriggerPhase phase, TriggerEvent event, std::string_view key) const {
        std::shared_lock<std::shared_mutex> lock(this->registryMtx);
        std::vector<std::pair<std::string, bool>> matching;
        for (const Trigger& t : this->registry.triggers) {
            if (t.phase == phase && t.event == event && t.rule.matches(key)) {
                matching.emplace_back(t.name, t.quick);
            }
        }
        return matching;
    }

    void ScriptEngine::recordRun(const std::string& name, bool known, std::chrono::steady_clock::time_point start) {
        const bool quick = std::chrono::steady_clock::now() - start < QUICK_RUN;
        if (quick == known) {
            return;
        }
        std::unique_lock<std::shared_mutex> lock(this->registryMtx);
        const auto trigger = std::ranges::find(this->registry.triggers, name, &Trigger::name);
        if (trigger != this->registry.triggers.end()) {
            trigger->quick = quick;
        }
    }

    bool ScriptEngine::isValidName(std::string_view name) {
        return !name.empty() && name.size() <= 64 && std::all_of(name.begin(), name.end(), [](unsigned char c) { return std::isalnum(c) || c == '_' || c == '-'; });
    }

} // namespace Zest

/// Called by the patched lstrlib.c (see CMakeLists.txt) for each step of a pattern match.
void zest_count_match(lua_State* L);

void zest_count_match(lua_State* L) {
    Zest::countSteps(L, 1);
}
