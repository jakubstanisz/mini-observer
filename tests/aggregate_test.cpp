#include "query/aggregate.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <random>

using namespace mobs;

TEST(QuantileSketch, ErrorIsWithinTheBound) {
    std::mt19937 rng(3);
    std::lognormal_distribution<double> dist(3, 2);
    QuantileSketch all, a, b;
    std::vector<double> v;
    for (int i = 0; i < 20000; ++i) {
        const double x = i % 10 == 0 ? -dist(rng) : dist(rng);
        v.push_back(x);
        all.add(x);
        (i % 3 ? a : b).add(x);
    }
    std::sort(v.begin(), v.end());
    a.merge(b);
    ByteWriter w;
    a.encode(w);
    ByteReader r(w.data());
    const auto decoded = QuantileSketch::decode(r);
    for (double q : {0.0, 0.01, 0.05, 0.25, 0.5, 0.95, 0.99, 1.0}) {
        const double exact = v[static_cast<std::size_t>(q * (static_cast<double>(v.size()) - 1))];
        EXPECT_NEAR(all.quantile(q), exact, std::fabs(exact) * 0.0101) << q;
        EXPECT_EQ(a.quantile(q), all.quantile(q)) << "merge must be exact";
        EXPECT_EQ(decoded.quantile(q), all.quantile(q));
    }
}

TEST(QuantileSketch, Zeros) {
    QuantileSketch s;
    s.add(0);
    s.add(0);
    s.add(5);
    EXPECT_EQ(s.quantile(0.5), 0);
    EXPECT_NEAR(s.quantile(1), 5, 0.05);
}

TEST(Aggregator, MemoryLimit) {
    StatsCommand spec;
    spec.aggregates.push_back({Aggregate::Fn::Count, "", 0, "count"});
    spec.by = {"id"};
    Aggregator a(spec, std::make_shared<MemoryBudget>(10'000));
    EXPECT_THROW(
        for (int i = 0; i < 1000; ++i) {
            const std::string id = std::to_string(i);
            a.add(0, [&](std::string_view) { return std::optional<std::string_view>(id); });
        },
        MemoryLimitExceeded);
}
