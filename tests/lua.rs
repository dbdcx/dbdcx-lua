//! The tests of the extension lua of DuckDB (test/sql/*.test), and those of what is new here, through `dbdcx-driver`.
//! A test of DuckDB is a query; here it is a call with the same arguments, constants or columns of one batch. The
//! driver binds them to the parameters, which are Varchar and JSON, so numbers are text here.

use std::sync::{Arc, LazyLock};

use dbdcx::arrow_array::cast::AsArray;
use dbdcx::arrow_array::{Array, ArrayRef, Date32Array, Int32Array, RecordBatch, RecordBatchOptions, StringArray};
use dbdcx::arrow_ipc::writer::StreamWriter;
use dbdcx::arrow_schema::{DataType, Field, Schema};
use dbdcx_driver::{Argument, Call, Extension, Kind};

static EXTENSION: LazyLock<Extension> = LazyLock::new(|| {
    let path = std::env::var_os("LUA_WASM").expect("LUA_WASM is set by bazel test");
    Extension::load_file(path).unwrap()
});

/// An argument of a call: a constant, or a column with a value for each row.
enum Arg {
    Constant(Argument),
    Column(ArrayRef),
}

fn column(array: impl Array + 'static) -> Arg {
    Arg::Column(Arc::new(array))
}

fn text(value: &str) -> Arg {
    Arg::Constant(Argument::Text(value.into()))
}

fn null() -> Arg {
    Arg::Constant(Argument::Null)
}

fn texts(values: &[Option<&str>]) -> Arg {
    column(StringArray::from(values.to_vec()))
}

/// The integers of `range(0, 5)` as text, NULL below `null_below`.
fn range(null_below: i64) -> Arg {
    column(StringArray::from_iter(
        (0..5).map(|i| (i >= null_below).then(|| i.to_string())),
    ))
}

type Results = Result<Vec<Option<String>>, String>;

/// Calls a function on a batch of this many rows. The columns must follow each other: they are the batch.
fn call_rows(function: &str, rows: usize, arguments: Vec<Arg>) -> Results {
    let columns: Vec<ArrayRef> = arguments
        .iter()
        .filter_map(|argument| match argument {
            Arg::Column(values) => Some(values.clone()),
            Arg::Constant(_) => None,
        })
        .collect();
    let rows = columns.first().map_or(rows, |values| values.len());
    let fields: Vec<Field> = (columns.iter().enumerate())
        .map(|(index, values)| Field::new(format!("c{index}"), values.data_type().clone(), true))
        .collect();
    let schema = Arc::new(Schema::new(fields));
    let options = RecordBatchOptions::new().with_row_count(Some(rows));
    let batch = RecordBatch::try_new_with_options(schema.clone(), columns, &options).unwrap();
    let mut bytes = vec![];
    let mut writer = StreamWriter::try_new(&mut bytes, &schema).unwrap();
    writer.write(&batch).unwrap();
    writer.finish().unwrap();
    drop(writer);

    let mut call = Call::new(Kind::Scalar, function);
    let mut input = Some(Argument::Input(bytes));
    let mut after_columns = false;
    for argument in arguments {
        match argument {
            Arg::Constant(value) => {
                after_columns |= input.is_none();
                call.arguments.push(value);
            }
            Arg::Column(_) => {
                assert!(!after_columns, "the columns must follow each other");
                if let Some(input) = input.take() {
                    call.arguments.push(input);
                }
            }
        }
    }
    // Without columns, the batch has only rows
    call.arguments.extend(input);
    let output = EXTENSION.run(&call, &()).map_err(|error| error.0)?;
    let batch = output.one_batch().unwrap();
    assert_eq!(batch.num_rows(), rows);
    let results = batch.column(0).as_string::<i32>();
    Ok(results.iter().map(|value| value.map(str::to_owned)).collect())
}

fn lua(arguments: Vec<Arg>) -> Results {
    call_rows("lua", 1, arguments)
}

fn lua_json(arguments: Vec<Arg>) -> Results {
    call_rows("lua_json", 1, arguments)
}

fn ok(values: &[Option<&str>]) -> Results {
    Ok(values.iter().map(|value| value.map(str::to_owned)).collect())
}

fn one(value: &str) -> Results {
    ok(&[Some(value)])
}

fn some<'a>(values: &[&'a str]) -> Vec<Option<&'a str>> {
    values.iter().copied().map(Some).collect()
}

#[track_caller]
fn assert_error(results: Results, message: &str) {
    match results {
        Ok(values) => panic!("{values:?}, not an error with {message}"),
        Err(error) => assert!(error.contains(message), "{error}, not {message}"),
    }
}

// test/sql/lua.test

