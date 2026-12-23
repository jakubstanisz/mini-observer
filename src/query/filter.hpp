// Evaluating a filter expression on events, rows and the index.
#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string_view>
#include <vector>

#include "query/ast.hpp"
#include "storage/segment.hpp"
#include "util/text.hpp"

namespace mobs {

bool phrase_matches(const Expr& e, std::string_view raw);
bool compare_matches(const Expr& e, const std::optional<std::string_view>& field);

// `get(name)` returns the field's text, if present.
template <class GetField>
bool matches(const Expr& e, std::string_view raw, GetField& get) {
    switch (e.kind) {
        case Expr::Kind::All: return true;
        case Expr::Kind::And:
            for (const auto& c : e.children) {
                if (!matches(*c, raw, get)) return false;
            }
            return true;
        case Expr::Kind::Or:
            for (const auto& c : e.children) {
                if (matches(*c, raw, get)) return true;
            }
            return false;
        case Expr::Kind::Not: return !matches(*e.children[0], raw, get);
        case Expr::Kind::Phrase: return phrase_matches(e, raw);
        case Expr::Kind::Compare: return compare_matches(e, get(e.field));
    }
    return false;
}

// Sorted ordinals of a superset of the matching events, or nullopt for "could be any".
std::optional<std::vector<std::uint32_t>> candidates(const Expr& e, const Segment& segment);

}  // namespace mobs
