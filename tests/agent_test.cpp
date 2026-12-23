// The agent against a real node, one round at a time.
#include <gtest/gtest.h>

#include <fstream>
#include <thread>

#include "agent/agent.hpp"
#include "net/node.hpp"
#include "temp_dir.hpp"

using namespace mobs;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

struct AgentTest : testing::Test {
    TempDir data, logs;
    std::unique_ptr<Node> node;
    std::unique_ptr<Agent> agent;
    std::chrono::milliseconds linger = 1h;

    AgentTest() { start_node(0); }
    void start_node(std::uint16_t port) {
        NodeConfig c;
        c.store.dir = data.path;
        c.store.fsync = FsyncMode::Never;
        c.token = "t";
        c.ingest_port = port;
        c.search_port = 0;
        node = std::make_unique<Node>(c);
    }
    AgentConfig config(const std::string& pattern) const {
        AgentConfig c;
        c.patterns = {logs.path / pattern};
        c.server_port = node->ingest_port();
        c.token = "t";
        c.host = "h";
        c.state = data.path / "agent.state";
        c.poll = 5ms;
        c.linger = linger;
        return c;
    }
    void start_agent(const std::string& pattern = "app.log") {
        agent.reset();  // releases the state file first
        agent = std::make_unique<Agent>(config(pattern));
    }
    void write(const std::string& name, const std::string& text, std::ios::openmode mode = std::ios::app) const {
        std::ofstream(logs.path / name, mode) << text;
    }
    void round() const {
        while (agent->step()) {
        }
    }
    // Raw text of all stored events, oldest first
    std::vector<std::string> stored() const {
        std::vector<std::string> out;
        for (const auto& row : rows("| head 9999")) out.insert(out.begin(), as_text(row.back()));
        return out;
    }
    std::vector<std::vector<Value>> rows(const std::string& query) const {
        SearchRequest r;
        r.query = query;
        return search(r, node->store().snapshot(), {}).table.rows;
    }
    std::string value(const std::string& query) const { return as_text(rows(query).at(0).back()); }
};

using Lines = std::vector<std::string>;

}  // namespace

TEST_F(AgentTest, SendsCompleteLinesOnce) {
    write("app.log", "2026-07-01T09:00:00Z one\n\n2026-07-01T09:00:01Z two\r\n2026-07-01T09:00:02Z thr");
    start_agent();
    round();
    EXPECT_EQ(stored(), (Lines{"2026-07-01T09:00:00Z one", "2026-07-01T09:00:01Z two"}));
    write("app.log", "ee\n  at line 7\n");
    round();
    round();
    EXPECT_EQ(stored().size(), 4u);
    EXPECT_EQ(agent->sent(), 4u);
    // The time comes from the line, or from the line before.
    EXPECT_EQ(value("| stats max(_time)"), "1782896402");
    EXPECT_EQ(value("host=h sourcetype=log \"at line\" | stats min(_time)"), "1782896402");
}

TEST_F(AgentTest, AccessLogFieldsAreSearchable) {
    write("access.log", "10.0.0.7 - - [01/Jul/2026:11:00:00 +0200] \"GET /a?b=1 HTTP/1.1\" 503 9 \"-\" \"curl/8\"\n"
                        "10.0.0.7 - - [01/Jul/2026:11:00:01 +0200] \"GET /a HTTP/1.1\" 200 9 \"-\" \"curl/8\"\n");
    start_agent("*.log");
    round();
    EXPECT_EQ(value("status>=500 path=/a method=GET | stats count"), "1");
}

TEST_F(AgentTest, ContinuesAfterRestart) {
    write("app.log", "one\n");
    start_agent();
    round();
    agent->save_state();
    write("app.log", "two\n");
    start_agent();
    round();
    EXPECT_EQ(stored().size(), 2u);
    // Killed before it could save: lines are repeated, never lost.
    write("app.log", "three\n");
    round();
    start_agent();
    round();
    EXPECT_EQ(value("one | stats count"), "1");
    EXPECT_EQ(value("two | stats count"), "2");
    EXPECT_EQ(value("three | stats count"), "2");
}

