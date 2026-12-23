#include "storage/wal.hpp"

#include <gtest/gtest.h>

#include <thread>

#include "temp_dir.hpp"

using namespace mobs;

namespace {
std::vector<Event> batch(int id, int n) {
    std::vector<Event> out;
    for (int i = 0; i < n; ++i) {
        out.push_back({1000 + i, "h", "s", "t", "id=" + std::to_string(id) + "." + std::to_string(i), {{"k", "v"}}});
    }
    return out;
}
}  // namespace

TEST(Wal, RoundTrip) {
    TempDir dir;
    const auto p = dir.path / "w";
    WalWriter w(p, 7);
    w.append(encode_wal_record(batch(1, 3)));
    w.append(encode_wal_record(batch(2, 1)));
    const auto r = replay_wal(read_file(p));
    EXPECT_EQ(r.gen, 7u);
    EXPECT_EQ(r.dropped_bytes, 0u);
    ASSERT_EQ(r.batches.size(), 2u);
    EXPECT_EQ(r.batches[0], batch(1, 3));
    EXPECT_EQ(r.batches[1], batch(2, 1));
}

// A crash can cut the file anywhere. Every complete record must survive, nothing else may appear.
TEST(Wal, EveryPossibleTruncation) {
    TempDir dir;
    const auto p = dir.path / "w";
    WalWriter w(p, 1);
    const auto end1 = w.append(encode_wal_record(batch(1, 2)));
    const auto end2 = w.append(encode_wal_record(batch(2, 2)));
    const std::string all = read_file(p);
    for (std::size_t n = 0; n <= all.size(); ++n) {
        const auto r = replay_wal(std::string_view(all).substr(0, n));
        const std::size_t expected = n >= end2 ? 2 : n >= end1 ? 1 : 0;
        ASSERT_EQ(r.batches.size(), expected) << "cut at " << n;
        const std::size_t valid = n >= end2 ? end2 : n >= end1 ? end1 : n >= 16 ? 16 : 0;
        ASSERT_EQ(r.dropped_bytes, n - valid) << "cut at " << n;
    }
}

TEST(Wal, EveryFlippedByteIsDetected) {
    TempDir dir;
    const auto p = dir.path / "w";
    WalWriter w(p, 1);
    const auto end1 = w.append(encode_wal_record(batch(1, 1)));
    w.append(encode_wal_record(batch(2, 1)));
    const std::string all = read_file(p);
    for (std::size_t i = end1; i < all.size(); ++i) {
        std::string bad = all;
        bad[i] = static_cast<char>(bad[i] ^ 0x10);
        const auto r = replay_wal(bad);
        ASSERT_EQ(r.batches.size(), 1u) << i;
        ASSERT_GT(r.dropped_bytes, 0u);
    }
}

TEST(Wal, ConcurrentSyncsAreShared) {
    TempDir dir;
    WalWriter w(dir.path / "w", 1);
    std::mutex mu;
    std::vector<std::jthread> threads;
    for (int t = 0; t < 8; ++t) {
        threads.emplace_back([&, t] {
            for (int i = 0; i < 10; ++i) {
                std::uint64_t end;
                {
                    std::lock_guard lock(mu);
                    end = w.append(encode_wal_record(batch(t * 100 + i, 1)));
                }
                w.sync_to(end);
            }
        });
    }
    threads.clear();
    EXPECT_LE(w.syncs(), 80u);
    EXPECT_GE(w.syncs(), 1u);
    EXPECT_EQ(replay_wal(read_file(dir.path / "w")).batches.size(), 80u);
}
