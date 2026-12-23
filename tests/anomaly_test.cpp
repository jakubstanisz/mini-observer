#include "query/anomaly.hpp"

#include <gtest/gtest.h>

#include <cmath>
#include <random>

using namespace mobs;

TEST(RollingMad, HandComputed) {
    RollingMad d(5);
    EXPECT_FALSE(d.next(1).valid);
    EXPECT_FALSE(d.next(2).valid);
    d.next(3);
    d.next(4);
    d.next(5);
    const auto s = d.next(10);  // history 1..5: median 3, MAD 1
    EXPECT_TRUE(s.valid);
    EXPECT_EQ(s.expected, 3);
    EXPECT_NEAR(s.score, 7 / 1.4826, 1e-9);
    EXPECT_EQ(d.next(4).expected, 4);  // history 2,3,4,5,10
}

TEST(RollingMad, EarlierOutliersDoNotHideLaterOnes) {
    std::mt19937 rng(1);
    std::normal_distribution<double> noise(100, 5);
    RollingMad d(30);
    int false_alarms = 0;
    for (int i = 0; i < 1000; ++i) {
        const bool spike = i > 100 && i % 20 == 0;
        const auto s = d.next(spike ? 200 : noise(rng));
        if (spike) EXPECT_GT(s.score, 6) << i;
        else if (s.valid && std::fabs(s.score) > 6) ++false_alarms;
    }
    EXPECT_LT(false_alarms, 5);
}

TEST(RollingMad, ConstantSeries) {
    RollingMad d(10);
    for (int i = 0; i < 20; ++i) d.next(100);
    EXPECT_EQ(d.next(100).score, 0);
    EXPECT_NEAR(d.next(100.5).score, 0.5, 1e-9);  // half of the 1% floor
    EXPECT_NEAR(d.next(110).score, 10, 1e-9);
}
