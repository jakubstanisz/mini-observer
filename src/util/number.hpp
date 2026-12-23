#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace mobs {
// Accepts a complete finite decimal number ("12", "-0.5", "1e3"). No spaces, hex, inf or nan.
std::optional<double> parse_number(std::string_view s) noexcept;
// Shortest text that reads back as the same value; whole numbers have no decimal point.
std::string format_number(double v);
}  // namespace mobs
