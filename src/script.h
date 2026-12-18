#pragma once

#include <cstddef>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "src/columns.h"

// Lua scripts in a sandbox, without the SDK: the unit tests run them natively.
namespace lua {

/// The context of a script, Varchar or JSON: a string, or none for NULL, which is nil.
using Value = std::optional<std::string_view>;

/// How a script gets its context and returns its result.
enum class Mode {
    /// The context as a string, the result as text: `lua`.
    Text,
    /// The context is JSON, which the script gets decoded, and the result is encoded as JSON: `lua_json`.
    Json,
    /// The script returns nothing, but emits rows with `emit`: `lua_table` and `lua_each`.
    Rows,
};

/// A text of JSON, which scripts get decoded.
struct JsonText {
    std::string_view text;
};

/// A value that goes into a script or comes from `emit`: none is NULL and nil. A column of the type Json has the JSON
/// as a string.
using Cell = std::variant<std::monostate, bool, int64_t, double, std::string_view, JsonText>;

/// A global of a script, or a column of a row that it gets.
struct Named {
    std::string_view name;
    Cell value;
};

/// Where the run of a script is.
struct Step {
    enum Kind {
        /// `text` is the result.
        Done,
        /// The host wants its thread back: `Sandbox::resume` goes on.
        Yielded,
        /// The rows emitted so far are a batch, which the host should get: `Sandbox::resume` goes on.
        Batch,
        /// `text` is the message of the error.
        Failed,
    };
    Kind kind;
    std::string text;
};

/// The most memory that the Lua states of an instance have together, in bytes. Arrow batches and the SDK have the rest.
inline constexpr size_t MEMORY_LIMIT = 48 * 1024 * 1024;

/// A batch has this many rows or bytes.
inline constexpr size_t BATCH_ROWS = 2048;
inline constexpr size_t BATCH_BYTES = 1024 * 1024;
/// The most bytes of rows that a script can emit where it cannot yield, e.g. in a coroutine of its own.
inline constexpr size_t EMIT_LIMIT = 8 * 1024 * 1024;

/// A Lua state with the safe standard libraries: base, coroutine, math, string, table and utf8, without what reads
/// files and without binary chunks. It runs one script after the other, each in an environment of its own, with its
/// context as a global. A script runs as a coroutine, which yields every so many instructions if `should_yield` says
/// so.
class Sandbox {
   public:
    /// The columns are those of the rows in `Mode::Rows`.
    static std::expected<Sandbox, std::string> create(Mode mode, std::vector<Column> columns = {});
    Sandbox(Sandbox&&) noexcept;
    Sandbox& operator=(Sandbox&&) noexcept;
    ~Sandbox();

    /// Starts a script, with the context as the global of this name.
    Step start(std::string_view script, const Value& context, std::string_view name);
    /// Starts a script with these globals.
    Step start(std::string_view script, std::span<const Named> globals);
    /// Starts a script with a row as the global of this name: a table with the values by the names of their columns.
    Step start_with_row(std::string_view script, std::span<const Named> row, std::string_view name);
    /// Goes on with the script after `Step::Yielded` or `Step::Batch`.
    Step resume();

    /// Asked while a script runs; it yields if this returns true.
    std::function<bool()> should_yield;
    /// Gets each row that a script emits, a value for each column, which fits its type. The strings are valid only
    /// during the call.
    std::function<void(std::span<const Cell>)> on_row;

    struct State;

   private:
    struct Chunk;

    explicit Sandbox(std::unique_ptr<State> state);
    Step start(const Chunk& chunk);

    std::unique_ptr<State> state_;
};

/// Whether the text is UTF-8.
bool is_utf8(std::string_view text);

}  // namespace lua
