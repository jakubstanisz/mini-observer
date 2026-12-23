#include "query/executor.hpp"

#include <algorithm>
#include <cmath>
#include <tuple>

#include "query/filter.hpp"
#include "util/text.hpp"

namespace mobs {
namespace {

using Clock = std::chrono::steady_clock;

// Strict order "a is shown before b": newest first, then latest arrival.
bool newer(const Hit& a, const Hit& b) {
    return std::tie(a.event.time_ms, a.node, a.gen, a.ordinal) > std::tie(b.event.time_ms, b.node, b.gen, b.ordinal);
}

}  // namespace

void ScanStats::merge(const ScanStats& o) {
    segments += o.segments;
    segments_skipped_by_time += o.segments_skipped_by_time;
    segments_skipped_by_index += o.segments_skipped_by_index;
    blocks += o.blocks;
    blocks_read += o.blocks_read;
    events_scanned += o.events_scanned;
    events_matched += o.events_matched;
}

Plan::Plan(const SearchRequest& r) : query_(parse_query(r.query)), earliest_(r.earliest_ms), latest_(r.latest_ms) {
    predicate_ = std::move(query_.filter);
    auto& commands = query_.commands;
    while (next_command_ < commands.size()) {
        auto* where = std::get_if<WhereCommand>(&commands[next_command_]);
        if (!where) break;
        auto both = std::make_unique<Expr>();
        both->kind = Expr::Kind::And;
        both->children.push_back(std::move(predicate_));
        both->children.push_back(std::move(where->expr));
        predicate_ = std::move(both);
        ++next_command_;
    }
    if (next_command_ == commands.size()) {
        top_n_ = std::max<std::size_t>(r.limit, 1);
        implicit_limit_ = true;
    } else if (const auto* stats = std::get_if<StatsCommand>(&commands[next_command_])) {
        stats_ = stats;
        ++next_command_;
    } else if (const auto* head = std::get_if<HeadCommand>(&commands[next_command_])) {
        top_n_ = head->n;
        ++next_command_;
    }
}

namespace {
const StatsCommand kNoStats{};
}

PartialResult::PartialResult(const Plan& plan, const SearchLimits& limits)
    : plan_(&plan), memory_limit_(limits.memory_bytes),
      aggregator_(plan.stats_ ? *plan.stats_ : kNoStats, limits.memory_bytes) {}

bool PartialResult::wants(std::int64_t max_time) const {
    return plan_->top_n_ == 0 || hits_.size() < plan_->top_n_ || max_time >= hits_.front().event.time_ms;
}

void PartialResult::add_hit(Hit h) {
    const std::size_t n = plan_->top_n_;
    if (n > 0 && hits_.size() == n) {
        if (!newer(h, hits_.front())) return;
        std::pop_heap(hits_.begin(), hits_.end(), newer);
        hit_bytes_ -= hits_.back().event.memory();
        hits_.pop_back();
    }
    hit_bytes_ += h.event.memory();
    if (hit_bytes_ > memory_limit_) throw MemoryLimitExceeded();
    hits_.push_back(std::move(h));
    if (n > 0) std::push_heap(hits_.begin(), hits_.end(), newer);
}

void PartialResult::merge(PartialResult&& o) {
    stats.merge(o.stats);
    warnings.insert(warnings.end(), o.warnings.begin(), o.warnings.end());
    aggregator_.merge(o.aggregator_);
    for (Hit& h : o.hits_) add_hit(std::move(h));
}

std::string PartialResult::encode() const {
    ByteWriter w;
    for (const auto v : {stats.segments, stats.segments_skipped_by_time, stats.segments_skipped_by_index, stats.blocks,
                         stats.blocks_read, stats.events_scanned, stats.events_matched}) {
        w.varint(v);
    }
    w.varint(warnings.size());
    for (const auto& s : warnings) w.str(s);
    aggregator_.encode(w);
    w.varint(hits_.size());
    for (const Hit& h : hits_) {
        w.varint(h.gen);
        w.varint(h.ordinal);
        encode_event(w, h.event);
    }
    return w.take();
}

void PartialResult::merge_encoded(std::string_view data, std::uint64_t node) {
    ByteReader r(data);
    ScanStats s;
    for (auto* v : {&s.segments, &s.segments_skipped_by_time, &s.segments_skipped_by_index, &s.blocks, &s.blocks_read,
                    &s.events_scanned, &s.events_matched}) {
        *v = r.varint();
    }
    stats.merge(s);
    const std::size_t n_warnings = r.count(1);
    for (std::size_t i = 0; i < n_warnings; ++i) warnings.emplace_back(r.str());
    aggregator_.merge_encoded(r);
    const std::size_t n_hits = r.count(15);
    EventView v;
    for (std::size_t i = 0; i < n_hits; ++i) {
        Hit h;
        h.node = node;
        h.gen = r.varint();
        h.ordinal = r.varint();
        decode_event(r, v);
        h.event = v.to_event();
        add_hit(std::move(h));
    }
    if (!r.empty()) throw CorruptData("trailing bytes in partial result");
}

class MapRun {
public:
    MapRun(const Plan& p, const SearchLimits& l, const SearchOptions& o)
        : plan_(p), options_(o), deadline_(Clock::now() + l.timeout), out_(p, l) {}

