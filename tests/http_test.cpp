// End-to-end tests over real TCP.
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include "net/cluster.hpp"
#include "net/http_client.hpp"
#include "net/node.hpp"
#include "temp_dir.hpp"

using namespace mobs;
using namespace std::chrono_literals;

namespace {

struct TestNode {
    TempDir dir;
    std::unique_ptr<Node> node;
    explicit TestNode(const std::function<void(NodeConfig&)>& tweak = {}) {
        NodeConfig c;
        c.store.dir = dir.path;
        c.store.fsync = FsyncMode::Never;
        c.token = "t";
        c.ingest_port = c.search_port = 0;
        if (tweak) tweak(c);
        node = std::make_unique<Node>(c);
    }
    HttpResponse post(const std::string& body, const std::string& auth = "Splunk t") const {
        return HttpClient("127.0.0.1", node->ingest_port())
            .request("POST", "/services/collector/event", body, 5s, {{"Authorization", auth}});
    }
    HttpResponse query(const std::string& json) const {
        return HttpClient("127.0.0.1", node->search_port()).request("POST", "/api/v1/search", json, 5s);
    }
};

bool contains(const std::string& s, std::string_view part) { return s.find(part) != std::string::npos; }

}  // namespace

TEST(Http, IngestThenSearch) {
    TestNode n;
    auto r = n.post(R"({"event":{"status":500,"q":"a\"b\n"},"host":"web-1","time":100.5}{"event":"status=200","host":"web-2"})");
    EXPECT_EQ(r.status, 200);
    EXPECT_EQ(r.body, R"({"text":"Success","code":0})");
    r = n.query(R"({"query":"status>=500"})");
    EXPECT_EQ(r.status, 200);
    EXPECT_TRUE(contains(r.body, R"("rows":[[100.5,"web-1","http","httpevent","{\"status\":500,\"q\":\"a\\\"b\\n\"}"]])")) << r.body;
    r = n.query(R"({"query":"| stats count by host","earliest":100,"latest":101})");
    EXPECT_TRUE(contains(r.body, R"("columns":["host","count"],"rows":[["web-1",1]])")) << r.body;
    r = n.query(R"({"query":"| stats count","earliest":"-1h","latest":"now"})");
    EXPECT_EQ(r.status, 200);
}

TEST(Http, IngestErrors) {
    TestNode n;
    EXPECT_EQ(n.post("{}", "").status, 401);
    EXPECT_EQ(n.post("{}", "Splunk no").status, 403);
    EXPECT_EQ(n.post("").status, 400);
    const auto r = n.post(R"({"event":"ok"}{"event":""})");
    EXPECT_EQ(r.status, 400);
    EXPECT_EQ(r.body, R"({"text":"Event field cannot be blank","code":13,"invalid-event-number":1})");
    EXPECT_EQ(n.node->store().stats().events, 0u);  // nothing of a rejected request is kept

    HttpClient c("127.0.0.1", n.node->ingest_port());
    EXPECT_EQ(c.request("GET", "/services/collector/event", "", 5s).status, 405);
    EXPECT_EQ(c.request("GET", "/nope", "", 5s).status, 404);
    EXPECT_EQ(c.request("GET", "/services/collector/health", "", 5s).body, R"({"text":"HEC is healthy","code":17})");
}

TEST(Http, SearchErrors) {
    TestNode n;
    auto r = n.query(R"({"query":"a | frob"})");
    EXPECT_EQ(r.status, 400);
    EXPECT_EQ(r.body, R"({"error":{"code":"bad_query","message":"unknown command 'frob'","position":4}})");
    for (const char* body : {"", "[]", "{}", R"({"query":1})", R"({"query":"a","earliest":"soon"})", R"({"query":"a","limit":0})",
                             R"({"query":"a","typo":1})"}) {
        EXPECT_EQ(n.query(body).status, 400) << body;
    }
}

TEST(Http, OverflowIsStillValidJson) {
    TestNode n;
    n.post(R"({"event":"v=1e308"}{"event":"v=1e308"})");
    const auto r = n.query(R"q({"query":"| stats sum(v) max(v)"})q");
    EXPECT_TRUE(contains(r.body, R"("rows":[[null,1e+308]])")) << r.body;
}

