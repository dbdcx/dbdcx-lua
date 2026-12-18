// The Lua sandbox natively: the sandbox, yields, the memory limit and UTF-8.

#include "src/script.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

using lua::Mode;
using lua::Sandbox;
using lua::Step;
using lua::Value;

#define CHECK(condition)                                                     \
    if (!(condition)) {                                                      \
        std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
        std::abort();                                                        \
    }

#define CHECK_EQ(actual, expected)                                                             \
    if ((actual) != (expected)) {                                                              \
        std::fprintf(stderr, "%s:%d: %s is \"%s\", not \"%s\"\n", __FILE__, __LINE__, #actual, \
                     std::string(actual).c_str(), std::string(expected).c_str());              \
        std::abort();                                                                          \
    }

namespace {

Sandbox sandbox(Mode mode = Mode::Text) {
    auto sandbox = Sandbox::create(mode);
    CHECK(sandbox);
    return std::move(*sandbox);
}

/// The result of a script, which must not fail.
std::string run(Sandbox& lua, std::string_view script, const Value& context = {}, std::string_view name = "context") {
    auto step = lua.start(script, context, name);
    if (step.kind != Step::Done) std::fprintf(stderr, "%s: %s\n", std::string(script).c_str(), step.text.c_str());
    CHECK(step.kind == Step::Done);
    return step.text;
}

/// The message of a script, which must fail.
std::string error(Sandbox& lua, std::string_view script, const Value& context = {}) {
    auto step = lua.start(script, context, "context");
    CHECK(step.kind == Step::Failed);
    return step.text;
}

void results_are_text() {
    auto lua = sandbox();
    CHECK_EQ(run(lua, "return 1 + 2"), "3");
    CHECK_EQ(run(lua, "return 1 / 2"), "0.5");
    // Lua 5.5 writes floats with as many digits as they need
    CHECK_EQ(run(lua, "return 2^53"), "9007199254740992.0");
    CHECK_EQ(run(lua, "return 0.1"), "0.1");
    CHECK_EQ(run(lua, "return 1 < 2"), "true");
    CHECK_EQ(run(lua, "return"), "nil");
    CHECK_EQ(run(lua, "return nil, 1"), "nil");
    CHECK_EQ(run(lua, "return 'a', 'b'"), "a");
    CHECK_EQ(run(lua, "return {}"), "Unknown type: table");
    CHECK_EQ(run(lua, "return print"), "Unknown type: function");
    CHECK_EQ(run(lua, "return _VERSION"), "Lua 5.5");
}

void contexts_are_strings() {
    auto lua = sandbox();
    CHECK_EQ(run(lua, "return type(context)", "5"), "string");
    // Lua takes strings that are numbers in arithmetic
    CHECK_EQ(run(lua, "return context + 1", "5"), "6");
    CHECK_EQ(run(lua, "return tostring(math.type(context))", "5"), "nil");
    CHECK_EQ(run(lua, "return context == nil", Value()), "true");
    CHECK_EQ(run(lua, "return #context", std::string_view("a\0b", 3)), "3");
    CHECK_EQ(run(lua, "return c .. tostring(context)", std::string_view("x"), "c"), "xnil");
}

void errors_have_the_messages_of_lua() {
    auto lua = sandbox();
    CHECK_EQ(error(lua, "aaa"), "[string \"line\"]:1: syntax error near <eof>");
    CHECK_EQ(error(lua, "error('x')"), "[string \"line\"]:1: x");
    CHECK_EQ(error(lua, "error('x', 0)"), "x");
    CHECK_EQ(error(lua, "error({})"), "Unknown type: table");
    // Lua 5.5 has no nil errors
    CHECK_EQ(error(lua, "error()"), "<no error object>");
    CHECK_EQ(error(lua, "error(true)"), "true");
    CHECK_EQ(error(lua, "error(1.5)"), "1.5");
    CHECK_EQ(error(lua, "coroutine.yield(1)"), "attempt to yield from outside a coroutine");
    // Frames of many values fill the stack of Lua before its memory
    auto overflow = error(lua, R"(
        local values = {} for i = 1, 150 do values[i] = "v" .. i end
        return load("local f f = function() local " .. table.concat(values, ",") .. " local r = f() return r end return f")()()
    )");
    CHECK(overflow.ends_with(": stack overflow"));
    // Messages are UTF-8
    CHECK_EQ(error(lua, "error('a\\255b', 0)"),
             "a\xEF\xBF\xBD"
             "b");
    // pcall catches errors, also in coroutines
    CHECK_EQ(run(lua, "local ok, e = pcall(error, 'y') return tostring(ok) .. e"), "falsey");
    CHECK_EQ(run(lua, "return select(2, coroutine.resume(coroutine.create(function() error('z', 0) end)))"), "z");
    // The state goes on after errors
    CHECK_EQ(run(lua, "return 'after'"), "after");
}

void sandbox_has_only_safe_libraries() {
    auto lua = sandbox();
    for (auto name : {"io", "os", "package", "require", "debug", "dofile", "loadfile"}) {
        CHECK_EQ(run(lua, std::string("return type(") + name + ")"), "nil");
    }
    for (auto name : {"coroutine", "math", "string", "table", "utf8"}) {
        CHECK_EQ(run(lua, std::string("return type(") + name + ")"), "table");
    }
    CHECK_EQ(run(lua, "return load('return 1 + 1')()"), "2");
    CHECK_EQ(run(lua, "local f = load('return x', 'chunk', 't', {x = 3}) return f()"), "3");
    CHECK_EQ(run(lua, "return select(2, load(string.dump(function() end)))"),
             "attempt to load a binary chunk (mode is 't')");
    CHECK(error(lua, "\x1bLua").find("attempt to load a binary chunk") != std::string::npos);
}

void rows_have_their_own_globals() {
    auto lua = sandbox();
    CHECK_EQ(run(lua, "x = 1 return x"), "1");
    CHECK_EQ(run(lua, "return tostring(x)"), "nil");
    CHECK_EQ(run(lua, "_G.y = 2 rawset(_G, 'z', 3) return y + z"), "5");
    CHECK_EQ(run(lua, "return tostring(y) .. tostring(z)"), "nilnil");
    CHECK(error(lua, "setmetatable(_ENV, nil)").ends_with("cannot change a protected metatable"));
    CHECK_EQ(run(lua, "return tostring(getmetatable(_ENV)) .. type(string)"), "falsetable");
    // The context of a row is not that of the next one, also under another name
    CHECK_EQ(run(lua, "return ctx", std::string_view("A"), "ctx"), "A");
    CHECK_EQ(run(lua, "return tostring(ctx)", std::string_view("B"), "ctx2"), "nil");
    // Scripts in the cache keep running with the environment of their row
    for (int i = 0; i < 200; i++) {
        auto script = "return context + " + std::to_string(i % 70);
        CHECK_EQ(run(lua, script, std::to_string(i)), std::to_string(i + i % 70));
    }
}

void json_is_decoded_and_encoded() {
    auto lua = sandbox(Mode::Json);
    CHECK_EQ(run(lua, "return context.hello", std::string_view(R"({"hello":"world"})")), "\"world\"");
    CHECK_EQ(run(lua, "return context", std::string_view(R"({"hello":"world"})")), R"({"hello":"world"})");
    CHECK_EQ(run(lua, "return {context[1], 123}", std::string_view("[\"a\", 2]")), "[\"a\",123]");
    CHECK_EQ(run(lua, "return context[1] + context[2]", std::string_view("[1,2,-1]")), "3");
    CHECK_EQ(run(lua, "return context * -1", std::string_view("5")), "-5");
    CHECK_EQ(run(lua, "return context", std::string_view("null")), "null");
    CHECK_EQ(run(lua, "return"), "null");
    CHECK_EQ(run(lua, "return context + 1", "1"), "2");
    CHECK_EQ(error(lua, "return print"), "type 'function' is not supported by JSON.");
    CHECK(error(lua, "return 1", std::string_view("[1,")).find("unterminated") != std::string::npos);
    auto deep = std::string(100000, '[') + std::string(100000, ']');
    auto overflow = error(lua, "return type(context)", std::string_view(deep));
    CHECK(overflow.starts_with("[string \"dkjson.lua\"]:") && overflow.ends_with(": stack overflow"));
}

void long_scripts_yield_when_asked() {
    auto lua = sandbox();
    int asked = 0;
    lua.should_yield = [&asked] { return ++asked % 2 == 0; };
    auto step = lua.start("local n = 0 for i = 1, 1000000 do n = n + i end return n", {}, "context");
    int yields = 0;
    while (step.kind == Step::Yielded) {
        yields++;
        step = lua.resume();
    }
    CHECK(step.kind == Step::Done);
    CHECK_EQ(step.text, "500000500000");
    CHECK(yields > 10);
    // Coroutines of the script are not preempted: they would yield to the script
    lua.should_yield = [] { return true; };
    step = lua.start(R"(
        local co = coroutine.wrap(function() for i = 1, 100000 do end return "done" end)
        return co()
    )",
                     {}, "context");
    while (step.kind == Step::Yielded) step = lua.resume();
    CHECK_EQ(step.text, "done");
    // Nor where Lua cannot yield, e.g. in a function that table.sort calls
    step = lua.start(R"(
        local t = {3, 1, 2}
        table.sort(t, function(a, b) for i = 1, 30000 do end return a < b end)
        return table.concat(t, ",")
    )",
                     {}, "context");
    while (step.kind == Step::Yielded) step = lua.resume();
    CHECK_EQ(step.text, "1,2,3");
}

