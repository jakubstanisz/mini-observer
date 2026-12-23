#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace mobs {

// A mistake in the query text, with the byte position it was found at.
struct ParseError : std::runtime_error {
    ParseError(std::size_t pos, const std::string& msg) : std::runtime_error(msg), position(pos) {}
    std::size_t position;
};

enum class CompareOp { Eq, Ne, Lt, Le, Gt, Ge };

struct Expr {
    enum class Kind { All, And, Or, Not, Phrase, Compare };
    Kind kind = Kind::All;
    std::vector<std::unique_ptr<Expr>> children;  // And, Or: 2+; Not: 1

    std::vector<std::string> tokens;  // Phrase: consecutive tokens, lower case
    bool prefix = false;              // last token or value ends with '*'

    std::string field;  // Compare
    CompareOp op = CompareOp::Eq;
    std::string value;
    std::optional<double> number;  // value as a number
    bool numeric_eq = false;       // = and != compare numbers when both sides are numeric ("where")
};
using ExprPtr = std::unique_ptr<Expr>;

struct Aggregate {
    enum class Fn { Count, Sum, Avg, Min, Max, Percentile };
    Fn fn = Fn::Count;
    std::string field;  // empty only for plain count
    double percentile = 0;
    std::string name;  // output column
};

struct WhereCommand { ExprPtr expr; };
struct StatsCommand {
    std::vector<Aggregate> aggregates;
    std::vector<std::string> by;
    std::int64_t span_ms = 0;  // > 0 for timechart
};
struct SortCommand {
    struct Key { std::string field; bool descending; };
    std::vector<Key> keys;
};
struct HeadCommand { std::size_t n; };
// Adds the columns expected, score and anomaly (0 or 1) to each row of a table.
struct AnomaliesCommand {
    std::string field;  // empty: the last column
    std::size_t window = 30;
    double threshold = 4;
};
using Command = std::variant<WhereCommand, StatsCommand, SortCommand, HeadCommand, AnomaliesCommand>;

struct Query {
    ExprPtr filter;  // never null
    std::vector<Command> commands;
};

// Throws ParseError.
Query parse_query(std::string_view text);

}  // namespace mobs
