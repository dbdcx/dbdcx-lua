// The scalar functions lua and lua_json: each row runs a Lua script, with a value of the row as its context.

#include <optional>
#include <string>
#include <string_view>

#include "dbdcx/functions.h"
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

}  // namespace

DBDCX_SCALAR("lua", Lua<lua::Mode::Text>)
DBDCX_SCALAR("lua_json", Lua<lua::Mode::Json>)
