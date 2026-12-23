#include "storage/wal.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <stdexcept>

#include "util/crc32c.hpp"

namespace mobs {
namespace {
constexpr std::string_view kMagic = "MOBSWAL1";
constexpr std::size_t kHeaderSize = 16;
constexpr std::size_t kMinEventSize = 13;  // i64 time and five one-byte varints
}  // namespace

std::string encode_wal_record(const std::vector<Event>& events) {
    ByteWriter payload;
    payload.varint(events.size());
    for (const Event& e : events) encode_event(payload, e);

    ByteWriter rec;
    rec.fixed(static_cast<std::uint32_t>(payload.size()));
    rec.fixed(crc32c(payload.data()));
    rec.raw(payload.data());
    return rec.take();
}

WalWriter::WalWriter(const std::filesystem::path& path, std::uint64_t gen)
    : fd_(open_file(path, O_WRONLY | O_CREAT | O_EXCL | O_APPEND)) {
    try {
        ByteWriter h;
        h.raw(kMagic);
        h.fixed(gen);
        write_all(fd_.get(), h.data());
        size_ = kHeaderSize;
        sync_dir(path.parent_path());
    } catch (...) {
        ::unlink(path.c_str());  // so that a later attempt with the same number can succeed
        throw;
    }
}

std::uint64_t WalWriter::append(std::string_view record) {
    if (broken_) throw std::runtime_error("WAL is unusable after an earlier I/O error");
    const std::uint64_t before = size_;
    try {
        write_all(fd_.get(), record);
    } catch (...) {
        // Without the cut, records appended later would sit behind garbage and be lost.
        if (::ftruncate(fd_.get(), static_cast<off_t>(before)) != 0) broken_ = true;
        throw;
    }
    size_ = before + record.size();
    return size_;
}

void WalWriter::sync_to(std::uint64_t offset) {
    std::lock_guard lock(sync_mu_);
    if (synced_ >= offset) return;
    if (broken_) throw std::runtime_error("WAL is unusable after an earlier I/O error");
    const std::uint64_t end = size_;  // also covers everything appended while we waited
    try {
        sync_fd(fd_.get());
    } catch (...) {
        // After a failed fsync the kernel may have dropped the dirty pages; retrying could
        // report success for data that is gone.
        broken_ = true;
        throw;
    }
    synced_ = end;
    ++syncs_;
}

void WalWriter::sync_all() { sync_to(size_); }

std::uint64_t WalWriter::syncs() const {
    std::lock_guard lock(sync_mu_);
    return syncs_;
}

WalReplay replay_wal(std::string_view file) {
    WalReplay out;
    if (file.size() < kHeaderSize || file.substr(0, kMagic.size()) != kMagic) {
        out.dropped_bytes = file.size();
        return out;
    }
    ByteReader r(file.substr(kMagic.size()));
    out.gen = r.fixed<std::uint64_t>();
    while (!r.empty()) {
        const std::size_t left = r.remaining();
        try {
            const auto len = r.fixed<std::uint32_t>();
            const auto crc = r.fixed<std::uint32_t>();
            const auto payload = r.bytes(len);
#ifndef FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION
            if (crc32c(payload) != crc) throw CorruptData("WAL record checksum mismatch");
#else
            (void)crc;
#endif
            ByteReader p(payload);
            const std::size_t n = p.count(kMinEventSize);
            std::vector<Event> batch;
            batch.reserve(n);
            EventView v;
            for (std::size_t i = 0; i < n; ++i) {
                decode_event(p, v);
                batch.push_back(v.to_event());
            }
            if (!p.empty()) throw CorruptData("trailing bytes in WAL record");
            out.batches.push_back(std::move(batch));
        } catch (const CorruptData&) {
            out.dropped_bytes = left;
            break;
        }
    }
    return out;
}

}  // namespace mobs
