# lua

A [dbdcx](https://github.com/dbdcx/dbdc-extension-sdk) extension that runs Lua scripts in queries. It is a port of the
community extension [lua](https://github.com/isaacbrodsky/duckdb-lua) of DuckDB, with the same functions, arguments and
messages, Lua 5.5 and dkjson for JSON:

```sql
SELECT lua('return "Hello " .. context', 'World');            -- Hello World
SELECT lua('return n * 2', x, 'n') FROM t;                     -- each row, with x as the global n
SELECT lua_json('return {context.a, 123}', '{"a": "b"}');      -- ["b",123]
```

The table functions `lua_table` and `lua_each` are new here: their scripts emit rows.

## Functions

`lua(script, context, name)` runs the script and returns what it returns as Varchar. `lua_json(script, context, name)`
decodes the context from JSON, runs the script and returns its result encoded as JSON. Every argument can be a constant
or a column.

| Argument | |
| --- | --- |
| `script` | The Lua script, a chunk: `return` gives its result. NULL returns NULL |
| `context` | Optional. The global `context` of the script; nil if NULL or left out |
| `name` | Optional. Another name for the global of the context, e.g. `ctx`; `context` if NULL or left out |

Each row runs the script on its own: globals that the script sets, and the context, are gone in the next row.

### Results of lua

The first value that the script returns, as text:

| Lua | Varchar |
| --- | --- |
| nil, or no value | `nil` |
| A string | The string, which must be UTF-8 |
| A number | As `tostring` writes it: `3`, `5.0`, `0.1`, `9007199254740992.0` |
| true, false | `true`, `false` |
| A table, a function, a coroutine | `Unknown type: ` and the type, e.g. `Unknown type: table` |

### JSON

`lua_json` decodes the context with [dkjson](https://dkolf.de/dkjson-lua/) 2.8: objects and arrays are tables, null is
nil. It encodes the first result with dkjson: nil is `null`, a table is an array if its keys are 1 to n and an object
otherwise. Functions and coroutines cannot be encoded: `type 'function' is not supported by JSON.`

### Rows of a script: lua_table

`lua_table(script, columns, context, name, parts)` returns the rows that the script emits:

```sql
SELECT * FROM lua_table('
  for i = 1, tonumber(context) do
    emit { n = i, square = i * i, label = "row " .. i }
  end
', 'n bigint, square bigint, label varchar', '5');
```

| Argument | |
| --- | --- |
| `script` | The Lua script. It runs once, or once for each part |
| `columns` | The columns of the rows: names with types, separated by commas |
| `context`, `name` | Optional. As for `lua` |
| `parts` | Optional. How many times the script runs, 1 if NULL or left out |

`emit` takes a row, a table with the values by the names of their columns. A column that the row does not have, or nil,
is NULL; a field that is no column is an error. A script returns nothing: a value is an error, so that
`return {...}` does not look like no rows.

The query is planned without running the script, so `columns` declares the result. Names are as written, without folding
their case, and those that are no identifiers are in double quotes: `"my label" varchar`. The types are those of the
manifest for which Lua has values:

| Type | Lua |
| --- | --- |
| `bool`, `boolean` | true, false |
| `smallint`, `integer`, `int`, `bigint` | An integer, or a float with the value of one, e.g. `2.0`, in the range of the type |
| `float`, `double` | A number |
| `varchar`, `text` | A string, which must be UTF-8, or a number, as `tostring` writes it |
| `json` | Any value that dkjson encodes |

Other values are errors, e.g. `emit: the column n is an integer, not 2.5`. Dates and decimals are cast in SQL from
Varchar.

With `parts`, the script runs that many times, with the globals `part`, from 1, and `parts`. Workers of the host share
the parts, on several threads if it has them, so the rows have no order:

```sql
SELECT count(*) FROM lua_table('
  for i = part, 10000000, parts do emit { n = i } end
', 'n bigint', NULL, NULL, 16);
```

### Rows for each row of a table: lua_each

`lua_each(script, columns, input, name)` runs the script for each row of a table, and returns the rows that it emits,
any number for each:

```sql
SELECT * FROM lua_each('
  for word in context.text:gmatch("%a+") do emit { id = context.id, word = word } end
', 'id bigint, word varchar', TABLE(SELECT id, text FROM documents));
```

The script has the row as the global `context`, or that of `name`: a table with the values by the names of the columns.
Booleans, integers, floats and Varchar are those of Lua, JSON is decoded, and NULL is nil. Other types, e.g. Date and
Numeric, fail the call and must be cast. `columns` and `emit` are as for `lua_table`; only what the script emits is in
the result, not the row. Workers share the batches of the input, so the rows have no order, and a script cannot add up
the rows of the input: SQL does that.

### Types of the context

The manifest declares the context of `lua` as Varchar and that of `lua_json` as JSON, as a function has one signature.
Hosts bind calls to it as SQL does: the context is text, and a number, a boolean or a date must be cast to Varchar,
e.g. `lua('return context + 1', x::VARCHAR)`; a call with another type does not bind. Lua takes strings that are
numbers in arithmetic, so `return context + 1` is `6` for `'5'`; but `if context` is true also for `'false'`, and
`math.type` is nil.

## Errors

An error of a script fails the call with `Lua Error: ` and the message of Lua, e.g.
`Lua Error: [string "line"]:1: syntax error near <eof>`, as in DuckDB. An error value that is not a string or a number
is its type, `Lua Error: Unknown type: table`. Bytes of a message that are not UTF-8 become U+FFFD. A result that is not
UTF-8 fails the call: `the result of the script is not UTF-8`.

## Sandbox

Scripts have the libraries base, coroutine, math, string, table and utf8 of Lua 5.5. They do not have io, os, package
and `require`, or debug, nor `dofile` and `loadfile` of base. `load` takes only text: binary chunks can crash Lua.
`print` writes to the standard output of the instance, which hosts may drop.

The Lua states of an instance have at most 48 MiB of memory together. A script that needs more fails with
`Lua Error: not enough memory`. The module has 64 MiB, the default limit of hosts.

Every evaluator, or worker of a table function, has a Lua state, in which it runs the scripts of its rows one after the other, each in an
environment of its own, whose `_G` is the environment and whose metatable gives the globals of the state. The tables of
the libraries are those of the state: a script that changes them, e.g. `string.trim = ...`, changes them for the next
rows of the evaluator. So do chunks that `load` compiles without an environment, which have the globals of the state.
The state keeps up to 64 scripts compiled.

A script runs as a coroutine of the state. Every 10000 instructions it asks the host whether it wants its thread back,
and yields if so. The call goes on when the host resumes it, so long scripts do not hold a thread, also in browsers,
which cannot preempt. Coroutines of the script, and functions that Lua calls from C, e.g. the comparison of
`table.sort`, do not yield. `emit` yields, too, when there are 2048 rows or 1 MiB of them, so that the host gets a
batch. Where it cannot yield, e.g. in a function that `string.gsub` calls, the rows wait for the next `emit` that can, at
most 8 MiB of them. There is no limit on instructions, as in DuckDB; a host may end a call that takes too long.

## Differences from DuckDB

- **One signature.** DuckDB has overloads of `lua` for Varchar, the integers, the floats and Boolean; here the context
  is Varchar, to which other types must be cast (Types of the context).
- **Globals.** DuckDB runs the rows of a vector, up to 2048, in one Lua state: globals of a script are there in the next
  row, except the context. Here every row has an environment of its own.
- **Sandbox.** DuckDB opens every library of Lua, with io, os and package. Here scripts have the safe ones, at most
  48 MiB of memory, and yield to the host.
- **Positions in dkjson.** Where the stack of Lua is full differs by a few values, so the line in a message such as
  `[string "dkjson.lua"]:572: stack overflow` may be another one.
- **UTF-8.** A result that is not UTF-8 is an error; DuckDB returns the bytes.

## How Lua runs in WebAssembly

Lua raises errors with `longjmp` to the `setjmp` of the protected call. wasi-sdk has them with the exception handling of
WebAssembly: Lua's C sources are compiled with `-mllvm -wasm-enable-sjlj` and linked with libsetjmp
(`bazel/lua.BUILD`), so `setjmp` is a block that catches what `longjmp` throws. The instructions are those with exnref
(`-wasm-use-legacy-eh=false`), which Wasmtime runs by default, and Chromium, Firefox and WebKit too; Wasmtime does not
run the legacy ones. The C++ of the extension has no exceptions: it runs Lua only in protected calls and coroutines, where errors end.

## Build and test

```
bazel build -c opt //:lua   # bazel-bin/lua.wasm
bazel test //...
```

- `lua_test` runs the tests of the extension of DuckDB (`test/sql/*.test`), those of numbers with the numbers as text,
  and those of what is new here, on `dbdcx-driver`, which binds the calls to the types of the parameters.
- `unit_test` runs the sandbox natively, with the address and undefined behavior sanitizers: yields, memory, UTF-8, the
  columns and rows of the table functions.
- `browser_test_chromium`, `browser_test_firefox` and `browser_test_webkit` run the functions in browsers, on rows of
  arguments, and `lua_table`, on the browser test host of the SDK, which has no table inputs for `lua_each`.
- `hyper_test_chromium` runs SQL on the extension in Hyper ([tests/hyper](../tests/hyper)), with the hyperdb-wasm
  of the SDK.
- `clang_format_test`, `rustfmt_test` and `clippy_test` check the code. `bazel run @dbdcx//bazel:clang_format` and
  `bazel run @dbdcx//bazel:rustfmt` format it.

The extension is in C++ (`src/lua.cc`, the functions; `src/script.cc`, the sandbox; `src/columns.cc`, the argument `columns`). `dbdcx_cc` builds it with
wasi-sdk, whose toolchains the SDK registers. The tests are in Rust, so `MODULE.bazel` has the Rust toolchain of the SDK.

Keep the SDK commit in `MODULE.bazel`, `.github/workflows/build.yml` and `.github/workflows/release.yml` in sync.
To build against a local checkout, add this to `.bazelrc.user`, which git ignores:

```
common --override_module=dbdcx=/absolute/path/to/dbdc-extension-sdk
```

## Credits

The functions, their tests and the messages are those of [duckdb-lua](https://github.com/isaacbrodsky/duckdb-lua) by
Isaac Brodsky, MIT License.

[dkjson](https://dkolf.de/dkjson-lua/) is by David Heiko Kolf, MIT License; its notice is in the module, which the
extension carries as it is.

The logo is [that of Lua](https://www.lua.org/images/), Copyright © 1998 Lua.org, graphic design by Alexandre
Nakonechnyj. The monochrome version is adapted from it.

The extension contains [Lua](https://www.lua.org) 5.5.0:

```
Copyright (C) 1994-2025 Lua.org, PUC-Rio.

Permission is hereby granted, free of charge, to any person obtaining
a copy of this software and associated documentation files (the
"Software"), to deal in the Software without restriction, including
without limitation the rights to use, copy, modify, merge, publish,
distribute, sublicense, and/or sell copies of the Software, and to
permit persons to whom the Software is furnished to do so, subject to
the following conditions:

The above copyright notice and this permission notice shall be
included in all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
```
