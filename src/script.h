#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <variant>

// Lua scripts in a sandbox, without the SDK: the unit tests run them natively.
namespace lua {

/// A value of SQL as a script gets it: NULL is nil, then a boolean, an integer, a number or a string.
using Value = std::variant<std::monostate, bool, int64_t, double, std::string_view>;

/// How a script gets its context and returns its result.
enum class Mode {
    /// The context as it is, the result as text: `lua`.
    Text,
    /// A string context is JSON, which the script gets decoded, and the result is encoded as JSON: `lua_json`.
    Json,
};

/// Where the run of a script is.
struct Step {
    enum Kind {
        /// `text` is the result.
        Done,
        /// The host wants its thread back: `Sandbox::resume` goes on.
        Yielded,
        /// `text` is the message of the error.
        Failed,
    };
    Kind kind;
    std::string text;
};

/// The most memory that the Lua states of an instance have together, in bytes. Arrow batches and the SDK have the rest.
inline constexpr size_t MEMORY_LIMIT = 48 * 1024 * 1024;

/// A Lua state with the safe standard libraries: base, coroutine, math, string, table and utf8, without what reads
/// files and without binary chunks. It runs one script after the other, each in an environment of its own, with its
/// context as a global. A script runs as a coroutine, which yields every so many instructions if `should_yield` says
/// so.
class Sandbox {
   public:
    static std::expected<Sandbox, std::string> create(Mode mode);
    Sandbox(Sandbox&&) noexcept;
    Sandbox& operator=(Sandbox&&) noexcept;
    ~Sandbox();

    /// Starts a script, with the context as the global of this name.
    Step start(std::string_view script, const Value& context, std::string_view name);
    /// Goes on with the script after `Step::Yielded`.
    Step resume();

    /// Asked while a script runs; it yields if this returns true.
    std::function<bool()> should_yield;

    struct State;

   private:
    explicit Sandbox(std::unique_ptr<State> state);

    std::unique_ptr<State> state_;
};

/// Whether the text is UTF-8.
bool is_utf8(std::string_view text);

}  // namespace lua
