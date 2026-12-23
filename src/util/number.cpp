#include "util/number.hpp"

#include <charconv>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace mobs {

std::optional<double> parse_number(std::string_view s) noexcept {
    // strtod instead of from_chars: libc++ gained the floating-point overload only recently.
    char buf[64];
    if (s.empty() || s.size() >= sizeof buf) return std::nullopt;
    const char last = s.back();
    if (!(last >= '0' && last <= '9') && last != '.') return std::nullopt;
    bool digit = false;
    for (const char c : s) {
        if (c >= '0' && c <= '9') digit = true;
        else if (c != '.' && c != '-' && c != '+' && c != 'e' && c != 'E') return std::nullopt;
    }
    if (!digit) return std::nullopt;
    std::memcpy(buf, s.data(), s.size());
    buf[s.size()] = '\0';
    char* end = nullptr;
    const double v = std::strtod(buf, &end);
    if (end != buf + s.size() || !std::isfinite(v)) return std::nullopt;
    return v;
}

std::string format_number(double v) {
    char buf[40];
    if (v == std::floor(v) && std::fabs(v) < 9007199254740992.0) {
        const auto r = std::to_chars(buf, buf + sizeof buf, static_cast<long long>(v));
        return {buf, r.ptr};
    }
    const auto r = std::to_chars(buf, buf + sizeof buf, v);
    return {buf, r.ptr};
}

}  // namespace mobs
