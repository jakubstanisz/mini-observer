#include "query/filter.hpp"

#include <algorithm>
#include <iterator>

#include "util/number.hpp"

namespace mobs {

bool phrase_matches(const Expr& e, std::string_view raw) {
    const auto token_matches = [&](std::size_t i, std::string_view t) {
        const bool last = i + 1 == e.tokens.size();
        return last && e.prefix ? istarts_with(t, e.tokens[i]) : iequals(t, e.tokens[i]);
    };
    std::size_t pos = 0;
    for (auto t = next_token(raw, pos); !t.empty(); t = next_token(raw, pos)) {
        if (!token_matches(0, t)) continue;
        std::size_t p = pos, i = 1;
        while (i < e.tokens.size() && token_matches(i, next_token(raw, p))) ++i;
        if (i == e.tokens.size()) return true;
    }
    return false;
}

bool compare_matches(const Expr& e, const std::optional<std::string_view>& field) {
    if (!field) return false;
    if (e.op == CompareOp::Eq || e.op == CompareOp::Ne) {
        bool equal;
        const auto n = e.numeric_eq && e.number ? parse_number(*field) : std::nullopt;
        if (n) equal = *n == *e.number;
        else equal = e.prefix ? istarts_with(*field, e.value) : iequals(*field, e.value);
        return equal == (e.op == CompareOp::Eq);
    }
    const auto n = parse_number(*field);
    if (!n) return false;
    switch (e.op) {
        case CompareOp::Lt: return *n < *e.number;
        case CompareOp::Le: return *n <= *e.number;
        case CompareOp::Gt: return *n > *e.number;
        default: return *n >= *e.number;
    }
}

namespace {
using Ordinals = std::vector<std::uint32_t>;

std::optional<Ordinals> term_or_prefix(const Segment& s, const std::string& term, bool prefix) {
    // Reading more postings than this costs more than it saves.
    if (prefix) return s.lookup_prefix(term, s.event_count());
    return s.lookup(term);
}

Ordinals intersect(const Ordinals& a, const Ordinals& b) {
    Ordinals out;
    std::set_intersection(a.begin(), a.end(), b.begin(), b.end(), std::back_inserter(out));
    return out;
}
}  // namespace

std::optional<Ordinals> candidates(const Expr& e, const Segment& s) {
    std::optional<Ordinals> result;
    switch (e.kind) {
        case Expr::Kind::And:
            for (const auto& c : e.children) {
                auto r = candidates(*c, s);
                if (!r) continue;
                result = result ? intersect(*result, *r) : std::move(*r);
                if (result->empty()) break;
            }
            return result;
        case Expr::Kind::Or:
            result.emplace();
            for (const auto& c : e.children) {
                auto r = candidates(*c, s);
                if (!r) return std::nullopt;
                Ordinals merged;
                std::set_union(result->begin(), result->end(), r->begin(), r->end(), std::back_inserter(merged));
                result = std::move(merged);
            }
            return result;
        case Expr::Kind::Phrase:
            for (std::size_t i = 0; i < e.tokens.size(); ++i) {
                auto r = term_or_prefix(s, word_term(e.tokens[i]), e.prefix && i + 1 == e.tokens.size());
                if (!r) continue;
                result = result ? intersect(*result, *r) : std::move(*r);
                if (result->empty()) break;
            }
            return result;
        case Expr::Kind::Compare:
            // Numeric equality ("500" = "500.0") and ranges have no single term.
            if (e.op != CompareOp::Eq || e.numeric_eq || is_virtual_field(e.field)) return std::nullopt;
            return term_or_prefix(s, field_term(e.field, e.value), e.prefix);
        case Expr::Kind::All:
        case Expr::Kind::Not: return std::nullopt;  // the complement of a superset is not a superset
    }
    return std::nullopt;
}

}  // namespace mobs
