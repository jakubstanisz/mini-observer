#include "query/aggregate.hpp"

#include <algorithm>
#include <cmath>

namespace mobs {
namespace {
const double kGamma = (1 + QuantileSketch::kRelativeError) / (1 - QuantileSketch::kRelativeError);
const double kLogGamma = std::log(kGamma);
constexpr double kSmallest = 1e-9;  // magnitudes below count as zero
constexpr std::size_t kBucketBytes = 64;

std::int32_t bucket_of(double magnitude) { return static_cast<std::int32_t>(std::ceil(std::log(magnitude) / kLogGamma)); }
double bucket_value(std::int32_t b) { return 2 * std::pow(kGamma, b) / (kGamma + 1); }

std::int64_t floor_to(std::int64_t t, std::int64_t span) {
    const std::int64_t r = t % span;
    return t - (r < 0 ? r + span : r);
}
}  // namespace

void QuantileSketch::add(double v) {
    ++count_;
    if (std::fabs(v) < kSmallest) ++zero_;
    else if (v > 0) ++positive_[bucket_of(v)];
    else ++negative_[bucket_of(-v)];
}

void QuantileSketch::merge(const QuantileSketch& o) {
    count_ += o.count_;
    zero_ += o.zero_;
    for (const auto& [b, n] : o.positive_) positive_[b] += n;
    for (const auto& [b, n] : o.negative_) negative_[b] += n;
}

double QuantileSketch::quantile(double q) const {
    // Rank of the wanted value among the sorted values, counted from 0.
    auto rank = static_cast<std::uint64_t>(std::floor(q * static_cast<double>(count_ - 1)));
    for (auto it = negative_.rbegin(); it != negative_.rend(); ++it) {
        if (rank < it->second) return -bucket_value(it->first);
        rank -= it->second;
    }
    if (rank < zero_) return 0;
    rank -= zero_;
    for (const auto& [b, n] : positive_) {
        if (rank < n) return bucket_value(b);
        rank -= n;
    }
    return positive_.empty() ? 0 : bucket_value(positive_.rbegin()->first);
}

void QuantileSketch::encode(ByteWriter& w) const {
    w.varint(zero_);
    for (const auto* m : {&positive_, &negative_}) {
        w.varint(m->size());
        for (const auto& [b, n] : *m) {
            w.fixed(b);
            w.varint(n);
        }
    }
}

QuantileSketch QuantileSketch::decode(ByteReader& r) {
    QuantileSketch s;
    s.count_ = s.zero_ = r.varint();
    for (auto* m : {&s.positive_, &s.negative_}) {
        const std::size_t n = r.count(5);
        for (std::size_t i = 0; i < n; ++i) {
            const auto b = r.fixed<std::int32_t>();
            const auto c = r.varint();
            (*m)[b] += c;
            s.count_ += c;
        }
    }
    return s;
}

void Aggregator::charge(std::size_t bytes) {
    used_ += bytes;
    if (used_ > limit_) throw MemoryLimitExceeded();
}

std::vector<Aggregator::State>& Aggregator::group(const std::string& key) {
    const auto it = groups_.find(key);
    if (it != groups_.end()) return it->second;
    charge(key.size() + 96 + spec_->aggregates.size() * sizeof(State));
    return groups_.emplace(key, spec_->aggregates.size()).first->second;
}

void Aggregator::add(std::int64_t time_ms, const GetField& get) {
    ByteWriter key;
    if (spec_->span_ms > 0) key.fixed(floor_to(time_ms, spec_->span_ms));
    for (const auto& f : spec_->by) {
        const auto v = get(f);
        if (!v) return;
        key.str(*v);
    }
    auto& states = group(key.data());
    for (std::size_t i = 0; i < states.size(); ++i) {
        const Aggregate& a = spec_->aggregates[i];
        State& s = states[i];
        if (a.field.empty()) {
            ++s.count;
            continue;
        }
        const auto v = get(a.field);
        if (!v) continue;
        if (a.fn == Aggregate::Fn::Count) {
            ++s.count;
            continue;
        }
        const auto n = parse_number(*v);
        if (!n) continue;
        ++s.count;
        s.sum += *n;
        s.min = std::min(s.min, *n);
        s.max = std::max(s.max, *n);
        if (a.fn == Aggregate::Fn::Percentile) {
            const std::size_t before = s.sketch.buckets();
            s.sketch.add(*n);
            charge((s.sketch.buckets() - before) * kBucketBytes);
        }
    }
}

void Aggregator::merge_state(State& into, const State& from) {
    into.count += from.count;
    into.sum += from.sum;
    into.min = std::min(into.min, from.min);
    into.max = std::max(into.max, from.max);
    const std::size_t before = into.sketch.buckets();
    into.sketch.merge(from.sketch);
    charge((into.sketch.buckets() - before) * kBucketBytes);
}

void Aggregator::merge(const Aggregator& o) {
    for (const auto& [key, states] : o.groups_) {
        auto& mine = group(key);
        for (std::size_t i = 0; i < states.size(); ++i) merge_state(mine[i], states[i]);
    }
}

void Aggregator::encode(ByteWriter& w) const {
    w.varint(groups_.size());
    for (const auto& [key, states] : groups_) {
        w.str(key);
        for (const State& s : states) {
            w.varint(s.count);
            w.fixed(s.sum);
            w.fixed(s.min);
            w.fixed(s.max);
            s.sketch.encode(w);
        }
    }
}

void Aggregator::merge_encoded(ByteReader& r) {
    const std::size_t n = r.count(1);
    for (std::size_t g = 0; g < n; ++g) {
        const std::string key(r.str());
        // finish() decodes keys, so check their form here.
        ByteReader k(key);
        if (spec_->span_ms > 0) k.fixed<std::int64_t>();
        for (std::size_t i = 0; i < spec_->by.size(); ++i) k.str();
        if (!k.empty()) throw CorruptData("bad group key");
        auto& mine = group(key);
        for (auto& state : mine) {
            State s;
            s.count = r.varint();
            s.sum = r.fixed<double>();
            s.min = r.fixed<double>();
            s.max = r.fixed<double>();
            s.sketch = QuantileSketch::decode(r);
            merge_state(state, s);
        }
    }
}

Table Aggregator::finish(std::size_t max_rows) const {
    const bool timed = spec_->span_ms > 0;
    Table t;
    if (timed) t.columns.push_back("_time");
    t.columns.insert(t.columns.end(), spec_->by.begin(), spec_->by.end());
    for (const auto& a : spec_->aggregates) t.columns.push_back(a.name);

    const auto cell = [](const Aggregate& a, const State& s) -> Value {
        if (a.fn == Aggregate::Fn::Count) return static_cast<double>(s.count);
        if (s.count == 0) return {};
        switch (a.fn) {
            case Aggregate::Fn::Sum: return s.sum;
            case Aggregate::Fn::Avg: return s.sum / static_cast<double>(s.count);
            case Aggregate::Fn::Min: return s.min;
            case Aggregate::Fn::Max: return s.max;
            default:
                if (s.sketch.count() == 0) return {};
                return std::clamp(s.sketch.quantile(a.percentile / 100), s.min, s.max);
        }
    };
    const std::vector<State> none(spec_->aggregates.size());
    const auto add_row = [&](std::int64_t time, const std::vector<std::string>& by, const std::vector<State>& states) {
        std::vector<Value> row;
        if (timed) row.emplace_back(static_cast<double>(time) / 1000);
        for (const auto& v : by) row.emplace_back(v);
        for (std::size_t i = 0; i < states.size(); ++i) row.push_back(cell(spec_->aggregates[i], states[i]));
        t.rows.push_back(std::move(row));
    };

    const auto less = [](const std::vector<std::string>& a, const std::vector<std::string>& b) {
        for (std::size_t i = 0; i < a.size(); ++i) {
            if (const int c = compare_values(a[i], b[i]); c != 0) return c < 0;
        }
        return a < b;  // "1" and "1.0" are different groups
    };
    using Series = std::map<std::int64_t, const std::vector<State>*>;
    std::map<std::vector<std::string>, Series, decltype(less)> series(less);
    std::int64_t lo = INT64_MAX, hi = INT64_MIN;
    for (const auto& [key, states] : groups_) {
        ByteReader k(key);
        const std::int64_t time = timed ? k.fixed<std::int64_t>() : 0;
        std::vector<std::string> by;
        for (std::size_t i = 0; i < spec_->by.size(); ++i) by.emplace_back(k.str());
        series[std::move(by)][time] = &states;
        lo = std::min(lo, time);
        hi = std::max(hi, time);
    }

    if (series.empty()) {
        if (!timed && spec_->by.empty()) add_row(0, {}, none);  // "stats count" of nothing is 0
        return t;
    }
    if (!timed) {
        for (const auto& [by, s] : series) add_row(0, by, *s.begin()->second);
        return t;
    }
    const auto buckets = (static_cast<std::uint64_t>(hi) - static_cast<std::uint64_t>(lo)) / static_cast<std::uint64_t>(spec_->span_ms) + 1;
    if (buckets > max_rows / series.size()) {
        throw std::length_error("timechart would have more than " + std::to_string(max_rows) +
                                " rows; use a larger span or a narrower time range");
    }
    for (std::int64_t time = lo; time <= hi; time += spec_->span_ms) {
        for (const auto& [by, s] : series) {
            const auto it = s.find(time);
            add_row(time, by, it == s.end() ? none : *it->second);
        }
    }
    return t;
}

}  // namespace mobs
