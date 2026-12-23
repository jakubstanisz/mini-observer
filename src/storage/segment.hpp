// Immutable, compressed and indexed segment files. Format: docs/DESIGN.md.
#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "util/event.hpp"
#include "util/file.hpp"

namespace mobs {

struct SegmentOptions {
    std::size_t block_bytes = 128 * 1024;      // events per block, before compression
    std::size_t term_block_bytes = 32 * 1024;  // dictionary and postings per block
    int zstd_level = 3;
};

// Builds a complete segment file. Events are stored in time order; equal times keep
// their order of arrival.
std::string build_segment(std::vector<const Event*> events, std::uint64_t gen, const SegmentOptions& opt = {});

// Where a segment is read from: a file, or memory in tests and fuzzing.
class ByteSource {
public:
    virtual ~ByteSource() = default;
    virtual std::uint64_t size() const = 0;
    // Exactly `n` bytes, or CorruptData.
    virtual std::string read(std::uint64_t offset, std::size_t n) const = 0;
};
std::unique_ptr<ByteSource> file_source(const std::filesystem::path& p);
std::unique_ptr<ByteSource> memory_source(std::string data);

// Decompressed events of one block. Views from next() point into this object.
class EventBlock {
public:
    EventBlock(std::string data, std::uint32_t count) : data_(std::move(data)), reader_(data_), left_(count) {}
    EventBlock(const EventBlock&) = delete;
    EventBlock& operator=(const EventBlock&) = delete;
    bool next(EventView& out) {
        if (left_ == 0) return false;
        --left_;
        decode_event(reader_, out);
        return true;
    }

private:
    std::string data_;
    ByteReader reader_;
    std::uint32_t left_;
};

class Segment {
public:
    struct Block {
        std::uint64_t offset;
        std::uint32_t size, raw_size, crc;
        std::uint32_t first, count;  // ordinals of its events
        std::int64_t min_time, max_time;
    };

    // Reads and checks the footer. Throws CorruptData or std::system_error.
    explicit Segment(std::unique_ptr<ByteSource> source);

    std::uint64_t gen() const noexcept { return gen_; }
    std::uint32_t event_count() const noexcept { return events_; }
    std::uint64_t file_size() const noexcept { return source_->size(); }
    std::uint64_t raw_bytes() const noexcept { return raw_bytes_; }
    std::int64_t min_time() const noexcept { return min_time_; }
    std::int64_t max_time() const noexcept { return max_time_; }
    const std::vector<Block>& blocks() const noexcept { return blocks_; }

    std::unique_ptr<EventBlock> read_block(std::size_t i) const;

    // Sorted ordinals of events having exactly this term.
    std::vector<std::uint32_t> lookup(std::string_view term) const;
    // The same for all terms with the prefix. nullopt if there are more than `max_postings`
    // entries, in which case the caller should scan.
    std::optional<std::vector<std::uint32_t>> lookup_prefix(std::string_view prefix, std::size_t max_postings) const;

private:
    struct TermBlock {
        std::uint64_t offset;
        std::uint32_t size, raw_size, crc;
        std::string first_term;
    };
    std::string load(std::uint64_t offset, std::uint32_t size, std::uint32_t raw_size, std::uint32_t crc) const;
    // Calls fn(term, count, postings) for terms >= `from` until it returns false.
    template <class Fn>
    void for_terms(std::string_view from, Fn fn) const;
    void decode_postings(std::string_view data, std::size_t count, std::vector<std::uint32_t>& out) const;

    std::unique_ptr<ByteSource> source_;
    std::uint64_t gen_ = 0, raw_bytes_ = 0;
    std::uint32_t events_ = 0;
    std::int64_t min_time_ = 0, max_time_ = 0;
    std::vector<Block> blocks_;
    std::vector<TermBlock> term_blocks_;
};

}  // namespace mobs
