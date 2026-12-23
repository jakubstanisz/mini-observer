#include <gtest/gtest.h>

#include <map>
#include <random>

#include "query/executor.hpp"
#include "temp_dir.hpp"

using namespace mobs;

namespace {

struct Db {
    TempDir dir;
    std::unique_ptr<Store> store;
    explicit Db(std::size_t block = 128 * 1024) {
        StoreConfig c;
        c.dir = dir.path;
        c.fsync = FsyncMode::Never;
        c.segment.block_bytes = block;
        c.segment.term_block_bytes = 512;
        store = std::make_unique<Store>(c);
    }
    void add(std::int64_t t, std::string raw, std::string host = "h") {
        store->append({{t, std::move(host), "src", "st", std::move(raw), {}}});
    }
    SearchResult run(const std::string& q, bool index = true, std::int64_t from = 0, std::int64_t to = INT64_MAX) {
        return search({q, from, to, 100, index}, store->snapshot(), {});
    }
    std::string text(const std::string& q) { return show(run(q)); }
    static std::string show(const SearchResult& r) {
        std::string s;
        for (const auto& row : r.table.rows) {
            for (std::size_t i = 0; i < row.size(); ++i) {
                if (r.events && i + 1 != row.size()) continue;  // only _raw
                s += (s.empty() || s.back() == '\n' ? "" : ",") + as_text(row[i]);
            }
            s += "\n";
        }
        return s;
    }
};

}  // namespace

TEST(Search, EventsNewestFirstAcrossBufferAndSegments) {
    Db db;
    db.add(3, "c x");
    db.add(1, "a x");
    db.store->flush();
    db.add(2, "b x");
    db.add(3, "d x");
    EXPECT_EQ(db.text("x"), "d x\nc x\nb x\na x\n");
    EXPECT_EQ(db.text("x | head 2"), "d x\nc x\n");
    EXPECT_EQ(Db::show(db.run("x", true, 2, 3)), "b x\n");
    EXPECT_EQ(db.text("x | sort _time | head 1"), "a x\n");
}

TEST(Search, EqualTimesShowTheLatestArrivalFirst) {
    Db db;
    for (const char* raw : {"a", "b", "c"}) {
        db.add(5, raw);
        db.store->flush();
    }
    EXPECT_EQ(db.text("| head 1"), "c\n");
    EXPECT_EQ(db.text("| head 2"), "c\nb\n");
}

TEST(Search, Semantics) {
    Db db;
    db.add(1, "status=500 path=/a user=Bob msg=\"disk full\" ip=10.0.0.1");
    db.add(2, "status=404 path=/b user=ann ip=110.0.0.1");
    db.add(3, R"({"status":500.0,"req":{"path":"/c"}})");
    for (int flushed = 0; flushed < 2; ++flushed) {
        const auto count = [&](const std::string& q) { return db.run(q + " | stats count").table.rows[0][0]; };
        EXPECT_EQ(count("BOB"), Value(1.0));
        EXPECT_EQ(count("user=bob"), Value(1.0));
        EXPECT_EQ(count("user!=bob"), Value(1.0));       // the field must exist
        EXPECT_EQ(count("NOT user=bob"), Value(2.0));
        EXPECT_EQ(count("10.0.0.1"), Value(1.0));        // token sequence, so not 110.0.0.1
        EXPECT_EQ(count("\"disk full\""), Value(1.0));
        EXPECT_EQ(count("\"full disk\""), Value(0.0));
        EXPECT_EQ(count("dis*"), Value(1.0));
        EXPECT_EQ(count("dis"), Value(0.0));
        EXPECT_EQ(count("req.path=/c"), Value(1.0));
        EXPECT_EQ(count("status=*"), Value(3.0));
        EXPECT_EQ(count("status>=500"), Value(2.0));
        EXPECT_EQ(count("* | where status=500"), Value(2.0));  // numeric
        EXPECT_EQ(count("host=h _time=0.002"), Value(1.0));     // virtual fields are not indexed
        db.store->flush();
    }
}

