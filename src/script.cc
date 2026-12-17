#include "src/script.h"

#include <cstdlib>
#include <utility>

extern "C" {
#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"
}

namespace lua {
namespace {

/// The name of scripts in messages, as in DuckDB: `[string "line"]:1: ...`
constexpr char SCRIPT_NAME[] = "line";

/// dkjson, the JSON module of lua_json, after an empty line, as in DuckDB: messages have its lines
constexpr char DKJSON[] =
#include "src/dkjson.inc"
    ;
constexpr char DKJSON_NAME[] = "dkjson.lua";

/// What the sandbox takes from base, after the libraries are open: no files, and only text chunks, because binary ones
/// can crash Lua.
constexpr char RESTRICT[] = R"(
local load = load
_G.load = function (chunk, chunkname, mode, ...) return load(chunk, chunkname, "t", ...) end
dofile, loadfile = nil, nil
)";

/// Instructions of a script between two questions to `should_yield`
constexpr int HOOK_COUNT = 10000;

/// The compiled scripts that a state keeps, by their text. It forgets all of them when it has this many, instead of
/// keeping every script of a column.
constexpr int CACHED_SCRIPTS = 64;

/// The memory of all states of the instance, in bytes
size_t memory_in_use = 0;

void* allocate(void*, void* block, size_t old_size, size_t new_size) {
    // Without a block, the old size is the type of what Lua allocates
    if (!block) old_size = 0;
    if (new_size == 0) {
        std::free(block);
        memory_in_use -= old_size;
        return nullptr;
    }
    if (new_size > old_size && memory_in_use - old_size + new_size > MEMORY_LIMIT) return nullptr;
    void* moved = std::realloc(block, new_size);
    if (moved) memory_in_use = memory_in_use - old_size + new_size;
    return moved;
}

/// Only for errors outside of protected calls, which this file does not make: Lua aborts after it.
int panic(lua_State*) { return 0; }

}  // namespace

struct Sandbox::State {
    Mode mode;
    lua_State* L = nullptr;
    /// References of the registry: the compiled scripts by their text, the metatable of the environments of scripts,
    /// and dkjson
    int scripts = LUA_NOREF;
    int cached = 0;
    int environment = LUA_NOREF;
    int json = LUA_NOREF;
    /// The coroutine of the script that runs, and its reference
    lua_State* thread = nullptr;
    int thread_ref = LUA_NOREF;
    /// Whether the hook yielded, rather than the script
    bool preempted = false;
    /// That of the sandbox while it runs a script
    const std::function<bool()>* should_yield = nullptr;

    ~State() {
        if (L) lua_close(L);
    }
};

