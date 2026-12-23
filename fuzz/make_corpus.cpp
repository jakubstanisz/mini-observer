// Writes valid WAL and segment files as starting points: make_corpus <corpus dir>
#include <filesystem>
#include <fstream>

#include "storage/segment.hpp"
#include "storage/wal.hpp"

int main(int argc, char** argv) {
    if (argc != 2) return 2;
    const std::filesystem::path dir = argv[1];
    std::vector<mobs::Event> events;
    for (int i = 0; i < 12; ++i) {
        events.push_back({i * 10, "h" + std::to_string(i % 2), "s", "t", "error n=" + std::to_string(i), {{"k", "v"}}});
    }
    std::string wal("MOBSWAL1\1\0\0\0\0\0\0\0", 16);
    wal += mobs::encode_wal_record({events[0]}) + mobs::encode_wal_record({events[1], events[2]});
    std::ofstream(dir / "wal" / "two_records", std::ios::binary) << wal;
    std::vector<const mobs::Event*> p;
    for (const auto& e : events) p.push_back(&e);
    std::ofstream(dir / "segment" / "small", std::ios::binary) << mobs::build_segment(p, 1, {.block_bytes = 100, .term_block_bytes = 100});
}
