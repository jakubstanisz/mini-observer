#include "storage/segment.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <map>
#include <random>
#include <set>

#include "util/text.hpp"

using namespace mobs;

namespace {

std::vector<Event> sample(int n) {
    std::mt19937 rng(1);
    std::vector<Event> out;
    for (int i = 0; i < n; ++i) {
        out.push_back({static_cast<std::int64_t>(rng() % 5000), "web-" + std::to_string(rng() % 3), "s", "t",
                       "user=" + std::to_string(rng() % 50) + " Level=" + (rng() % 4 ? "info" : "ERROR") + " n" +
                           std::to_string(i),
                       {}});
    }
    return out;
}

std::string build(const std::vector<Event>& events, SegmentOptions opt = {}) {
    std::vector<const Event*> p;
    for (const auto& e : events) p.push_back(&e);
    return build_segment(p, 9, opt);
}

std::vector<Event> read_all(const Segment& s) {
    std::vector<Event> out;
    for (std::size_t i = 0; i < s.blocks().size(); ++i) {
        const auto b = s.read_block(i);
        EventView v;
        while (b->next(v)) out.push_back(v.to_event());
    }
    return out;
}

constexpr SegmentOptions kSmall{.block_bytes = 2000, .term_block_bytes = 300, .zstd_level = 1};

}  // namespace

TEST(Segment, StoresEventsInTimeOrder) {
    auto events = sample(1000);
    const Segment s(memory_source(build(events, kSmall)));
    EXPECT_EQ(s.gen(), 9u);
    EXPECT_GT(s.blocks().size(), 5u);
    std::stable_sort(events.begin(), events.end(), [](auto& a, auto& b) { return a.time_ms < b.time_ms; });
    EXPECT_EQ(read_all(s), events);
    EXPECT_EQ(s.min_time(), events.front().time_ms);
    EXPECT_EQ(s.max_time(), events.back().time_ms);
}

TEST(Segment, EveryTermHasExactPostings) {
    const Segment s(memory_source(build(sample(1000), kSmall)));
    std::map<std::string, std::vector<std::uint32_t>> expected;
    std::uint32_t i = 0;
    for (const Event& e : read_all(s)) {
        std::set<std::string> terms{field_term("host", e.host), field_term("source", "s"), field_term("sourcetype", "t")};
        std::size_t pos = 0;
        for (auto t = next_token(e.raw, pos); !t.empty(); t = next_token(e.raw, pos)) terms.insert(word_term(t));
        FieldList f;
        extract_fields(e.raw, f);
        for (auto& [k, v] : f) terms.insert(field_term(k, v));
        for (auto& t : terms) expected[t].push_back(i);
        ++i;
    }
    for (const auto& [term, postings] : expected) ASSERT_EQ(s.lookup(term), postings) << term;
    EXPECT_TRUE(s.lookup("wmissing").empty());
    EXPECT_TRUE(s.lookup("").empty());
    EXPECT_TRUE(s.lookup("zzz").empty());

    const auto hosts = s.lookup_prefix(field_term("host", "web"), 100000);
    ASSERT_TRUE(hosts);
    EXPECT_EQ(hosts->size(), 1000u);
    EXPECT_FALSE(s.lookup_prefix(field_term("host", "web"), 500));
}

TEST(Segment, LongTermsAreTruncatedTheSameWayOnBothSides) {
    const std::string longw(5000, 'x');
    const std::vector<Event> e{{1, "h", "s", "t", longw, {{longw, longw}}}};
    const Segment s(memory_source(build(e)));
    EXPECT_EQ(s.lookup(word_term(longw)).size(), 1u);
    EXPECT_EQ(s.lookup(field_term(longw, longw)).size(), 1u);
}

// Damage must surface as an exception, never as different data.
TEST(Segment, DetectsDamageAnywhere) {
    const auto events = sample(60);
    const std::string good = build(events, kSmall);
    const auto original = read_all(Segment(memory_source(good)));
    const auto errors = original.size();
    ASSERT_EQ(errors, 60u);
    for (std::size_t i = 0; i < good.size(); ++i) {
        std::string bad = good;
        bad[i] = static_cast<char>(bad[i] ^ 0x41);
        try {
            const Segment s(memory_source(bad));
            // Reaching here means the damage is in a data block; reading that block must throw.
            ASSERT_THROW(
                {
                    read_all(s);
                    s.lookup_prefix("", 1u << 30);
                },
                CorruptData)
                << "byte " << i;
        } catch (const CorruptData&) {
        }
    }
    for (std::size_t n = 0; n < good.size(); n += 7) {
        EXPECT_THROW(Segment(memory_source(good.substr(0, n))), CorruptData);
    }
}
