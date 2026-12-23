// Alerts: queries that run by themselves and report when their result crosses a limit.
#pragma once

#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "query/executor.hpp"

namespace mobs {

struct AlertRule {
    std::string name;
    std::string query;             // must produce a table; its last column is compared
    std::int64_t window_s = 300;   // the query covers this long before each check
    std::int64_t every_s = 60;     // at most window_s, so that no event is left out
    bool above = true;             // fires above the threshold; otherwise below it
    double threshold = 0;
};

struct BadAlert : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// Throws BadAlert.
AlertRule parse_alert_rule(std::string_view json);

// Result of one check.
struct Verdict {
    bool met = false;             // some row is beyond the threshold
    std::optional<double> value;  // the most extreme row
    std::string detail;           // the rows beyond the threshold, if rows have names
};
Verdict judge(const AlertRule& rule, const SearchResult& result);

// Address of a program that wants to be told. Throws std::invalid_argument.
struct Webhook {
    std::string host;
    std::uint16_t port = 80;
    std::string path = "/";
};
Webhook parse_webhook(const std::string& url);

struct AlertsConfig {
    std::filesystem::path file;  // rules, states and history
    std::optional<Webhook> webhook;
    bool background = true;      // off: only check() runs alerts (tests)
};

// One thread runs the queries one after another, a second one calls the webhook, so that a
// slow receiver does not delay checks. Both survive errors; the errors are shown in json().
class Alerts {
public:
    using Search = std::function<SearchResult(const SearchRequest&)>;

    Alerts(AlertsConfig cfg, Search search);  // throws if the file is damaged
    ~Alerts();
    Alerts(const Alerts&) = delete;
    Alerts& operator=(const Alerts&) = delete;

    // The rule is tried first: errors in the query are thrown as by a search.
    void add(const AlertRule& rule);
    bool change(std::uint64_t id, const AlertRule& rule);  // false: no such alert
    bool remove(std::uint64_t id);
    std::string json() const;

    // Runs every alert that is due.
    void check(std::int64_t now_ms);

private:
    struct Alert {
        std::uint64_t id = 0;
        AlertRule rule;
        bool firing = false;
        std::int64_t since_ms = 0;  // of the present state
        // Not saved:
        std::uint64_t revision = 0;   // tells a changed rule from the one a running check used
        std::int64_t checked_ms = 0;  // end of the window checked last
        std::optional<double> value;
        std::string detail, error;
    };
    enum class Delivery { None, Pending, Sent, Failed };
    struct Change {
        std::int64_t time_ms = 0;
        std::string name, text;
        bool firing = false;
        std::optional<double> value;
        Delivery delivery = Delivery::None;
    };
    struct State {
        std::uint64_t next_id = 1;
        std::vector<Alert> alerts;
        std::vector<Change> history;  // oldest first
    };

    SearchResult run(const AlertRule& rule, std::int64_t now_ms) const;
    void try_out(const AlertRule& rule) const;
    static std::string to_json(const State& s, bool with_webhook);
    void load();
    void save(const State& s) const;
    void apply(Alert& a, std::int64_t now_ms, const Verdict& v);
    void check_loop(std::stop_token stop);
    void notify_loop(std::stop_token stop);

    AlertsConfig cfg_;
    Search search_;
    mutable std::mutex mu_;
    std::condition_variable_any check_cv_, notify_cv_;
    State state_;
    std::uint64_t revisions_ = 0;
    std::jthread checker_, notifier_;  // last: they stop before the state above goes away
};

}  // namespace mobs
