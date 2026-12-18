#include "src/script.h"

#include <cstdint>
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
    /// Whether `emit` yielded, because the rows are a batch
    bool batch = false;
    /// Those of the sandbox while it runs a script
    const std::function<bool()>* should_yield = nullptr;
    const std::function<void(std::span<const Cell>)>* on_row = nullptr;

    /// The columns of the rows, and the reference of a table with their names by position and their positions by name
    std::vector<Column> columns;
    int names = LUA_NOREF;
    /// The row of `emit`; not on its stack, which errors of Lua leave without destructors
    std::vector<Cell> row;
    /// What was emitted since the last batch
    size_t rows = 0;
    size_t bytes = 0;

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

/// Pushes the function of dkjson with this name.
void push_json(lua_State* L, const char* name) {
    lua_rawgeti(L, LUA_REGISTRYINDEX, state_of(L).json);
    lua_getfield(L, -1, name);
    lua_remove(L, -2);
}

const char* type_name(Type type) {
    switch (type) {
        case Type::Bool:
            return "a boolean";
        case Type::SmallInt:
        case Type::Integer:
        case Type::BigInt:
            return "an integer";
        case Type::Float:
        case Type::Double:
            return "a number";
        case Type::Varchar:
            return "a string";
        case Type::Json:
            return "a value";
    }
    return "";
}

/// The value at this index of the stack for a column, without conversions that lose something; JSON is encoded already.
/// A string stays on the stack, in place of the value. Raises an error if the value does not fit.
Cell to_cell(lua_State* L, int index, const Column& column) {
    if (lua_isnil(L, index)) return {};
    int type = lua_type(L, index);
    switch (column.type) {
        case Type::Bool:
            if (type == LUA_TBOOLEAN) return lua_toboolean(L, index) != 0;
            break;
        case Type::SmallInt:
        case Type::Integer:
        case Type::BigInt: {
            int is_integer = 0;
            if (type != LUA_TNUMBER) break;
            int64_t value = lua_tointegerx(L, index, &is_integer);
            if (!is_integer) break;
            int64_t max = column.type == Type::SmallInt  ? INT16_MAX
                          : column.type == Type::Integer ? INT32_MAX
                                                         : INT64_MAX;
            if (value > max || value < -max - 1) {
                luaL_error(L, "emit: the value %I of the column %s is out of range", static_cast<LUAI_UACINT>(value),
                           column.name.c_str());
            }
            return value;
        }
        case Type::Float:
        case Type::Double:
            if (type == LUA_TNUMBER) return static_cast<double>(lua_tonumber(L, index));
            break;
        case Type::Varchar:
        case Type::Json: {
            // Numbers are strings as in Lua, as `tostring` writes them
            if (type != LUA_TSTRING && type != LUA_TNUMBER) break;
            size_t length = 0;
            const char* text = lua_tolstring(L, index, &length);
            if (!text) break;
            std::string_view value(text, length);
            if (!is_utf8(value)) luaL_error(L, "emit: the value of the column %s is not UTF-8", column.name.c_str());
            return value;
        }
    }
    if (type == LUA_TNUMBER) {
        luaL_error(L, "emit: the column %s is %s, not %s", column.name.c_str(), type_name(column.type),
                   lua_tostring(L, index));
    }
    luaL_error(L, "emit: the column %s is %s, not a %s", column.name.c_str(), type_name(column.type),
               lua_typename(L, type));
    return {};
}

