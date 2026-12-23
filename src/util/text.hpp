// Tokens and fields of an event: the one definition shared by indexing and searching.
#pragma once

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "util/event.hpp"

namespace mobs {

constexpr char lower(char c) noexcept { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; }
std::string to_lower(std::string_view s);
bool iequals(std::string_view a, std::string_view b) noexcept;
bool istarts_with(std::string_view s, std::string_view prefix) noexcept;

// Letters, digits, '_' and every non-ASCII byte belong to tokens.
constexpr bool is_token_char(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
           static_cast<unsigned char>(c) >= 0x80;
}

// Next token of `s` at or after `pos`; empty at the end. `pos` moves behind the token.
inline std::string_view next_token(std::string_view s, std::size_t& pos) noexcept {
    while (pos < s.size() && !is_token_char(s[pos])) ++pos;
    const std::size_t start = pos;
    while (pos < s.size() && is_token_char(s[pos])) ++pos;
    return s.substr(start, pos - start);
}

using FieldList = std::vector<std::pair<std::string, std::string>>;

// Fields found in the raw text: leaves of a JSON object (nested names joined with '.',
// arrays skipped) or key=value pairs of plain text. May contain a name more than once.
void extract_fields(std::string_view raw, FieldList& out);

// _time and _raw are computed, not indexed.
constexpr bool is_virtual_field(std::string_view name) noexcept { return name == "_time" || name == "_raw"; }

// Field access for one event at a time. Precedence: _time/_raw, host/source/sourcetype,
// explicit fields, extracted fields; the first value of a name wins.
// Looks up single names in the raw text instead of building a FieldList: most queries need
// one or two fields of an event.
class EventFields {
public:
    EventFields();
    ~EventFields();
    EventFields(const EventFields&) = delete;
    EventFields& operator=(const EventFields&) = delete;

    // `e` must stay unchanged until the next reset().
    void reset(const EventView& e);
    // The result is valid until the next call of get() or reset().
    std::optional<std::string_view> get(std::string_view name);

private:
    struct Json;
    enum class Format { Unknown, Json, Text };
    const EventView* e_ = nullptr;
    Format format_ = Format::Unknown;
    std::unique_ptr<Json> json_;
    std::string scratch_;
};

// Index terms. A word term and a field term never collide.
inline constexpr std::size_t kMaxTerm = 256;
std::string word_term(std::string_view token);
std::string field_term(std::string_view name, std::string_view value);

}  // namespace mobs
