#include "alert/alerts.hpp"

#include <simdjson.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>

#include "net/api.hpp"
#include "net/http_client.hpp"
#include "util/file.hpp"
#include "util/json.hpp"

namespace mobs {
namespace {

using simdjson::dom::element;
using simdjson::dom::object;
using namespace std::chrono_literals;

constexpr std::size_t kMaxAlerts = 100, kMaxHistory = 100, kMaxName = 80, kNamedRows = 5;
constexpr std::int64_t kMaxWindow = 7 * 86'400;
constexpr std::int64_t kGraceMs = 1000;
constexpr std::int64_t kGiveUpMs = 3'600'000;  // old news is not worth delivering

std::int64_t whole_seconds(element v, const std::string& key) {
    double d;
    if (v.get(d) || d < 1 || d > static_cast<double>(kMaxWindow) || d != std::floor(d)) {
        throw BadAlert("'" + key + "' must be a whole number of seconds between 1 and " + std::to_string(kMaxWindow));
    }
    return static_cast<std::int64_t>(d);
}

std::string text_of(element v, const std::string& key) {
    std::string_view s;
    if (v.get(s)) throw BadAlert("'" + key + "' must be a string");
    return std::string(s);
}

// Keys that do not belong to a rule are passed to `other`.
template <class Other>
AlertRule read_rule(object o, Other other) {
    AlertRule r;
    bool has_threshold = false;
    for (const auto [k, v] : o) {
        const std::string key(k);
        if (key == "name") r.name = text_of(v, key);
        else if (key == "query") r.query = text_of(v, key);
        else if (key == "window_s") r.window_s = whole_seconds(v, key);
        else if (key == "every_s") r.every_s = whole_seconds(v, key);
        else if (key == "condition") {
            const auto c = text_of(v, key);
            if (c != "above" && c != "below") throw BadAlert("'condition' must be \"above\" or \"below\"");
            r.above = c == "above";
        } else if (key == "threshold") {
            if (v.get(r.threshold)) throw BadAlert("'threshold' must be a number");
            has_threshold = true;
        } else {
            other(key, v);
        }
    }
    if (r.name.empty() || r.name.size() > kMaxName) throw BadAlert("'name' must have 1 to " + std::to_string(kMaxName) + " bytes");
    if (r.query.empty()) throw BadAlert("'query' is missing");
    if (!has_threshold) throw BadAlert("'threshold' is missing");
    if (r.every_s > r.window_s) throw BadAlert("'every_s' must not be longer than 'window_s', or events in between would be missed");
    return r;
}

std::string span_text(std::int64_t s) {
    if (s % 86'400 == 0) return std::to_string(s / 86'400) + " d";
    if (s % 3600 == 0) return std::to_string(s / 3600) + " h";
    if (s % 60 == 0) return std::to_string(s / 60) + " min";
    return std::to_string(s) + " s";
}

std::string short_number(double v) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.6g", v);
    return buf;
}

std::string describe(const AlertRule& r, bool firing, const Verdict& v) {
    std::string out = r.name + (firing ? " is firing: " : " is back to normal: ");
    out += v.value ? short_number(*v.value) : "no result";
    if (firing) {
        out += std::string(r.above ? ", more than " : ", less than ") + short_number(r.threshold) + " in the last " + span_text(r.window_s);
        if (!v.detail.empty()) out += " (" + v.detail + ")";
    }
    return out;
}

// Checks happen at multiples of every_s, so that the windows of successive checks touch each
// other exactly. They run a moment later, because events need time to arrive.
std::int64_t check_time(const AlertRule& r, std::int64_t now) {
    const std::int64_t step = r.every_s * 1000;
    return (now - kGraceMs) / step * step;
}

double seconds(std::int64_t ms) { return static_cast<double>(ms) / 1000; }
std::int64_t millis(element v) {
    double d;
    if (v.get(d)) throw BadAlert("a time is not a number");
    return std::llround(d * 1000);
}

void write_optional(JsonWriter& j, const std::optional<double>& v) {
    if (v) j.number(*v);
    else j.null();
}

constexpr std::string_view kDelivery[] = {"none", "pending", "sent", "failed"};

}  // namespace

