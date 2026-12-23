// Write-ahead log: one file per in-memory buffer, one record per ingest request.
#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "util/event.hpp"
#include "util/file.hpp"

namespace mobs {

std::string encode_wal_record(const std::vector<Event>& events);

class WalWriter {
public:
    // Creates the file (it must not exist) and makes its directory entry durable.
    WalWriter(const std::filesystem::path& path, std::uint64_t gen);

    // Appends an encoded record. On failure the file is cut back to its previous length;
    // if even that fails the writer refuses further appends. Callers serialize append().
    // Returns the file length after the record, to be passed to sync_to().
    std::uint64_t append(std::string_view record);

    // Returns once the first `offset` bytes are on the device. Thread-safe. Callers that
    // arrive while a sync is running are covered together by the next one (group commit).
    void sync_to(std::uint64_t offset);
    void sync_all();

    std::uint64_t syncs() const;

private:
    UniqueFd fd_;
    std::atomic<std::uint64_t> size_{0};
    std::atomic<bool> broken_{false};
    mutable std::mutex sync_mu_;
    std::uint64_t synced_ = 0;  // guarded by sync_mu_
    std::uint64_t syncs_ = 0;   // guarded by sync_mu_
};

struct WalReplay {
    std::uint64_t gen = 0;
    std::vector<std::vector<Event>> batches;
    std::uint64_t dropped_bytes = 0;  // tail after the last valid record
};

// Decodes every valid record up to the first damaged one. Never throws for bad content:
// an unreadable header means that everything is dropped.
WalReplay replay_wal(std::string_view file);

}  // namespace mobs
