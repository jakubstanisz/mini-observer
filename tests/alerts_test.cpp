#include <gtest/gtest.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <atomic>
#include <thread>

#include "alert/alerts.hpp"
#include "net/cluster.hpp"
#include "net/http_client.hpp"
#include "net/node.hpp"
#include "temp_dir.hpp"

using namespace mobs;
using namespace std::chrono_literals;

namespace {

SearchResult table(std::vector<std::string> columns, std::vector<std::vector<Value>> rows) {
    SearchResult r;
    r.table.columns = std::move(columns);
    r.table.rows = std::move(rows);
    return r;
}

AlertRule rule(double threshold, bool above = true) {
    AlertRule r;
    r.name = "errors";
    r.query = "| stats count";
    r.window_s = r.every_s = 60;
    r.above = above;
    r.threshold = threshold;
    return r;
}

bool contains(const std::string& s, std::string_view part) { return s.find(part) != std::string::npos; }

// Alerts on a search that answers with `value`, checked by hand.
struct Fake {
    TempDir dir;
    double value = 0;
    std::vector<std::string> warnings;
    bool broken = false;
    std::vector<SearchRequest> asked;
    std::optional<Webhook> webhook;
    std::unique_ptr<Alerts> alerts;

    Fake() { open(); }
    void open() {
        alerts.reset();
        AlertsConfig c{dir.path / "alerts.json", webhook, false};
        alerts = std::make_unique<Alerts>(c, [this](const SearchRequest& r) {
            asked.push_back(r);
            if (broken) throw std::runtime_error("disk on fire");
            auto t = table({"count"}, {{value}});
            t.warnings = warnings;
            return t;
        });
    }
    bool has(std::string_view part) const { return contains(alerts->json(), part); }
};

constexpr std::int64_t kMinute = 60'000;

}  // namespace

TEST(Alerts, Judge) {
    const auto one = [](double x) { return table({"count"}, {{x}}); };
    EXPECT_FALSE(judge(rule(5), one(5)).met);
    EXPECT_TRUE(judge(rule(5), one(6)).met);
    EXPECT_FALSE(judge(rule(5, false), one(5)).met);
    EXPECT_TRUE(judge(rule(5, false), one(4)).met);
    EXPECT_EQ(judge(rule(5), one(4)).value, 4);

    const auto hosts = table({"host", "count"}, {{std::string("a"), 7.0}, {std::string("b"), 2.0}, {std::string("c"), 9.0}});
    auto v = judge(rule(5), hosts);
    EXPECT_EQ(v.value, 9);
    EXPECT_EQ(v.detail, "a 7, c 9");
    v = judge(rule(3, false), hosts);
    EXPECT_EQ(v.value, 2);
    EXPECT_EQ(v.detail, "b 2");

    std::vector<std::vector<Value>> many;
    for (int i = 0; i < 8; ++i) many.push_back({static_cast<double>(i), 10.0});
    EXPECT_EQ(judge(rule(5), table({"n", "count"}, many)).detail, "0 10, 1 10, 2 10, 3 10, 4 10 and 3 more");

    EXPECT_FALSE(judge(rule(5, false), table({"count"}, {})).met);  // nothing to compare
    EXPECT_FALSE(judge(rule(5, false), table({"avg"}, {{Value{}}})).met);
}

TEST(Alerts, ParseRule) {
    const auto r = parse_alert_rule(R"({"name":"n","query":"x | stats count","window_s":120,"every_s":30,"condition":"below","threshold":1.5})");
    EXPECT_EQ(r.query, "x | stats count");
    EXPECT_EQ(r.window_s, 120);
    EXPECT_EQ(r.every_s, 30);
    EXPECT_FALSE(r.above);
    EXPECT_EQ(r.threshold, 1.5);
    for (const char* bad : {"", "[]", "{}", R"({"name":"n","query":"q"})", R"({"name":"","query":"q","threshold":1})",
                            R"({"name":"n","query":"q","threshold":"1"})", R"({"name":"n","query":"q","threshold":1,"window_s":0})",
                            R"({"name":"n","query":"q","threshold":1,"window_s":1.5})", R"({"name":"n","query":"q","threshold":1,"window_s":10})",
                            R"({"name":"n","query":"q","threshold":1,"condition":"equal"})", R"({"name":"n","query":"q","threshold":1,"x":1})"}) {
        EXPECT_THROW(parse_alert_rule(bad), BadAlert) << bad;
    }
}