/// The function `emit` of scripts: adds a row, a table with the values by the names of their columns. Yields the
/// coroutine of the script when the rows are a batch; what cannot yield goes on, and a later call yields.
int emit(lua_State* L) {
    auto& state = state_of(L);
    luaL_checktype(L, 1, LUA_TTABLE);
    if (lua_gettop(L) > 1) return luaL_error(L, "emit: takes one row, a table");
    if (state.bytes >= EMIT_LIMIT) {
        return luaL_error(L, "emit: too many rows in a coroutine or a function that Lua calls from C");
    }
    auto columns = static_cast<int>(state.columns.size());
    luaL_checkstack(L, columns + 8, "too many columns");
    lua_rawgeti(L, LUA_REGISTRYINDEX, state.names);  // 2
    lua_pushnil(L);
    while (lua_next(L, 1)) {
        lua_pop(L, 1);
        lua_pushvalue(L, -1);
        if (lua_type(L, -1) != LUA_TSTRING || lua_rawget(L, 2) == LUA_TNIL) {
            lua_settop(L, 3);
            return luaL_error(L, "emit: there is no column %s", luaL_tolstring(L, 3, nullptr));
        }
        lua_pop(L, 1);
    }
    for (int i = 1; i <= columns; i++) {
        lua_rawgeti(L, 2, i);
        lua_rawget(L, 1);
    }
    // JSON first: it runs functions of the script, e.g. __tojson, which can change the table and call `emit`
    for (int i = 0; i < columns; i++) {
        if (state.columns[static_cast<size_t>(i)].type != Type::Json || lua_isnil(L, i + 3)) continue;
        push_json(L, "encode");
        lua_pushvalue(L, i + 3);
        lua_call(L, 1, 1);
        lua_replace(L, i + 3);
    }
    size_t bytes = 0;
    for (int i = 0; i < columns; i++) {
        Cell cell = to_cell(L, i + 3, state.columns[static_cast<size_t>(i)]);
        bytes += sizeof(int64_t);
        if (const auto* text = std::get_if<std::string_view>(&cell)) bytes += text->size();
        state.row[static_cast<size_t>(i)] = cell;
    }
    if (state.on_row && *state.on_row) (*state.on_row)(state.row);
    state.rows++;
    state.bytes += bytes;
    if (state.rows < BATCH_ROWS && state.bytes < BATCH_BYTES) return 0;
    if (L != state.thread || !lua_isyieldable(L)) return 0;
    state.batch = true;
    return lua_yield(L, 0);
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
    if (state.mode != Mode::Text) {
        if (luaL_loadbufferx(L, DKJSON, sizeof(DKJSON) - 1, DKJSON_NAME, "t") != LUA_OK) return lua_error(L);
        lua_call(L, 0, 1);
        state.json = luaL_ref(L, LUA_REGISTRYINDEX);
    }
    if (state.mode == Mode::Rows) {
        lua_createtable(L, static_cast<int>(state.columns.size()), static_cast<int>(state.columns.size()));
        lua_Integer position = 0;
        for (const auto& column : state.columns) {
            lua_pushlstring(L, column.name.data(), column.name.size());
            lua_pushvalue(L, -1);
            lua_rawseti(L, -3, ++position);
            lua_pushinteger(L, position);
            lua_rawset(L, -3);
        }
        state.names = luaL_ref(L, LUA_REGISTRYINDEX);
        lua_register(L, "emit", emit);
    }
    return 0;
}

/// Pushes a value: nil for NULL, and JSON decoded.
void push_cell(lua_State* L, const Cell& cell) {
    if (const auto* boolean = std::get_if<bool>(&cell)) {
        lua_pushboolean(L, *boolean);
    } else if (const auto* integer = std::get_if<int64_t>(&cell)) {
        lua_pushinteger(L, *integer);
    } else if (const auto* number = std::get_if<double>(&cell)) {
        lua_pushnumber(L, *number);
    } else if (const auto* text = std::get_if<std::string_view>(&cell)) {
        lua_pushlstring(L, text->data(), text->size());
    } else if (const auto* json = std::get_if<JsonText>(&cell)) {
        push_json(L, "decode");
        lua_pushlstring(L, json->text.data(), json->text.size());
        // The value, the position after it, and the error, if any
        lua_call(L, 1, 3);
        if (lua_isstring(L, -1)) lua_error(L);
        lua_pop(L, 2);
    } else {
        lua_pushnil(L);
    }
}