AlertRule parse_alert_rule(std::string_view json) {
    simdjson::dom::parser parser;
    object o;
    if (parser.parse(json.data(), json.size()).get(o)) throw BadAlert("the body must be a JSON object");
    return read_rule(o, [](const std::string& key, element) { throw BadAlert("unknown key '" + key + "'"); });
}

Verdict judge(const AlertRule& rule, const SearchResult& result) {
    Verdict v;
    std::size_t beyond = 0;
    for (const auto& row : result.table.rows) {
        const auto x = row.empty() ? std::nullopt : as_number(row.back());
        if (!x) continue;
        if (!v.value || (rule.above ? *x > *v.value : *x < *v.value)) v.value = x;
        if (rule.above ? *x <= rule.threshold : *x >= rule.threshold) continue;
        v.met = true;
        if (row.size() == 1 || ++beyond > kNamedRows) continue;
        if (!v.detail.empty()) v.detail += ", ";
        for (std::size_t i = 0; i + 1 < row.size(); ++i) v.detail += as_text(row[i]) + " ";
        v.detail += short_number(*x);
    }
    if (beyond > kNamedRows) v.detail += " and " + std::to_string(beyond - kNamedRows) + " more";
    return v;
}

Webhook parse_webhook(const std::string& url) {
    constexpr std::string_view kScheme = "http://";
    if (!url.starts_with(kScheme)) throw std::invalid_argument("must start with http:// (there is no TLS)");
    const std::string rest = url.substr(kScheme.size());
    const auto slash = std::min(rest.find('/'), rest.size());
    const std::string address = rest.substr(0, slash);
    const auto colon = std::min(address.find(':'), address.size());
    Webhook w;
    w.host = address.substr(0, colon);
    if (colon < address.size()) {
        const auto port = parse_number(address.substr(colon + 1));
        if (!port || *port < 1 || *port > 65535 || *port != std::floor(*port)) throw std::invalid_argument("bad port");
        w.port = static_cast<std::uint16_t>(*port);
    }
    if (slash < rest.size()) w.path = rest.substr(slash);
    if (w.host.empty() || url.find_first_of(" \r\n#@") != std::string::npos) throw std::invalid_argument("not a valid address");
    return w;
}

Alerts::Alerts(AlertsConfig cfg, Search search) : cfg_(std::move(cfg)), search_(std::move(search)) {
    load();
    if (!cfg_.background) return;
    checker_ = std::jthread([this](std::stop_token st) { check_loop(st); });
    if (cfg_.webhook) notifier_ = std::jthread([this](std::stop_token st) { notify_loop(st); });
}

Alerts::~Alerts() = default;

std::string Alerts::to_json(const State& s, bool with_webhook) {
    JsonWriter j;
    j.begin_object();
    j.key("webhook").boolean(with_webhook);
    j.key("next_id").number(static_cast<double>(s.next_id));
    j.key("alerts").begin_array();
    for (const Alert& a : s.alerts) {
        j.begin_object();
        j.key("id").number(static_cast<double>(a.id));
        j.key("name").string(a.rule.name);
        j.key("query").string(a.rule.query);
        j.key("window_s").number(static_cast<double>(a.rule.window_s));
        j.key("every_s").number(static_cast<double>(a.rule.every_s));
        j.key("condition").string(a.rule.above ? "above" : "below");
        j.key("threshold").number(a.rule.threshold);
        j.key("state").string(a.firing ? "firing" : "ok");
        j.key("since").number(seconds(a.since_ms));
        j.key("checked").number(seconds(a.checked_ms));
        j.key("value");
        write_optional(j, a.value);
        j.key("detail").string(a.detail);
        j.key("error").string(a.error);
        j.end_object();
    }
    j.end_array().key("history").begin_array();
    for (const Change& c : s.history) {
        j.begin_object();
        j.key("time").number(seconds(c.time_ms));
        j.key("name").string(c.name);
        j.key("state").string(c.firing ? "firing" : "ok");
        j.key("value");
        write_optional(j, c.value);
        j.key("text").string(c.text);
        j.key("webhook").string(kDelivery[static_cast<int>(c.delivery)]);
        j.end_object();
    }
    j.end_array().end_object();
    return j.take();
}

