// A damaged segment may only raise CorruptData.
#include "storage/segment.hpp"

extern "C" int LLVMFuzzerTestOneInput(const unsigned char* data, std::size_t size) {
    try {
        const mobs::Segment s(mobs::memory_source({reinterpret_cast<const char*>(data), size}));
        s.lookup("werror");
        s.lookup_prefix("f", 1000);
        for (std::size_t i = 0; i < s.blocks().size() && i < 8; ++i) {
            const auto b = s.read_block(i);
            mobs::EventView v;
            while (b->next(v)) {}
        }
    } catch (const mobs::CorruptData&) {
    }
    return 0;
}