void memory_is_limited() {
    auto lua = sandbox();
    CHECK_EQ(error(lua, "local t = {} for i = 1, 1e9 do t[i] = ('x'):rep(1000) .. i end"), "not enough memory");
    CHECK_EQ(run(lua, "return 'after'"), "after");
}

/// A value of a row as text
std::string cell_text(const lua::Cell& cell) {
    if (const auto* boolean = std::get_if<bool>(&cell)) return *boolean ? "true" : "false";
    if (const auto* integer = std::get_if<int64_t>(&cell)) return std::to_string(*integer);
    if (const auto* number = std::get_if<double>(&cell)) return std::to_string(*number);
    if (const auto* text = std::get_if<std::string_view>(&cell)) return "'" + std::string(*text) + "'";
    return "NULL";
}

/// A sandbox for rows, and what its scripts emitted
struct Table {
    Sandbox lua;
    std::string rows;
    size_t count = 0;
    size_t batches = 0;

    explicit Table(std::string_view columns) : lua(open(columns)) {
        lua.on_row = [this](std::span<const lua::Cell> row) {
            count++;
            if (count > 10) return;
            for (size_t i = 0; i < row.size(); i++) rows += (i ? "," : "") + cell_text(row[i]);
            rows += ";";
        };
    }
    static Sandbox open(std::string_view columns) {
        auto parsed = lua::parse_columns(columns);
        CHECK(parsed);
        auto sandbox = Sandbox::create(Mode::Rows, *parsed);
        CHECK(sandbox);
        return std::move(*sandbox);
    }
    /// The rows of a script, which is `step`, or the message of its error
    std::string finish(Step step) {
        while (step.kind == Step::Batch || step.kind == Step::Yielded) {
            if (step.kind == Step::Batch) batches++;
            step = lua.resume();
        }
        if (step.kind == Step::Failed) return step.text;
        return std::exchange(rows, {});
    }
    std::string run(std::string_view script, const Value& context = {}) {
        return finish(lua.start(script, context, "context"));
    }
};

