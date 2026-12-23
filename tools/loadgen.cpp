// Sends realistic, reproducible log events to one or more HEC endpoints and reports
// throughput and request latency.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "net/api.hpp"
#include "net/http_client.hpp"

namespace {

using Clock = std::chrono::steady_clock;

struct Config {
    std::vector<std::pair<std::string, std::uint16_t>> targets;
    std::string token = "demo-token";
    std::uint64_t events = 100'000;
    int connections = 4;
    int batch = 100;
    unsigned seed = 1;
    double hours = 1;  // events are spread over this long before now
    int follow = 0;    // afterwards send this many events per second until stopped
};

// Three sources: nginx access logs (JSON), application logs (key=value), sshd (plain text).
class Generator {
public:
    explicit Generator(unsigned seed) : rng_(seed) {}

    // web-<troubled> answers slowly and with errors; 0: all hosts are fine.
    void event(std::string& out, double time, int troubled) {
        char buf[768];
        const int host = roll(5) + 1;
        const bool incident = host == troubled;
        const int kind = roll(10);
        if (kind < 6) {
            static constexpr const char* kPaths[] = {"/", "/login", "/api/v1/orders", "/api/v1/users", "/static/app.js", "/health"};
            static constexpr const char* kMethods[] = {"GET", "GET", "GET", "POST"};
            const int r = roll(1000);
            const int status = incident && r < 400 ? 503 : r < 8 ? 500 : r < 40 ? 404 : r < 80 ? 302 : 200;
            const double ms = std::exp(normal_(rng_) * 0.6 + (incident ? 6.0 : 3.0));
            std::snprintf(buf, sizeof buf,
                          R"({"time":%.3f,"host":"web-%d","source":"/var/log/nginx/access.log","sourcetype":"nginx","event":)"
                          R"({"method":"%s","path":"%s","status":%d,"bytes":%d,"duration_ms":%.1f,"client":"10.%d.%d.%d"}})",
                          time, host, kMethods[roll(4)], kPaths[roll(6)], status, 200 + roll(20000), ms, roll(4), roll(256),
                          roll(256));
        } else if (kind < 9) {
            static constexpr const char* kInfo[] = {"order created", "cache refreshed", "user logged in", "payment accepted"};
            static constexpr const char* kError[] = {"connection refused by upstream", "database timeout", "payment rejected"};
            const int r = roll(100);
            const bool error = r < (incident ? 45 : 3);
            const char* level = error ? "ERROR" : r < 12 ? "WARN" : "INFO";
            std::snprintf(buf, sizeof buf,
                          R"({"time":%.3f,"host":"web-%d","source":"/var/log/app.log","sourcetype":"app","event":)"
                          R"("level=%s service=%s msg=\"%s\" user_id=%d request_id=%08x%08x","fields":{"env":"prod"}})",
                          time, host, level, roll(2) ? "orders" : "billing", error ? kError[roll(3)] : kInfo[roll(4)],
                          roll(5000), static_cast<unsigned>(rng_()), static_cast<unsigned>(rng_()));
        } else {
            static constexpr const char* kUsers[] = {"root", "admin", "deploy", "ubuntu"};
            std::snprintf(buf, sizeof buf,
                          R"({"time":%.3f,"host":"web-%d","source":"/var/log/auth.log","sourcetype":"sshd","event":)"
                          R"("%s password for %s from 192.168.%d.%d port %d ssh2"})",
                          time, host, roll(4) ? "Failed" : "Accepted", kUsers[roll(4)], roll(8), roll(256), 1024 + roll(60000));
        }
        out += buf;
    }

private:
    int roll(int n) { return static_cast<int>(rng_() % static_cast<unsigned>(n)); }
    std::mt19937 rng_;
    std::normal_distribution<double> normal_;
};

// Live traffic for the web page. Once in four minutes one host has a bad minute.
void follow(const Config& cfg, const mobs::HttpClient::Headers& headers) {
    Generator g(cfg.seed + 1'000'000);
    std::vector<mobs::HttpClient> clients;
    for (const auto& [host, port] : cfg.targets) clients.emplace_back(host, port);
    constexpr int kTicksPerSecond = 5;
    auto tick = Clock::now();
    for (std::size_t n = 0;; ++n) {
        const double now = static_cast<double>(mobs::now_ms()) / 1000;
        const auto second = static_cast<std::int64_t>(now);
        const int troubled = second % 240 >= 180 ? static_cast<int>(second / 240 % 5) + 1 : 0;
        std::string body;
        const int count = std::max(1, cfg.follow / kTicksPerSecond);
        for (int i = 0; i < count; ++i) g.event(body, now, troubled);
        const auto r = clients[n % clients.size()].request("POST", "/services/collector/event", body, std::chrono::seconds(30), headers);
        if (r.status != 200 && r.status != 503) throw mobs::HttpError("HTTP " + std::to_string(r.status) + ": " + r.body);
        std::this_thread::sleep_until(tick += std::chrono::milliseconds(1000 / kTicksPerSecond));
    }
}

