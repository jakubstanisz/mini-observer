// Any query text must either parse or raise ParseError with a position inside the text;
// a parsed query must run on a small data set without anything but the documented errors.
#include <cstdlib>

#include "query/executor.hpp"

extern "C" int LLVMFuzzerTestOneInput(const unsigned char* data, std::size_t size) {
    static const mobs::Snapshot snapshot = [] {
        mobs::Batch b{{1000, "web-1", "s", "t", "level=ERROR status=500 msg=\"disk full\"", {{"env", "prod"}}},
                      {2000, "web-2", "s", "t", R"({"status":200,"ms":1.5,"a":{"b":"x"}})", {}},
                      {61000, "web-1", "s", "t", "plain error text", {}}};
        mobs::Snapshot s;
        std::vector<const mobs::Event*> p;
        for (const auto& e : b) p.push_back(&e);
        s.segments.push_back(std::make_shared<const mobs::Segment>(mobs::memory_source(mobs::build_segment(p, 1))));
        s.buffers.push_back({2, {std::make_shared<const mobs::Batch>(b)}});
        return s;
    }();
    const std::string text(reinterpret_cast<const char*>(data), size);
    mobs::SearchLimits limits;
    limits.threads = 1;
    try {
        mobs::SearchRequest r{text};
        const auto indexed = mobs::search(r, snapshot, limits);
        r.use_index = false;
        const auto scanned = mobs::search(r, snapshot, limits);
        if (indexed.table.rows != scanned.table.rows) std::abort();
    } catch (const mobs::ParseError& e) {
        if (e.position > size) std::abort();
    } catch (const mobs::MemoryLimitExceeded&) {
    } catch (const mobs::BadPipeline&) {
    } catch (const std::length_error&) {  // timechart with too many rows
    }
    return 0;
}