std::string Alerts::json() const {
    std::lock_guard lock(mu_);
    return to_json(state_, cfg_.webhook.has_value());
}

void Alerts::save(const State& s) const { write_file_atomically(std::filesystem::absolute(cfg_.file), to_json(s, cfg_.webhook.has_value())); }

void Alerts::load() {
    if (!std::filesystem::exists(cfg_.file)) return;
    try {
        const std::string text = read_file(cfg_.file);
        simdjson::dom::parser parser;
        const element root = parser.parse(text);
        state_.next_id = root["next_id"].get_uint64();
        for (const object o : root["alerts"].get_array()) {
            Alert a;
            a.rule = read_rule(o, [&](const std::string& key, element v) {
                if (key == "id") a.id = v.get_uint64();
                else if (key == "state") a.firing = text_of(v, key) == "firing";
                else if (key == "since") a.since_ms = millis(v);
            });
            state_.alerts.push_back(std::move(a));
        }
        for (const object o : root["history"].get_array()) {
            Change c;
            c.time_ms = millis(o["time"]);
            c.name = text_of(o["name"], "name");
            c.text = text_of(o["text"], "text");
            c.firing = text_of(o["state"], "state") == "firing";
            if (double v; !o["value"].get(v)) c.value = v;
            const auto d = std::find(std::begin(kDelivery), std::end(kDelivery), text_of(o["webhook"], "webhook"));
            c.delivery = d == std::end(kDelivery) ? Delivery::None : static_cast<Delivery>(d - std::begin(kDelivery));
            state_.history.push_back(std::move(c));
        }
    } catch (const std::exception& e) {
        throw std::runtime_error(cfg_.file.string() + " is damaged: " + e.what());
    }
}

SearchResult Alerts::run(const AlertRule& rule, std::int64_t now) const {
    SearchRequest r;
    r.query = rule.query;
    r.earliest_ms = now - rule.window_s * 1000;
    r.latest_ms = now;
    return search_(r);
}

void Alerts::try_out(const AlertRule& rule) const {
    const SearchResult r = run(rule, now_ms());
    if (r.events) throw BadAlert("the query must end in a number to compare, for example with | stats count");
    const auto& rows = r.table.rows;
    const auto is_text = [](const auto& row) { return std::holds_alternative<std::string>(row.back()) && !as_number(row.back()); };
    if (std::any_of(rows.begin(), rows.end(), is_text)) {
        throw BadAlert("the last column of the result must be a number, but '" + r.table.columns.back() + "' is not");
    }
}

void Alerts::add(const AlertRule& rule) {
    try_out(rule);
    std::lock_guard lock(mu_);
    if (state_.alerts.size() >= kMaxAlerts) throw BadAlert("there can be at most " + std::to_string(kMaxAlerts) + " alerts");
    State next = state_;
    Alert a;
    a.id = next.next_id++;
    a.rule = rule;
    a.since_ms = now_ms();
    next.alerts.push_back(std::move(a));
    save(next);
    state_ = std::move(next);
    check_cv_.notify_one();
}

bool Alerts::change(std::uint64_t id, const AlertRule& rule) {
    try_out(rule);
    std::lock_guard lock(mu_);
    State next = state_;
    const auto it = std::find_if(next.alerts.begin(), next.alerts.end(), [&](const Alert& a) { return a.id == id; });
    if (it == next.alerts.end()) return false;
    *it = {};  // a different question: its state starts anew
    it->id = id;
    it->revision = ++revisions_;
    it->rule = rule;
    it->since_ms = now_ms();
    save(next);
    state_ = std::move(next);
    check_cv_.notify_one();
    return true;
}

bool Alerts::remove(std::uint64_t id) {
    std::lock_guard lock(mu_);
    State next = state_;
    if (std::erase_if(next.alerts, [&](const Alert& a) { return a.id == id; }) == 0) return false;
    save(next);
    state_ = std::move(next);
    return true;
}