    PartialResult run(const Snapshot& snapshot) {
        for (const auto& b : snapshot.buffers) scan_buffer(b);

        // Newest first, so that a "newest N" query can stop early.
        auto segments = snapshot.segments;
        std::sort(segments.begin(), segments.end(),
                  [](const auto& a, const auto& b) { return a->max_time() > b->max_time(); });
        for (const auto& s : segments) {
            try {
                scan_segment(*s);
            } catch (const CorruptData& e) {
                unreadable(*s, e.what());
            } catch (const std::system_error& e) {
                unreadable(*s, e.what());
            }
        }
        return std::move(out_);
    }

private:
    void unreadable(const Segment& s, const std::string& why) {
        out_.warnings.push_back("segment " + std::to_string(s.gen()) + " could not be read: " + why);
    }
    void check_deadline() const {
        if (Clock::now() > deadline_) throw QueryTimeout();
    }
    bool overlaps(std::int64_t lo, std::int64_t hi) const { return hi >= plan_.earliest_ && lo < plan_.latest_; }

    void scan_buffer(const BufferSnapshot& b) {
        std::uint64_t ordinal = 0;
        for (const auto& batch : b.batches) {
            check_deadline();
            for (const Event& e : *batch) {
                view_.assign(e);
                consider(b.gen, ordinal++);
            }
        }
    }

    void scan_segment(const Segment& s) {
        ++out_.stats.segments;
        out_.stats.blocks += s.blocks().size();
        if (!overlaps(s.min_time(), s.max_time()) || !out_.wants(s.max_time())) {
            ++out_.stats.segments_skipped_by_time;
            return;
        }
        check_deadline();
        std::optional<std::vector<std::uint32_t>> wanted;
        if (options_.use_index) wanted = candidates(*plan_.predicate_, s);
        if (wanted && wanted->empty()) {
            ++out_.stats.segments_skipped_by_index;
            return;
        }
        for (std::size_t i = s.blocks().size(); i-- > 0;) {
            const auto& b = s.blocks()[i];
            if (!overlaps(b.min_time, b.max_time)) continue;
            if (!out_.wants(b.max_time)) break;  // earlier blocks are older still
            std::vector<std::uint32_t>::const_iterator next, end;
            if (wanted) {
                next = std::lower_bound(wanted->begin(), wanted->end(), b.first);
                end = std::lower_bound(next, wanted->cend(), b.first + b.count);
                if (next == end) continue;
            }
            check_deadline();
            const auto block = s.read_block(i);
            ++out_.stats.blocks_read;
            for (std::uint32_t ordinal = b.first; block->next(view_); ++ordinal) {
                if (wanted) {
                    if (next == end) break;
                    if (*next != ordinal) continue;
                    ++next;
                }
                consider(s.gen(), ordinal);
            }
        }
    }

    // Evaluates view_ and keeps or aggregates it if it matches.
    void consider(std::uint64_t gen, std::uint64_t ordinal) {
        if (view_.time_ms < plan_.earliest_ || view_.time_ms >= plan_.latest_) return;
        ++out_.stats.events_scanned;
        EventFields fields(view_);
        const auto get = [&](std::string_view name) { return fields.get(name); };
        if (!matches(*plan_.predicate_, view_.raw, get)) return;
        ++out_.stats.events_matched;
        if (plan_.stats_) out_.aggregator_.add(view_.time_ms, get);
        else if (out_.wants(view_.time_ms)) out_.add_hit({view_.to_event(), 0, gen, ordinal});
    }

    const Plan& plan_;
    const SearchOptions options_;
    const Clock::time_point deadline_;
    PartialResult out_;
    EventView view_;
};

PartialResult run_map(const Plan& plan, const Snapshot& s, const SearchLimits& l, const SearchOptions& o) {
    return MapRun(plan, l, o).run(s);
}

// Runs the remaining commands on either events or table rows.
struct Reducer {
    const Plan& plan;
    const SearchLimits& limits;
    bool is_events;
    std::vector<Hit> hits;
    Table table;

    std::size_t size() const { return is_events ? hits.size() : table.rows.size(); }

