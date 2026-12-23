// Lexer and recursive-descent parser. Grammar: docs/DESIGN.md.
#include <algorithm>
#include <cmath>

#include "query/ast.hpp"
#include "util/number.hpp"
#include "util/text.hpp"

namespace mobs {
namespace {

constexpr std::size_t kMaxQuery = 16 * 1024;
constexpr int kMaxDepth = 64;
constexpr std::string_view kDelimiters = " \t\n\r|(),=<>!\"";

struct Token {
    enum class Kind { Word, Quoted, Op, Pipe, Open, Close, Comma, End };
    Kind kind;
    std::string text;
    std::size_t pos;
};

std::vector<Token> tokenize(std::string_view s) {
    using K = Token::Kind;
    std::vector<Token> out;
    std::size_t i = 0;
    while (i < s.size()) {
        const char c = s[i];
        const std::size_t start = i;
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            ++i;
        } else if (c == '|') {
            out.push_back({K::Pipe, "|", i++});
        } else if (c == '(') {
            out.push_back({K::Open, "(", i++});
        } else if (c == ')') {
            out.push_back({K::Close, ")", i++});
        } else if (c == ',') {
            out.push_back({K::Comma, ",", i++});
        } else if (c == '=' || c == '<' || c == '>' || c == '!') {
            std::string op(1, c);
            ++i;
            if (c != '=' && i < s.size() && s[i] == '=') {
                op += '=';
                ++i;
            }
            if (op == "!") throw ParseError(start, "expected '!='");
            out.push_back({K::Op, std::move(op), start});
        } else if (c == '"') {
            std::string text;
            for (++i; i < s.size() && s[i] != '"'; ++i) {
                if (s[i] == '\\' && i + 1 < s.size()) ++i;
                text += s[i];
            }
            if (i == s.size()) throw ParseError(start, "missing closing quote");
            ++i;
            out.push_back({K::Quoted, std::move(text), start});
        } else {
            while (i < s.size() && kDelimiters.find(s[i]) == std::string_view::npos) ++i;
            out.push_back({K::Word, std::string(s.substr(start, i - start)), start});
        }
    }
    out.push_back({K::End, "", s.size()});
    return out;
}

class Parser {
public:
    explicit Parser(std::string_view text) : tokens_(tokenize(text)) {}

    Query run() {
        Query q;
        if (at(K::End) || at(K::Pipe)) q.filter = std::make_unique<Expr>();
        else q.filter = parse_or(false);
        while (accept(K::Pipe)) q.commands.push_back(command());
        if (!at(K::End)) fail("unexpected '" + peek().text + "'");
        return q;
    }

private:
    using K = Token::Kind;

    const Token& peek(std::size_t ahead = 0) const { return tokens_[std::min(i_ + ahead, tokens_.size() - 1)]; }
    bool at(K k) const { return peek().kind == k; }
    bool at_word(std::string_view w) const { return at(K::Word) && iequals(peek().text, w); }
    // Operators are upper case only, so that a search for the word "or" stays possible.
    bool at_keyword(std::string_view w) const { return at(K::Word) && peek().text == w; }
    Token take() { return tokens_[at(K::End) ? i_ : i_++]; }
    bool accept(K k) {
        if (!at(k)) return false;
        ++i_;
        return true;
    }
    bool accept_word(std::string_view w) {
        if (!at_word(w)) return false;
        ++i_;
        return true;
    }
    [[noreturn]] void fail(const std::string& msg) const { throw ParseError(peek().pos, msg); }
    std::string name(const char* what) {
        if (!at(K::Word) && !at(K::Quoted)) fail(std::string("expected ") + what);
        return take().text;
    }

    // `where` is true inside a where command: comparisons only.
    ExprPtr parse_or(bool where) {
        auto first = parse_and(where);
        if (!at_keyword("OR")) return first;
        auto e = std::make_unique<Expr>();
        e->kind = Expr::Kind::Or;
        e->children.push_back(std::move(first));
        while (at_keyword("OR")) {
            take();
            e->children.push_back(parse_and(where));
        }
        return e;
    }

    ExprPtr parse_and(bool where) {
        auto first = parse_unary(where);
        auto e = std::make_unique<Expr>();
        e->kind = Expr::Kind::And;
        e->children.push_back(std::move(first));
        while (true) {
            if (at_keyword("AND")) take();
            else if (at(K::End) || at(K::Pipe) || at(K::Close) || at_keyword("OR")) break;
            e->children.push_back(parse_unary(where));
        }
        return e->children.size() == 1 ? std::move(e->children[0]) : std::move(e);
    }

