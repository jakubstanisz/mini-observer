// Query execution in two halves. map: next to the data, filters and partially aggregates.
// reduce: merges partial results and runs the rest of the pipeline.
#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "query/aggregate.hpp"
#include "query/ast.hpp"
#include "storage/store.hpp"

namespace mobs {

struct SearchRequest {
    std::string query;
    std::int64_t earliest_ms = 0;         // inclusive
    std::int64_t latest_ms = INT64_MAX;   // exclusive
    std::size_t limit = 100;              // events returned when the query has no "head"
    bool use_index = true;                // off: scan everything (tests and benchmarks)
    bool trace = false;                   // report what happened to every block
};

struct SearchLimits {
    std::chrono::milliseconds timeout{30'000};
    std::size_t memory_bytes = 256u << 20;
    std::size_t max_rows = 10'000;
    std::size_t threads = 4;  // segments of one query scanned at the same time
};

struct QueryTimeout : std::runtime_error {
    QueryTimeout() : std::runtime_error("query exceeded its time limit") {}
};

// A command was applied to rows it cannot work on.
struct BadPipeline : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct ScanStats {
    std::uint64_t segments = 0, segments_skipped_by_time = 0, segments_skipped_by_index = 0;
    std::uint64_t blocks = 0, blocks_read = 0;
    std::uint64_t events_scanned = 0;  // evaluated by the predicate
    std::uint64_t events_matched = 0;
    void merge(const ScanStats& o);
};

// What a query did with one segment or in-memory buffer.
struct ScanTrace {
    // One character per block of a segment.
    enum Block : char {
        kMatched = 'm',      // read, contains matching events
        kNoMatch = 'r',      // read in vain
        kIndex = 'i',        // the index ruled it out
        kTime = 't',         // outside the time range
        kNotNeeded = 'n',    // enough newer events were already found
        kNotReached = 'x',   // the segment could not be read
    };
    std::uint64_t node = 0, gen = 0;
    bool buffer = false;  // in memory, has no blocks
    std::uint64_t events = 0;
    std::int64_t min_time = 0, max_time = 0;  // 0 for buffers
    std::uint64_t thread = 0;
    double start_ms = 0, end_ms = 0;  // since the map step began on this node
    std::string blocks;
};

// An event with its position, which makes the order of equal times deterministic.
struct Hit {
    Event event;
    std::uint64_t node = 0, gen = 0, ordinal = 0;
};

class PartialResult;

// Parsed query split into its map and reduce halves.
class Plan {
public:
    // Throws ParseError.
    explicit Plan(const SearchRequest& r);
    Plan(const Plan&) = delete;
    Plan& operator=(const Plan&) = delete;

private:
    friend class PartialResult;
    friend class MapRun;
    friend struct Reducer;
    friend PartialResult run_map(const Plan&, const Snapshot&, const SearchLimits&);
    Query query_;
    std::int64_t earliest_, latest_;
    bool use_index_, trace_;
    ExprPtr predicate_;                     // filter and leading "where" commands
    const StatsCommand* stats_ = nullptr;   // aggregated by map
    std::size_t top_n_ = 0;                 // newest events to keep, 0 = all
    bool implicit_limit_ = false;           // top_n_ comes from SearchRequest::limit
    std::size_t next_command_ = 0;          // first command left for reduce
};

class PartialResult {
public:
    PartialResult(const Plan& plan, std::shared_ptr<MemoryBudget> budget);

    ScanStats stats;
    std::vector<std::string> warnings;  // not empty: some data could not be read
    std::vector<ScanTrace> trace;       // only if requested

    void merge(PartialResult&& o);
    std::string encode() const;
    // Merges an encoded partial result; `node` keeps the order of events stable.
    // Throws CorruptData.
    void merge_encoded(std::string_view data, std::uint64_t node);

private:
    friend class MapRun;
    friend struct Reducer;
    void add_hit(Hit h);
    bool wants(std::int64_t max_time) const;  // could an event this new still be kept?

    const Plan* plan_;
    std::shared_ptr<MemoryBudget> budget_;
    Aggregator aggregator_;
    std::vector<Hit> hits_;  // a heap with the oldest hit on top while top_n_ > 0
};

PartialResult run_map(const Plan& plan, const Snapshot& snapshot, const SearchLimits& limits);

struct SearchResult {
    Table table;
    bool events = false;     // rows are events: _time, host, source, sourcetype, _raw
    bool truncated = false;  // more rows exist than were returned
    ScanStats stats;
    std::vector<std::string> warnings;
    std::vector<ScanTrace> trace;
    double map_ms = 0, reduce_ms = 0;
};
// Sets map_ms and reduce_ms; `start` is when the map half began.
SearchResult run_reduce(const Plan& plan, PartialResult&& partial, const SearchLimits& limits,
                        std::chrono::steady_clock::time_point start);

// Both halves on one node.
SearchResult search(const SearchRequest& r, const Snapshot& s, const SearchLimits& l);

}  // namespace mobs