#[test]
fn scripts() {
    assert_eq!(lua(vec![text("return 1 + 2")]), one("3"));
    assert_eq!(lua(vec![text(r#"return "aa" .. "bb""#)]), one("aabb"));
    assert_eq!(lua(vec![text("return _VERSION")]), one("Lua 5.5"));
    assert_eq!(lua(vec![text("return 1 > 2")]), one("false"));
    assert_eq!(lua(vec![text("return 1 < 2")]), one("true"));
    assert_error(
        lua(vec![text("1 < 2")]),
        r#"Lua Error: [string "line"]:1: unexpected symbol near '1'"#,
    );
    assert_error(
        lua(vec![text("aaa")]),
        r#"Lua Error: [string "line"]:1: syntax error near <eof>"#,
    );
    assert_error(lua(vec![text("error({})")]), "Lua Error: Unknown type: table");
    let abc = vec![Some("abc"); 5];
    assert_eq!(call_rows("lua", 5, vec![text(r#"return "abc""#)]), ok(&abc));
    let scripts: Vec<String> = (0..5).map(|i| format!(r#"return "abc{i}""#)).collect();
    let scripts: Vec<Option<&str>> = scripts.iter().map(|script| Some(script.as_str())).collect();
    assert_eq!(
        lua(vec![texts(&scripts)]),
        ok(&some(&["abc0", "abc1", "abc2", "abc3", "abc4"]))
    );
    let nulls = [&scripts[..3], &[None, None]].concat();
    assert_eq!(
        lua(vec![texts(&nulls)]),
        ok(&[Some("abc0"), Some("abc1"), Some("abc2"), None, None])
    );
    assert_eq!(
        lua(vec![text(
            r#"function fn() return "Can not serialize function" end; return fn"#
        )]),
        one("Unknown type: function")
    );
    let scripts = [
        Some(r#"return "A" .. "B""#),
        None,
        Some("return true"),
        Some("return false"),
    ];
    assert_eq!(
        lua(vec![texts(&[&scripts[..], &[Some("return -1")]].concat())]),
        ok(&[Some("AB"), None, Some("true"), Some("false"), Some("-1")])
    );
    assert_error(
        lua(vec![texts(&[&scripts[..], &[Some("invalid")]].concat())]),
        r#"Lua Error: [string "line"]:1: syntax error near <eof>"#,
    );
}

// test/sql/lua_integer.test, with the numbers as text: the context is Varchar, to which SQL does not cast numbers
// (docs/lua.md, Types of the context)

#[test]
fn numbers_as_text() {
    let context = |value: &str| lua(vec![text("return context"), text(value)]);
    assert_eq!(context("5"), one("5"));
    assert_eq!(context("5.0"), one("5.0"));
    assert_eq!(context("-5"), one("-5"));
    assert_error(
        lua(vec![text("++++"), text("5")]),
        r#"Lua Error: [string "line"]:1: unexpected symbol near '+'"#,
    );
    assert_eq!(lua(vec![text(r#"return "aa" .. context"#), text("100")]), one("aa100"));
    // Lua takes strings that are numbers in arithmetic
    assert_eq!(lua(vec![text("return context + 1"), text("5")]), one("6"));
    assert_eq!(lua(vec![text("return context * 1.0"), text("5")]), one("5.0"));
    assert_eq!(lua(vec![text("return abc"), text("5"), text("abc")]), one("5"));
    assert_eq!(lua(vec![text("return abc"), text("5"), text("abc2")]), one("nil"));
    // Every string is true, also false
    let branch = r#"if context then return "a" else return "b" end"#;
    assert_eq!(lua(vec![text(branch), text("true")]), one("a"));
    assert_eq!(lua(vec![text(branch), text("false")]), one("a"));
    assert_eq!(lua(vec![text(branch), null()]), one("b"));
    assert_eq!(
        lua(vec![text(r#"return "abc" .. context"#), range(0)]),
        ok(&some(&["abc0", "abc1", "abc2", "abc3", "abc4"]))
    );
    assert_eq!(lua(vec![null(), range(0)]), ok(&[None; 5]));
    let branch = r#"if context == nil then return "a" else return "b" end"#;
    assert_eq!(lua(vec![text(branch), range(3)]), ok(&some(&["a", "a", "a", "b", "b"])));
}

#[test]
fn arguments_of_other_types_are_rejected() {
    // DuckDB has overloads of lua for numbers and booleans; here the call does not bind
    let rejected = |function: &str, arguments: Vec<Arg>, message: &str| {
        assert_error(call_rows(function, 1, arguments), message);
    };
    let context = |value: Argument| vec![text("return context"), Arg::Constant(value)];
    let message = |given: &str| format!("argument 2 of lua, context, is {given} and not Utf8");
    rejected("lua", context(Argument::Integer(5)), &message("Int64"));
    rejected("lua", context(Argument::Float(5.0)), &message("Float64"));
    rejected("lua", context(Argument::Boolean(true)), &message("Boolean"));
    let date = Argument::Constant(Arc::new(Date32Array::from(vec![0])));
    rejected("lua", context(date), &message("Date32"));
    let integers = vec![text("return context"), column(Int32Array::from(vec![1, 2]))];
    rejected("lua", integers, &message("Int32"));
    let script = vec![Arg::Constant(Argument::Integer(1))];
    rejected("lua", script, "argument 1 of lua, script, is Int64 and not Utf8");
    let json = vec![text("return context"), Arg::Constant(Argument::Integer(1))];
    rejected(
        "lua_json",
        json,
        "argument 2 of lua_json, context, is Int64 and not Utf8",
    );
}

// test/sql/lua_varchar.test

#[test]
fn strings() {
    assert_eq!(lua(vec![null(), text("abc")]), ok(&[None]));
    // Left out, the context is NULL
    assert_eq!(lua(vec![text("return context == nil")]), one("true"));
    assert_eq!(lua(vec![text("return context"), text("abc")]), one("abc"));
    assert_eq!(lua(vec![text(r#"return "aa" .. context"#), text("cc")]), one("aacc"));
    assert_eq!(lua(vec![text("return 1 > 2"), text("")]), one("false"));
    assert_eq!(lua(vec![text("return 1 < 2"), text("nulllllll")]), one("true"));
    assert_eq!(lua(vec![text("return 1 < 2"), text("NULL")]), one("true"));
    assert_error(
        lua(vec![text("1 < 2"), text("abcdefghijkl")]),
        r#"Lua Error: [string "line"]:1: unexpected symbol near '1'"#,
    );
    assert_error(
        lua(vec![text("aaa"), text("abcdef")]),
        r#"Lua Error: [string "line"]:1: syntax error near <eof>"#,
    );
    let numbers = some(&["0", "1", "2", "3", "4"]);
    assert_eq!(
        lua(vec![text(r#"return "abc" .. context"#), texts(&numbers)]),
        ok(&some(&["abc0", "abc1", "abc2", "abc3", "abc4"]))
    );
    let script = Some(r#"return context == "4""#);
    assert_eq!(
        lua(vec![texts(&[None, None, None, script, script]), texts(&numbers)]),
        ok(&[None, None, None, Some("false"), Some("true")])
    );
    let numbers = [None, None, None, Some("3"), Some("4")];
    assert_eq!(
        lua(vec![text("return context == nil"), texts(&numbers)]),
        ok(&some(&["true", "true", "true", "false", "false"]))
    );
}

// test/sql/lua_varchar_context.test

#[test]
fn names_of_the_context() {
    assert_eq!(lua(vec![text("return context"), text("abc"), text("ctx")]), one("nil"));
    assert_eq!(lua(vec![text("return ctx"), text("abc"), text("ctx")]), one("abc"));
    let all = |scripts: [&str; 3]| {
        lua(vec![
            texts(&scripts.map(Some)),
            texts(&some(&["A", "B", "C"])),
            texts(&some(&["ctx", "ctx2", "ctx3"])),
        ])
    };
    let script = "return tostring(ctx) .. tostring(ctx2) .. tostring(ctx3)";
    assert_eq!(all([script; 3]), ok(&some(&["Anilnil", "nilBnil", "nilnilC"])));
    let rotated = [
        script,
        "return tostring(ctx2) .. tostring(ctx3) .. tostring(ctx)",
        "return tostring(ctx3) .. tostring(ctx) .. tostring(ctx2)",
    ];
    assert_eq!(all(rotated), ok(&some(&["Anilnil", "Bnilnil", "Cnilnil"])));
    // With another space, so that the script is compiled again
    let spaced = [
        script,
        "return tostring(ctx)  .. tostring(ctx2) .. tostring(ctx3)",
        script,
    ];
    assert_eq!(all(spaced), ok(&some(&["Anilnil", "nilBnil", "nilnilC"])));
}

// test/sql/lua_json.test

#[test]
fn json() {
    let hello = || text(r#"{"hello":"world"}"#);
    assert_error(
        lua_json(vec![text("aaa"), hello()]),
        r#"Lua Error: [string "line"]:1: syntax error near <eof>"#,
    );
    assert_eq!(
        lua_json(vec![text(r#"return context["hello"]"#), hello()]),
        one(r#""world""#)
    );
    assert_eq!(lua_json(vec![null(), hello()]), ok(&[None]));
    assert_eq!(
        lua_json(vec![text("return context"), hello()]),
        one(r#"{"hello":"world"}"#)
    );
    assert_error(
        lua_json(vec![
            text(r#"function fn() return "Can not serialize function" end; return fn"#),
            hello(),
        ]),
        "type 'function' is not supported by JSON.",
    );
    assert_eq!(
        lua_json(vec![text(r#"return {context["hello"], 123}"#), hello()]),
        one(r#"["world",123]"#)
    );
    assert_eq!(
        lua_json(vec![text("return context[1] + context[2]"), text("[1,2,-1]")]),
        one("3")
    );
    assert_eq!(lua_json(vec![text("return context * -1"), text("5")]), one("-5"));
    assert_eq!(
        lua_json(vec![text("return context"), text(r#""aaa""#)]),
        one(r#""aaa""#)
    );
    assert_eq!(
        lua_json(vec![text("return context_abc"), text(r#""aaa""#), text("context_abc")]),
        one(r#""aaa""#)
    );
    let numbers = some(&["0", "1", "2", "3", "4"]);
    let concatenate = || text(r#"return "abc" .. context"#);
    assert_eq!(
        lua_json(vec![concatenate(), texts(&numbers)]),
        ok(&some(&[
            r#""abc0""#,
            r#""abc1""#,
            r#""abc2""#,
            r#""abc3""#,
            r#""abc4""#
        ]))
    );
    assert_error(
        lua_json(vec![concatenate(), texts(&[None, None, None, Some("3"), Some("4")])]),
        r#"Lua Error: [string "line"]:1: attempt to concatenate a nil value (global 'context')"#,
    );
    // Valid JSON, too deep for dkjson. DuckDB has the line 572 in the message, where its stack was full; this stack
    // has a few more values below dkjson, and it is full at another call
    let deep = "[".repeat(100_000) + &"]".repeat(100_000);
    let overflow = lua_json(vec![text("return type(context)"), text(&deep)]).unwrap_err();
    assert!(overflow.contains(r#"Lua Error: [string "dkjson.lua"]:"#), "{overflow}");
    assert!(overflow.ends_with(": stack overflow"), "{overflow}");
    // DuckDB casts the integers to JSON, which is text
    let script = Some("return context == 1");
    assert_eq!(
        lua_json(vec![texts(&[script, script, script, None, None]), range(0)]),
        ok(&[Some("false"), Some("true"), Some("false"), None, None])
    );
}

// What is new here

#[test]
fn sandbox() {
    for library in ["io", "os", "package", "require", "debug", "dofile", "loadfile"] {
        assert_eq!(lua(vec![text(&format!("return type({library})"))]), one("nil"));
    }
    assert_eq!(lua(vec![text("return load('return 1 + 1')()")]), one("2"));
    assert_eq!(lua(vec![text("return string.format('%5.2f', math.pi)")]), one(" 3.14"));
    // Every row has globals of its own
    assert_eq!(
        lua(vec![texts(&some(&["x = 1 return x", "return tostring(x)"]))]),
        ok(&some(&["1", "nil"]))
    );
    assert_error(
        lua(vec![text("local t = {} while true do t[#t + 1] = ('x'):rep(1000) end")]),
        "Lua Error: not enough memory",
    );
}

#[test]
fn text_that_is_not_utf8() {
    assert_error(
        lua(vec![text(r#"return "\255""#)]),
        "the result of the script is not UTF-8",
    );
    assert_error(lua(vec![text("error('\\255', 0)")]), "Lua Error: \u{fffd}");
}

#[test]
fn evaluators_in_parallel() {
    // Batches of an input stream are morsels, which workers on several instances evaluate
    let schema = Arc::new(Schema::new(vec![Field::new("c0", DataType::Utf8, true)]));
    let mut bytes = vec![];
    let mut writer = StreamWriter::try_new(&mut bytes, &schema).unwrap();
    for batch in 0..8 {
        let numbers = StringArray::from_iter_values((batch * 1000..(batch + 1) * 1000).map(|i: i64| i.to_string()));
        writer
            .write(&RecordBatch::try_new(schema.clone(), vec![Arc::new(numbers)]).unwrap())
            .unwrap();
    }
    writer.finish().unwrap();
    drop(writer);
    let mut call = Call::new(Kind::Scalar, "lua");
    call.arguments
        .push(Argument::Text("x = (x or 0) + context return x * 2".into()));
    call.arguments.push(Argument::Input(bytes));
    call.parallelism = 4;
    let output = EXTENSION.run(&call, &()).unwrap();
    let mut results: Vec<i64> = (output.batches().unwrap().iter())
        .flat_map(|batch| {
            let values = batch.column(0).as_string::<i32>();
            values
                .iter()
                .map(|value| value.unwrap().parse().unwrap())
                .collect::<Vec<i64>>()
        })
        .collect();
    results.sort_unstable();
    assert_eq!(results, (0..8000).map(|i| i * 2).collect::<Vec<_>>());
}