    ExprPtr parse_unary(bool where) {
        struct Depth {
            int& d;
            explicit Depth(int& x) : d(x) { ++d; }
            ~Depth() { --d; }
        } guard(depth_);
        if (depth_ > kMaxDepth) fail("expression is nested too deeply");

        if (at_keyword("NOT")) {
            take();
            auto e = std::make_unique<Expr>();
            e->kind = Expr::Kind::Not;
            e->children.push_back(parse_unary(where));
            return e;
        }
        if (accept(K::Open)) {
            auto e = parse_or(where);
            if (!accept(K::Close)) fail("expected ')'");
            return e;
        }
        if (at_keyword("AND") || at_keyword("OR")) fail("expected a search term before '" + peek().text + "'");
        if (!at(K::Word) && !at(K::Quoted)) {
            fail(at(K::End) || at(K::Pipe) ? "expected a search term" : "unexpected '" + peek().text + "'");
        }
        if (peek(1).kind == K::Op) return comparison(where);
        if (where) fail("expected a comparison such as status>=500");
        return phrase();
    }

    ExprPtr comparison(bool where) {
        auto e = std::make_unique<Expr>();
        e->kind = Expr::Kind::Compare;
        e->field = take().text;
        if (e->field.empty()) fail("field name is empty");
        const Token op = take();
        e->op = op.text == "=" ? CompareOp::Eq : op.text == "!=" ? CompareOp::Ne : op.text == "<" ? CompareOp::Lt
              : op.text == "<=" ? CompareOp::Le : op.text == ">" ? CompareOp::Gt : CompareOp::Ge;
        const bool quoted = at(K::Quoted);
        const std::size_t pos = peek().pos;
        e->value = name("a value");
        e->number = parse_number(e->value);
        e->numeric_eq = where;
        const bool equality = e->op == CompareOp::Eq || e->op == CompareOp::Ne;
        if (!equality && !e->number) throw ParseError(pos, "'" + op.text + "' needs a number");
        if (equality && !where && !quoted) e->prefix = strip_star(e->value, pos);
        return e;
    }

    static bool strip_star(std::string& s, std::size_t pos) {
        const auto star = s.find('*');
        if (star == std::string::npos) return false;
        if (star + 1 != s.size()) throw ParseError(pos + star, "'*' is supported only at the end");
        s.pop_back();
        return true;
    }

    ExprPtr phrase() {
        const bool quoted = at(K::Quoted);
        const std::size_t pos = peek().pos;
        std::string text = take().text;
        auto e = std::make_unique<Expr>();
        const bool star = !quoted && strip_star(text, pos);
        if (star && text.empty()) return e;  // "*" matches everything
        e->kind = Expr::Kind::Phrase;
        std::size_t p = 0;
        for (auto t = next_token(text, p); !t.empty(); t = next_token(text, p)) e->tokens.push_back(to_lower(t));
        if (e->tokens.empty()) throw ParseError(pos, "search term has no letters or digits");
        e->prefix = star && is_token_char(text.back());  // in "web-*" the star adds nothing
        return e;
    }

    Command command() {
        if (accept_word("where")) return WhereCommand{parse_or(true)};
        if (accept_word("stats")) return stats(false);
        if (accept_word("timechart")) return stats(true);
        if (accept_word("sort")) return sort();
        if (accept_word("anomalies")) return anomalies();
        if (accept_word("head")) return HeadCommand{integer("a number of rows")};
        fail(at(K::Word) ? "unknown command '" + peek().text + "'" : "expected a command");
    }

