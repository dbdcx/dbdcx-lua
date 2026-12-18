#include "src/columns.h"

#include <algorithm>
#include <utility>

namespace lua {
namespace {

constexpr std::pair<std::string_view, Type> TYPES[] = {
    {"bool", Type::Bool},       {"boolean", Type::Bool},  {"smallint", Type::SmallInt}, {"integer", Type::Integer},
    {"int", Type::Integer},     {"bigint", Type::BigInt}, {"float", Type::Float},       {"double", Type::Double},
    {"varchar", Type::Varchar}, {"text", Type::Varchar},  {"json", Type::Json},
};

bool is_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

/// Letters, digits, underscores, and every character beyond ASCII
bool is_word(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
           static_cast<unsigned char>(c) >= 0x80;
}

/// What is left of the text
struct Reader {
    std::string_view rest;

    void skip_spaces() {
        while (!rest.empty() && is_space(rest.front())) rest.remove_prefix(1);
    }
    bool take(char c) {
        skip_spaces();
        if (!rest.starts_with(c)) return false;
        rest.remove_prefix(1);
        return true;
    }
    std::string_view word() {
        skip_spaces();
        auto end = std::ranges::find_if_not(rest, is_word);
        auto word = rest.substr(0, static_cast<size_t>(end - rest.begin()));
        rest.remove_prefix(word.size());
        return word;
    }
    /// What follows the opening quote, up to the closing one; two quotes are one of the name. False without an end.
    bool quoted(std::string& name) {
        while (!rest.empty()) {
            char c = rest.front();
            rest.remove_prefix(1);
            if (c == '"') {
                if (!rest.starts_with('"')) return true;
                rest.remove_prefix(1);
            }
            name += c;
        }
        return false;
    }
};

}  // namespace

std::expected<std::vector<Column>, std::string> parse_columns(std::string_view text) {
    std::vector<Column> columns;
    Reader reader{text};
    do {
        std::string name;
        if (reader.take('"')) {
            if (!reader.quoted(name)) return std::unexpected("the name \"" + name + " has no closing quote");
        } else {
            name = reader.word();
        }
        if (name.empty()) {
            return std::unexpected("expected the name of a column" +
                                   (reader.rest.empty() ? " at the end" : " before " + std::string(reader.rest)));
        }
        std::string type(reader.word());
        if (type.empty()) return std::unexpected("the column " + name + " has no type");
        std::ranges::transform(type, type.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c; });
        const auto* known = std::ranges::find(TYPES, type, &std::pair<std::string_view, Type>::first);
        if (known == std::end(TYPES)) {
            return std::unexpected("the type " + type + " of the column " + name +
                                   " is none of bool, smallint, integer, bigint, float, double, varchar and json");
        }
        if (std::ranges::contains(columns, name, &Column::name)) {
            return std::unexpected("the column " + name + " is there twice");
        }
        columns.push_back({std::move(name), known->second});
    } while (reader.take(','));
    reader.skip_spaces();
    if (!reader.rest.empty()) {
        return std::unexpected("expected a comma after the type of the column " + columns.back().name + ", not " +
                               std::string(reader.rest));
    }
    return columns;
}

}  // namespace lua
