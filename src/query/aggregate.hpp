// Mergeable aggregation: the partial state of `stats` and `timechart`.
#pragma once

#include <atomic>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "query/ast.hpp"
#include "query/value.hpp"
#include "util/bytes.hpp"

namespace mobs {

// Floating-point sum that also keeps the rounding error (Neumaier). Threads and nodes add
// in no fixed order; a plain sum would then change in its last digits from run to run.
class StableSum {
public:
    void add(double v) noexcept {
        const double s = high_ + v, part = s - high_;
        low_ += (high_ - (s - part)) + (v - part);
        high_ = s;
    }
    void merge(const StableSum& o) noexcept {
        add(o.high_);
        low_ += o.low_;
    }
    // After an overflow the error term means nothing.
    double value() const noexcept { return std::isfinite(high_) ? high_ + low_ : high_; }
    void encode(ByteWriter& w) const {
        w.fixed(high_);
        w.fixed(low_);
    }
    static StableSum decode(ByteReader& r) {
        StableSum s;
        s.high_ = r.fixed<double>();
        s.low_ = r.fixed<double>();
        return s;
    }

private:
    double high_ = 0, low_ = 0;
};

// Quantile sketch with relative error (DDSketch, Masson et al., VLDB 2019): values are
// counted in buckets whose bounds grow by a constant factor. Merging adds the counts, so
// a merged sketch equals the sketch of all values.
class QuantileSketch {
public:
    static constexpr double kRelativeError = 0.01;
    void add(double v);
    void merge(const QuantileSketch& o);
    std::uint64_t count() const noexcept { return count_; }
    double quantile(double q) const;  // q in [0,1]; needs count() > 0
    std::size_t buckets() const noexcept { return positive_.size() + negative_.size(); }
    void encode(ByteWriter& w) const;
    static QuantileSketch decode(ByteReader& r);

private:
    std::map<std::int32_t, std::uint64_t> positive_, negative_;  // negative_: by magnitude
    std::uint64_t zero_ = 0, count_ = 0;
};

// Raised when a query needs more memory than its budget.
struct MemoryLimitExceeded : std::runtime_error {
    MemoryLimitExceeded() : std::runtime_error("query needs more memory than allowed; narrow the filter or the time range") {}
};

// Shared by all threads of one query.
class MemoryBudget {
public:
    explicit MemoryBudget(std::size_t limit) : limit_(limit) {}
    void charge(std::size_t bytes) {
        if (used_.fetch_add(bytes, std::memory_order_relaxed) + bytes > limit_) throw MemoryLimitExceeded();
    }
    void release(std::size_t bytes) { used_.fetch_sub(bytes, std::memory_order_relaxed); }

private:
    const std::size_t limit_;
    std::atomic<std::size_t> used_{0};
};

struct Table {
    std::vector<std::string> columns;
    std::vector<std::vector<Value>> rows;
};

class Aggregator {
public:
    // `spec` must outlive the aggregator.
    Aggregator(const StatsCommand& spec, std::shared_ptr<MemoryBudget> budget) : spec_(&spec), budget_(std::move(budget)) {}

    using GetField = std::function<std::optional<std::string_view>(std::string_view)>;
    // Events lacking one of the "by" fields are not counted.
    void add(std::int64_t time_ms, const GetField& get);
    void merge(const Aggregator& o);
    // Rows ordered by time, then by the "by" values. timechart fills empty intervals.
    Table finish(std::size_t max_rows) const;

    void encode(ByteWriter& w) const;
    void merge_encoded(ByteReader& r);

private:
    struct State {
        std::uint64_t count = 0;
        StableSum sum;
        double min = std::numeric_limits<double>::infinity();
        double max = -std::numeric_limits<double>::infinity();
        QuantileSketch sketch;  // used by percentiles only
    };
    // Key: encoded time bucket and "by" values.
    std::vector<State>& group(const std::string& key);
    void merge_state(State& into, const State& from);

    const StatsCommand* spec_;
    std::shared_ptr<MemoryBudget> budget_;
    std::unordered_map<std::string, std::vector<State>> groups_;
};

}  // namespace mobs
