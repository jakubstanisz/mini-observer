#include "util/text.hpp"

#include <simdjson.h>

#include "util/number.hpp"



namespace mobs {

std::string to_lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = lower(c);
    return out;
}

bool iequals(std::string_view a, std::string_view b) noexcept {
    return a.size() == b.size() && istarts_with(a, b);
}

bool istarts_with(std::string_view s, std::string_view prefix) noexcept {
    if (s.size() < prefix.size()) return false;
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        if (lower(s[i]) != lower(prefix[i])) return false;
    }
    return true;
}

namespace {

constexpr int kMaxJsonDepth = 16;

void flatten(simdjson::dom::object obj, const std::string& prefix, int depth, FieldList& out) {
    for (const auto [key, v] : obj) {
        std::string name = prefix + std::string(key);
        switch (v.type()) {
            case simdjson::dom::element_type::OBJECT:
                if (depth < kMaxJsonDepth) flatten(v.get_object().value_unsafe(), name + ".", depth + 1, out);
                break;
            case simdjson::dom::element_type::ARRAY:
            case simdjson::dom::element_type::NULL_VALUE: break;
            case simdjson::dom::element_type::STRING:
                out.emplace_back(std::move(name), std::string(v.get_string().value_unsafe()));
                break;
            default: out.emplace_back(std::move(name), simdjson::minify(v));
        }
    }
}

bool extract_json(std::string_view raw, FieldList& out) {
    thread_local simdjson::dom::parser parser;
    simdjson::dom::object obj;
    if (parser.parse(raw.data(), raw.size()).get(obj)) return false;
    flatten(obj, "", 0, out);
    return true;
}

constexpr bool is_key_start(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }
constexpr bool is_key_char(char c) { return is_key_start(c) || (c >= '0' && c <= '9') || c == '.'; }
constexpr bool is_separator(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == ',' || c == ';' || c == '(' || c == ')' ||
           c == '[' || c == ']';
}

// Calls fn(key, value) for every pair until it returns false.
template <class Fn>
void for_each_kv(std::string_view s, Fn fn) {
    std::size_t i = 0;
    while (i < s.size()) {
        // A key starts at the beginning or after a separator, so "?a=1" in a URL is no field.
        if (is_separator(s[i])) {
            ++i;
            continue;
        }
        const std::size_t start = i;
        if (is_key_start(s[i])) {
            while (i < s.size() && is_key_char(s[i])) ++i;
            if (i < s.size() && s[i] == '=') {
                const auto key = s.substr(start, i - start);
                ++i;
                if (i < s.size() && s[i] == '"') {
                    const std::size_t end = s.find('"', i + 1);
                    if (end != std::string_view::npos) {
                        if (!fn(key, s.substr(i + 1, end - i - 1))) return;
                        i = end + 1;
                        continue;
                    }
                }
                const std::size_t v = i;
                while (i < s.size() && !is_separator(s[i])) ++i;
                if (i > v && !fn(key, s.substr(v, i - v))) return;
                continue;
            }
        }
        while (i < s.size() && !is_separator(s[i])) ++i;
    }
}

}  // namespace

void extract_fields(std::string_view raw, FieldList& out) {
    if (!raw.empty() && raw.front() == '{' && extract_json(raw, out)) return;
    for_each_kv(raw, [&](std::string_view k, std::string_view v) {
        out.emplace_back(k, v);
        return true;
    });
}

namespace {

// The first leaf that flatten() would call `name`, or nullopt.
std::optional<simdjson::dom::element> find_leaf(simdjson::dom::object obj, std::string_view name, int depth) {
    for (const auto [key, v] : obj) {
        if (!name.starts_with(key)) continue;
        const auto rest = name.substr(key.size());
        switch (v.type()) {
            case simdjson::dom::element_type::OBJECT:
                if (rest.starts_with('.') && depth < kMaxJsonDepth) {
                    if (const auto r = find_leaf(v.get_object().value_unsafe(), rest.substr(1), depth + 1)) return r;
                }
                break;
            case simdjson::dom::element_type::ARRAY:
            case simdjson::dom::element_type::NULL_VALUE: break;
            default:
                if (rest.empty()) return v;
        }
    }
    return std::nullopt;
}

}  // namespace

struct EventFields::Json {
    simdjson::dom::parser parser;
    simdjson::dom::object root;
};

EventFields::EventFields() : json_(std::make_unique<Json>()) {}
EventFields::~EventFields() = default;

void EventFields::reset(const EventView& e) {
    e_ = &e;
    format_ = Format::Unknown;
}

std::optional<std::string_view> EventFields::get(std::string_view name) {
    const EventView& e = *e_;
    if (name == "_raw") return e.raw;
    if (name == "_time") {
        scratch_ = format_number(static_cast<double>(e.time_ms) / 1000);
        return scratch_;
    }
    if (name == "host") return e.host;
    if (name == "source") return e.source;
    if (name == "sourcetype") return e.sourcetype;
    for (const auto& [k, v] : e.fields) {
        if (k == name) return v;
    }
    if (format_ == Format::Unknown) {
        const bool json = e.raw.starts_with('{') && !json_->parser.parse(e.raw.data(), e.raw.size()).get(json_->root);
        format_ = json ? Format::Json : Format::Text;
    }
    std::optional<std::string_view> found;
    if (format_ == Format::Json) {
        const auto leaf = find_leaf(json_->root, name, 0);
        if (!leaf) return std::nullopt;
        if (leaf->is_string()) return leaf->get_string().value_unsafe();
        scratch_ = simdjson::minify(*leaf);
        return scratch_;
    }
    for_each_kv(e.raw, [&](std::string_view k, std::string_view v) {
        if (k != name) return true;
        found = v;
        return false;
    });
    return found;
}

std::string word_term(std::string_view token) {
    std::string t = "w" + to_lower(token);
    if (t.size() > kMaxTerm) t.resize(kMaxTerm);
    return t;
}

std::string field_term(std::string_view name, std::string_view value) {
    std::string t = "f";
    t += name;
    t += '\x1f';
    t += to_lower(value.substr(0, kMaxTerm));
    if (t.size() > kMaxTerm) t.resize(kMaxTerm);
    return t;
}

}  // namespace mobs