TEST(Search, Stats) {
    Db db;
    for (int i = 1; i <= 10; ++i) db.add(i * 1000, "ms=" + std::to_string(i), i % 2 ? "odd" : "even");
    db.add(20'000, "no number", "odd");
    db.store->flush();
    EXPECT_EQ(db.text("| stats count, count(ms), sum(ms), avg(ms), min(ms), max(ms)"), "11,10,55,5.5,1,10\n");
    EXPECT_EQ(db.text("| stats count by host | sort -count"), "odd,6\neven,5\n");
    EXPECT_EQ(db.text("| stats count by host | where count<6"), "even,5\n");
    EXPECT_EQ(db.text("| stats sum(ms) as s by host | stats max(s)"), "30\n");
    EXPECT_EQ(db.text("nothing | stats count, avg(ms)"), "0,\n");
    EXPECT_EQ(db.text("nothing | stats count by host"), "");
    EXPECT_EQ(db.text("| head 3 | stats sum(ms)"), "19\n");
}

TEST(Search, TimechartFillsGaps) {
    Db db;
    for (int t : {1000, 1500, 2100, 5000}) db.add(t, "v=1", t < 2000 ? "a" : "b");
    EXPECT_EQ(db.text("| timechart span=1s count sum(v)"), "1,2,2\n2,1,1\n3,0,\n4,0,\n5,1,1\n");
    EXPECT_EQ(db.text("| timechart span=2s count by host"), "0,a,2\n0,b,0\n2,a,0\n2,b,1\n4,a,0\n4,b,1\n");
    db.add(9'000'000'000'000, "v=1");
    EXPECT_THROW(db.text("| timechart span=1s count"), std::length_error);
}

TEST(Search, LimitsAreEnforced) {
    Db db;
    for (int i = 0; i < 300; ++i) db.add(i, "x" + std::to_string(i));
    const auto snap = db.store->snapshot();
    EXPECT_TRUE(db.run("").truncated);
    EXPECT_FALSE(db.run("x1").truncated);
    SearchLimits l;
    l.memory_bytes = 5000;
    EXPECT_THROW(search({"| sort _raw"}, snap, l), MemoryLimitExceeded);
    l = {};
    l.timeout = std::chrono::milliseconds(-1);
    EXPECT_THROW(search({"x1"}, snap, l), QueryTimeout);
}

TEST(Search, SkipsWhatItDoesNotNeed) {
    Db db(1000);
    for (int s = 0; s < 4; ++s) {
        for (int i = 0; i < 500; ++i) db.add(s * 1000 + i, "seg" + std::to_string(s) + " n" + std::to_string(i));
        db.store->flush();
    }
    auto r = db.run("seg2 n17 | stats count");
    EXPECT_EQ(r.table.rows[0][0], Value(1.0));
    EXPECT_EQ(r.stats.segments_skipped_by_index, 3u);
    EXPECT_EQ(r.stats.blocks_read, 1u);
    EXPECT_EQ(r.stats.events_scanned, 1u);
    r = db.run("| stats count", true, 1000, 2000);
    EXPECT_EQ(r.table.rows[0][0], Value(500.0));
    EXPECT_EQ(r.stats.segments_skipped_by_time, 3u);
    r = db.run("| head 3");  // newest events only
    EXPECT_EQ(r.stats.blocks_read, 1u);
}

TEST(Search, DamagedSegmentGivesAWarning) {
    Db db;
    db.add(1, "x a");
    db.store->flush();
    db.add(2, "x b");
    auto snap = db.store->snapshot();
    std::string file = read_file(db.dir.path / "seg-000000000001.seg");
    file[20] = static_cast<char>(file[20] ^ 1);
    snap.segments = {std::make_shared<const Segment>(memory_source(file))};
    const auto r = search({"x"}, snap, {});
    EXPECT_EQ(Db::show(r), "x b\n");
    EXPECT_EQ(r.warnings.size(), 1u);
}

// Random data and random filters. Three independent ways to the answer must agree: with
// the index, by a full scan, and a reference evaluation on structured data that shares no
// code with the tokenizer, the field extraction or the parser.
TEST(Search, DifferentialIndexScanReference) {
    std::mt19937 rng(12345);
    const auto pick = [&](int n) { return static_cast<int>(rng() % static_cast<unsigned>(n)); };
    struct Row { std::int64_t time; std::string host; int status; std::string user; std::vector<std::string> words; };
    const std::vector<std::string> words{"alpha", "beta", "gamma", "delta", "alphabet", "bet"};
    const std::vector<std::string> users{"ann", "bob", "anna", ""};  // empty: no such field

    Db db(1500);
    std::vector<Row> rows;
    for (int i = 0; i < 3000; ++i) {
        Row r{pick(100000), "web" + std::to_string(pick(4)), 200 + 100 * pick(4), users[static_cast<std::size_t>(pick(4))], {}};
        const int n = 1 + pick(3);
        for (int k = 0; k < n; ++k) r.words.push_back(words[static_cast<std::size_t>(pick(6))]);
        std::string text;
        for (const auto& w : r.words) text += (text.empty() ? "" : " ") + w;
        std::string raw;
        if (pick(2)) {
            raw = R"({"msg":")" + text + R"(","status":)" + std::to_string(r.status);
            if (!r.user.empty()) raw += R"(,"user":")" + r.user + "\"";
            raw += "}";
        } else {
            raw = text + " status=" + std::to_string(r.status);
            if (!r.user.empty()) raw += " user=" + r.user;
        }
        db.add(r.time, raw, r.host);
        rows.push_back(std::move(r));
        if (i % 700 == 699) db.store->flush();
    }

    using Pred = std::function<bool(const Row&)>;
    std::function<std::pair<std::string, Pred>(int)> gen = [&](int depth) -> std::pair<std::string, Pred> {
        const int kind = depth == 0 ? pick(7) : pick(11);
        const std::string w = words[static_cast<std::size_t>(pick(6))];
        const std::string u = users[static_cast<std::size_t>(pick(3))];
        const int st = 200 + 100 * pick(4);
        const auto has = [](const Row& row, const std::string& x) {
            return std::find(row.words.begin(), row.words.end(), x) != row.words.end();
        };
        switch (kind) {
            case 0: case 1: return {w, [=](const Row& row) { return has(row, w); }};
            case 2: return {w.substr(0, 3) + "*", [=](const Row& row) {
                        return std::any_of(row.words.begin(), row.words.end(),
                                           [&](const auto& x) { return x.starts_with(w.substr(0, 3)); });
                    }};
            case 3: return {"user=" + u, [=](const Row& row) { return row.user == u; }};
            case 4: return {"user!=" + u, [=](const Row& row) { return !row.user.empty() && row.user != u; }};
            case 5: return {"status>=" + std::to_string(st), [=](const Row& row) { return row.status >= st; }};
            case 6: {
                const std::string w2 = words[static_cast<std::size_t>(pick(6))];
                return {"\"" + w + " " + w2 + "\"", [=](const Row& row) {
                            for (std::size_t i = 0; i + 1 < row.words.size(); ++i) {
                                if (row.words[i] == w && row.words[i + 1] == w2) return true;
                            }
                            return false;
                        }};
            }
            case 7: {
                auto [q, p] = gen(depth - 1);
                return {"NOT (" + q + ")", [inner = p](const Row& row) { return !inner(row); }};
            }
            default: {
                auto [q1, p1] = gen(depth - 1);
                auto [q2, p2] = gen(depth - 1);
                if (kind == 8) return {"(" + q1 + " OR " + q2 + ")", [l = p1, r = p2](const Row& row) { return l(row) || r(row); }};
                return {"(" + q1 + " " + q2 + ")", [l = p1, r = p2](const Row& row) { return l(row) && r(row); }};
            }
        }
    };

    std::uint64_t read_with_index = 0, read_with_scan = 0;
    for (int i = 0; i < 400; ++i) {
        const auto [filter, pred] = gen(3);
        const std::int64_t from = pick(2) ? 0 : pick(100000), to = pick(2) ? 1'000'000 : from + pick(50000);
        std::map<std::string, std::pair<double, double>> expected;
        for (const Row& r : rows) {
            if (r.time < from || r.time >= to || !pred(r)) continue;
            auto& e = expected[r.host];
            e.first += 1;
            e.second += r.status;
        }
        std::string want;
        for (const auto& [host, e] : expected) want += host + "," + format_number(e.first) + "," + format_number(e.second) + "\n";

        const std::string q = filter + " | stats count sum(status) by host";
        const auto indexed = db.run(q, true, from, to), scanned = db.run(q, false, from, to);
        ASSERT_EQ(Db::show(indexed), want) << q;
        ASSERT_EQ(Db::show(scanned), want) << q;
        read_with_index += indexed.stats.blocks_read;
        read_with_scan += scanned.stats.blocks_read;

        const std::string events = filter + " | head 20";
        ASSERT_EQ(Db::show(db.run(events, true, from, to)), Db::show(db.run(events, false, from, to))) << events;
    }
    EXPECT_LT(read_with_index, read_with_scan);  // the index was really in use
}

