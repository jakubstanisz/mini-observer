#include "net/hec.hpp"

#include <simdjson.h>

#include <cmath>

#include "util/number.hpp"

namespace mobs {
namespace {

using simdjson::dom::element;
using simdjson::dom::element_type;

struct Reject {
    HecStatus status;
};

constexpr bool is_space(char c) { return c == ' ' || c == '\n' || c == '\r' || c == '\t'; }

// Length of the JSON object at the start of `s`, 0 if it is not complete. Only finds the
// boundary; the content is validated by the JSON parser.
std::size_t object_length(std::string_view s) {
    int depth = 0;
    bool in_string = false;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (in_string) {
            if (c == '\\') ++i;
            else if (c == '"') in_string = false;
        } else if (c == '"') {
            in_string = true;
        } else if (c == '{') {
            ++depth;
        } else if (c == '}' && --depth == 0) {
            return i + 1;
        }
    }
    return 0;
}

// Seconds with optional fraction; larger magnitudes are read as ms, us or ns, as HEC does.
std::int64_t to_millis(double t) {
    if (t < 0) throw Reject{hec::kInvalidFormat};
    double ms;
    if (t < 1e11) ms = t * 1e3;
    else if (t < 1e14) ms = t;
    else if (t < 1e17) ms = t / 1e3;
    else if (t < 1e20) ms = t / 1e6;
    else throw Reject{hec::kInvalidFormat};
    return std::llround(ms);
}

std::string scalar_text(element v) {
    if (v.type() == element_type::STRING) return std::string(std::string_view(v));
    return simdjson::minify(v);
}

std::string metadata(element v) {
    if (v.type() != element_type::STRING) throw Reject{hec::kInvalidFormat};
    return std::string(std::string_view(v));
}

Event parse_event(simdjson::dom::parser& parser, std::string_view text, std::int64_t now_ms) {
    simdjson::dom::object obj;
    if (parser.parse(text.data(), text.size()).get(obj)) throw Reject{hec::kInvalidFormat};

    Event e;
    e.time_ms = now_ms;
    e.source = "http";
    e.sourcetype = "httpevent";
    bool has_event = false;
    for (const auto [key, v] : obj) {
        if (key == "event") {
            if (v.is_null()) continue;
            has_event = true;
            e.raw = scalar_text(v);
        } else if (key == "time") {
            if (v.is_null()) continue;
            double t;
            if (v.type() == element_type::STRING) {
                const auto n = parse_number(std::string_view(v));
                if (!n) throw Reject{hec::kInvalidFormat};
                t = *n;
            } else if (v.get(t)) {
                throw Reject{hec::kInvalidFormat};
            }
            e.time_ms = to_millis(t);
        } else if (key == "host") {
            e.host = metadata(v);
        } else if (key == "source") {
            e.source = metadata(v);
        } else if (key == "sourcetype") {
            e.sourcetype = metadata(v);
        } else if (key == "fields") {
            simdjson::dom::object fields;
            if (v.get(fields)) throw Reject{hec::kFieldsError};
            for (const auto [name, value] : fields) {
                const auto t = value.type();
                if (t == element_type::OBJECT || t == element_type::ARRAY) throw Reject{hec::kFieldsError};
                e.fields.emplace_back(name, scalar_text(value));
            }
        }
        // Other keys, "index" included, are ignored: there is one index.
    }
    if (!has_event) throw Reject{hec::kEventRequired};
    if (e.raw.empty()) throw Reject{hec::kEventBlank};
    return e;
}

}  // namespace

HecResult parse_hec_body(std::string_view body, std::int64_t now_ms) {
    thread_local simdjson::dom::parser parser;
    HecResult out;
    while (true) {
        while (!body.empty() && is_space(body.front())) body.remove_prefix(1);
        if (body.empty()) break;
        try {
            const std::size_t n = body.front() == '{' ? object_length(body) : 0;
            if (n == 0) throw Reject{hec::kInvalidFormat};
            out.events.push_back(parse_event(parser, body.substr(0, n), now_ms));
            body.remove_prefix(n);
        } catch (const Reject& r) {
            const std::size_t position = out.events.size();
            return {r.status, {}, position};
        }
    }
    if (out.events.empty()) out.status = hec::kNoData;
    return out;
}

std::optional<HecStatus> check_hec_auth(std::optional<std::string_view> authorization, std::string_view token) {
    if (!authorization || authorization->empty()) return hec::kTokenRequired;
    constexpr std::string_view kScheme = "splunk ";
    const std::string_view a = *authorization;
    if (a.size() < kScheme.size()) return hec::kInvalidAuthorization;
    for (std::size_t i = 0; i < kScheme.size(); ++i) {
        const char c = a[i];
        if ((c >= 'A' && c <= 'Z' ? c + 32 : c) != kScheme[i]) return hec::kInvalidAuthorization;
    }
    const auto given = a.substr(kScheme.size());
    // Time does not depend on where the first difference is.
    unsigned diff = given.size() != token.size();
    for (std::size_t i = 0; i < given.size(); ++i) {
        diff |= static_cast<unsigned char>(given[i] ^ (token.empty() ? '\1' : token[i % token.size()]));
    }
    if (diff) return hec::kInvalidToken;
    return std::nullopt;
}

std::string hec_json(const HecStatus& s, std::optional<std::size_t> invalid_event) {
    std::string out = R"({"text":")" + std::string(s.text) + R"(","code":)" + std::to_string(s.code);
    if (invalid_event) out += R"(,"invalid-event-number":)" + std::to_string(*invalid_event);
    return out + "}";
}

}  // namespace mobs