    AnomaliesCommand anomalies() {
        AnomaliesCommand c;
        while (at(K::Word)) {
            const Token option = take();
            if (!at(K::Op) || peek().text != "=") fail("expected '=' after '" + option.text + "'");
            take();
            const std::size_t pos = peek().pos;
            if (option.text == "field") {
                c.field = name("a column name");
            } else if (option.text == "window") {
                c.window = integer("a number of rows");
                if (c.window < 4 || c.window > 10'000) throw ParseError(pos, "window must be between 4 and 10000");
            } else if (option.text == "threshold") {
                const auto n = parse_number(name("a number"));
                if (!n || *n <= 0) throw ParseError(pos, "threshold must be a positive number");
                c.threshold = *n;
            } else {
                throw ParseError(option.pos, "unknown option '" + option.text + "', use field, window or threshold");
            }
        }
        return c;
    }

    std::size_t integer(const char* what) {
        const std::size_t pos = peek().pos;
        const auto n = parse_number(name(what));
        if (!n || *n < 1 || *n > 1e9 || *n != std::floor(*n)) throw ParseError(pos, "expected a positive whole number");
        return static_cast<std::size_t>(*n);
    }

    SortCommand sort() {
        SortCommand s;
        do {
            const std::size_t pos = peek().pos;
            std::string f = name("a field to sort by");
            const bool desc = f.starts_with('-');
            if (desc || f.starts_with('+')) f.erase(0, 1);
            if (f.empty()) throw ParseError(pos, "expected a field to sort by");
            s.keys.push_back({std::move(f), desc});
            accept(K::Comma);
        } while (at(K::Word) || at(K::Quoted));
        return s;
    }

    std::int64_t span() {
        const std::size_t pos = peek().pos;
        const std::string t = name("a duration such as 5m");
        const auto unit = t.find_first_not_of("0123456789");
        const auto n = parse_number(std::string_view(t).substr(0, unit));
        const std::string u = unit == std::string::npos ? "" : t.substr(unit);
        const double ms = u == "ms" ? 1 : u == "s" ? 1e3 : u == "m" ? 6e4 : u == "h" ? 3.6e6 : u == "d" ? 8.64e7 : 0;
        if (!n || *n < 1 || ms == 0 || *n * ms > 8.64e10) throw ParseError(pos, "expected a duration such as 30s, 5m or 1h");
        return static_cast<std::int64_t>(*n * ms);
    }

    StatsCommand stats(bool timechart) {
        StatsCommand s;
        if (timechart) {
            s.span_ms = 60'000;
            if (at_word("span") && peek(1).kind == K::Op && peek(1).text == "=") {
                i_ += 2;
                s.span_ms = span();
            }
        }
        do {
            s.aggregates.push_back(aggregate());
            accept(K::Comma);
        } while (at(K::Word) && !at_word("by"));
        if (accept_word("by")) {
            do {
                if (timechart && !s.by.empty()) fail("timechart supports one field after 'by'");
                s.by.push_back(name("a field after 'by'"));
                accept(K::Comma);
            } while (at(K::Word) || at(K::Quoted));
        }
        std::vector<std::string> columns = s.by;
        if (timechart) columns.push_back("_time");
        for (const auto& a : s.aggregates) columns.push_back(a.name);
        std::sort(columns.begin(), columns.end());
        const auto dup = std::adjacent_find(columns.begin(), columns.end());
        if (dup != columns.end()) fail("column '" + *dup + "' appears twice, rename it with 'as'");
        return s;
    }

    Aggregate aggregate() {
        const std::size_t pos = peek().pos;
        const std::string fn = to_lower(name("an aggregate such as count or avg(field)"));
        Aggregate a;
        if (fn == "count") a.fn = Aggregate::Fn::Count;
        else if (fn == "sum") a.fn = Aggregate::Fn::Sum;
        else if (fn == "avg") a.fn = Aggregate::Fn::Avg;
        else if (fn == "min") a.fn = Aggregate::Fn::Min;
        else if (fn == "max") a.fn = Aggregate::Fn::Max;
        else {
            const auto p = fn.starts_with('p') ? parse_number(std::string_view(fn).substr(1)) : std::nullopt;
            if (!p || *p < 0 || *p > 100) throw ParseError(pos, "unknown aggregate '" + fn + "'");
            a.fn = Aggregate::Fn::Percentile;
            a.percentile = *p;
        }
        a.name = fn;
        if (accept(K::Open)) {
            a.field = name("a field name");
            if (!accept(K::Close)) fail("expected ')'");
            a.name += "(" + a.field + ")";
        } else if (a.fn != Aggregate::Fn::Count) {
            fail("expected '(' and a field name");
        }
        if (accept_word("as")) a.name = name("a name after 'as'");
        return a;
    }

    std::vector<Token> tokens_;
    std::size_t i_ = 0;
    int depth_ = 0;
};

}  // namespace

Query parse_query(std::string_view text) {
    if (text.size() > kMaxQuery) throw ParseError(kMaxQuery, "query is too long");
    return Parser(text).run();
}

}  // namespace mobs
