#pragma once

#include <expected>
#include <string>
#include <string_view>
#include <vector>

// The columns of the rows that scripts emit, without the SDK: the unit tests run them natively.
namespace lua {

/// The types of columns, those of the manifest that Lua has values for.
enum class Type { Bool, SmallInt, Integer, BigInt, Float, Double, Varchar, Json };

struct Column {
    std::string name;
    Type type;
};

/// Reads a list of columns, `n bigint, "my label" varchar`. Names are as written, without folding their case, and
/// unique; those that are no identifiers are in double quotes.
std::expected<std::vector<Column>, std::string> parse_columns(std::string_view text);

}  // namespace lua