namespace {

Sandbox::State& state_of(lua_State* L) { return **static_cast<Sandbox::State**>(lua_getextraspace(L)); }

/// Yields the coroutine of the script when the host wants its thread back. Coroutines of the script have the hook too,
/// but do not yield to it: only that of the script does, and only where it can.
void hook(lua_State* L, lua_Debug*) {
    auto& state = state_of(L);
    if (L != state.thread || !lua_isyieldable(L)) return;
    if (!state.should_yield || !*state.should_yield || !(*state.should_yield)()) return;
    state.preempted = true;
    lua_yield(L, 0);
}

/// Opens the libraries of the sandbox and keeps what scripts need. Protected.
int setup(lua_State* L) {
    auto& state = state_of(L);
    static const luaL_Reg libraries[] = {
        {LUA_GNAME, luaopen_base},        {LUA_COLIBNAME, luaopen_coroutine}, {LUA_MATHLIBNAME, luaopen_math},
        {LUA_STRLIBNAME, luaopen_string}, {LUA_TABLIBNAME, luaopen_table},    {LUA_UTF8LIBNAME, luaopen_utf8},
    };
    for (const auto& library : libraries) {
        luaL_requiref(L, library.name, library.func, 1);
        lua_pop(L, 1);
    }
    if (luaL_loadbufferx(L, RESTRICT, sizeof(RESTRICT) - 1, "=sandbox", "t") != LUA_OK) return lua_error(L);
    lua_call(L, 0, 0);
    lua_newtable(L);
    state.scripts = luaL_ref(L, LUA_REGISTRYINDEX);
    // Globals that a script did not set are those of the state. Scripts cannot change the metatable of their
    // environment, which is that of all of them
    lua_createtable(L, 0, 2);
    lua_pushglobaltable(L);
    lua_setfield(L, -2, "__index");
    lua_pushboolean(L, false);
    lua_setfield(L, -2, "__metatable");
    state.environment = luaL_ref(L, LUA_REGISTRYINDEX);
    if (state.mode == Mode::Json) {
        if (luaL_loadbufferx(L, DKJSON, sizeof(DKJSON) - 1, DKJSON_NAME, "t") != LUA_OK) return lua_error(L);
        lua_call(L, 0, 1);
        state.json = luaL_ref(L, LUA_REGISTRYINDEX);
    }
    return 0;
}

/// Pushes the function of dkjson with this name.
void push_json(lua_State* L, const char* name) {
    lua_rawgeti(L, LUA_REGISTRYINDEX, state_of(L).json);
    lua_getfield(L, -1, name);
    lua_remove(L, -2);
}

/// Pushes the context: JSON text decoded, in the mode of JSON, and the value as it is otherwise.
void push_context(lua_State* L, const Value& context) {
    if (const auto* text = std::get_if<std::string_view>(&context)) {
        if (state_of(L).mode == Mode::Json) {
            push_json(L, "decode");
            lua_pushlstring(L, text->data(), text->size());
            // The value, the position after it, and the error, if any
            lua_call(L, 1, 3);
            if (lua_isstring(L, -1)) lua_error(L);
            lua_pop(L, 2);
        } else {
            lua_pushlstring(L, text->data(), text->size());
        }
    } else if (const auto* boolean = std::get_if<bool>(&context)) {
        lua_pushboolean(L, *boolean);
    } else if (const auto* integer = std::get_if<int64_t>(&context)) {
        lua_pushinteger(L, *integer);
    } else if (const auto* number = std::get_if<double>(&context)) {
        lua_pushnumber(L, *number);
    } else {
        lua_pushnil(L);
    }
}

struct Row {
    std::string_view script;
    const Value& context;
    std::string_view name;
};

/// Creates the coroutine of a script, in an environment of its own with the context. Protected.
int prepare(lua_State* L) {
    auto& state = state_of(L);
    const auto& row = *static_cast<const Row*>(lua_touserdata(L, 1));
    if (state.cached == CACHED_SCRIPTS) {
        lua_newtable(L);
        lua_rawseti(L, LUA_REGISTRYINDEX, state.scripts);
        state.cached = 0;
    }
    lua_rawgeti(L, LUA_REGISTRYINDEX, state.scripts);  // 2
    lua_pushlstring(L, row.script.data(), row.script.size());
    if (lua_rawget(L, 2) != LUA_TFUNCTION) {
        lua_pop(L, 1);
        if (luaL_loadbufferx(L, row.script.data(), row.script.size(), SCRIPT_NAME, "t") != LUA_OK) return lua_error(L);
        lua_pushlstring(L, row.script.data(), row.script.size());
        lua_pushvalue(L, -2);
        lua_rawset(L, 2);
        state.cached++;
    }
    // 3: the script. 4: its environment, whose _G is itself, so that the script cannot set globals of the state
    lua_newtable(L);
    lua_rawgeti(L, LUA_REGISTRYINDEX, state.environment);
    lua_setmetatable(L, 4);
    lua_pushvalue(L, 4);
    lua_setfield(L, 4, "_G");
    lua_pushlstring(L, row.name.data(), row.name.size());
    push_context(L, row.context);
    lua_rawset(L, 4);
    // The first upvalue of a chunk is its _ENV
    lua_setupvalue(L, 3, 1);
    lua_State* thread = lua_newthread(L);
    lua_pushvalue(L, 3);
    lua_xmove(L, thread, 1);
    lua_sethook(thread, hook, LUA_MASKCOUNT, HOOK_COUNT);
    state.thread_ref = luaL_ref(L, LUA_REGISTRYINDEX);
    state.thread = thread;
    return 0;
}

/// The value as text, as DuckDB has it: nil, a string or a number as `tostring` writes it, true or false, or the type.
/// Protected.
int describe(lua_State* L) {
    switch (lua_type(L, 1)) {
        case LUA_TNONE:
        case LUA_TNIL:
            lua_pushliteral(L, "nil");
            break;
        case LUA_TSTRING:
        case LUA_TNUMBER:
            lua_tolstring(L, 1, nullptr);
            lua_pushvalue(L, 1);
            break;
        case LUA_TBOOLEAN:
            lua_pushstring(L, lua_toboolean(L, 1) ? "true" : "false");
            break;
        default:
            lua_pushfstring(L, "Unknown type: %s", luaL_typename(L, 1));
    }
    return 1;
}

/// The value as JSON. Protected.
int encode(lua_State* L) {
    push_json(L, "encode");
    lua_pushvalue(L, 1);
    lua_call(L, 1, 1);
    return 1;
}

/// The string on top of the stack, which it pops.
std::string pop_string(lua_State* L) {
    size_t length = 0;
    const char* text = lua_tolstring(L, -1, &length);
    std::string result(text, length);
    lua_pop(L, 1);
    return result;
}

/// The value on top of the stack as text, which it pops; with `describe`.
std::string pop_text(lua_State* L) {
    lua_pushcfunction(L, describe);
    lua_insert(L, -2);
    if (lua_pcall(L, 1, 1, 0) != LUA_OK) {
        lua_pop(L, 1);
        return "not enough memory";
    }
    return pop_string(L);
}

/// The text with U+FFFD for each byte that is not part of UTF-8.
std::string to_utf8(std::string_view text) {
    if (is_utf8(text)) return std::string(text);
    std::string result;
    for (size_t i = 0; i < text.size();) {
        auto lead = static_cast<unsigned char>(text[i]);
        size_t length = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : lead >= 0xC0 ? 2 : 1;
        if (i + length <= text.size() && is_utf8(text.substr(i, length))) {
            result.append(text.substr(i, length));
            i += length;
        } else {
            result.append("\xEF\xBF\xBD");
            i++;
        }
    }
    return result;
}

Step failed(std::string message) { return {Step::Failed, to_utf8(message)}; }

}  // namespace