/// Sets the values in the table on top of the stack by their names.
void set_fields(lua_State* L, std::span<const Named> values) {
    for (const auto& [name, value] : values) {
        lua_pushlstring(L, name.data(), name.size());
        push_cell(L, value);
        lua_rawset(L, -3);
    }
}

}  // namespace

/// A script to start
struct Sandbox::Chunk {
    std::string_view script;
    std::span<const Named> globals = {};
    /// The name of the global that is the row; none without one
    std::optional<std::string_view> row_name = {};
    std::span<const Named> row = {};

    static int prepare(lua_State* L);
};

/// Creates the coroutine of a script, in an environment of its own with the globals. Protected.
int Sandbox::Chunk::prepare(lua_State* L) {
    auto& state = state_of(L);
    const auto& chunk = *static_cast<const Chunk*>(lua_touserdata(L, 1));
    auto script = chunk.script;
    if (state.cached == CACHED_SCRIPTS) {
        lua_newtable(L);
        lua_rawseti(L, LUA_REGISTRYINDEX, state.scripts);
        state.cached = 0;
    }
    lua_rawgeti(L, LUA_REGISTRYINDEX, state.scripts);  // 2
    lua_pushlstring(L, script.data(), script.size());
    if (lua_rawget(L, 2) != LUA_TFUNCTION) {
        lua_pop(L, 1);
        if (luaL_loadbufferx(L, script.data(), script.size(), SCRIPT_NAME, "t") != LUA_OK) return lua_error(L);
        lua_pushlstring(L, script.data(), script.size());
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
    set_fields(L, chunk.globals);
    if (chunk.row_name) {
        lua_pushlstring(L, chunk.row_name->data(), chunk.row_name->size());
        lua_createtable(L, 0, static_cast<int>(chunk.row.size()));
        set_fields(L, chunk.row);
        lua_rawset(L, 4);
    }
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

namespace {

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

std::expected<Sandbox, std::string> Sandbox::create(Mode mode, std::vector<Column> columns) {
    auto state = std::make_unique<State>();
    state->mode = mode;
    state->row.resize(columns.size());
    state->columns = std::move(columns);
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
    Named global{name, {}};
    if (context && state_->mode == Mode::Json) {
        global.value = JsonText{*context};
    } else if (context) {
        global.value = *context;
    }
    return start(Chunk{.script = script, .globals = {&global, 1}});
}

Step Sandbox::start(std::string_view script, std::span<const Named> globals) {
    return start(Chunk{.script = script, .globals = globals});
}

Step Sandbox::start_with_row(std::string_view script, std::span<const Named> row, std::string_view name) {
    return start(Chunk{.script = script, .row_name = name, .row = row});
}

Step Sandbox::start(const Chunk& chunk) {
    lua_State* L = state_->L;
    lua_settop(L, 0);
    // A script that yielded and was not resumed
    luaL_unref(L, LUA_REGISTRYINDEX, state_->thread_ref);
    state_->thread = nullptr;
    state_->thread_ref = LUA_NOREF;
    lua_pushcfunction(L, Chunk::prepare);
    lua_pushlightuserdata(L, const_cast<Chunk*>(&chunk));
    if (lua_pcall(L, 1, 0, 0) != LUA_OK) return failed(pop_text(L));
    return resume();
}

Step Sandbox::resume() {
    State& state = *state_;
    lua_State* L = state.L;
    lua_State* thread = state.thread;
    if (!thread) return failed("no script runs");
    state.should_yield = &should_yield;
    state.on_row = &on_row;
    state.preempted = false;
    state.batch = false;
    int results = 0;
    int status = lua_resume(thread, L, 0, &results);
    state.should_yield = nullptr;
    state.on_row = nullptr;
    if (status == LUA_YIELD && state.batch) {
        state.rows = state.bytes = 0;
        return {Step::Batch, {}};
    }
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
        if (state.mode == Mode::Rows) {
            step =
                lua_isnil(L, -1) ? Step{Step::Done, {}} : failed("a script adds its rows with emit, not with return");
        } else if (state.mode == Mode::Text) {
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
