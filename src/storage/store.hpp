// Event store: WAL + in-memory buffers + immutable segments in one directory.
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

#include "storage/segment.hpp"
#include "storage/wal.hpp"

namespace mobs {

enum class FsyncMode { Always, Interval, Never };

struct StoreConfig {
    std::filesystem::path dir;
    FsyncMode fsync = FsyncMode::Interval;
    std::chrono::milliseconds fsync_interval{200};
    std::size_t buffer_bytes = 32u << 20;  // a fuller buffer is turned into a segment
    std::size_t max_sealed = 3;            // buffers allowed to wait for the flusher
    std::uint64_t max_disk_bytes = 0;      // retention, 0 = unlimited
    std::chrono::milliseconds max_age{0};  // retention, 0 = unlimited
    SegmentOptions segment{};
};

using Batch = std::vector<Event>;

struct BufferSnapshot {
    std::uint64_t gen = 0;
    std::vector<std::shared_ptr<const Batch>> batches;
};

// A consistent view of all events at one moment. Holding it keeps deleted files readable.
struct Snapshot {
    std::vector<std::shared_ptr<const Segment>> segments;
    std::vector<BufferSnapshot> buffers;
};

struct StoreStats {
    std::uint64_t events = 0, segments = 0, segment_bytes = 0, segment_raw_bytes = 0;
    std::uint64_t buffered_events = 0, buffered_bytes = 0, sealed_buffers = 0;
    std::uint64_t unreadable_segments = 0, flush_failures = 0;
};

class Store {
public:
    // Locks the directory, recovers earlier data and starts the background threads.
    explicit Store(StoreConfig cfg);
    ~Store();
    Store(const Store&) = delete;
    Store& operator=(const Store&) = delete;

    enum class Append { Ok, Busy };
    // Stores the batch as a unit. On Ok it is searchable and as durable as cfg.fsync says.
    // Busy: the disk does not keep up, nothing was stored. Throws on I/O errors.
    Append append(Batch batch);

    Snapshot snapshot() const;
    StoreStats stats() const;
    bool busy() const;

    // Turns everything buffered into segments and waits for it (tests, benchmarks).
    void flush();
    void apply_retention(std::int64_t now_ms);

private:
    struct Buffer {
        std::uint64_t gen = 0;
        std::unique_ptr<WalWriter> wal;
        std::vector<std::shared_ptr<const Batch>> batches;
        std::size_t bytes = 0;
        std::uint64_t events = 0;
    };

    std::filesystem::path wal_path(std::uint64_t gen) const;
    std::filesystem::path segment_path(std::uint64_t gen) const;
    void recover();
    std::shared_ptr<Buffer> new_buffer();
    void rotate_locked();
    std::shared_ptr<const Segment> write_segment(std::uint64_t gen,
                                                 const std::vector<std::shared_ptr<const Batch>>& batches);
    void flush_loop(std::stop_token st);
    void sync_loop(std::stop_token st);
    bool full_locked() const;

    StoreConfig cfg_;
    UniqueFd lock_fd_;

    mutable std::mutex mu_;
    std::condition_variable_any work_cv_;  // flusher: a sealed buffer is waiting
    std::condition_variable_any idle_cv_;  // flush(): no sealed buffer is left
    std::uint64_t next_gen_ = 1;
    std::shared_ptr<Buffer> active_;
    std::deque<std::shared_ptr<Buffer>> sealed_;             // oldest first
    std::vector<std::shared_ptr<const Segment>> segments_;  // by generation
    std::uint64_t unreadable_ = 0, flush_failures_ = 0;

    std::jthread flusher_, syncer_;  // last: they stop before the state above goes away
};

}  // namespace mobs