int run(const Config& cfg) {
    const std::uint64_t batches = (cfg.events + static_cast<std::uint64_t>(cfg.batch) - 1) / static_cast<std::uint64_t>(cfg.batch);
    const double seconds = cfg.hours * 3600;
    const double start = static_cast<double>(mobs::now_ms()) / 1000 - seconds;

    // Generated up front, so that the measurement contains the server and not this program.
    std::vector<std::string> bodies(batches);
    std::uint64_t bytes = 0, made = 0;
    for (std::uint64_t b = 0; b < batches; ++b) {
        Generator g(cfg.seed + static_cast<unsigned>(b));
        for (int i = 0; i < cfg.batch && made < cfg.events; ++i, ++made) {
            // In the last tenth of the time range web-3 has an incident.
            const double position = static_cast<double>(made) / static_cast<double>(cfg.events);
            g.event(bodies[b], start + position * seconds, position > 0.9 ? 3 : 0);
        }
        bytes += bodies[b].size();
    }

    const mobs::HttpClient::Headers headers{{"Authorization", "Splunk " + cfg.token}};
    std::atomic<std::uint64_t> next{0}, busy{0};
    std::atomic<bool> failed{false};
    std::mutex mu;
    std::vector<double> latencies;
    const auto t0 = Clock::now();
    {
        std::vector<std::jthread> threads;
        for (int t = 0; t < cfg.connections; ++t) {
            threads.emplace_back([&, t] {
                const auto& [host, port] = cfg.targets[static_cast<std::size_t>(t) % cfg.targets.size()];
                mobs::HttpClient client(host, port);
                std::vector<double> mine;
                try {
                    for (std::uint64_t b; !failed && (b = next++) < batches;) {
                        while (true) {
                            const auto s = Clock::now();
                            const auto r = client.request("POST", "/services/collector/event", bodies[b], std::chrono::seconds(30), headers);
                            if (r.status == 200) {
                                mine.push_back(std::chrono::duration<double, std::milli>(Clock::now() - s).count());
                                break;
                            }
                            if (r.status != 503) throw mobs::HttpError("HTTP " + std::to_string(r.status) + ": " + r.body);
                            ++busy;
                            std::this_thread::sleep_for(std::chrono::milliseconds(20));
                        }
                    }
                } catch (const std::exception& e) {
                    std::fprintf(stderr, "loadgen: %s:%u: %s\n", host.c_str(), port, e.what());
                    failed = true;
                }
                std::lock_guard lock(mu);
                latencies.insert(latencies.end(), mine.begin(), mine.end());
            });
        }
    }
    const double elapsed = std::chrono::duration<double>(Clock::now() - t0).count();
    if (failed || latencies.empty()) return 1;
    std::sort(latencies.begin(), latencies.end());
    const auto pct = [&](double q) { return latencies[static_cast<std::size_t>(q * static_cast<double>(latencies.size() - 1))]; };
    std::printf("{\"events\":%llu,\"bytes\":%llu,\"seconds\":%.3f,\"events_per_second\":%.0f,\"mb_per_second\":%.1f,"
                "\"p50_ms\":%.3f,\"p99_ms\":%.3f,\"busy_replies\":%llu}\n",
                static_cast<unsigned long long>(made), static_cast<unsigned long long>(bytes), elapsed,
                static_cast<double>(made) / elapsed, static_cast<double>(bytes) / elapsed / 1e6, pct(0.5), pct(0.99),
                static_cast<unsigned long long>(busy.load()));
    if (cfg.follow > 0) {
        std::fflush(stdout);
        follow(cfg, headers);
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    Config c;
    for (int i = 1; i < argc; i += 2) {
        const std::string a = argv[i];
        const char* v = i + 1 < argc ? argv[i + 1] : nullptr;
        if (v && a == "--target") {
            const std::string t = v;
            const auto colon = t.rfind(':');
            if (colon == std::string::npos) {
                std::fprintf(stderr, "loadgen: --target needs HOST:PORT\n");
                return 2;
            }
            c.targets.emplace_back(t.substr(0, colon), static_cast<std::uint16_t>(std::atoi(t.c_str() + colon + 1)));
        } else if (v && a == "--token") c.token = v;
        else if (v && a == "--events") c.events = std::strtoull(v, nullptr, 10);
        else if (v && a == "--connections") c.connections = std::max(1, std::atoi(v));
        else if (v && a == "--batch") c.batch = std::clamp(std::atoi(v), 1, 2000);
        else if (v && a == "--seed") c.seed = static_cast<unsigned>(std::atoi(v));
        else if (v && a == "--hours") c.hours = std::atof(v);
        else if (v && a == "--follow") c.follow = std::atoi(v);
        else {
            std::fprintf(stderr, "usage: loadgen [--target HOST:PORT]... [--token T] [--events N] [--connections N]\n"
                                 "               [--batch N] [--seed N] [--hours H] [--follow EVENTS_PER_SECOND]\n");
            return 2;
        }
    }
    if (c.targets.empty()) c.targets.emplace_back("127.0.0.1", 8088);
    try {
        return run(c);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "loadgen: %s\n", e.what());
        return 1;
    }
}