void columns_are_parsed() {
    auto columns = lua::parse_columns(
        " n BIGINT,\n\"my \"\"label\"\"\" varchar , Gr\xC3\xB6\xC3\x9F"
        "e double");
    CHECK(columns && columns->size() == 3);
    CHECK_EQ((*columns)[0].name, "n");
    CHECK((*columns)[0].type == lua::Type::BigInt);
    CHECK_EQ((*columns)[1].name, "my \"label\"");
    CHECK((*columns)[1].type == lua::Type::Varchar);
    CHECK_EQ((*columns)[2].name,
             "Gr\xC3\xB6\xC3\x9F"
             "e");
    auto message = [](std::string_view text) {
        auto parsed = lua::parse_columns(text);
        CHECK(!parsed);
        return parsed.error();
    };
    CHECK_EQ(message(""), "expected the name of a column at the end");
    CHECK_EQ(message("n bigint,"), "expected the name of a column at the end");
    CHECK_EQ(message("(n bigint)"), "expected the name of a column before (n bigint)");
    CHECK_EQ(message("n"), "the column n has no type");
    CHECK_EQ(message("\"n"), "the name \"n has no closing quote");
    CHECK_EQ(message("n bigint m bigint"), "expected a comma after the type of the column n, not m bigint");
    CHECK_EQ(message("n bigint, n double"), "the column n is there twice");
    CHECK(message("d date").starts_with("the type date of the column d is none of bool, "));
}