TEST(Http, ServesTheWebPage) {
    TestNode n;
    HttpClient c("127.0.0.1", n.node->search_port());
    auto r = c.request("GET", "/", "", 5s);
    EXPECT_EQ(r.status, 200);
    EXPECT_TRUE(r.body.starts_with("<!DOCTYPE html>"));
    r = c.request("GET", "/js/main.js", "", 5s);
    EXPECT_EQ(r.status, 200);
    EXPECT_TRUE(contains(r.body, "import"));
    EXPECT_EQ(c.request("GET", "/js/none.js", "", 5s).status, 404);
    EXPECT_EQ(c.request("POST", "/style.css", "", 5s).status, 405);
}

TEST(Http, TimeoutIsReported) {
    TestNode n([](NodeConfig& c) { c.limits.timeout = -1ms; });
    n.post(R"({"event":"a"})");
    EXPECT_EQ(n.query(R"({"query":"a"})").status, 504);
}

TEST(Http, OverloadGives503AndRecovers) {
    TestNode n([](NodeConfig& c) {
        c.store.buffer_bytes = 200'000;
        c.store.max_sealed = 1;
        c.store.segment.zstd_level = 19;  // makes the flusher slower than ingest
    });
    std::string body;
    for (int i = 0; i < 400; ++i) body += R"({"event":"id=)" + std::to_string(i * 7919) + " " + std::string(400, 'a') + R"("})";
    int ok = 0, busy = 0;
    for (int i = 0; i < 60; ++i) {
        const auto r = n.post(body);
        if (r.status == 200) ++ok;
        else {
            ASSERT_EQ(r.status, 503);
            EXPECT_EQ(r.body, R"({"text":"Server is busy","code":9})");
            ++busy;
        }
    }
    EXPECT_GT(ok, 0);
    EXPECT_GT(busy, 0);
    n.node->store().flush();
    EXPECT_EQ(n.post(body).status, 200);
    EXPECT_EQ(n.node->store().stats().events, static_cast<std::uint64_t>(ok + 1) * 400);
}

TEST(Http, ClientReportsConnectionProblems) {
    std::uint16_t port;
    { TestNode n; port = n.node->search_port(); }
    HttpClient c("127.0.0.1", port);
    EXPECT_THROW(c.request("GET", "/healthz", "", 1s), HttpError);
}

TEST(Api, ParseTime) {
    EXPECT_EQ(parse_time("now", 5000), 5000);
    EXPECT_EQ(parse_time("-2s", 5000), 3000);
    EXPECT_EQ(parse_time("-1.5m", 100'000), 10'000);
    EXPECT_EQ(parse_time("12.5", 0), 12'500);
    for (auto s : {"", "-", "-5", "-5y", "+5m", "yesterday", "-m"}) EXPECT_FALSE(parse_time(s, 0)) << s;
}

namespace {
struct TestCluster {
    std::vector<std::unique_ptr<TestNode>> nodes;
    std::unique_ptr<BackgroundServer> coordinator;
    explicit TestCluster(int n, SearchLimits limits = {}, std::vector<NodeAddress> extra = {}) {
        std::vector<NodeAddress> addresses = std::move(extra);
        for (int i = 0; i < n; ++i) {
            nodes.push_back(std::make_unique<TestNode>());
            addresses.push_back({"127.0.0.1", nodes.back()->node->search_port()});
        }
        httpd::ServerConfig c;
        c.bind_address = "127.0.0.1";
        c.port = 0;
        coordinator = std::make_unique<BackgroundServer>(c, search_handler(cluster_backend(addresses, limits)));
    }
    HttpResponse query(const std::string& json) const {
        return HttpClient("127.0.0.1", coordinator->port()).request("POST", "/api/v1/search", json, 10s);
    }
};
std::string without_stats(const std::string& s) { return s.substr(0, s.find(",\"stats\"")); }
}  // namespace

TEST(Cluster, SameAnswersAsOneNodeWithAllData) {
    TestCluster c(3);
    TestNode all;
    for (int i = 0; i < 300; ++i) {
        const std::string e = R"({"time":)" + std::to_string(1000 + i) + R"(,"host":"h)" + std::to_string(i % 4) +
                              R"(","event":"ms=)" + std::to_string(i * 37 % 101) + R"("})";
        ASSERT_EQ(all.post(e).status, 200);
        ASSERT_EQ(c.nodes[static_cast<std::size_t>(i * i % 3)]->post(e).status, 200);
        if (i == 150) c.nodes[0]->node->store().flush();
    }
    for (const char* q : {"| stats count avg(ms) p95(ms) by host", "ms>50 | timechart span=1m sum(ms)", "ms<20", "h1 OR ms=7 | sort -ms | head 3",
                          "| stats count by ms | where count>2 | sort -count ms | head 5"}) {
        const std::string body = std::string(R"({"query":")") + q + R"("})";
        const auto a = c.query(body), b = all.query(body);
        EXPECT_EQ(a.status, 200);
        EXPECT_EQ(without_stats(a.body), without_stats(b.body)) << q;
    }
    EXPECT_EQ(c.query(R"({"query":"a |"})").status, 400);
}