TEST(Alerts, ParseWebhook) {
    const auto w = parse_webhook("http://hooks.local:9000/a?b=c");
    EXPECT_EQ(w.host, "hooks.local");
    EXPECT_EQ(w.port, 9000);
    EXPECT_EQ(w.path, "/a?b=c");
    EXPECT_EQ(parse_webhook("http://h").port, 80);
    EXPECT_EQ(parse_webhook("http://h").path, "/");
    for (const char* bad : {"", "h:1", "https://h/", "http://", "http://:1/", "http://h:0/", "http://h:x/", "http://h/a b", "http://u@h/"}) {
        EXPECT_THROW(parse_webhook(bad), std::invalid_argument) << bad;
    }
}

TEST(Alerts, ReportsOnlyChanges) {
    Fake f;
    f.alerts->add(rule(5));
    f.asked.clear();
    f.alerts->check(10 * kMinute + 500);  // events of the last minute may still be on their way
    ASSERT_EQ(f.asked.size(), 1u);
    EXPECT_EQ(f.asked[0].earliest_ms, 8 * kMinute);
    EXPECT_EQ(f.asked[0].latest_ms, 9 * kMinute);
    f.value = 8;
    f.alerts->check(10 * kMinute + 1500);
    ASSERT_EQ(f.asked.size(), 2u);
    EXPECT_EQ(f.asked[1].earliest_ms, 9 * kMinute);  // no gap between windows
    EXPECT_TRUE(f.has(R"("state":"firing","since":601.5,"checked":600,"value":8)")) << f.alerts->json();
    f.alerts->check(10 * kMinute + 30'000);
    EXPECT_EQ(f.asked.size(), 2u);  // not due
    f.value = 9;
    f.alerts->check(12 * kMinute);
    EXPECT_TRUE(f.has(R"("state":"firing","since":601.5)"));
    f.value = 1;
    f.alerts->check(13 * kMinute);
    EXPECT_TRUE(f.has(R"("history":[{"time":601.5,"name":"errors","state":"firing","value":8,)"
                      R"("text":"errors is firing: 8, more than 5 in the last 1 min","webhook":"none"},)"
                      R"({"time":780,"name":"errors","state":"ok","value":1,"text":"errors is back to normal: 1","webhook":"none"}]})"))
        << f.alerts->json();
}

TEST(Alerts, UncertainAnswersChangeNothing) {
    Fake f;
    f.alerts->add(rule(5));
    f.value = 8;
    f.alerts->check(2 * kMinute);
    f.value = 0;
    f.warnings = {"node b is missing"};
    f.alerts->check(4 * kMinute);
    EXPECT_TRUE(f.has(R"("state":"firing")"));
    EXPECT_TRUE(f.has(R"("error":"node b is missing")"));
    f.broken = true;
    f.alerts->check(6 * kMinute);
    EXPECT_TRUE(f.has(R"("state":"firing")"));
    EXPECT_TRUE(f.has(R"("error":"disk on fire")"));
    f.broken = false;
    f.warnings.clear();
    f.alerts->check(8 * kMinute);
    EXPECT_TRUE(f.has(R"("error":"")"));
    EXPECT_FALSE(f.has(R"("id":1,"name":"errors","query":"| stats count","window_s":60,"every_s":60,"condition":"above","threshold":5,"state":"firing")"));
    // A part of the data is enough to know that there is too much of it.
    f.value = 8;
    f.warnings = {"node b is missing"};
    f.alerts->check(10 * kMinute);
    EXPECT_TRUE(f.has(R"("threshold":5,"state":"firing")"));
}

TEST(Alerts, SurviveARestart) {
    Fake f;
    f.alerts->add(rule(5));
    f.value = 8;
    f.alerts->check(2 * kMinute);
    f.open();
    f.alerts->check(4 * kMinute);
    EXPECT_TRUE(f.has(R"("state":"firing","since":120)")) << f.alerts->json();
    const auto json = f.alerts->json();
    EXPECT_EQ(json.find("is firing"), json.rfind("is firing"));  // not reported again
    f.alerts->add(rule(6));
    EXPECT_TRUE(f.has(R"("id":2)"));

    f.alerts.reset();
    write_file_atomically(f.dir.path / "alerts.json", R"({"next_id":1,"alerts":[{"id":1}],"history":[]})");
    EXPECT_THROW(f.open(), std::runtime_error);
}

TEST(Alerts, RefusesTextInTheLastColumn) {
    TempDir dir;
    Value cell = std::string("web-1");
    Alerts alerts({dir.path / "a.json", {}, false}, [&](const SearchRequest&) { return table({"count", "host"}, {{1.0, cell}}); });
    EXPECT_THROW(alerts.add(rule(1)), BadAlert);
    cell = Value{};  // an average of nothing: there may be a number next time
    alerts.add(rule(1));
}

TEST(Alerts, ChangeAndRemove) {
    Fake f;
    f.alerts->add(rule(5));
    f.value = 8;
    f.alerts->check(2 * kMinute);
    EXPECT_TRUE(f.alerts->change(1, rule(10)));
    EXPECT_TRUE(f.has(R"("id":1,)"));
    EXPECT_TRUE(f.has(R"("threshold":10,"state":"ok")"));
    f.alerts->check(2 * kMinute);  // checked at once
    EXPECT_TRUE(f.has(R"("value":8)"));
    EXPECT_FALSE(f.alerts->change(2, rule(10)));
    EXPECT_FALSE(f.alerts->remove(2));
    EXPECT_TRUE(f.alerts->remove(1));
    EXPECT_TRUE(f.has(R"("alerts":[])"));
}

namespace {

struct AlertNode {
    TempDir dir;
    std::unique_ptr<Node> node;
    explicit AlertNode(std::optional<Webhook> webhook = {}) {
        NodeConfig c;
        c.store.dir = dir.path;
        c.store.fsync = FsyncMode::Never;
        c.token = "t";
        c.ingest_port = c.search_port = 0;
        c.webhook = webhook;
        node = std::make_unique<Node>(c);
    }
    HttpResponse request(const std::string& method, const std::string& path, const std::string& body = "",
                         const std::string& type = "application/json") const {
        return HttpClient("127.0.0.1", node->search_port()).request(method, path, body, 5s, {{"Content-Type", type}});
    }
};

const std::string kBusy = R"({"name":"busy","query":"x | stats count by host","window_s":60,"every_s":1,"threshold":1})";

}  // namespace

// Webhooks go to servers of other people, which may answer in ways that ours never does.
TEST(Alerts, WebhookNeedsOnlyAStatus) {
    const auto status = [](std::string_view answer) {
        const UniqueFd listener(::socket(AF_INET, SOCK_STREAM, 0));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof addr;
        EXPECT_EQ(::bind(listener.get(), reinterpret_cast<sockaddr*>(&addr), len), 0);
        EXPECT_EQ(::listen(listener.get(), 1), 0);
        ::getsockname(listener.get(), reinterpret_cast<sockaddr*>(&addr), &len);
        const std::jthread server([&] {
            const UniqueFd c(::accept(listener.get(), nullptr, nullptr));
            char buf[1024];
            (void)::recv(c.get(), buf, sizeof buf, 0);
            (void)::send(c.get(), answer.data(), answer.size(), 0);
            while (::recv(c.get(), buf, sizeof buf, 0) > 0) {}
        });
        return HttpClient("127.0.0.1", ntohs(addr.sin_port)).request_status("POST", "/", "{}", 5s);
    };
    EXPECT_EQ(status("HTTP/1.0 200 OK\r\nServer: python\r\n\r\n"), 200);
    EXPECT_EQ(status("HTTP/1.1 204 No Content\r\n\r\n"), 204);
    EXPECT_EQ(status("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\nok\r\n0\r\n\r\n"), 200);
    EXPECT_EQ(status("HTTP/1.1 500 Oops\r\n\r\n"), 500);
    EXPECT_THROW(status("SSH-2.0\r\n\r\n"), HttpError);
}

TEST(Alerts, Api) {
    AlertNode n;
    n.node->store().append({Event{now_ms(), "h", "", "", "x", {}}});
    auto r = n.request("GET", "/api/v1/alerts");
    EXPECT_EQ(r.body, R"({"webhook":false,"next_id":1,"alerts":[],"history":[]})");
    r = n.request("POST", "/api/v1/alerts", kBusy);
    EXPECT_EQ(r.status, 200);
    EXPECT_TRUE(contains(r.body, R"("alerts":[{"id":1,"name":"busy")")) << r.body;

    const auto refused = [&](const std::string& query, std::string_view why) {
        const auto a = n.request("POST", "/api/v1/alerts", R"({"name":"n","threshold":1,"query":")" + query + "\"}");
        EXPECT_EQ(a.status, 400) << query;
        EXPECT_TRUE(contains(a.body, why)) << a.body;
    };
    refused("x | frob", R"("message":"unknown command 'frob'","position":4)");
    refused("x", "must end in a number");
    r = n.request("POST", "/api/v1/alerts", kBusy, "text/plain");
    EXPECT_EQ(r.status, 400);
    EXPECT_TRUE(contains(r.body, "Content-Type"));

    EXPECT_EQ(n.request("PUT", "/api/v1/alerts/1", R"({"name":"new","query":"| stats count","threshold":5})").status, 200);
    EXPECT_EQ(n.request("PUT", "/api/v1/alerts/7", kBusy).status, 404);
    EXPECT_EQ(n.request("PUT", "/api/v1/alerts/1x", kBusy).status, 404);
    EXPECT_EQ(n.request("PUT", "/api/v1/alerts", kBusy).status, 405);
    EXPECT_EQ(n.request("GET", "/api/v1/alerts/1").status, 405);
    EXPECT_TRUE(contains(n.request("GET", "/api/v1/alerts").body, R"("name":"new")"));
    EXPECT_TRUE(contains(n.request("DELETE", "/api/v1/alerts/1").body, R"("alerts":[])"));
    EXPECT_EQ(n.request("DELETE", "/api/v1/alerts/1").status, 404);
}

