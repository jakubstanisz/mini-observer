#include "agent/log_line.hpp"

#include <simdjson.h>

#include <chrono>
#include <ctime>

namespace mobs {
namespace {

constexpr std::size_t kSearched = 256;  // a timestamp further right is part of the message
constexpr std::int64_t kDay = 86'400'000;
constexpr std::string_view kMonths = "JanFebMarAprMayJunJulAugSepOctNovDec";

constexpr bool is_digit(char c) { return c >= '0' && c <= '9'; }

// Reads the line from left to right; once something does not fit, `ok` stays false.
struct Reader {
    std::string_view s;
    bool ok = true;

    bool at(char c) const { return !s.empty() && s.front() == c; }
    bool take(char c) {
        if (!at(c)) return false;
        s.remove_prefix(1);
        return true;
    }
    void expect(char c) { ok = take(c) && ok; }
    int digits(std::size_t n) {
        int v = 0;
        for (std::size_t i = 0; i < n; ++i) {
            if (s.empty() || !is_digit(s.front())) return ok = false, 0;
            v = v * 10 + (s.front() - '0');
            s.remove_prefix(1);
        }
        return v;
    }
    int month() {
        const auto p = s.size() < 3 ? std::string_view::npos : kMonths.find(s.substr(0, 3));
        if (p == std::string_view::npos || p % 3 != 0) return ok = false, 0;
        s.remove_prefix(3);
        return static_cast<int>(p / 3) + 1;
    }
};

struct Clock {
    int h = 0, m = 0, s = 0, ms = 0;
};

Clock read_clock(Reader& r) {
    Clock c;
    c.h = r.digits(2);
    r.expect(':');
    c.m = r.digits(2);
    r.expect(':');
    c.s = r.digits(2);
    if (r.ok && r.s.size() > 1 && (r.at('.') || r.at(',')) && is_digit(r.s[1])) {
        r.s.remove_prefix(1);
        for (int unit = 100; !r.s.empty() && is_digit(r.s.front()); unit /= 10) c.ms += unit * r.digits(1);
    }
    r.ok = r.ok && c.h < 24 && c.m < 60 && c.s <= 60;
    return c;
}

// Minutes east of UTC; nullopt if no zone follows.
std::optional<int> read_zone(Reader r) {
    if (r.at('Z')) return 0;
    r.take(' ');
    const int sign = r.at('-') ? -1 : 1;
    if (!r.take('-') && !r.take('+')) return std::nullopt;
    const int h = r.digits(2);
    r.take(':');
    const int m = r.digits(2);
    if (!r.ok || h > 14 || m > 59 || (!r.s.empty() && is_digit(r.s.front()))) return std::nullopt;
    return sign * (h * 60 + m);
}

std::optional<std::int64_t> to_ms(int year, int month, int day, const Clock& c, std::optional<int> zone) {
    using namespace std::chrono;
    const year_month_day date{std::chrono::year(year), std::chrono::month(static_cast<unsigned>(month)),
                              std::chrono::day(static_cast<unsigned>(day))};
    if (!date.ok() || year < 1970) return std::nullopt;
    if (zone) {
        const auto t = sys_days(date) + hours(c.h) + minutes(c.m - *zone) + seconds(c.s);
        return duration_cast<milliseconds>(t.time_since_epoch()).count() + c.ms;
    }
    std::tm tm{};
    tm.tm_year = year - 1900;
    tm.tm_mon = month - 1;
    tm.tm_mday = day;
    tm.tm_hour = c.h;
    tm.tm_min = c.m;
    tm.tm_sec = c.s;
    tm.tm_isdst = -1;
    const std::time_t t = std::mktime(&tm);
    if (t == static_cast<std::time_t>(-1)) return std::nullopt;
    return static_cast<std::int64_t>(t) * 1000 + c.ms;
}

std::optional<std::int64_t> read_iso(Reader r) {
    const int year = r.digits(4);
    const char separator = r.at('/') ? '/' : '-';
    r.expect(separator);
    const int month = r.digits(2);
    r.expect(separator);
    const int day = r.digits(2);
    if (!r.take('T')) r.expect(' ');
    const Clock c = read_clock(r);
    return r.ok ? to_ms(year, month, day, c, read_zone(r)) : std::nullopt;
}

std::optional<std::int64_t> read_web(Reader r) {
    const int day = r.digits(2);
    r.expect('/');
    const int month = r.month();
    r.expect('/');
    const int year = r.digits(4);
    if (!r.take(' ')) r.expect(':');  // Python's http.server writes a space
    const Clock c = read_clock(r);
    return r.ok ? to_ms(year, month, day, c, read_zone(r)) : std::nullopt;
}

std::optional<std::int64_t> read_syslog(Reader r, std::int64_t now_ms) {
    const int month = r.month();
    r.expect(' ');
    const int day = r.take(' ') ? r.digits(1) : r.digits(2);
    r.expect(' ');
    const Clock c = read_clock(r);
    if (!r.ok) return std::nullopt;
    using namespace std::chrono;
    const auto today = floor<days>(sys_time<milliseconds>(milliseconds(now_ms + kDay)));
    const int year = static_cast<int>(year_month_day(today).year());
    for (int y = year; y > year - 5; --y) {  // February 29 may be up to four years back
        const auto t = to_ms(y, month, day, c, std::nullopt);
        if (t && *t <= now_ms + kDay) return t;
    }
    return std::nullopt;
}

}  // namespace

std::optional<std::int64_t> find_timestamp(std::string_view line, std::int64_t now_ms) {
    for (std::size_t i = 0; i < line.size() && i < kSearched; ++i) {
        const Reader r{line.substr(i)};
        std::optional<std::int64_t> t;
        if (is_digit(line[i])) {
            if (i > 0 && is_digit(line[i - 1])) continue;
            t = read_iso(r);
            if (!t) t = read_web(r);
        } else if (line[i] >= 'A' && line[i] <= 'S') {
            t = read_syslog(r, now_ms);
        }
        if (t && *t <= now_ms + kDay) return t;
    }
    return std::nullopt;
}

std::vector<std::pair<std::string_view, std::string_view>> access_log_fields(std::string_view line) {
    // client ident user [time] "request" status bytes ["referer" "user agent"]
    bool ok = true;
    const auto until = [&](std::string_view end) {
        const auto p = line.find(end);
        ok = ok && p != std::string_view::npos;
        const auto part = line.substr(0, p);
        line.remove_prefix(ok ? p + end.size() : line.size());
        return part;
    };
    const auto client = until(" ");
    const auto names = until(" [");
    until("] \"");
    const auto request = until("\" ");
    const auto status = until(" ");
    if (!ok || client.empty() || names.find(' ') == std::string_view::npos || status.size() != 3 ||
        !is_digit(status[0]) || !is_digit(status[1]) || !is_digit(status[2])) {
        return {};
    }
    std::vector<std::pair<std::string_view, std::string_view>> out{{"client", client}, {"status", status}};
    const auto size = line.substr(0, line.find(' '));
    if (!size.empty() && size.find_first_not_of("0123456789") == std::string_view::npos) out.emplace_back("bytes", size);
    const auto a = request.find(' '), b = request.rfind(' ');
    if (a != std::string_view::npos && b > a) {  // otherwise the client sent garbage
        const auto target = request.substr(a + 1, b - a - 1);
        out.emplace_back("method", request.substr(0, a));
        out.emplace_back("path", target.substr(0, target.find('?')));
    }
    if (line.ends_with('"')) {
        line.remove_suffix(1);
        const auto quote = line.rfind('"');
        if (quote != std::string_view::npos) out.emplace_back("user_agent", line.substr(quote + 1));
    }
    std::erase_if(out, [](const auto& f) { return f.second.empty(); });
    return out;
}

std::string to_utf8(std::string_view s) {
    if (simdjson::validate_utf8(s.data(), s.size())) return std::string(s);
    std::string out;
    while (!s.empty()) {
        const auto c = static_cast<unsigned char>(s.front());
        const std::size_t n = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
        if (n <= s.size() && simdjson::validate_utf8(s.data(), n)) {
            out += s.substr(0, n);
            s.remove_prefix(n);
        } else {
            out += "\xEF\xBF\xBD";
            s.remove_prefix(1);
        }
    }
    return out;
}

}  // namespace mobs
