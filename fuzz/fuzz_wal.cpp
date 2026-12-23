// Replaying arbitrary bytes must not crash, and what it accepts must survive a round trip.
#include <cstdlib>

#include "storage/wal.hpp"

extern "C" int LLVMFuzzerTestOneInput(const unsigned char* data, std::size_t size) {
    const auto r = mobs::replay_wal({reinterpret_cast<const char*>(data), size});
    if (r.dropped_bytes > size) std::abort();
    std::string again("MOBSWAL1\0\0\0\0\0\0\0\0", 16);
    for (const auto& b : r.batches) again += mobs::encode_wal_record(b);
    if (mobs::replay_wal(again).batches != r.batches) std::abort();
    return 0;
}
