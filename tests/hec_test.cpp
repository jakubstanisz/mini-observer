#include "net/hec.hpp"

#include <gtest/gtest.h>

using namespace mobs;

TEST(Hec, ParsesConcatenatedEvents) {
    const auto r = parse_hec_body(R"({"event":"a }{ \" b"}{"event":{"x":1, "y":"z"},"host":"h"}
      {"event":5,"time":"1433188255.500","source":"s","sourcetype":"t","fields":{"a":"b","n":2}})", 42);
    ASSERT_EQ(r.status.code, 0);
    ASSERT_EQ(r.events.size(), 3u);
    EXPECT_EQ(r.events[0].raw, "a }{ \" b");
    EXPECT_EQ(r.events[0].time_ms, 42);
    EXPECT_EQ(r.events[1].raw, R"({"x":1,"y":"z"})");
    EXPECT_EQ(r.events[1].host, "h");
    EXPECT_EQ(r.events[2].raw, "5");
    EXPECT_EQ(r.events[2].time_ms, 1433188255500);
    const std::vector<std::pair<std::string, std::string>> fields{{"a", "b"}, {"n", "2"}};
    EXPECT_EQ(r.events[2].fields, fields);
}

TEST(Hec, TimeUnits) {
    for (auto t : {"1433188255.5", "1433188255500", "1433188255500000", "1433188255500000000"}) {
        const auto r = parse_hec_body(R"({"event":"x","time":)" + std::string(t) + "}", 0);
        ASSERT_EQ(r.events.size(), 1u) << t;
        EXPECT_EQ(r.events[0].time_ms, 1433188255500) << t;
    }
}

TEST(Hec, RejectsWholeRequestAndNamesTheEvent) {
    struct Case { const char* body; int code; std::size_t pos; };
    for (const auto& c : std::initializer_list<Case>{
             {R"({"event":"a"}{"event":)", 6, 1},
             {R"({"event":"a"}{"nope":1})", 12, 1},
             {R"({"event":null})", 12, 0},
             {R"({"event":""})", 13, 0},
             {R"([{"event":"a"}])", 6, 0},
             {R"({"event":"a","time":"soon"})", 6, 0},
             {R"({"event":"a","time":-1})", 6, 0},
             {R"({"event":"a","host":1})", 6, 0},
             {R"({"event":"a","fields":{"x":{"y":1}}})", 15, 0},
             {R"({"event":"a" "b"})", 6, 0}}) {
        const auto r = parse_hec_body(c.body, 0);
        EXPECT_EQ(r.status.code, c.code) << c.body;
        EXPECT_TRUE(r.events.empty());
        EXPECT_EQ(r.invalid_event, c.pos) << c.body;
    }
    EXPECT_EQ(parse_hec_body("  \n", 0).status.code, 5);
}

TEST(Hec, Auth) {
    EXPECT_FALSE(check_hec_auth("Splunk secret", "secret"));
    EXPECT_FALSE(check_hec_auth("splunk secret", "secret"));
    EXPECT_EQ(check_hec_auth(std::nullopt, "secret")->code, 2);
    EXPECT_EQ(check_hec_auth("Bearer secret", "secret")->code, 3);
    EXPECT_EQ(check_hec_auth("Splunk secre", "secret")->code, 4);
    EXPECT_EQ(check_hec_auth("Splunk secretsecret", "secret")->code, 4);
    EXPECT_EQ(check_hec_auth("Splunk ", "secret")->code, 4);
}

TEST(Hec, Json) {
    EXPECT_EQ(hec_json(hec::kSuccess), R"({"text":"Success","code":0})");
    EXPECT_EQ(hec_json(hec::kInvalidFormat, 2), R"({"text":"Invalid data format","code":6,"invalid-event-number":2})");
}