void rows_are_emitted() {
    Table table("b bool, i integer, d double, s varchar, j json");
    CHECK_EQ(table.run("emit { b = true, i = 1, d = 1, s = 'x', j = {1, {a = 2}} }"),
             "true,1,1.000000,'x','[1,{\"a\":2}]';");
    CHECK_EQ(table.run("emit {} emit { b = false, i = 2.0, s = 3 }"),
             "NULL,NULL,NULL,NULL,NULL;false,2,NULL,'3',NULL;");
    CHECK_EQ(table.run("emit { s = context } return"), "NULL,NULL,NULL,NULL,NULL;");
    CHECK_EQ(table.run("emit { s = context }", "c"), "NULL,NULL,NULL,'c',NULL;");
    // Errors name the column, and those that the script catches leave no part of a row
    CHECK_EQ(table.run("emit { i = 2.5 }"), "[string \"line\"]:1: emit: the column i is an integer, not 2.5");
    CHECK_EQ(table.run("emit { i = 'a' }"), "[string \"line\"]:1: emit: the column i is an integer, not a string");
    CHECK_EQ(table.run("emit { b = 1 }"), "[string \"line\"]:1: emit: the column b is a boolean, not 1");
    CHECK_EQ(table.run("emit { i = 1 << 31 }"),
             "[string \"line\"]:1: emit: the value 2147483648 of the column i is out of range");
    CHECK_EQ(table.run("emit { s = '\\255' }"), "[string \"line\"]:1: emit: the value of the column s is not UTF-8");
    CHECK_EQ(table.run("emit { x = 1 }"), "[string \"line\"]:1: emit: there is no column x");
    CHECK_EQ(table.run("emit { 1 }"), "[string \"line\"]:1: emit: there is no column 1");
    CHECK(table.run("emit(1)").find("table expected, got number") != std::string::npos);
    CHECK_EQ(table.run("emit({}, {})"), "[string \"line\"]:1: emit: takes one row, a table");
    CHECK_EQ(table.run("emit { j = print }"), "type 'function' is not supported by JSON.");
    CHECK_EQ(table.run("return { i = 1 }"), "a script adds its rows with emit, not with return");
    CHECK_EQ(table.run("pcall(emit, { b = true, i = 'a' }) emit { i = 4 }"), "NULL,4,NULL,NULL,NULL;");
    // A row whose JSON emits a row
    CHECK_EQ(table.run(R"(
        local value = setmetatable({}, {__tojson = function() emit { i = 1, s = "in" .. "ner" } return "0" end})
        emit { i = 2, s = "outer", j = value }
    )"),
             "NULL,1,NULL,'inner',NULL;NULL,2,NULL,'outer','0';");
}

