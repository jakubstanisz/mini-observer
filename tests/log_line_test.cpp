#include <gtest/gtest.h>

#include <cstdlib>
#include <ctime>

#include "agent/log_line.hpp"

using namespace mobs;

namespace {

constexpr std::int64_t kNow = 1'782'900'000'000;  // 2026-07-01T10:00:00Z

// Times without a zone mean local time, so the tests fix the zone.
struct LogLine : testing::Test {
    LogLine() { set("UTC"); }
    ~LogLine() override { ::unsetenv("TZ"), ::tzset(); }
    static void set(const char* zone) { ::setenv("TZ", zone, 1), ::tzset(); }
    static std::int64_t at(std::string_view line) { return find_timestamp(line, kNow).value_or(-1); }
};

using Fields = std::vector<std::pair<std::string_view, std::string_view>>;

}  // namespace

TEST_F(LogLine, TimestampForms) {
    constexpr std::int64_t t = 1'782'896'400'000;  // 09:00:00Z on the same day
    EXPECT_EQ(at("2026-07-01T09:00:00Z start"), t);
    EXPECT_EQ(at("2026-07-01T09:00:00.25Z start"), t + 250);
    EXPECT_EQ(at("2026-07-01T11:00:00.123456+02:00 start"), t + 123);
    EXPECT_EQ(at("[2026-07-01 04:30:00 -0430] start"), t);
    EXPECT_EQ(at("2026-07-01 09:00:00,007 INFO start"), t + 7);
    EXPECT_EQ(at("2026/07/01 09:00:00 [error] 31#31: start"), t);
    EXPECT_EQ(at("10.0.0.7 - - [01/Jul/2026:11:00:00 +0200] \"GET / HTTP/1.1\" 200 5"), t);
    EXPECT_EQ(at("127.0.0.1 - - [01/Jul/2026 09:00:00] \"GET / HTTP/1.1\" 200 -"), t);
    EXPECT_EQ(at("Jul  1 09:00:00 web-1 sshd[7]: start"), t);
    EXPECT_EQ(at(R"({"level":"info","ts":"2026-07-01T09:00:00Z"})"), t);
}

TEST_F(LogLine, TimesWithoutZoneAreLocal) {
    set("Europe/Warsaw");
    EXPECT_EQ(at("2026-07-01 11:00:00 start"), 1'782'896'400'000);
    EXPECT_EQ(at("2026-01-01 01:00:00 start"), 1'767'225'600'000);  // winter time
    EXPECT_EQ(at("2026-07-01T09:00:00Z start"), 1'782'896'400'000);
}

TEST_F(LogLine, SyslogYearIsTheLatestInThePast) {
    EXPECT_EQ(at("Dec 31 23:59:59 web-1 x"), 1'767'225'599'000);  // 2025
    EXPECT_EQ(at("Feb 29 00:00:00 web-1 x"), 1'709'164'800'000);  // 2024
}

TEST_F(LogLine, NoTimestamp) {
    for (const char* line : {"", "start", "2026-07-01", "2026-13-01 09:00:00", "2026-02-30 09:00:00", "2026-07-01 25:00:00",
                             "12026-07-01 09:00:00", "May be", "99/Jul/2026:09:00:00", "2030-01-01 00:00:00 the licence ends"}) {
        EXPECT_EQ(at(line), -1) << line;
    }
    EXPECT_EQ(at(std::string(300, 'x') + "2026-07-01 09:00:00"), -1);
}

TEST_F(LogLine, AccessLog) {
    EXPECT_EQ(access_log_fields(R"(::1 - ann [01/Jul/2026:11:00:00 +0200] "GET /a/b?q=1 HTTP/1.1" 404 153 "https://x.pl/" "curl/8.7")"),
              (Fields{{"client", "::1"}, {"status", "404"}, {"bytes", "153"}, {"method", "GET"}, {"path", "/a/b"}, {"user_agent", "curl/8.7"}}));
    EXPECT_EQ(access_log_fields(R"(10.0.0.7 - - [01/Jul/2026:11:00:00 +0200] "HEAD / HTTP/1.0" 304 -)"),
              (Fields{{"client", "10.0.0.7"}, {"status", "304"}, {"method", "HEAD"}, {"path", "/"}}));
    // A scanner speaking TLS to a plain port
    EXPECT_EQ(access_log_fields(R"(10.0.0.7 - - [01/Jul/2026:11:00:00 +0200] "\x16\x03\x01" 400 157 "-" "-")"),
              (Fields{{"client", "10.0.0.7"}, {"status", "400"}, {"bytes", "157"}, {"user_agent", "-"}}));
    for (const char* line : {"", "level=INFO msg=x", R"(a - - [t] "GET / HTTP/1.1" ok 5)", R"(a - - [t] "GET / HTTP/1.1" 200)", "a [b] \"c\" 200 1"}) {
        EXPECT_TRUE(access_log_fields(line).empty()) << line;
    }
}

TEST_F(LogLine, InvalidUtf8IsReplaced) {
    EXPECT_EQ(to_utf8("zażółć 🎄"), "zażółć 🎄");
    EXPECT_EQ(to_utf8("a\xFF" "b\xC5"), "a\uFFFDb\uFFFD");
    EXPECT_EQ(to_utf8("\xE2\x82x€"), "\uFFFD\uFFFDx€");
}
