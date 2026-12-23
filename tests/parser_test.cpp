#include <gtest/gtest.h>

#include "query/ast.hpp"

using namespace mobs;

namespace {
std::string show(const Expr& e) {
    const auto list = [&](const char* op) {
        std::string s = std::string("(") + op;
        for (const auto& c : e.children) s += " " + show(*c);
        return s + ")";
    };
    switch (e.kind) {
        case Expr::Kind::All: return "*";
        case Expr::Kind::And: return list("and");
        case Expr::Kind::Or: return list("or");
        case Expr::Kind::Not: return list("not");
        case Expr::Kind::Phrase: {
            std::string s;
            for (const auto& t : e.tokens) s += (s.empty() ? "" : "_") + t;
            return s + (e.prefix ? "*" : "");
        }
        case Expr::Kind::Compare: {
            const char* ops[] = {"=", "!=", "<", "<=", ">", ">="};
            return e.field + ops[static_cast<int>(e.op)] + e.value + (e.prefix ? "*" : "");
        }
    }
    return "?";
}
std::string filter(const char* q) { return show(*parse_query(q).filter); }
}  // namespace

TEST(Parser, Filters) {
    EXPECT_EQ(filter(""), "*");
    EXPECT_EQ(filter("*"), "*");
    EXPECT_EQ(filter("Error disk"), "(and error disk)");
    EXPECT_EQ(filter("a b OR c AND NOT d"), "(or (and a b) (and c (not d)))");
    EXPECT_EQ(filter("(a OR b) c"), "(and (or a b) c)");
    EXPECT_EQ(filter("status>=500 host = web* x!=\"a b*\""), "(and status>=500 host=web* x!=a b*)");
    EXPECT_EQ(filter("10.0.0.1"), "10_0_0_1");
    EXPECT_EQ(filter("time*"), "time*");
    EXPECT_EQ(filter("web-*"), "web");
    EXPECT_EQ(filter("\"No space \\\"left\\\"\""), "no_space_left");
    EXPECT_EQ(filter("not and or"), "(and not and or)");
}

TEST(Parser, Commands) {
    const auto q = parse_query(
        "error | where status>=500 AND a=b | stats count, avg(ms) as m p95(ms) by host, path | sort -count +host | head 5");
    ASSERT_EQ(q.commands.size(), 4u);
    const auto& s = std::get<StatsCommand>(q.commands[1]);
    ASSERT_EQ(s.aggregates.size(), 3u);
    EXPECT_EQ(s.aggregates[1].name, "m");
    EXPECT_EQ(s.aggregates[2].name, "p95(ms)");
    EXPECT_EQ(s.aggregates[2].percentile, 95);
    EXPECT_EQ(s.by, (std::vector<std::string>{"host", "path"}));
    const auto& sort = std::get<SortCommand>(q.commands[2]);
    EXPECT_TRUE(sort.keys[0].descending);
    EXPECT_FALSE(sort.keys[1].descending);
    EXPECT_EQ(sort.keys[1].field, "host");
    EXPECT_EQ(std::get<HeadCommand>(q.commands[3]).n, 5u);

    const auto t = parse_query("| timechart span=5m count by host");
    EXPECT_EQ(std::get<StatsCommand>(t.commands[0]).span_ms, 300'000);
}

TEST(Parser, ErrorsPointAtTheProblem) {
    struct Case { const char* q; std::size_t pos; const char* text; };
    for (const auto& c : std::initializer_list<Case>{
             {"error |", 7, "expected a command"},
             {"error | frobnicate", 8, "unknown command 'frobnicate'"},
             {"(a OR b", 7, "expected ')'"},
             {"a )", 2, "unexpected ')'"},
             {"a OR", 4, "expected a search term"},
             {"OR a", 0, "expected a search term before 'OR'"},
             {"status>abc", 7, "'>' needs a number"},
             {"a !b", 2, "expected '!='"},
             {"\"open", 0, "missing closing quote"},
             {"f*o", 1, "'*' is supported only at the end"},
             {"---", 0, "search term has no letters or digits"},
             {"| stats median(x)", 8, "unknown aggregate 'median'"},
             {"| stats avg", 11, "expected '('"},
             {"| stats count count", 19, "column 'count' appears twice"},
             {"| head 0", 7, "expected a positive whole number"},
             {"| timechart span=5x count", 17, "expected a duration"},
             {"| where error", 8, "expected a comparison"}}) {
        try {
            parse_query(c.q);
            ADD_FAILURE() << "accepted: " << c.q;
        } catch (const ParseError& e) {
            EXPECT_EQ(e.position, c.pos) << c.q << " -> " << e.what();
            EXPECT_TRUE(std::string(e.what()).starts_with(c.text)) << c.q << " -> " << e.what();
        }
    }
}

TEST(Parser, DeepNestingIsRefused) {
    EXPECT_THROW(parse_query(std::string(5000, '(')), ParseError);
    std::string nots;
    for (int i = 0; i < 1000; ++i) nots += "NOT ";
    EXPECT_THROW(parse_query(nots + "a"), ParseError);
}
