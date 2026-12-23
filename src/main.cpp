#include <signal.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <optional>
#include <sstream>
#include <stop_token>
#include <string>
#include <thread>

#include "agent/agent.hpp"
#include "net/cluster.hpp"
#include "net/node.hpp"
#include "util/number.hpp"

namespace {

constexpr const char* kUsage = R"(usage: miniobserver serve --token TOKEN [options]
       miniobserver coordinate --nodes HOST:PORT,... [--bind ADDR] [--search-port N]
                               [--search-workers N] [--query-timeout-ms N]
                               [--alerts FILE [--webhook URL]]
       miniobserver agent --token TOKEN --files PATH,... [options]

serve options:

  --token TOKEN         HEC token clients must send (or MINIOBSERVER_TOKEN)
  --data DIR            data directory                       (default ./data)
  --bind ADDR           IPv4 address to listen on            (default 127.0.0.1)
  --ingest-port N       HEC endpoint                         (default 8088)
  --search-port N       search API, no authentication        (default 8089)
  --ingest-workers N    event loops for ingest               (default 4)
  --search-workers N    queries running at once              (default 4)
  --fsync MODE          always | interval | never            (default interval)
  --fsync-interval-ms N                                      (default 200)
  --buffer-mb N         in-memory buffer per segment         (default 32)
  --retention-hours N   delete segments older than this      (default: keep)
  --max-disk-mb N       delete oldest segments above this    (default: keep)
  --search-threads N    threads per query                    (default 4)
  --query-timeout-ms N                                       (default 30000)
  --webhook URL         told when an alert starts or ends    (http:// only)

agent options (sends log files to a server and follows them):

  --token TOKEN         HEC token of the server (or MINIOBSERVER_TOKEN)
  --files PATH,...      files to follow; quote patterns such as '/var/log/nginx/*.log'
  --server HOST:PORT    where to send                        (default 127.0.0.1:8088)
  --state FILE          remembers what was sent              (default ./agent.state)
  --host NAME           "host" of the events                 (default: this machine)
  --sourcetype NAME                                          (default log)
)";

struct UsageError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

class Options {
public:
    Options(int argc, char** argv) {
        for (int i = 2; i < argc; i += 2) {
            const std::string name = argv[i];
            if (!name.starts_with("--")) throw UsageError("unexpected argument " + name);
            if (i + 1 == argc) throw UsageError(name + " needs a value");
            values_[name] = argv[i + 1];
        }
    }
    std::string text(const std::string& name, std::string fallback) {
        const auto it = values_.find(name);
        if (it == values_.end()) return fallback;
        std::string v = it->second;
        values_.erase(it);
        return v;
    }
    std::uint64_t number(const std::string& name, std::uint64_t fallback, std::uint64_t min, std::uint64_t max) {
        const std::string t = text(name, "");
        if (t.empty()) return fallback;
        const auto v = mobs::parse_number(t);
        if (!v || *v < static_cast<double>(min) || *v > static_cast<double>(max)) {
            throw UsageError(name + " must be between " + std::to_string(min) + " and " + std::to_string(max));
        }
        return static_cast<std::uint64_t>(*v);
    }
    void finish() const {
        if (!values_.empty()) throw UsageError("unknown option " + values_.begin()->first);
    }

private:
    std::map<std::string, std::string> values_;
};

mobs::FsyncMode fsync_mode(const std::string& s) {
    if (s == "always") return mobs::FsyncMode::Always;
    if (s == "interval") return mobs::FsyncMode::Interval;
    if (s == "never") return mobs::FsyncMode::Never;
    throw UsageError("--fsync must be always, interval or never");
}

void wait_for_signal(const sigset_t& set) {
    int sig = 0;
    sigwait(&set, &sig);
    std::printf("miniobserver: stopping\n");
}

std::string token(Options& opt) {
    const char* env = std::getenv("MINIOBSERVER_TOKEN");
    std::string t = opt.text("--token", env ? env : "");
    if (t.empty()) throw UsageError("--token is required");
    return t;
}

std::vector<mobs::NodeAddress> addresses(Options& opt, const std::string& name, const std::string& fallback) {
    try {
        return mobs::parse_nodes(opt.text(name, fallback));
    } catch (const std::invalid_argument& e) {
        throw UsageError(name + ": " + e.what());
    }
}

std::optional<mobs::Webhook> webhook(Options& opt) {
    const std::string url = opt.text("--webhook", "");
    if (url.empty()) return std::nullopt;
    try {
        return mobs::parse_webhook(url);
    } catch (const std::invalid_argument& e) {
        throw UsageError(std::string("--webhook: ") + e.what());
    }
}

int serve(Options opt, const sigset_t& signals) {
    mobs::NodeConfig c;
    c.token = token(opt);
    c.store.dir = opt.text("--data", "data");
    c.bind = opt.text("--bind", c.bind);
    c.ingest_port = static_cast<std::uint16_t>(opt.number("--ingest-port", 8088, 0, 65535));
    c.search_port = static_cast<std::uint16_t>(opt.number("--search-port", 8089, 0, 65535));
    c.ingest_workers = opt.number("--ingest-workers", 4, 1, 256);
    c.search_workers = opt.number("--search-workers", 4, 1, 256);
    c.store.fsync = fsync_mode(opt.text("--fsync", "interval"));
    c.store.fsync_interval = std::chrono::milliseconds(opt.number("--fsync-interval-ms", 200, 1, 60'000));
    c.store.buffer_bytes = opt.number("--buffer-mb", 32, 1, 1024) << 20;
    c.store.max_age = std::chrono::hours(opt.number("--retention-hours", 0, 1, 1'000'000));
    c.store.max_disk_bytes = opt.number("--max-disk-mb", 0, 1, 100'000'000) << 20;
    c.limits.threads = opt.number("--search-threads", 4, 1, 256);
    c.limits.timeout = std::chrono::milliseconds(opt.number("--query-timeout-ms", 30'000, 1, 3'600'000));
    c.webhook = webhook(opt);
    opt.finish();

    mobs::Node node(c);
    std::printf("miniobserver: %llu events in %s\n", static_cast<unsigned long long>(node.store().stats().events),
                c.store.dir.c_str());
    std::printf("miniobserver: ingest http://%s:%u/services/collector/event\n", c.bind.c_str(), node.ingest_port());
    std::printf("miniobserver: search http://%s:%u/api/v1/search\n", c.bind.c_str(), node.search_port());
    std::fflush(stdout);
    wait_for_signal(signals);
    return 0;
}

// Answers searches by asking other nodes; stores nothing itself except alerts.
int coordinate(Options opt, const sigset_t& signals) {
    auto nodes = addresses(opt, "--nodes", "");
    mobs::SearchLimits limits;
    limits.timeout = std::chrono::milliseconds(opt.number("--query-timeout-ms", 30'000, 1, 3'600'000));
    httpd::ServerConfig c;
    c.bind_address = opt.text("--bind", "127.0.0.1");
    c.port = static_cast<std::uint16_t>(opt.number("--search-port", 8089, 0, 65535));
    c.workers = opt.number("--search-workers", 4, 1, 256);
    mobs::AlertsConfig alerts_config;
    alerts_config.file = opt.text("--alerts", "");
    alerts_config.webhook = webhook(opt);
    if (alerts_config.webhook && alerts_config.file.empty()) throw UsageError("--webhook needs --alerts");
    opt.finish();

    const std::size_t count = nodes.size();
    const std::string bind = c.bind_address;
    const auto backend = mobs::cluster_backend(std::move(nodes), limits);
    std::optional<mobs::Alerts> alerts;
    if (!alerts_config.file.empty()) alerts.emplace(alerts_config, backend.search);
    mobs::BackgroundServer server(c, mobs::search_handler(backend, alerts ? &*alerts : nullptr));
    std::printf("miniobserver: coordinating %zu node(s)\n", count);
    std::printf("miniobserver: search http://%s:%u/api/v1/search\n", bind.c_str(), server.port());
    std::fflush(stdout);
    wait_for_signal(signals);
    return 0;
}

int agent(Options opt, const sigset_t& signals) {
    mobs::AgentConfig c;
    c.token = token(opt);
    std::stringstream files(opt.text("--files", ""));
    for (std::string f; std::getline(files, f, ',');) {
        if (!f.empty()) c.patterns.push_back(f);
    }
    if (c.patterns.empty()) throw UsageError("--files is required");
    const auto server = addresses(opt, "--server", "127.0.0.1:8088");
    if (server.size() != 1) throw UsageError("--server takes one address");
    c.server_host = server[0].host;
    c.server_port = server[0].port;
    c.state = opt.text("--state", c.state.string());
    char name[256] = "";
    ::gethostname(name, sizeof name - 1);
    c.host = opt.text("--host", name);
    c.sourcetype = opt.text("--sourcetype", c.sourcetype);
    opt.finish();

    mobs::Agent a(c);
    std::stop_source stop;
    // Detached: if the agent fails, nobody will send the signal this thread waits for.
    std::thread([stop, signals]() mutable {
        wait_for_signal(signals);
        stop.request_stop();
    }).detach();
    a.run(stop.get_token());
    std::printf("miniobserver: %llu events sent\n", static_cast<unsigned long long>(a.sent()));
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    // Blocked before any thread starts, so that only sigwait() receives them.
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGINT);
    sigaddset(&signals, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &signals, nullptr);
    try {
        const std::string command = argc > 1 ? argv[1] : "";
        if (command == "--help" || command == "help") {
            std::fputs(kUsage, stdout);
            return 0;
        }
        if (command == "serve") return serve(Options(argc, argv), signals);
        if (command == "coordinate") return coordinate(Options(argc, argv), signals);
        if (command == "agent") return agent(Options(argc, argv), signals);
        throw UsageError(command.empty() ? "missing command" : "unknown command " + command);
    } catch (const UsageError& e) {
        std::fprintf(stderr, "miniobserver: %s\n\n%s", e.what(), kUsage);
        return 2;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "miniobserver: %s\n", e.what());
        return 1;
    }
}
