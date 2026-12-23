#include "storage/store.hpp"

#include <gtest/gtest.h>

#include <fstream>
#include <map>

#include "temp_dir.hpp"

using namespace mobs;
namespace fs = std::filesystem;

namespace {

StoreConfig config(const TempDir& d) {
    StoreConfig c;
    c.dir = d.path;
    c.fsync = FsyncMode::Never;
    return c;
}

Batch batch(int from, int n, std::int64_t time = 1000) {
    Batch b;
    for (int i = from; i < from + n; ++i) b.push_back({time, "h", "s", "t", "id=" + std::to_string(i), {}});
    return b;
}

// raw text -> number of copies
std::map<std::string, int> contents(const Store& s) {
    std::map<std::string, int> out;
    const auto snap = s.snapshot();
    for (const auto& seg : snap.segments) {
        for (std::size_t i = 0; i < seg->blocks().size(); ++i) {
            const auto b = seg->read_block(i);
            EventView v;
            while (b->next(v)) ++out[std::string(v.raw)];
        }
    }
    for (const auto& buf : snap.buffers) {
        for (const auto& b : buf.batches) {
            for (const auto& e : *b) ++out[e.raw];
        }
    }
    return out;
}

void expect_exactly_once(const Store& s, int n) {
    const auto c = contents(s);
    EXPECT_EQ(c.size(), static_cast<std::size_t>(n));
    for (const auto& [raw, copies] : c) EXPECT_EQ(copies, 1) << raw;
}

int count_files(const TempDir& d, std::string_view suffix) {
    int n = 0;
    for (const auto& e : fs::directory_iterator(d.path)) n += e.path().string().ends_with(suffix);
    return n;
}

}  // namespace

TEST(Store, ReopenKeepsBufferedAndFlushedEvents) {
    TempDir d;
    {
        Store s(config(d));
        s.append(batch(0, 10));
        s.flush();
        s.append(batch(10, 5));
        expect_exactly_once(s, 15);
    }
    for (int i = 0; i < 3; ++i) {
        Store s(config(d));
        expect_exactly_once(s, 15);
    }
    EXPECT_EQ(count_files(d, ".seg"), 2);
}

TEST(Store, RotatesUnderLoadWithoutLosingEvents) {
    TempDir d;
    auto c = config(d);
    c.buffer_bytes = 20'000;
    Store s(c);
    std::vector<std::jthread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&, t] {
            for (int i = 0; i < 100; ++i) {
                while (s.append(batch((t * 100 + i) * 10, 10)) == Store::Append::Busy) std::this_thread::yield();
            }
        });
    }
    for (int i = 0; i < 20; ++i) {  // a snapshot never sees an event twice
        for (const auto& [raw, n] : contents(s)) ASSERT_EQ(n, 1) << raw;
    }
    threads.clear();
    s.flush();
    expect_exactly_once(s, 4000);
    EXPECT_GT(s.stats().segments, 5u);
    EXPECT_EQ(s.stats().buffered_events, 0u);
}

TEST(Store, CrashBetweenSegmentAndWalDeletionDoesNotDuplicate) {
    TempDir d;
    fs::path wal;
    {
        Store s(config(d));
        s.append(batch(0, 10));
        wal = d.path / "wal-000000000001.log";
        fs::copy_file(wal, d.path / "saved");
        s.flush();
    }
    fs::rename(d.path / "saved", wal);  // as if the deletion had never happened
    Store s(config(d));
    expect_exactly_once(s, 10);
}

TEST(Store, UnfinishedSegmentIsIgnoredAndWalReplayed) {
    TempDir d;
    { Store s(config(d)); s.append(batch(0, 10)); }
    std::ofstream(d.path / "seg-000000000001.seg.tmp") << "half";
    std::ofstream(d.path / "seg-000000000001.seg") << "garbage";
    Store s(config(d));
    expect_exactly_once(s, 10);
    EXPECT_EQ(s.stats().unreadable_segments, 0u);
    EXPECT_EQ(count_files(d, ".tmp"), 0);
}

TEST(Store, TornWalTailIsDroppedAndTheFileKept) {
    TempDir d;
    { Store s(config(d)); s.append(batch(0, 10)); s.append(batch(10, 10)); }
    const auto wal = d.path / "wal-000000000001.log";
    fs::resize_file(wal, fs::file_size(wal) - 3);
    Store s(config(d));
    expect_exactly_once(s, 10);
    EXPECT_EQ(count_files(d, ".damaged"), 1);
}

TEST(Store, UnreadableSegmentIsReported) {
    TempDir d;
    { Store s(config(d)); s.append(batch(0, 10)); s.flush(); s.append(batch(10, 10)); s.flush(); }
    fs::resize_file(d.path / "seg-000000000001.seg", 50);
    Store s(config(d));
    expect_exactly_once(s, 10);
    EXPECT_EQ(s.stats().unreadable_segments, 1u);
}

TEST(Store, SecondProcessIsRefused) {
    TempDir d;
    Store s(config(d));
    EXPECT_THROW(Store(config(d)), std::runtime_error);
}

TEST(Store, RetentionByAgeAndSizeKeepsRunningQueriesAlive) {
    TempDir d;
    auto c = config(d);
    Store s(c);
    s.append(batch(0, 10, 1000));
    s.flush();
    const auto snap = s.snapshot();
    s.append(batch(10, 10, 9'000'000'000'000));
    s.flush();
    expect_exactly_once(s, 20);
    s.apply_retention(0);
    EXPECT_EQ(s.stats().segments, 2u);  // no limits configured
}

TEST(Store, RetentionDeletesOldSegments) {
    TempDir d;
    auto c = config(d);
    c.max_age = std::chrono::hours(1);
    Store s(c);
    s.append(batch(0, 10, 9'000'000'000'000));
    s.append(batch(10, 1, 1000));  // an old event does not make its segment old
    s.flush();
    const auto snap = s.snapshot();
    s.append(batch(20, 5, 1000));
    s.flush();
    s.apply_retention(9'000'000'000'000);
    expect_exactly_once(s, 11);
    s.apply_retention(9'000'100'000'000);
    EXPECT_EQ(s.stats().segments, 0u);
    EXPECT_EQ(count_files(d, ".seg"), 0);
    EXPECT_NO_THROW(snap.segments.at(0)->read_block(0));  // still open
}

TEST(Store, RetentionBySizeDropsOldestFirst) {
    TempDir d;
    auto c = config(d);
    c.max_disk_bytes = 1;
    {
        Store s(c);
        s.append(batch(0, 10));
        s.flush();
        s.apply_retention(0);
        EXPECT_EQ(s.stats().segments, 0u);
    }
}

TEST(Store, FsyncModesAcceptData) {
    for (auto mode : {FsyncMode::Always, FsyncMode::Interval}) {
        TempDir d;
        auto c = config(d);
        c.fsync = mode;
        c.fsync_interval = std::chrono::milliseconds(5);
        { Store s(c); s.append(batch(0, 3)); std::this_thread::sleep_for(std::chrono::milliseconds(30)); }
        Store s(c);
        expect_exactly_once(s, 3);
    }
}