void rows_come_in_batches() {
    Table table("n bigint, s varchar");
    auto many = std::to_string(3 * lua::BATCH_ROWS + 1);
    table.run("for i = 1, " + many + " do emit { n = i } end");
    CHECK_EQ(std::to_string(table.count), many);
    CHECK(table.batches == 3);
    // Large values make batches of few rows
    table.batches = 0;
    table.run("for i = 1, 8 do emit { s = ('x'):rep(600000) } end");
    CHECK(table.batches == 4);
    // Where the script cannot yield, the rows wait for the next call of emit that can
    table.batches = table.count = 0;
    table.rows.clear();
    table.run("(('x'):rep(5000)):gsub('x', function(x) emit { s = x } end) emit {}");
    CHECK(table.count == 5001 && table.batches == 1);
    table.run(
        "for i in coroutine.wrap(function() for i = 1, 5000 do emit { n = i } coroutine.yield(i) end end) do end");
    CHECK(table.count == 10001);
    CHECK(table.run("coroutine.wrap(function() while true do emit { s = ('x'):rep(10000) } end end)()")
              .ends_with("emit: too many rows in a coroutine or a function that Lua calls from C"));
    // The host gets its thread back also from scripts that emit
    Table busy("n bigint");
    busy.lua.should_yield = [] { return true; };
    busy.run("for i = 1, 5000 do emit { n = i } end");
    CHECK(busy.count == 5000 && busy.batches == 2);
}

void scripts_have_rows() {
    Table table("s varchar");
    lua::Named row[] = {
        {"id", int64_t{7}},
        {"ok", true},
        {"x", 0.5},
        {"name", std::string_view("Ada")},
        {"tags", lua::JsonText{"[1, 2]"}},
        {"none", {}},
    };
    auto script =
        "emit { s = r.id + r.tags[2] .. ' ' .. tostring(r.ok) .. ' ' .. r.x .. ' ' .. r.name .. ' ' .. "
        "tostring(r.none) .. ' ' .. tostring(context) }";
    CHECK_EQ(table.finish(table.lua.start_with_row(script, row, "r")), "'9 true 0.5 Ada nil nil';");
    lua::Named invalid[] = {{"tags", lua::JsonText{"[1"}}};
    CHECK(table.finish(table.lua.start_with_row("", invalid, "r")).find("unterminated") != std::string::npos);
    lua::Named globals[] = {{"part", int64_t{2}}, {"parts", int64_t{3}}};
    CHECK_EQ(table.finish(table.lua.start("emit { s = part .. '/' .. parts }", globals)), "'2/3';");
    // Only the sandbox for rows has emit
    auto scalar = sandbox();
    CHECK_EQ(run(scalar, "return type(emit)"), "nil");
}

void utf8_is_checked() {
    CHECK(lua::is_utf8("abc"));
    CHECK(lua::is_utf8("\xC3\xA4\xE2\x82\xAC\xF0\x9F\x98\x80"));
    CHECK(!lua::is_utf8("\xFF"));
    CHECK(!lua::is_utf8("\xC3"));
    CHECK(!lua::is_utf8("\xC0\x80"));
    CHECK(!lua::is_utf8("\xED\xA0\x80"));
    CHECK(!lua::is_utf8("\xF4\x90\x80\x80"));
}

}  // namespace

int main() {
    results_are_text();
    contexts_are_strings();
    errors_have_the_messages_of_lua();
    sandbox_has_only_safe_libraries();
    rows_have_their_own_globals();
    json_is_decoded_and_encoded();
    long_scripts_yield_when_asked();
    memory_is_limited();
    columns_are_parsed();
    rows_are_emitted();
    rows_come_in_batches();
    scripts_have_rows();
    utf8_is_checked();
    std::puts("passed");
}
