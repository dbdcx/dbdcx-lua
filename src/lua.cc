// The scalar functions lua and lua_json: each row runs a Lua script, with a value of the row as its context. The table
// functions lua_table and lua_each: a script emits rows, once per call or part of it, or for each row of a table.

#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "dbdcx/functions.h"
#include "src/columns.h"
#include "src/script.h"

using namespace dbdcx;

namespace {

/// The strings of an argument for the rows of a batch.
struct Strings {
    /// The column of the batch; none for a constant
    const ArrowArrayView* column = nullptr;
    std::optional<std::string_view> constant;

    /// That of a row; none for NULL.
    std::optional<std::string_view> operator[](int64_t row) const {
        if (!column) return constant;
        if (ArrowArrayViewIsNull(column, row)) return std::nullopt;
        auto view = ArrowArrayViewGetStringUnsafe(column, row);
        return std::string_view(view.data, static_cast<size_t>(view.size_bytes));
    }
};

/// A string argument: a constant of the call, or a column of the batches. The host binds the arguments to the
/// parameters, Varchar and JSON, so they are strings, and NULL for those that the call leaves out.
class Argument {
   public:
    /// That at this position of the call.
    static Result<Argument> of(const Metadata& metadata, size_t position) {
        auto invalid = [position](std::string_view problem) {
            return fail("argument " + std::to_string(position + 1) + " " + std::string(problem));
        };
        const auto* arguments = metadata.root()->arguments();
        if (!arguments || position >= arguments->size()) return invalid("is missing");
        const auto* scalar = arguments->Get(static_cast<flatbuffers::uoffset_t>(position))->data_as_ScalarArgument();
        if (!scalar) return invalid("is no value");
        Argument argument;
        if (scalar->source() == functions::ArgumentSource::Input) {
            argument.index_ = scalar->field_index();
            return argument;
        }
        auto constant = metadata.optional_string_argument(position);
        if (!constant) return std::unexpected(std::move(constant.error()));
        argument.constant_ = std::move(*constant);
        return argument;
    }

    /// Its strings for this batch.
    Result<Strings> values(const Array& batch) const {
        if (index_ < 0) return Strings{.constant = constant_};
        if (index_ >= batch.columns()) return fail("the batch has no column " + std::to_string(index_));
        const auto* column = batch.column(index_);
        if (column->storage_type != NANOARROW_TYPE_STRING) {
            return fail("the column " + std::to_string(index_) + " is " + ArrowTypeString(column->storage_type) +
                        " and not a string");
        }
        return Strings{.column = column, .constant = std::nullopt};
    }

