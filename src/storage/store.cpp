#include "storage/store.hpp"

#include <fcntl.h>
#include <sys/file.h>

#include <algorithm>
#include <cstdio>
#include <map>
#include <stdexcept>

namespace mobs {
namespace fs = std::filesystem;
namespace {

std::int64_t now_millis() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

std::string numbered(const char* prefix, std::uint64_t gen, const char* suffix) {
    char buf[64];
    std::snprintf(buf, sizeof buf, "%s-%012llu%s", prefix, static_cast<unsigned long long>(gen), suffix);
    return buf;
}

std::optional<std::uint64_t> parse_name(const std::string& name, std::string_view prefix, std::string_view suffix) {
    if (!name.starts_with(prefix) || !name.ends_with(suffix) || name.size() <= prefix.size() + suffix.size()) return {};
    const auto digits = name.substr(prefix.size(), name.size() - prefix.size() - suffix.size());
    if (digits.size() > 19 || digits.find_first_not_of("0123456789") != std::string::npos) return {};
    return std::stoull(digits);
}

}  // namespace

fs::path Store::wal_path(std::uint64_t gen) const { return cfg_.dir / numbered("wal", gen, ".log"); }
fs::path Store::segment_path(std::uint64_t gen) const { return cfg_.dir / numbered("seg", gen, ".seg"); }

Store::Store(StoreConfig cfg) : cfg_(std::move(cfg)) {
    fs::create_directories(cfg_.dir);
    lock_fd_ = open_file(cfg_.dir / "LOCK", O_RDWR | O_CREAT);
    if (::flock(lock_fd_.get(), LOCK_EX | LOCK_NB) != 0) {
        throw std::runtime_error("data directory is in use by another process: " + cfg_.dir.string());
    }
    recover();
    active_ = new_buffer();
    flusher_ = std::jthread([this](std::stop_token st) { flush_loop(st); });
    if (cfg_.fsync == FsyncMode::Interval) syncer_ = std::jthread([this](std::stop_token st) { sync_loop(st); });
}

Store::~Store() {
    syncer_ = {};
    flusher_ = {};
    // Whatever is still buffered stays in its WAL and is recovered on the next start.
    try {
        for (const auto& b : sealed_) b->wal->sync_all();
        if (active_) active_->wal->sync_all();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "store: final sync failed: %s\n", e.what());
    }
}

void Store::recover() {
    std::map<std::uint64_t, fs::path> wals, segs;
    for (const auto& entry : fs::directory_iterator(cfg_.dir)) {
        const std::string name = entry.path().filename().string();
        if (name.ends_with(".tmp")) {
            fs::remove(entry.path());  // unfinished segment; its WAL still exists
        } else if (const auto g = parse_name(name, "wal-", ".log")) {
            wals.emplace(*g, entry.path());
        } else if (const auto s = parse_name(name, "seg-", ".seg")) {
            segs.emplace(*s, entry.path());
        }
    }

    for (const auto& [gen, path] : segs) {
        next_gen_ = std::max(next_gen_, gen + 1);
        try {
            auto seg = std::make_shared<const Segment>(file_source(path));
            if (seg->gen() != gen) throw CorruptData("generation does not match the file name");
            segments_.push_back(std::move(seg));
        } catch (const std::exception& e) {
            std::fprintf(stderr, "store: ignoring unreadable segment %s: %s\n", path.c_str(), e.what());
            if (!wals.contains(gen)) ++unreadable_;  // otherwise the WAL below replaces it
        }
    }

    for (const auto& [gen, path] : wals) {
        next_gen_ = std::max(next_gen_, gen + 1);
        const bool has_segment =
            std::any_of(segments_.begin(), segments_.end(), [g = gen](const auto& s) { return s->gen() == g; });
        if (!has_segment) {
            WalReplay replay = replay_wal(read_file(path));
            std::vector<std::shared_ptr<const Batch>> batches;
            for (auto& b : replay.batches) {
                if (!b.empty()) batches.push_back(std::make_shared<const Batch>(std::move(b)));
            }
            if (!batches.empty()) segments_.push_back(write_segment(gen, batches));
            if (replay.dropped_bytes > 0) {
                auto kept = path;
                kept += ".damaged";
                std::fprintf(stderr, "store: %s: dropped %llu bytes after the last valid record, original kept as %s\n",
                             path.c_str(), static_cast<unsigned long long>(replay.dropped_bytes), kept.c_str());
                fs::rename(path, kept);
                continue;
            }
        }
        fs::remove(path);
    }
    sync_dir(cfg_.dir);
    std::sort(segments_.begin(), segments_.end(), [](const auto& a, const auto& b) { return a->gen() < b->gen(); });
}

std::shared_ptr<Store::Buffer> Store::new_buffer() {
    auto b = std::make_shared<Buffer>();
    b->gen = next_gen_;
    b->wal = std::make_unique<WalWriter>(wal_path(b->gen), b->gen);
    ++next_gen_;
    return b;
}

void Store::rotate_locked() {
    auto fresh = new_buffer();  // may throw; the current buffer then simply stays active
    sealed_.push_back(std::exchange(active_, std::move(fresh)));
    work_cv_.notify_one();
}

bool Store::full_locked() const {
    return sealed_.size() >= cfg_.max_sealed && active_->bytes >= cfg_.buffer_bytes;
}

bool Store::busy() const {
    std::lock_guard lock(mu_);
    return full_locked();
}