TEST_F(AgentTest, RotationByRename) {
    write("app.log", "one\n");
    start_agent();
    round();
    write("app.log", "two\n");  // not read before the rename
    fs::rename(logs.path / "app.log", logs.path / "app.log.1");
    write("app.log", "three\n");
    write("app.log.1", "four\n");  // the writer still holds the old file
    round();
    EXPECT_EQ(value("| stats count"), "4");
}

TEST_F(AgentTest, RotationWhileStopped) {
    write("app.log", "one\n");
    start_agent();
    round();
    agent->save_state();
    agent.reset();
    write("app.log", "two\n");
    fs::rename(logs.path / "app.log", logs.path / "app.log.1");
    write("app.log", "three\n");
    write("other.log", "unrelated\n");
    start_agent();
    round();
    EXPECT_EQ(value("| stats count"), "3");
    EXPECT_EQ(value("two | stats count"), "1");
}

TEST_F(AgentTest, RenamedFileUnderAPatternIsNotSentAgain) {
    write("app.log", "one\n");
    start_agent("app.log*");
    round();
    fs::rename(logs.path / "app.log", logs.path / "app.log.1");
    write("app.log", "two\n");
    round();
    EXPECT_EQ(value("| stats count"), "2");
}

TEST_F(AgentTest, LeavesARotatedFileAndSendsItsLastLine) {
    linger = 0ms;
    write("app.log", "one\nlast words");
    start_agent();
    round();
    EXPECT_EQ(value("| stats count"), "1");
    fs::remove(logs.path / "app.log");
    round();
    round();
    EXPECT_EQ(value("\"last words\" | stats count"), "1");
    agent->save_state();
    EXPECT_EQ(read_file(data.path / "agent.state").find("app.log"), std::string::npos);
}

TEST_F(AgentTest, TruncatedFileIsReadFromTheStart) {
    write("app.log", "first\n");
    start_agent();
    round();
    write("app.log", "x\n", std::ios::trunc);
    round();
    write("app.log", "a longer text than before\n", std::ios::trunc);  // only the checksum can tell
    round();
    EXPECT_EQ(value("| stats count"), "3");
}

TEST_F(AgentTest, LongAndBrokenLines) {
    std::string binary = "bad \xFF\x01 bytes\n";
    write("app.log", std::string(150'000, 'a') + "\n" + std::string(300'000, '\x01') + "\n" + binary + "end\n");
    start_agent();
    round();
    EXPECT_EQ(value("end | stats count"), "1");
    EXPECT_EQ(value("bad bytes | stats count"), "1");
    EXPECT_EQ(value("| stats count"), "10");  // 3 + 5 parts of at most 64 KiB, and two lines
}

TEST_F(AgentTest, ManyLines) {
    std::string text;
    for (int i = 0; i < 50'000; ++i) text += "n=" + std::to_string(i) + "\n";
    write("app.log", text);
    start_agent();
    round();
    EXPECT_EQ(rows("| stats count sum(n) max(n)").at(0), (std::vector<Value>{50000.0, 1249975000.0, 49999.0}));
}

TEST_F(AgentTest, WaitsForTheServer) {
    const auto port = node->ingest_port();
    write("app.log", "one\n");
    start_agent();
    std::jthread t([&](std::stop_token st) { agent->run(st); });
    const auto wait_for = [&](const std::string& count) {
        for (int i = 0; i < 1000 && value("| stats count") != count; ++i) std::this_thread::sleep_for(5ms);
        EXPECT_EQ(value("| stats count"), count);
    };
    wait_for("1");
    node.reset();
    write("app.log", "two\n");
    std::this_thread::sleep_for(50ms);
    start_node(port);
    wait_for("2");
    t.request_stop();
    t.join();
    EXPECT_NE(read_file(data.path / "agent.state").find(" 8 "), std::string::npos);  // both lines
}

TEST_F(AgentTest, StopsWhenRefused) {
    write("app.log", "one\n");
    auto c = config("app.log");
    c.token = "wrong";
    Agent a(c);
    EXPECT_THROW(a.run({}), AgentRejected);
}

TEST_F(AgentTest, StateFileIsProtected) {
    start_agent();
    EXPECT_THROW(Agent second(config("app.log")), std::runtime_error);
    agent.reset();
    std::ofstream(data.path / "agent.state") << "something else\n";
    EXPECT_THROW(start_agent(), std::runtime_error);
}