// The cluster splits data over nodes: merging encoded partials must not change results.
TEST(Search, MergedPartialsEqualOneNode) {
    Db all, a, b;
    std::mt19937 rng(5);
    for (int i = 0; i < 2000; ++i) {
        const std::string raw = "ms=" + std::to_string(rng() % 1000) + " code=" + std::to_string(rng() % 5);
        all.add(i, raw);
        (rng() % 3 ? a : b).add(i, raw);
    }
    for (const std::string q : {"| stats count avg(ms) p95(ms) min(ms) by code", "code=1 | timechart span=1s p50(ms)",
                                "code=2 | head 7", "code=3 | sort -ms _time | head 4", "| stats count by code | sort -count"}) {
        const SearchRequest r{q};
        const Plan plan(r);
        PartialResult merged(plan, std::make_shared<MemoryBudget>(1u << 30));
        merged.merge_encoded(run_map(plan, a.store->snapshot(), {}).encode(), 0);
        merged.merge_encoded(run_map(plan, b.store->snapshot(), {}).encode(), 1);
        EXPECT_EQ(Db::show(run_reduce(plan, std::move(merged), {}, {})), all.text(q)) << q;
    }
}

TEST(Search, AnomaliesPerSeries) {
    Db db;
    for (int minute = 0; minute < 40; ++minute) {
        // Host a is steady at 5 per minute with one burst; host b always runs at 20.
        for (int i = 0; i < (minute == 30 ? 20 : 5); ++i) db.add(minute * 60'000 + i, "x", "a");
        for (int i = 0; i < 20; ++i) db.add(minute * 60'000 + i, "x", "b");
    }
    EXPECT_EQ(db.text("| timechart span=1m count by host | anomalies window=10 | where anomaly=1"), "1800,a,20,5,300,1\n");
    EXPECT_THROW(db.text("| anomalies"), BadPipeline);
    EXPECT_THROW(db.text("| stats count | anomalies field=nope"), BadPipeline);
    EXPECT_THROW(db.text("| timechart count | anomalies window=2"), ParseError);
    EXPECT_THROW(db.text("| timechart count | anomalies size=2"), ParseError);
}

// Threads finish in a different order every time; the answer must not show it.
TEST(Search, ParallelSumsAreReproducible) {
    Db db;
    std::mt19937 rng(9);
    for (int s = 0; s < 12; ++s) {
        for (int i = 0; i < 300; ++i) db.add(i, "ms=" + std::to_string(static_cast<double>(rng() % 1'000'000) / 1000));
        db.store->flush();
    }
    const auto snap = db.store->snapshot();
    SearchLimits one, many;
    one.threads = 1;
    many.threads = 8;
    const auto expected = search({"| stats sum(ms) avg(ms)"}, snap, one).table.rows;
    for (int i = 0; i < 100; ++i) ASSERT_EQ(search({"| stats sum(ms) avg(ms)"}, snap, many).table.rows, expected);
}

TEST(Search, TraceExplainsEveryBlock) {
    Db db;
    for (int i = 0; i < 3000; ++i) db.add(i, i == 1500 ? "needle" : "hay " + std::string(300, 'x'));
    db.store->flush();
    db.add(5000, "hay");
    const auto trace = [&](SearchRequest r) {
        r.trace = true;
        const auto result = search(r, db.store->snapshot(), {});
        EXPECT_EQ(result.trace.size(), 2u);
        EXPECT_TRUE(result.trace[0].buffer);
        EXPECT_EQ(result.trace[0].events, 1u);
        const std::string blocks = result.trace[1].blocks;
        EXPECT_EQ(blocks.size(), result.stats.blocks);
        EXPECT_EQ(static_cast<std::uint64_t>(std::count(blocks.begin(), blocks.end(), 'm') + std::count(blocks.begin(), blocks.end(), 'r')),
                  result.stats.blocks_read);
        return blocks;
    };
    const auto only = [](const std::string& s, const std::string& allowed) { return s.find_first_not_of(allowed) == std::string::npos; };

    std::string b = trace({"needle | stats count"});
    ASSERT_GT(b.size(), 4u);
    EXPECT_EQ(std::count(b.begin(), b.end(), 'm'), 1);
    EXPECT_TRUE(only(b, "mi")) << b;
    b = trace({.query = "needle | stats count", .use_index = false});
    EXPECT_EQ(std::count(b.begin(), b.end(), 'm'), 1);
    EXPECT_TRUE(only(b, "mr")) << b;
    b = trace({.query = "hay", .limit = 2});
    EXPECT_EQ(b.back(), 'm');  // the newest block is enough
    EXPECT_TRUE(only(b.substr(0, b.size() - 1), "n")) << b;
    b = trace({.query = "hay | stats count", .earliest_ms = 2990});
    EXPECT_EQ(b.back(), 'm');
    EXPECT_EQ(b.front(), 't');
    EXPECT_TRUE(search({"needle"}, db.store->snapshot(), {}).trace.empty());
}
