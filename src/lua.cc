// The scalar functions lua and lua_json: each row runs a Lua script, with a value of the row as its context.

#include <optional>
#include <string>
#include <string_view>

#include "dbdcx/functions.h"
#include "src/script.h"

using namespace dbdcx;

namespace {

/// The values of an argument for a batch: NULL if there are none.
struct Column {
    const ArrowArrayView* values = nullptr;
    ArrowType type = NANOARROW_TYPE_NA;
};

/// The values of an argument for the rows of a batch: a column of the batch, or a constant of the metadata.
class Argument {
   public:
    /// That at this position of the call; NULL if the call has none.
    static Result<Argument> of(const Metadata& metadata, size_t position) {
        Argument argument;
        const auto* arguments = metadata.root()->arguments();
        if (!arguments || position >= arguments->size()) return argument;
        const auto* scalar = arguments->Get(static_cast<flatbuffers::uoffset_t>(position))->data_as_ScalarArgument();
        if (!scalar) return fail("argument " + std::to_string(position + 1) + " is no scalar");
        if (scalar->source() == functions::ArgumentSource::Input) {
            argument.index_ = scalar->field_index();
            return argument;
        }
        const auto* stream = metadata.root()->scalar_arguments();
        if (!scalar->value_available() || !stream) {
            return fail("argument " + std::to_string(position + 1) + " has no value");
        }
        const auto& bytes = metadata.bytes();
        auto constants = Array::from_stream(bytes.slice(stream->data() - bytes.data(), stream->size()));
        if (!constants) return std::unexpected(std::move(constants.error()));
        if (scalar->field() >= constants->columns()) {
            return fail("argument " + std::to_string(position + 1) + " has no value");
        }
        argument.constants_ = std::move(*constants);
        argument.index_ = scalar->field();
        return argument;
    }

    /// Its values for this batch; none for NULL. The value of a row is at `row(row)`.
    Result<Column> values(const Array& batch) const {
        if (index_ < 0) return Column();
        const Array& values = constants_ ? *constants_ : batch;
        if (index_ >= values.columns()) return fail("the batch has no column " + std::to_string(index_));
        // The type of the values, which their view has only for storage, e.g. int32 for date32
        ArrowSchemaView schema;
        ArrowError error;
        if (ArrowSchemaViewInit(&schema, values.schema()->children[index_], &error) != NANOARROW_OK) {
            return fail(error.message);
        }
        return Column{values.column(index_), schema.type};
    }

    int64_t row(int64_t row) const { return constants_ ? 0 : row; }