   private:
    std::optional<std::string> constant_;
    int64_t index_ = -1;
};

/// lua(script, context, name) and lua_json(script, context, name). An evaluator has a Lua state, which runs the
/// script of each row in an environment of its own, with the context as the global `name`, by default `context`.
template <lua::Mode MODE> struct Lua {
    static Future<Description> describe_call(const Metadata&, const HostContext&) {
        if (MODE == lua::Mode::Text) co_return co_await Description::scalar(NANOARROW_TYPE_STRING);
        co_return co_await Description::from_fields(
            {{.name = "result", .type = NANOARROW_TYPE_STRING, .metadata = {{"dbdcx:type", "JSON"}}}});
    }

    static Future<void> run(const Metadata& metadata, ScalarRunContext& cx) {
        co_await cx.yield_work(ScalarWork::from_worker<run_batches>().constant_state(metadata.bytes()));
    }

    static Future<Buffer> run_batches(const Buffer& state, ScalarWorker& worker) {
        auto metadata = co_await Metadata::parse(state);
        auto script = co_await Argument::of(metadata, 0);
        auto context = co_await Argument::of(metadata, 1);
        auto name = co_await Argument::of(metadata, 2);
        auto sandbox = lua::Sandbox::create(MODE);
        if (!sandbox) co_return fail("Lua Error: " + sandbox.error());
        Lua evaluator(std::move(*sandbox), std::move(script), std::move(context), std::move(name));
        co_await worker.map_batches([&](const Array& batch, Reporter& cx) { return evaluator.evaluate(batch, cx); });
        co_return Buffer();
    }

    Future<Array> evaluate(const Array& batch, Reporter& cx) {
        sandbox_.should_yield = [&cx] { return cx.should_yield(); };
        auto scripts = co_await script_.values(batch);
        auto contexts = co_await context_.values(batch);
        auto names = co_await name_.values(batch);
        ArrayBuilder results(NANOARROW_TYPE_STRING);
        for (int64_t row = 0; row < batch.length(); row++) {
            auto script = scripts[row];
            if (!script) {
                results.values().append_null();
                continue;
            }
            auto step = sandbox_.start(*script, contexts[row], names[row].value_or("context"));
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

/// The columns of the output, which the second argument of the table functions declares.
Result<std::vector<lua::Column>> output_columns(const Metadata& metadata) {
    auto text = metadata.string_argument(1);
    if (!text) return std::unexpected(std::move(text.error()));
    auto columns = lua::parse_columns(*text);
    if (!columns) return fail("columns: " + columns.error());
    return std::move(*columns);
}

std::vector<Field> output_fields(const std::vector<lua::Column>& columns) {
    std::vector<Field> fields;
    for (const auto& [name, type] : columns) {
        switch (type) {
            case lua::Type::Bool:
                fields.push_back({name, NANOARROW_TYPE_BOOL});
                break;
            case lua::Type::SmallInt:
                fields.push_back({name, NANOARROW_TYPE_INT16});
                break;
            case lua::Type::Integer:
                fields.push_back({name, NANOARROW_TYPE_INT32});
                break;
            case lua::Type::BigInt:
                fields.push_back({name, NANOARROW_TYPE_INT64});
                break;
            case lua::Type::Float:
                fields.push_back({name, NANOARROW_TYPE_FLOAT});
                break;
            case lua::Type::Double:
                fields.push_back({name, NANOARROW_TYPE_DOUBLE});
                break;
            case lua::Type::Varchar:
                fields.push_back({name, NANOARROW_TYPE_STRING});
                break;
            case lua::Type::Json:
                fields.push_back({name, NANOARROW_TYPE_STRING, true, {{"dbdcx:type", "JSON"}}});
                break;
        }
    }
    return fields;
}

/// What a worker of a table function runs scripts with: a sandbox, and the rows that the scripts emitted and the host
/// does not have yet. Stays where it is, because the sandbox refers to it.
class Emitter {
   public:
    static Result<std::unique_ptr<Emitter>> create(const Metadata& metadata) {
        auto columns = output_columns(metadata);
        if (!columns) return std::unexpected(std::move(columns.error()));
        auto fields = output_fields(*columns);
        auto sandbox = lua::Sandbox::create(lua::Mode::Rows, std::move(*columns));
        if (!sandbox) return fail("Lua Error: " + sandbox.error());
        return std::unique_ptr<Emitter>(new Emitter(std::move(*sandbox), std::move(fields)));
    }
    Emitter(const Emitter&) = delete;
    Emitter& operator=(const Emitter&) = delete;

    lua::Sandbox& sandbox() { return sandbox_; }

    /// Runs the script that the sandbox started to its end. Rows that are no batch yet stay here.
    Future<void> finish(lua::Step step, Worker& worker) {
        while (step.kind != lua::Step::Done) {
            if (step.kind == lua::Step::Failed) co_await fail("Lua Error: " + step.text);
            if (step.kind == lua::Step::Batch) {
                co_await flush(worker);
            } else {
                co_await worker.yield_now();
            }
            step = sandbox_.resume();
        }
    }

    /// Emits the rows that are left.
    Future<void> flush(Worker& worker) {
        if (!rows_) co_return;
        auto rows = std::exchange(rows_, nullptr);
        co_await worker.emit_rows(co_await rows->finish());
    }

   private:
    Emitter(lua::Sandbox sandbox, std::vector<Field> fields)
        : sandbox_(std::move(sandbox)), fields_(std::move(fields)) {
        sandbox_.on_row = [this](std::span<const lua::Cell> row) { append(row); };
    }

    void append(std::span<const lua::Cell> row) {
        // The fields are those of the description, which planning made a schema of
        if (!rows_) rows_ = std::make_unique<ArrayBuilder>(std::move(*make_schema(fields_)));
        for (size_t i = 0; i < row.size(); i++) {
            auto column = rows_->column(static_cast<int64_t>(i));
            if (const auto* boolean = std::get_if<bool>(&row[i])) {
                column.append(int64_t{*boolean});
            } else if (const auto* integer = std::get_if<int64_t>(&row[i])) {
                column.append(*integer);
            } else if (const auto* number = std::get_if<double>(&row[i])) {
                column.append(*number);
            } else if (const auto* text = std::get_if<std::string_view>(&row[i])) {
                column.append(*text);
            } else {
                column.append_null();
            }
        }
    }

    lua::Sandbox sandbox_;
    std::vector<Field> fields_;
    std::unique_ptr<ArrayBuilder> rows_;
};

/// The number of parts of lua_table, 1 if it is left out.
Result<int64_t> number_of_parts(const Metadata& metadata) {
    auto parts = metadata.optional_integer_argument(4);
    if (!parts) return std::unexpected(std::move(parts.error()));
    if (parts->value_or(1) < 1) return fail("parts must be at least 1, not " + std::to_string(**parts));
    return parts->value_or(1);
}

/// The morsels of lua_table: the numbers of the parts, from 1.
Future<void> number_parts(const Buffer& state, MorselGenerator& generator) {
    auto parts = state.values<int64_t>()[0];
    for (int64_t part = 1; part <= parts; part++) co_await generator.yield_morsel(std::vector{part});
}

/// Runs the script of lua_table for parts.
Future<Buffer> run_parts(const Buffer& state, Worker& worker) {
    auto metadata = co_await Metadata::parse(state);
    auto script = co_await metadata.string_argument(0);
    auto context = co_await metadata.optional_string_argument(2);
    auto name = co_await metadata.optional_string_argument(3);
    auto parts = co_await number_of_parts(metadata);
    auto emitter = co_await Emitter::create(metadata);
    emitter->sandbox().should_yield = [&worker] { return worker.should_yield(); };
    while (auto part = co_await worker.next_morsel()) {
        lua::Named globals[] = {
            {"part", part->values<int64_t>()[0]},
            {"parts", parts},
            {name ? std::string_view(*name) : "context", {}},
        };
        if (context) globals[2].value = std::string_view(*context);
        co_await emitter->finish(emitter->sandbox().start(script, globals), worker);
        worker.progress(1);
    }
    co_await emitter->flush(worker);
    co_return Buffer();
}

/// lua_table(script, columns, context, name, parts): the rows that the script emits. It runs once for each part, with
/// the globals `part` and `parts`, and workers share the parts.
struct LuaTable {
    static Future<Description> describe_call(const Metadata& metadata, const HostContext&) {
        co_await number_of_parts(metadata);
        auto description = co_await Description::from_fields(output_fields(co_await output_columns(metadata)));
        description.progress = Unit::Items;
        co_return description;
    }

    static WorkGenerator run(const Metadata& metadata, RunContext& scheduler) {
        auto parts = co_await number_of_parts(metadata);
        scheduler.estimate(static_cast<uint64_t>(parts));
        co_yield TableWork(run_parts)
            .constant_state(metadata.bytes())
            .consumes_morsels(number_parts, std::vector{parts})
            .produces_output();
    }
};

/// A column of the input of lua_each.
struct InputColumn {
    std::string_view name;
    const ArrowArrayView* values;
    /// How Lua gets the values
    enum { Bool, Integer, Number, Text, Json } kind;

    static Result<InputColumn> of(const ArrowSchema* schema, const ArrowArrayView* values) {
        InputColumn column{schema->name ? schema->name : "", values, Text};
        ArrowSchemaView view;
        ArrowError error{};
        if (ArrowSchemaViewInit(&view, schema, &error) != NANOARROW_OK) return fail(error.message);
        switch (view.type) {
            case NANOARROW_TYPE_BOOL:
                column.kind = Bool;
                return column;
            case NANOARROW_TYPE_INT8:
            case NANOARROW_TYPE_INT16:
            case NANOARROW_TYPE_INT32:
            case NANOARROW_TYPE_INT64:
            case NANOARROW_TYPE_UINT8:
            case NANOARROW_TYPE_UINT16:
            case NANOARROW_TYPE_UINT32:
                column.kind = Integer;
                return column;
            case NANOARROW_TYPE_FLOAT:
            case NANOARROW_TYPE_DOUBLE:
                column.kind = Number;
                return column;
            case NANOARROW_TYPE_STRING: {
                ArrowStringView type{nullptr, 0};
                if (ArrowMetadataGetValue(schema->metadata, ArrowCharView("dbdcx:type"), &type) != NANOARROW_OK) {
                    return fail("the metadata of the column " + std::string(column.name) + " is invalid");
                }
                if (std::string_view(type.data, static_cast<size_t>(type.size_bytes)) == "JSON") column.kind = Json;
                return column;
            }
            default:
                return fail("the column " + std::string(column.name) + " of the input is " +
                            ArrowTypeString(view.type) + ", which Lua does not have: cast it, e.g. to varchar");
        }
    }

    lua::Cell operator[](int64_t row) const {
        if (ArrowArrayViewIsNull(values, row)) return {};
        switch (kind) {
            case Bool:
                return ArrowArrayViewGetIntUnsafe(values, row) != 0;
            case Integer:
                return ArrowArrayViewGetIntUnsafe(values, row);
            case Number:
                return ArrowArrayViewGetDoubleUnsafe(values, row);
            case Text:
            case Json:
                break;
        }
        auto view = ArrowArrayViewGetStringUnsafe(values, row);
        std::string_view text(view.data, static_cast<size_t>(view.size_bytes));
        if (kind == Json) return lua::JsonText{text};
        return text;
    }
};

/// Runs the script of lua_each for the rows of batches.
Future<Buffer> run_rows(const Buffer& state, Worker& worker) {
    auto metadata = co_await Metadata::parse(state);
    auto script = co_await metadata.string_argument(0);
    auto name = (co_await metadata.optional_string_argument(3)).value_or("context");
    auto emitter = co_await Emitter::create(metadata);
    emitter->sandbox().should_yield = [&worker] { return worker.should_yield(); };
    while (auto batch = co_await worker.next_input()) {
        std::vector<InputColumn> columns;
        std::vector<lua::Named> row;
        for (int64_t i = 0; i < batch->columns(); i++) {
            columns.push_back(co_await InputColumn::of(batch->schema()->children[i], batch->column(i)));
            row.push_back({columns.back().name, {}});
        }
        for (int64_t index = 0; index < batch->length(); index++) {
            // Scripts of a few instructions do not ask the host themselves
            if (index % 64 == 63 && worker.should_yield()) co_await worker.yield_now();
            for (size_t i = 0; i < columns.size(); i++) row[i].value = columns[i][index];
            co_await emitter->finish(emitter->sandbox().start_with_row(script, row, name), worker);
        }
        worker.progress(static_cast<uint64_t>(batch->length()));
    }
    co_await emitter->flush(worker);
    co_return Buffer();
}

/// lua_each(script, columns, input, name): the rows that the script emits for each row of the input, which it has as
/// the global `name`, by default `context`. Workers share the batches of the input.
struct LuaEach {
    static Future<Description> describe_call(const Metadata& metadata, const HostContext&) {
        auto description = co_await Description::from_fields(output_fields(co_await output_columns(metadata)));
        description.inputs = {InputDescriptor::pipelined()};
        description.progress = Unit::Rows;
        co_return description;
    }

    static WorkGenerator run(const Metadata& metadata, RunContext&) {
        co_yield TableWork(run_rows).constant_state(metadata.bytes()).consumes_input(0).produces_output();
    }
};

}  // namespace

DBDCX_SCALAR("lua", Lua<lua::Mode::Text>)
DBDCX_SCALAR("lua_json", Lua<lua::Mode::Json>)
DBDCX_TABLE("lua_table", LuaTable)
DBDCX_TABLE("lua_each", LuaEach)