Store::Append Store::append(Batch batch) {
    if (batch.empty()) return Append::Ok;
    const std::string record = encode_wal_record(batch);
    std::size_t bytes = 0;
    for (const Event& e : batch) bytes += e.memory();
    const std::size_t count = batch.size();
    auto shared = std::make_shared<const Batch>(std::move(batch));

    std::shared_ptr<Buffer> buffer;
    std::uint64_t end;
    {
        std::lock_guard lock(mu_);
        if (active_->bytes >= cfg_.buffer_bytes) {
            if (sealed_.size() >= cfg_.max_sealed) return Append::Busy;
            rotate_locked();
        }
        buffer = active_;
        end = buffer->wal->append(record);
        buffer->batches.push_back(std::move(shared));
        buffer->bytes += bytes;
        buffer->events += count;
    }
    if (cfg_.fsync == FsyncMode::Always) buffer->wal->sync_to(end);
    return Append::Ok;
}

std::shared_ptr<const Segment> Store::write_segment(std::uint64_t gen,
                                                    const std::vector<std::shared_ptr<const Batch>>& batches) {
    std::vector<const Event*> events;
    for (const auto& b : batches) {
        for (const Event& e : *b) events.push_back(&e);
    }
    const auto path = segment_path(gen);
    write_file_atomically(path, build_segment(std::move(events), gen, cfg_.segment));
    return std::make_shared<const Segment>(file_source(path));
}

void Store::flush_loop(std::stop_token st) {
    while (!st.stop_requested()) {
        std::shared_ptr<Buffer> buffer;
        {
            std::unique_lock lock(mu_);
            work_cv_.wait_for(lock, st, std::chrono::seconds(10), [this] { return !sealed_.empty(); });
            if (st.stop_requested()) return;
            if (!sealed_.empty()) buffer = sealed_.front();
        }
        try {
            if (buffer) {
                // The buffer is sealed, so nobody changes it while we read it without the lock.
                auto segment = write_segment(buffer->gen, buffer->batches);
                {
                    // One step for readers: the events are never in both places or in none.
                    std::lock_guard lock(mu_);
                    segments_.push_back(std::move(segment));
                    sealed_.pop_front();
                    if (sealed_.empty()) idle_cv_.notify_all();
                }
                fs::remove(wal_path(buffer->gen));
            }
            apply_retention(now_millis());
        } catch (const std::exception& e) {
            std::fprintf(stderr, "store: background work failed, will retry: %s\n", e.what());
            std::unique_lock lock(mu_);
            ++flush_failures_;
            work_cv_.wait_for(lock, st, std::chrono::seconds(1), [] { return false; });
        }
    }
}

void Store::sync_loop(std::stop_token st) {
    std::mutex m;
    std::condition_variable_any cv;
    std::unique_lock sleep(m);
    while (!cv.wait_for(sleep, st, cfg_.fsync_interval, [] { return false; }) && !st.stop_requested()) {
        std::vector<std::shared_ptr<Buffer>> buffers;
        {
            std::lock_guard lock(mu_);
            buffers.assign(sealed_.begin(), sealed_.end());
            buffers.push_back(active_);
        }
        for (const auto& b : buffers) {
            try {
                b->wal->sync_all();
            } catch (const std::exception& e) {
                std::fprintf(stderr, "store: WAL sync failed: %s\n", e.what());
            }
        }
    }
}

Snapshot Store::snapshot() const {
    std::lock_guard lock(mu_);
    Snapshot s;
    s.segments = segments_;
    for (const auto& b : sealed_) s.buffers.push_back({b->gen, b->batches});
    s.buffers.push_back({active_->gen, active_->batches});
    return s;
}

StoreStats Store::stats() const {
    std::lock_guard lock(mu_);
    StoreStats s;
    for (const auto& seg : segments_) {
        s.events += seg->event_count();
        s.segment_bytes += seg->file_size();
        s.segment_raw_bytes += seg->raw_bytes();
    }
    const auto add = [&](const Buffer& b) {
        s.buffered_events += b.events;
        s.buffered_bytes += b.bytes;
    };
    for (const auto& b : sealed_) add(*b);
    add(*active_);
    s.events += s.buffered_events;
    s.segments = segments_.size();
    s.sealed_buffers = sealed_.size();
    s.unreadable_segments = unreadable_;
    s.flush_failures = flush_failures_;
    return s;
}

void Store::flush() {
    std::unique_lock lock(mu_);
    if (!active_->batches.empty()) rotate_locked();
    idle_cv_.wait(lock, [this] { return sealed_.empty(); });
}

void Store::apply_retention(std::int64_t now_ms) {
    std::vector<std::shared_ptr<const Segment>> doomed;
    {
        std::lock_guard lock(mu_);
        std::uint64_t total = 0;
        for (const auto& s : segments_) total += s->file_size();
        std::erase_if(segments_, [&](const auto& s) {
            const bool old = cfg_.max_age.count() > 0 && s->max_time() < now_ms - cfg_.max_age.count();
            const bool too_much = cfg_.max_disk_bytes > 0 && total > cfg_.max_disk_bytes;
            if (!old && !too_much) return false;
            total -= s->file_size();
            doomed.push_back(s);
            return true;
        });
    }
    // Running queries keep their open descriptor, so unlinking is safe.
    for (const auto& s : doomed) fs::remove(segment_path(s->gen()));
}

}  // namespace mobs