   private:
    std::optional<Array> constants_;
    int64_t index_ = -1;
};

bool is_null(const Column& column, int64_t row) {
    return column.type == NANOARROW_TYPE_NA || ArrowArrayViewIsNull(column.values, row);
}

/// A string of a row; none for NULL.
Result<std::optional<std::string_view>> text(const Column& column, int64_t row, std::string_view what) {
    if (is_null(column, row)) return std::nullopt;
    const auto* values = column.values;
    switch (column.type) {
        case NANOARROW_TYPE_STRING:
        case NANOARROW_TYPE_LARGE_STRING: {
            auto view = ArrowArrayViewGetStringUnsafe(values, row);
            return std::string_view(view.data, static_cast<size_t>(view.size_bytes));
        }
        default:
            return fail(std::string(what) + " is no VARCHAR but " + ArrowTypeString(column.type));
    }
}

/// The value of a row as Lua gets it. Integers stay integers, except the unsigned ones of 64 bits, which are numbers as
/// in DuckDB.
Result<lua::Value> value(const Column& column, int64_t row) {
    if (is_null(column, row)) return std::monostate();
    const auto* values = column.values;
    switch (column.type) {
        case NANOARROW_TYPE_BOOL:
            return ArrowArrayViewGetIntUnsafe(values, row) != 0;
        case NANOARROW_TYPE_INT8:
        case NANOARROW_TYPE_INT16:
        case NANOARROW_TYPE_INT32:
        case NANOARROW_TYPE_INT64:
        case NANOARROW_TYPE_UINT8:
        case NANOARROW_TYPE_UINT16:
        case NANOARROW_TYPE_UINT32:
            return ArrowArrayViewGetIntUnsafe(values, row);
        case NANOARROW_TYPE_UINT64:
            return static_cast<double>(ArrowArrayViewGetUIntUnsafe(values, row));
        case NANOARROW_TYPE_FLOAT:
        case NANOARROW_TYPE_DOUBLE:
            return ArrowArrayViewGetDoubleUnsafe(values, row);
        case NANOARROW_TYPE_STRING:
        case NANOARROW_TYPE_LARGE_STRING:
        case NANOARROW_TYPE_BINARY:
        case NANOARROW_TYPE_LARGE_BINARY: {
            auto view = ArrowArrayViewGetBytesUnsafe(values, row);
            return std::string_view(view.data.as_char, static_cast<size_t>(view.size_bytes));
        }
        default:
            return fail(std::string("the context is ") + ArrowTypeString(column.type) +
                        ", which Lua does not get: cast it to VARCHAR");
    }
}

/// lua(script, context, name) and lua_json(script, context, name). An evaluator has a Lua state, which runs the
/// script of each row in an environment of its own, with the context as the global `name`, by default `context`.
template <lua::Mode MODE> struct Lua : ScalarFunction {
    static Future<Description> describe_call(const Metadata&, const HostContext&) {
        if (MODE == lua::Mode::Text) co_return co_await Description::scalar(NANOARROW_TYPE_STRING);
        co_return co_await Description::from_fields(
            {{.name = "result", .type = NANOARROW_TYPE_STRING, .metadata = {{"dbdcx:type", "JSON"}}}});
    }

    static Future<Lua> prepare_evaluator(const Metadata& metadata, const Buffer&, const HostContext&) {
        auto script = co_await Argument::of(metadata, 0);
        auto context = co_await Argument::of(metadata, 1);
        auto name = co_await Argument::of(metadata, 2);
        auto sandbox = lua::Sandbox::create(MODE);
        if (!sandbox) co_return fail("Lua Error: " + sandbox.error());
        co_return Lua(std::move(*sandbox), std::move(script), std::move(context), std::move(name));
    }

    Future<Array> evaluate(const Array& batch, Reporter& cx) {
        sandbox_.should_yield = [&cx] { return cx.should_yield(); };
        auto scripts = co_await script_.values(batch);
        auto contexts = co_await context_.values(batch);
        auto names = co_await name_.values(batch);
        ArrayBuilder results(NANOARROW_TYPE_STRING);
        for (int64_t row = 0; row < batch.length(); row++) {
            auto script = co_await text(scripts, script_.row(row), "the script");
            if (!script) {
                results.values().append_null();
                continue;
            }
            auto context = co_await value(contexts, context_.row(row));
            auto name = co_await text(names, name_.row(row), "the name");
            auto step = sandbox_.start(*script, context, name.value_or("context"));
            while (step.kind == lua::Step::Yielded) {
                co_await cx.yield_now();
                step = sandbox_.resume();
            }
            if (step.kind == lua::Step::Failed) co_return fail("Lua Error: " + step.text);
            if (!lua::is_utf8(step.text)) co_return fail("the result of the script is not UTF-8");
            results.values().append(std::string_view(step.text));
        }
        co_return co_await results.finish();
    }

    Lua(lua::Sandbox sandbox, Argument script, Argument context, Argument name)
        : sandbox_(std::move(sandbox)),
          script_(std::move(script)),
          context_(std::move(context)),
          name_(std::move(name)) {}

    lua::Sandbox sandbox_;
    Argument script_;
    Argument context_;
    Argument name_;
};

#ifdef LUA_BROWSER_TESTS

// The browser tests call only table functions: those of the same names run the scalar function on the constants of the
// call, and return its result as one row.

/// A batch of this many rows, without columns.
Result<Array> rows(int64_t count) {
    nanoarrow::UniqueSchema schema;
    ArrowSchemaInit(schema.get());
    if (ArrowSchemaSetTypeStruct(schema.get(), 0) != NANOARROW_OK) return fail("no schema");
    nanoarrow::UniqueArray array;
    if (ArrowArrayInitFromSchema(array.get(), schema.get(), nullptr) != NANOARROW_OK) return fail("no array");
    array->length = count;
    if (ArrowArrayFinishBuildingDefault(array.get(), nullptr) != NANOARROW_OK) return fail("no array");
    return Array::make(std::move(schema), std::move(array));
}

template <lua::Mode MODE> Future<Buffer> evaluate_once(const Buffer& state, Worker& worker) {
    auto metadata = co_await Metadata::parse(state);
    auto evaluator = co_await Lua<MODE>::prepare_evaluator(metadata, Buffer(), worker);
    auto results = co_await evaluator.evaluate(co_await rows(1), worker);
    co_await worker.emit_rows(co_await results.as_column("result"));
    co_return Buffer();
}

template <lua::Mode MODE> struct Table {
    static Future<Description> describe_call(const Metadata&, const HostContext&) {
        co_return co_await Description::from_fields({{"result", NANOARROW_TYPE_STRING}});
    }

    static TaskGenerator run(const Metadata& metadata, Scheduler&) {
        co_yield Task(evaluate_once<MODE>).constant_state(metadata.bytes()).produces_output();
    }
};

#endif

}  // namespace

DBDCX_SCALAR("lua", Lua<lua::Mode::Text>)
DBDCX_SCALAR("lua_json", Lua<lua::Mode::Json>)

#ifdef LUA_BROWSER_TESTS
DBDCX_TABLE("lua", Table<lua::Mode::Text>)
DBDCX_TABLE("lua_json", Table<lua::Mode::Json>)
#endif
