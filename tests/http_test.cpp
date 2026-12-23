// End-to-end tests over real TCP.
#include <gtest/gtest.h>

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