void Alerts::check(std::int64_t now) {
    std::vector<Alert> due;
    {
        std::lock_guard lock(mu_);
        for (const Alert& a : state_.alerts) {
            if (a.checked_ms != check_time(a.rule, now)) due.push_back(a);
        }
    }
    for (const Alert& old : due) {
        const AlertRule& rule = old.rule;
        const std::int64_t at = check_time(rule, now);
        Verdict v;
        std::string error;
        try {
            const SearchResult r = run(rule, at);
            v = judge(rule, r);
            // Without some of the data a count can only be too low: "more than" is still
            // certain if it holds, everything else is unknown.
            if (!r.warnings.empty() && !(rule.above && v.met)) error = r.warnings.front();
        } catch (const std::exception& e) {
            error = e.what();
        }
        std::lock_guard lock(mu_);
        const auto a = std::find_if(state_.alerts.begin(), state_.alerts.end(), 
                                    [&](const Alert& x) { return x.id == old.id && x.revision == old.revision; });
        if (a == state_.alerts.end()) continue;  // removed or changed meanwhile
        a->checked_ms = at;
        a->error = error;
        if (error.empty()) apply(*a, now, v);
    }
}

// Called with the lock held.
void Alerts::apply(Alert& a, std::int64_t now, const Verdict& v) {
    a.value = v.value;
    a.detail = v.detail;
    if (v.met == a.firing) return;
    a.firing = v.met;
    a.since_ms = now;
    state_.history.push_back({now, a.rule.name, describe(a.rule, v.met, v), v.met, v.value,
                              cfg_.webhook ? Delivery::Pending : Delivery::None});
    if (state_.history.size() > kMaxHistory) state_.history.erase(state_.history.begin());
    try {
        save(state_);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "alerts: cannot save: %s\n", e.what());
    }
    notify_cv_.notify_one();
}

void Alerts::check_loop(std::stop_token stop) {
    while (!stop.stop_requested()) {
        check(now_ms());
        std::unique_lock lock(mu_);
        const std::int64_t now = now_ms();
        std::int64_t wait = 3'600'000;
        for (const Alert& a : state_.alerts) {
            wait = std::min(wait, check_time(a.rule, now) + a.rule.every_s * 1000 + kGraceMs - now);
        }
        // Short sleeps, because the clock can be changed while waiting.
        check_cv_.wait_for(lock, stop, std::chrono::milliseconds(std::clamp<std::int64_t>(wait, 1, 1000)), [] { return false; });
    }
}

void Alerts::notify_loop(std::stop_token stop) {
    const auto pending = [this] {
        return std::find_if(state_.history.begin(), state_.history.end(), [](const Change& c) { return c.delivery == Delivery::Pending; });
    };
    auto pause = 1000ms;
    std::unique_lock lock(mu_);
    while (notify_cv_.wait(lock, stop, [&] { return pending() != state_.history.end(); }), !stop.stop_requested()) {
        const Change c = *pending();
        lock.unlock();
        JsonWriter j;
        j.begin_object();
        j.key("text").string(c.text);  // chat programs show this key
        j.key("alert").string(c.name).key("state").string(c.firing ? "firing" : "ok");
        j.key("value");
        write_optional(j, c.value);
        j.key("time").number(seconds(c.time_ms)).end_object();
        std::string error;
        try {
            const int status = HttpClient(cfg_.webhook->host, cfg_.webhook->port)
                               .request_status("POST", cfg_.webhook->path, j.take(), 5s, {{"Content-Type", "application/json"}, {"Connection", "close"}});
            if (status < 200 || status > 299) error = "HTTP " + std::to_string(status);
        } catch (const HttpError& e) {
            error = e.what();
        }
        lock.lock();
        const bool over = error.empty() || now_ms() - c.time_ms > kGiveUpMs;
        if (!error.empty()) std::fprintf(stderr, "alerts: webhook: %s%s\n", error.c_str(), over ? "; giving up" : "");
        if (over) {
            // The history may have been shortened meanwhile, but its order never changes.
            const auto it = pending();
            if (it != state_.history.end() && it->time_ms == c.time_ms && it->text == c.text) {
                it->delivery = error.empty() ? Delivery::Sent : Delivery::Failed;
                try {
                    save(state_);
                } catch (const std::exception& e) {
                    std::fprintf(stderr, "alerts: cannot save: %s\n", e.what());
                }
            }
            pause = 1000ms;
        } else {
            notify_cv_.wait_for(lock, stop, pause, [] { return false; });
            pause = std::min(pause * 2, 60'000ms);
        }
    }
}

}  // namespace mobs
