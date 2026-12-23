#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "util/bytes.hpp"

namespace mobs {

struct Event {
    std::int64_t time_ms = 0;  // Unix epoch
    std::string host, source, sourcetype;
    std::string raw;  // event text; JSON events are stored minified
    std::vector<std::pair<std::string, std::string>> fields;  // explicit HEC "fields"

    // Approximate heap footprint, used for buffer limits.
    std::size_t memory() const noexcept;
    bool operator==(const Event&) const = default;
};

// The same event without ownership; points into an Event or a decoded block.
struct EventView {
    std::int64_t time_ms = 0;
    std::string_view host, source, sourcetype, raw;
    std::vector<std::pair<std::string_view, std::string_view>> fields;

    void assign(const Event& e);
    Event to_event() const;
};

void encode_event(ByteWriter& w, const Event& e);
// Reuses the capacity of `out.fields`.
void decode_event(ByteReader& r, EventView& out);

}  // namespace mobs
