#include "util/text.hpp"

#include <gtest/gtest.h>

using namespace mobs;

namespace {
FieldList fields(std::string_view raw) {
    FieldList f;
    extract_fields(raw, f);
    return f;
}
}  // namespace

TEST(Text, Tokens) {
    std::vector<std::string> got;
    const std::string_view s = "GET /api/v1?x=10.0.0.1 żółw_1!";
    std::size_t pos = 0;
    for (auto t = next_token(s, pos); !t.empty(); t = next_token(s, pos)) got.emplace_back(t);
    EXPECT_EQ(got, (std::vector<std::string>{"GET", "api", "v1", "x", "10", "0", "0", "1", "żółw_1"}));
}

TEST(Text, KeyValueFields) {
    EXPECT_EQ(fields(R"(ts=1 level=ERROR msg="no space left" url=/a?b=1&c=2, k.v=[x] =bad 9x=1 e=)"),
              (FieldList{{"ts", "1"}, {"level", "ERROR"}, {"msg", "no space left"}, {"url", "/a?b=1&c=2"}}));
    EXPECT_EQ(fields("a=\"open"), (FieldList{{"a", "\"open"}}));
}

TEST(Text, JsonFields) {
    EXPECT_EQ(fields(R"({"a":1,"b":{"c":"x","d":[1]},"e":true,"f":null,"g":1.5})"),
              (FieldList{{"a", "1"}, {"b.c", "x"}, {"e", "true"}, {"g", "1.5"}}));
    EXPECT_EQ(fields("{broken a=1"), (FieldList{{"a", "1"}}));
}

TEST(Text, FieldPrecedence) {
    const Event e{0, "real", "s", "t", "host=fake a=1 a=2 b=raw", {{"b", "explicit"}}};
    EventView v;
    v.assign(e);
    EventFields f(v);
    EXPECT_EQ(f.get("host"), "real");
    EXPECT_EQ(f.get("a"), "1");
    EXPECT_EQ(f.get("b"), "explicit");
    EXPECT_FALSE(f.get("zzz"));
}