// From an event over HTTP to a call of the webhook, which fails the first time.
TEST(Alerts, CallsTheWebhook) {
    std::mutex mu;
    std::vector<std::string> received;
    std::atomic<int> calls{0};
    httpd::ServerConfig c;
    c.bind_address = "127.0.0.1";
    c.port = 0;
    BackgroundServer receiver(c, [&](const httpd::Request& req, httpd::Response& resp) {
        if (calls++ == 0) {
            resp.status = 500;
            return;
        }
        std::lock_guard lock(mu);
        received.emplace_back(req.path);
        received.emplace_back(req.body.data(), req.body.size());
    });
    AlertNode n(Webhook{"127.0.0.1", receiver.port(), "/hook"});
    ASSERT_EQ(n.request("POST", "/api/v1/alerts", kBusy).status, 200);
    const std::int64_t t = now_ms();
    n.node->store().append({Event{t, "web-1", "", "", "x", {}}, Event{t, "web-1", "", "", "x", {}}, Event{t, "web-2", "", "", "x", {}}});
    const auto delivered = [&] { return contains(n.request("GET", "/api/v1/alerts").body, R"("webhook":"sent")"); };
    for (int i = 0; i < 200 && !delivered(); ++i) std::this_thread::sleep_for(50ms);
    EXPECT_TRUE(delivered());
    std::lock_guard lock(mu);
    ASSERT_EQ(received.size(), 2u);
    EXPECT_EQ(received[0], "/hook");
    EXPECT_TRUE(received[1].starts_with(
        R"x({"text":"busy is firing: 2, more than 1 in the last 1 min (web-1 2)","alert":"busy","state":"firing","value":2,"time":)x"))
        << received[1];
}

TEST(Alerts, OnACoordinator) {
    AlertNode n;
    TempDir dir;
    const auto backend = cluster_backend({{"127.0.0.1", n.node->search_port()}}, {});
    Alerts alerts({dir.path / "a.json", {}, false}, backend.search);
    alerts.add(rule(0));
    const std::int64_t t = now_ms();
    n.node->store().append({Event{t, "h", "", "", "x", {}}});
    alerts.check(t + 62'000 - t % 60'000);
    EXPECT_TRUE(contains(alerts.json(), R"("state":"firing")")) << alerts.json();
    n.node.reset();
    alerts.check(t + 200'000);
    EXPECT_TRUE(contains(alerts.json(), R"("state":"firing")")) << alerts.json();
    EXPECT_TRUE(contains(alerts.json(), "is missing from this result")) << alerts.json();
}
