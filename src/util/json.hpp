#pragma once

#include <cmath>
#include <string>
#include <string_view>
#include <utility>

#include "util/number.hpp"

namespace mobs {

// Minimal JSON output. The caller is responsible for balanced begin/end calls.
class JsonWriter {
public:
    JsonWriter& begin_object() { return open('{'); }
    JsonWriter& end_object() { return close('}'); }
    JsonWriter& begin_array() { return open('['); }
    JsonWriter& end_array() { return close(']'); }
    JsonWriter& key(std::string_view k) {
        string(k);
        out_ += ':';
        comma_ = false;
        return *this;
    }
    JsonWriter& string(std::string_view s) {
        separate();
        out_ += '"';
        for (const char c : s) {
            const auto u = static_cast<unsigned char>(c);
            if (c == '"' || c == '\\') (out_ += '\\') += c;
            else if (c == '\n') out_ += "\\n";
            else if (c == '\t') out_ += "\\t";
            else if (c == '\r') out_ += "\\r";
            else if (u < 0x20) {
                constexpr char kHex[] = "0123456789abcdef";
                out_ += "\\u00";
                out_ += kHex[u >> 4];
                out_ += kHex[u & 15];
            } else {
                out_ += c;
            }
        }
        out_ += '"';
        return *this;
    }
    JsonWriter& number(double v) { return std::isfinite(v) ? literal(format_number(v)) : null(); }  // JSON has no inf
    JsonWriter& boolean(bool b) { return literal(b ? "true" : "false"); }
    JsonWriter& null() { return literal("null"); }
    std::string take() { return std::move(out_); }

private:
    void separate() {
        if (comma_) out_ += ',';
        comma_ = true;
    }
    JsonWriter& literal(std::string_view s) {
        separate();
        out_ += s;
        return *this;
    }
    JsonWriter& open(char c) {
        separate();
        out_ += c;
        comma_ = false;
        return *this;
    }
    JsonWriter& close(char c) {
        out_ += c;
        comma_ = true;
        return *this;
    }

    std::string out_;
    bool comma_ = false;
};

}  // namespace mobs
