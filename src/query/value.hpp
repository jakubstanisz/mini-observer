#pragma once

#include <optional>
#include <string>
#include <variant>

#include "util/number.hpp"

namespace mobs {

// A result cell: missing, number or text.
using Value = std::variant<std::monostate, double, std::string>;

inline std::optional<double> as_number(const Value& v) {
    if (const auto* d = std::get_if<double>(&v)) return *d;
    if (const auto* s = std::get_if<std::string>(&v)) return parse_number(*s);
    return std::nullopt;
}
inline std::string as_text(const Value& v) {
    if (const auto* d = std::get_if<double>(&v)) return format_number(*d);
    if (const auto* s = std::get_if<std::string>(&v)) return *s;
    return {};
}

// Total order: numbers (also as text), then other text, then missing.
int compare_values(const Value& a, const Value& b);

}  // namespace mobs
