// Outlier detection for time series with a rolling median and MAD.
#pragma once

#include <cstddef>
#include <deque>
#include <vector>

namespace mobs {

// Compares each value with the median of the preceding `window` values, in units of their
// spread. Median and MAD (median absolute deviation) are used instead of mean and standard
// deviation because an outlier inside the window barely moves them. Only past values are
// used, so the result for a point does not change when more data arrives.
class RollingMad {
public:
    explicit RollingMad(std::size_t window) : window_(window) {}

    struct Score {
        bool valid = false;  // false until half of the window is filled
        double expected = 0;
        double score = 0;  // signed distance in estimated standard deviations
    };
    Score next(double value);

private:
    std::size_t window_;
    std::deque<double> history_;
    std::vector<double> scratch_;
};

}  // namespace mobs