TEST(Cluster, TraceNamesTheNodes) {
    TestCluster c(2);
    for (auto& n : c.nodes) n->post(R"({"event":"x","time":7})");
    c.nodes[1]->node->store().flush();
    const auto r = c.query(R"({"query":"x","trace":true})");
    EXPECT_TRUE(contains(r.body, R"("trace":{"map_ms":)")) << r.body;
    EXPECT_TRUE(contains(r.body, R"({"kind":"buffer","node":0,"number":)")) << r.body;
    EXPECT_TRUE(contains(r.body, R"({"kind":"segment","node":1,"number":)")) << r.body;
    EXPECT_TRUE(contains(r.body, R"("earliest":7,"latest":7,"blocks":"m"})")) << r.body;
    EXPECT_FALSE(contains(c.query(R"({"query":"x"})").body, "trace"));
}

TEST(Cluster, LostNodeMakesTheResultPartial) {
    TestCluster c(3);
    for (auto& n : c.nodes) n->post(R"({"event":"x"})");
    const std::string q = R"({"query":"| stats count"})";
    EXPECT_TRUE(contains(c.query(q).body, R"("rows":[[3]],"truncated":false,"partial":false,"warnings":[])"));
    c.nodes[1].reset();
    auto r = c.query(q);
    EXPECT_EQ(r.status, 200);
    EXPECT_TRUE(contains(r.body, R"("rows":[[2]],"truncated":false,"partial":true,"warnings":["node 127.0.0.1:)")) << r.body;
    c.nodes[0].reset();
    c.nodes[2].reset();
    r = c.query(q);
    EXPECT_EQ(r.status, 502);
    EXPECT_TRUE(contains(r.body, "cluster_unavailable"));
}

// A node that accepts the connection but never answers must not block the query forever.
TEST(Cluster, SilentNodeIsGivenUpOn) {
    const UniqueFd silent(::socket(AF_INET, SOCK_STREAM, 0));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof addr;
    ASSERT_EQ(::bind(silent.get(), reinterpret_cast<sockaddr*>(&addr), len), 0);
    ASSERT_EQ(::listen(silent.get(), 8), 0);
    ::getsockname(silent.get(), reinterpret_cast<sockaddr*>(&addr), &len);

    SearchLimits l;
    l.timeout = 300ms;
    TestCluster c(1, l, {{"127.0.0.1", ntohs(addr.sin_port)}});
    c.nodes[0]->post(R"({"event":"x"})");
    const auto start = std::chrono::steady_clock::now();
    const auto r = c.query(R"({"query":"| stats count"})");
    EXPECT_LT(std::chrono::steady_clock::now() - start, 5s);
    EXPECT_TRUE(contains(r.body, R"("rows":[[1]])")) << r.body;
    EXPECT_TRUE(contains(r.body, "timed out")) << r.body;
}

TEST(Cluster, NodeRejectsGarbage) {
    TestNode n;
    const auto r = HttpClient("127.0.0.1", n.node->search_port()).request("POST", kMapPath, "garbage", 5s);
    EXPECT_EQ(r.status, 400);
}

TEST(Cluster, ParseNodes) {
    EXPECT_EQ(parse_nodes("a:1,b:2").at(1).name(), "b:2");
    for (const char* s : {"", "a", "a:", ":1", "a:0", "a:70000", "a:1,"}) EXPECT_THROW(parse_nodes(s), std::invalid_argument) << s;
}