std::expected<Sandbox, std::string> Sandbox::create(Mode mode) {
    auto state = std::make_unique<State>();
    state->mode = mode;
    state->L = lua_newstate(allocate, nullptr, luaL_makeseed(nullptr));
    if (!state->L) return std::unexpected("not enough memory");
    *static_cast<State**>(lua_getextraspace(state->L)) = state.get();
    lua_atpanic(state->L, panic);
    lua_pushcfunction(state->L, setup);
    if (lua_pcall(state->L, 0, 0, 0) != LUA_OK) return std::unexpected(to_utf8(pop_text(state->L)));
    return Sandbox(std::move(state));
}

Sandbox::Sandbox(std::unique_ptr<State> state) : state_(std::move(state)) {}
Sandbox::Sandbox(Sandbox&&) noexcept = default;
Sandbox& Sandbox::operator=(Sandbox&&) noexcept = default;
Sandbox::~Sandbox() = default;

Step Sandbox::start(std::string_view script, const Value& context, std::string_view name) {
    lua_State* L = state_->L;
    lua_settop(L, 0);
    // A script that yielded and was not resumed
    luaL_unref(L, LUA_REGISTRYINDEX, state_->thread_ref);
    state_->thread = nullptr;
    state_->thread_ref = LUA_NOREF;
    Row row{script, context, name};
    lua_pushcfunction(L, prepare);
    lua_pushlightuserdata(L, &row);
    if (lua_pcall(L, 1, 0, 0) != LUA_OK) return failed(pop_text(L));
    return resume();
}

Step Sandbox::resume() {
    State& state = *state_;
    lua_State* L = state.L;
    lua_State* thread = state.thread;
    if (!thread) return failed("no script runs");
    state.should_yield = &should_yield;
    state.preempted = false;
    int results = 0;
    int status = lua_resume(thread, L, 0, &results);
    state.should_yield = nullptr;
    if (status == LUA_YIELD && state.preempted) return {Step::Yielded, {}};
    lua_settop(L, 0);
    Step step;
    if (status == LUA_YIELD) {
        step = failed("attempt to yield from outside a coroutine");
    } else if (status != LUA_OK) {
        lua_xmove(thread, L, 1);
        step = failed(pop_text(L));
    } else {
        // The first result, as for one result of a call
        if (results == 0) {
            lua_pushnil(L);
        } else {
            lua_settop(thread, lua_gettop(thread) - results + 1);
            lua_xmove(thread, L, 1);
        }
        if (state.mode == Mode::Text) {
            step = {Step::Done, pop_text(L)};
        } else {
            lua_pushcfunction(L, encode);
            lua_insert(L, -2);
            step = lua_pcall(L, 1, 1, 0) == LUA_OK ? Step{Step::Done, pop_string(L)} : failed(pop_text(L));
        }
    }
    luaL_unref(L, LUA_REGISTRYINDEX, state.thread_ref);
    state.thread = nullptr;
    state.thread_ref = LUA_NOREF;
    return step;
}

bool is_utf8(std::string_view text) {
    const auto* bytes = reinterpret_cast<const unsigned char*>(text.data());
    size_t size = text.size();
    for (size_t i = 0; i < size;) {
        unsigned char first = bytes[i];
        size_t length;
        uint32_t code;
        if (first < 0x80) {
            i++;
            continue;
        } else if ((first & 0xE0) == 0xC0) {
            length = 2;
            code = first & 0x1F;
        } else if ((first & 0xF0) == 0xE0) {
            length = 3;
            code = first & 0x0F;
        } else if ((first & 0xF8) == 0xF0) {
            length = 4;
            code = first & 0x07;
        } else {
            return false;
        }
        if (i + length > size) return false;
        for (size_t k = 1; k < length; k++) {
            if ((bytes[i + k] & 0xC0) != 0x80) return false;
            code = (code << 6) | (bytes[i + k] & 0x3F);
        }
        // Overlong encodings, surrogates and what is beyond Unicode
        static constexpr uint32_t smallest[] = {0, 0, 0x80, 0x800, 0x10000};
        if (code < smallest[length] || (code >= 0xD800 && code <= 0xDFFF) || code > 0x10FFFF) return false;
        i += length;
    }
    return true;
}

}  // namespace lua
