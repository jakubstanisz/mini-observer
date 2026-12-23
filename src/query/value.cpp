#include "query/value.hpp"

namespace mobs {

int compare_values(const Value& a, const Value& b) {
    const auto na = as_number(a), nb = as_number(b);
    const auto rank = [](const Value& v, const std::optional<double>& n) {
        return n ? 0 : std::holds_alternative<std::string>(v) ? 1 : 2;
    };
    const int ra = rank(a, na), rb = rank(b, nb);
    if (ra != rb) return ra < rb ? -1 : 1;
    if (ra == 0) return *na < *nb ? -1 : *na > *nb ? 1 : 0;
    if (ra == 1) {
        const int c = std::get<std::string>(a).compare(std::get<std::string>(b));
        return c < 0 ? -1 : c > 0 ? 1 : 0;
    }
    return 0;
}

}  // namespace mobs
