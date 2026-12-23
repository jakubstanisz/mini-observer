#include "util/text.hpp"

#include <gtest/gtest.h>

#include <algorithm>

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
    EventFields f;
    f.reset(v);
    EXPECT_EQ(f.get("host"), "real");
    EXPECT_EQ(f.get("a"), "1");
    EXPECT_EQ(f.get("b"), "explicit");
    EXPECT_FALSE(f.get("zzz"));
}

// The indexer lists all fields, queries look up single ones: both must see the same.
TEST(Text, LookupAgreesWithFullExtraction) {
    const char* samples[] = {
        R"({"a":{"b":1,"c":{"d":"x"}},"a.b":2,"n":null,"arr":[{"a":1}],"a":{"e":true},"a":7,"":5,"x.":{"y":1.50}})",
        R"({"a.c":{"d":1},"a":{"c.d":2,"":{"":3}}})",
        R"(a=1 b="two words" a=3 c.d=4 e= "f=1" g="open h=2)",
        "{not json a=1}",
        "",
    };
    EventFields lookup;
    for (const char* raw : samples) {
        FieldList all;
        extract_fields(raw, all);
        EventView v;
        v.raw = raw;
        lookup.reset(v);
        for (const auto& [name, unused] : all) {
            const auto first = std::find_if(all.begin(), all.end(), [&, n = name](const auto& f) { return f.first == n; });
            ASSERT_EQ(lookup.get(name), first->second) << raw << " field " << name;
        }
        for (const char* name : {"n", "arr", "a.c", "zz", "a.", "."}) {
            const bool listed = std::any_of(all.begin(), all.end(), [&](const auto& f) { return f.first == name; });
            EXPECT_EQ(lookup.get(name).has_value(), listed) << raw << " field " << name;
        }
    }
}
