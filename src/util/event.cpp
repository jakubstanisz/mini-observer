#include "util/event.hpp"

namespace mobs {

std::size_t Event::memory() const noexcept {
    std::size_t n = sizeof(Event) + host.size() + source.size() + sourcetype.size() + raw.size();
    for (const auto& [k, v] : fields) n += sizeof(fields[0]) + k.size() + v.size();
    return n;
}

void EventView::assign(const Event& e) {
    time_ms = e.time_ms;
    host = e.host;
    source = e.source;
    sourcetype = e.sourcetype;
    raw = e.raw;
    fields.assign(e.fields.begin(), e.fields.end());
}

Event EventView::to_event() const {
    Event e{time_ms, std::string(host), std::string(source), std::string(sourcetype), std::string(raw), {}};
    e.fields.assign(fields.begin(), fields.end());
    return e;
}

void encode_event(ByteWriter& w, const Event& e) {
    w.fixed(e.time_ms);
    w.str(e.host);
    w.str(e.source);
    w.str(e.sourcetype);
    w.str(e.raw);
    w.varint(e.fields.size());
    for (const auto& [k, v] : e.fields) {
        w.str(k);
        w.str(v);
    }
}

void decode_event(ByteReader& r, EventView& out) {
    out.time_ms = r.fixed<std::int64_t>();
    out.host = r.str();
    out.source = r.str();
    out.sourcetype = r.str();
    out.raw = r.str();
    out.fields.clear();
    const std::size_t n = r.count(2);
    for (std::size_t i = 0; i < n; ++i) {
        const auto k = r.str();
        out.fields.emplace_back(k, r.str());
    }
}

}  // namespace mobs
