#include "query/anomaly.hpp"

#include <algorithm>
#include <cmath>

namespace mobs {
namespace {

double median(std::vector<double>& v) {
    const auto mid = v.begin() + static_cast<std::ptrdiff_t>(v.size() / 2);
    std::nth_element(v.begin(), mid, v.end());
    if (v.size() % 2 == 1) return *mid;
    return (*mid + *std::max_element(v.begin(), mid)) / 2;
}

// MAD * 1.4826 estimates the standard deviation of normally distributed data.
constexpr double kMadToSigma = 1.4826;
// A constant series has MAD 0. Changes below 1% of the level are then not worth an alarm.
constexpr double kMinRelativeSpread = 0.01;
constexpr double kMinSpread = 1e-9;

}  // namespace

RollingMad::Score RollingMad::next(double value) {
    Score s;
    if (history_.size() >= std::max<std::size_t>(window_ / 2, 2)) {
        scratch_.assign(history_.begin(), history_.end());
        s.valid = true;
        s.expected = median(scratch_);
        for (double& x : scratch_) x = std::fabs(x - s.expected);
        const double spread = std::max({median(scratch_) * kMadToSigma, std::fabs(s.expected) * kMinRelativeSpread, kMinSpread});
        s.score = (value - s.expected) / spread;
    }
    history_.push_back(value);
    if (history_.size() > window_) history_.pop_front();
    return s;
}

}  // namespace mobs