    // Calls fn(raw text, field getter) for row i.
    template <class Fn>
    auto with_row(std::size_t i, Fn fn) const {
        if (is_events) {
            EventView v;
            v.assign(hits[i].event);
            EventFields f(v);
            const auto get = [&](std::string_view name) { return f.get(name); };
            return fn(std::string_view(v.raw), get);
        }
        std::string text;
        const auto get = [&](std::string_view name) -> std::optional<std::string_view> {
            const auto c = std::find(table.columns.begin(), table.columns.end(), name);
            if (c == table.columns.end()) return std::nullopt;
            const Value& v = table.rows[i][static_cast<std::size_t>(c - table.columns.begin())];
            if (std::holds_alternative<std::monostate>(v)) return std::nullopt;
            text = as_text(v);
            return text;
        };
        return fn(std::string_view{}, get);
    }

    // Keeps the rows listed in `order`, in that order.
    void select(const std::vector<std::size_t>& order) {
        const auto pick = [&](auto& rows) {
            std::remove_reference_t<decltype(rows)> out;
            out.reserve(order.size());
            for (const std::size_t i : order) out.push_back(std::move(rows[i]));
            rows = std::move(out);
        };
        if (is_events) pick(hits);
        else pick(table.rows);
    }

    void operator()(const WhereCommand& c) {
        std::vector<std::size_t> keep;
        for (std::size_t i = 0; i < size(); ++i) {
            if (with_row(i, [&](std::string_view raw, auto& get) { return matches(*c.expr, raw, get); })) keep.push_back(i);
        }
        select(keep);
    }

    void operator()(const HeadCommand& c) {
        if (is_events) hits.resize(std::min(hits.size(), c.n));
        else table.rows.resize(std::min(table.rows.size(), c.n));
    }

    void operator()(const SortCommand& c) {
        std::vector<std::vector<Value>> keys(size());
        std::vector<std::size_t> order(size());
        for (std::size_t i = 0; i < size(); ++i) {
            order[i] = i;
            with_row(i, [&](std::string_view, auto& get) {
                for (const auto& k : c.keys) {
                    const auto v = get(k.field);
                    if (!v) keys[i].emplace_back();
                    else if (const auto n = parse_number(*v)) keys[i].emplace_back(*n);
                    else keys[i].emplace_back(std::string(*v));
                }
            });
        }
        std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
            for (std::size_t k = 0; k < c.keys.size(); ++k) {
                const Value &x = keys[a][k], &y = keys[b][k];
                const int r = compare_values(x, y);
                if (r == 0) continue;
                // Missing values stay last in both directions.
                if (std::holds_alternative<std::monostate>(x) || std::holds_alternative<std::monostate>(y)) return r < 0;
                return c.keys[k].descending ? r > 0 : r < 0;
            }
            return false;
        });
        select(order);
    }

    void operator()(const StatsCommand& c) {
        Aggregator agg(c, limits.memory_bytes);
        for (std::size_t i = 0; i < size(); ++i) {
            with_row(i, [&](std::string_view, auto& get) {
                std::int64_t time = 0;
                if (c.span_ms > 0) {
                    const auto text = get("_time");
                    const auto t = text ? parse_number(*text) : std::nullopt;
                    if (!t) return;
                    time = std::llround(*t * 1000);
                }
                agg.add(time, get);
            });
        }
        table = agg.finish(limits.max_rows);
        is_events = false;
        hits.clear();
    }

    SearchResult run(PartialResult&& p) {
        SearchResult out;
        const bool more = plan.implicit_limit_ && p.stats.events_matched > hits.size();
        for (std::size_t i = plan.next_command_; i < plan.query_.commands.size(); ++i) {
            std::visit(*this, plan.query_.commands[i]);
        }
        out.events = is_events;
        out.truncated = more || size() > limits.max_rows;
        (*this)(HeadCommand{limits.max_rows});
        if (is_events) {
            table.columns = {"_time", "host", "source", "sourcetype", "_raw"};
            table.rows.clear();
            for (Hit& h : hits) {
                Event& e = h.event;
                table.rows.push_back({static_cast<double>(e.time_ms) / 1000, std::move(e.host), std::move(e.source),
                                      std::move(e.sourcetype), std::move(e.raw)});
            }
        }
        out.table = std::move(table);
        out.stats = p.stats;
        out.warnings = std::move(p.warnings);
        return out;
    }

    static SearchResult reduce(const Plan& plan, PartialResult&& p, const SearchLimits& limits) {
        Reducer r{plan, limits, plan.stats_ == nullptr, {}, {}};
        if (plan.stats_) {
            r.table = p.aggregator_.finish(limits.max_rows);
        } else {
            r.hits = std::move(p.hits_);
            std::sort(r.hits.begin(), r.hits.end(), newer);
        }
        return r.run(std::move(p));
    }
};

SearchResult run_reduce(const Plan& plan, PartialResult&& partial, const SearchLimits& limits) {
    return Reducer::reduce(plan, std::move(partial), limits);
}

SearchResult search(const SearchRequest& r, const Snapshot& s, const SearchLimits& l, const SearchOptions& o) {
    const Plan plan(r);
    return run_reduce(plan, run_map(plan, s, l, o), l);
}

}  // namespace mobs
