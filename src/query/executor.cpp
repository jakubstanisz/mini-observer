#include "query/executor.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <exception>
#include <iterator>
#include <map>
#include <system_error>
#include <thread>
#include <tuple>

#include "query/anomaly.hpp"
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

Plan::Plan(const SearchRequest& r) : query_(parse_query(r.query)), earliest_(r.earliest_ms), latest_(r.latest_ms), use_index_(r.use_index), trace_(r.trace) {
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

PartialResult::PartialResult(const Plan& plan, std::shared_ptr<MemoryBudget> budget)
    : plan_(&plan), budget_(budget), aggregator_(plan.stats_ ? *plan.stats_ : kNoStats, std::move(budget)) {}

bool PartialResult::wants(std::int64_t max_time) const {
    return plan_->top_n_ == 0 || hits_.size() < plan_->top_n_ || max_time >= hits_.front().event.time_ms;
}

void PartialResult::add_hit(Hit h) {
    const std::size_t n = plan_->top_n_;
    if (n > 0 && hits_.size() == n) {
        if (!newer(h, hits_.front())) return;
        std::pop_heap(hits_.begin(), hits_.end(), newer);
        budget_->release(hits_.back().event.memory());
        hits_.pop_back();
    }
    budget_->charge(h.event.memory());
    hits_.push_back(std::move(h));
    if (n > 0) std::push_heap(hits_.begin(), hits_.end(), newer);
}

void PartialResult::merge(PartialResult&& o) {
    stats.merge(o.stats);
    warnings.insert(warnings.end(), o.warnings.begin(), o.warnings.end());
    std::move(o.trace.begin(), o.trace.end(), std::back_inserter(trace));
    aggregator_.merge(o.aggregator_);
    for (Hit& h : o.hits_) {
        o.budget_->release(h.event.memory());  // moved, not copied
        add_hit(std::move(h));
    }
}

std::string PartialResult::encode() const {
    ByteWriter w;
    for (const auto v : {stats.segments, stats.segments_skipped_by_time, stats.segments_skipped_by_index, stats.blocks,
                         stats.blocks_read, stats.events_scanned, stats.events_matched}) {
        w.varint(v);
    }
    w.varint(warnings.size());
    for (const auto& s : warnings) w.str(s);
    w.varint(trace.size());
    for (const auto& t : trace) {
        for (const auto v : {t.gen, std::uint64_t{t.buffer}, t.events, t.thread}) w.varint(v);
        w.fixed(t.min_time);
        w.fixed(t.max_time);
        w.fixed(t.start_ms);
        w.fixed(t.end_ms);
        w.str(t.blocks);
    }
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
    const std::size_t n_traces = r.count(37);
    for (std::size_t i = 0; i < n_traces; ++i) {
        ScanTrace t;
        t.node = node;
        t.gen = r.varint();
        t.buffer = r.varint() != 0;
        t.events = r.varint();
        t.thread = r.varint();
        t.min_time = r.fixed<std::int64_t>();
        t.max_time = r.fixed<std::int64_t>();
        t.start_ms = r.fixed<double>();
        t.end_ms = r.fixed<double>();
        t.blocks = r.str();
        trace.push_back(std::move(t));
    }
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

// Work of one thread of the map half.
class MapRun {
public:
    MapRun(const Plan& p, Clock::time_point start, Clock::time_point deadline, std::size_t thread,
           std::shared_ptr<MemoryBudget> budget)
        : plan_(p), start_(start), deadline_(deadline), thread_(thread), out_(p, std::move(budget)) {}

    void scan(const Segment& s) {
        ScanTrace t{.gen = s.gen(), .events = s.event_count(), .min_time = s.min_time(), .max_time = s.max_time()};
        t.blocks.assign(s.blocks().size(), ScanTrace::kNotReached);
        blocks_ = t.blocks.data();
        t.start_ms = elapsed_ms();
        try {
            scan_segment(s);
        } catch (const CorruptData& e) {
            unreadable(s, e.what());
        } catch (const std::system_error& e) {
            unreadable(s, e.what());
        }
        record(std::move(t));
    }

    void scan(const BufferSnapshot& b) {
        ScanTrace t{.gen = b.gen, .buffer = true};
        t.start_ms = elapsed_ms();
        std::uint64_t ordinal = 0;
        for (const auto& batch : b.batches) {
            check_deadline();
            for (const Event& e : *batch) {
                view_.assign(e);
                consider(b.gen, ordinal++);
            }
        }
        t.events = ordinal;
        record(std::move(t));
    }

    PartialResult take() { return std::move(out_); }

private:
    double elapsed_ms() const { return std::chrono::duration<double, std::milli>(Clock::now() - start_).count(); }
    void record(ScanTrace t) {
        if (!plan_.trace_) return;
        t.thread = thread_;
        t.end_ms = elapsed_ms();
        out_.trace.push_back(std::move(t));
    }
    void unreadable(const Segment& s, const std::string& why) {
        out_.warnings.push_back("segment " + std::to_string(s.gen()) + " could not be read: " + why);
    }
    void check_deadline() const {
        if (Clock::now() > deadline_) throw QueryTimeout();
    }
    bool overlaps(std::int64_t lo, std::int64_t hi) const { return hi >= plan_.earliest_ && lo < plan_.latest_; }

    void scan_segment(const Segment& s) {
        ++out_.stats.segments;
        out_.stats.blocks += s.blocks().size();
        const bool in_range = overlaps(s.min_time(), s.max_time());
        if (!in_range || !out_.wants(s.max_time())) {
            ++out_.stats.segments_skipped_by_time;
            std::fill_n(blocks_, s.blocks().size(), in_range ? ScanTrace::kNotNeeded : ScanTrace::kTime);
            return;
        }
        check_deadline();
        std::optional<std::vector<std::uint32_t>> wanted;
        if (plan_.use_index_) wanted = candidates(*plan_.predicate_, s);
        std::fill_n(blocks_, s.blocks().size(), ScanTrace::kIndex);
        if (wanted && wanted->empty()) {
            ++out_.stats.segments_skipped_by_index;
            return;
        }
        for (std::size_t i = s.blocks().size(); i-- > 0;) {
            const auto& b = s.blocks()[i];
            if (!overlaps(b.min_time, b.max_time)) {
                blocks_[i] = ScanTrace::kTime;
                continue;
            }
            if (!out_.wants(b.max_time)) {  // earlier blocks are older still
                std::fill_n(blocks_, i + 1, ScanTrace::kNotNeeded);
                break;
            }
            std::vector<std::uint32_t>::const_iterator next, end;
            if (wanted) {
                next = std::lower_bound(wanted->begin(), wanted->end(), b.first);
                end = std::lower_bound(next, wanted->cend(), b.first + b.count);
                if (next == end) continue;
            }
            check_deadline();
            const auto block = s.read_block(i);
            ++out_.stats.blocks_read;
            const auto matched_before = out_.stats.events_matched;
            for (std::uint32_t ordinal = b.first; block->next(view_); ++ordinal) {
                if (wanted) {
                    if (next == end) break;
                    if (*next != ordinal) continue;
                    ++next;
                }
                consider(s.gen(), ordinal);
            }
            blocks_[i] = out_.stats.events_matched > matched_before ? ScanTrace::kMatched : ScanTrace::kNoMatch;
        }
    }

    // Evaluates view_ and keeps or aggregates it if it matches.
    void consider(std::uint64_t gen, std::uint64_t ordinal) {
        if (view_.time_ms < plan_.earliest_ || view_.time_ms >= plan_.latest_) return;
        ++out_.stats.events_scanned;
        fields_.reset(view_);
        const auto get = [&](std::string_view name) { return fields_.get(name); };
        if (!matches(*plan_.predicate_, view_.raw, get)) return;
        ++out_.stats.events_matched;
        if (plan_.stats_) out_.aggregator_.add(view_.time_ms, get);
        else if (out_.wants(view_.time_ms)) out_.add_hit({view_.to_event(), 0, gen, ordinal});
    }

    const Plan& plan_;
    const Clock::time_point start_, deadline_;
    const std::size_t thread_;
    char* blocks_ = nullptr;  // states of the current segment's blocks
    PartialResult out_;
    EventView view_;
    EventFields fields_;
};

PartialResult run_map(const Plan& plan, const Snapshot& snapshot, const SearchLimits& limits) {
    const auto start = Clock::now();
    const auto deadline = start + limits.timeout;
    const auto budget = std::make_shared<MemoryBudget>(limits.memory_bytes);

    // Newest first, so that a "newest N" query can stop early.
    auto segments = snapshot.segments;
    std::sort(segments.begin(), segments.end(),
              [](const auto& a, const auto& b) { return a->max_time() > b->max_time(); });
    const std::size_t tasks = snapshot.buffers.size() + segments.size();

    // Threads take buffers and segments from a common list.
    std::atomic<std::size_t> next{0};
    const auto work = [&](MapRun& run) {
        for (std::size_t i; (i = next.fetch_add(1)) < tasks;) {
            if (i < snapshot.buffers.size()) run.scan(snapshot.buffers[i]);
            else run.scan(*segments[i - snapshot.buffers.size()]);
        }
    };

    // "Newest N" stays on one thread: it usually ends after a few blocks, while parallel
    // threads would read segments that the first one makes unnecessary.
    const std::size_t threads = plan.top_n_ > 0 ? 1 : std::clamp<std::size_t>(tasks, 1, std::max<std::size_t>(limits.threads, 1));
    std::vector<std::unique_ptr<MapRun>> runs;
    for (std::size_t t = 0; t < threads; ++t) runs.push_back(std::make_unique<MapRun>(plan, start, deadline, t, budget));
    std::vector<std::exception_ptr> errors(threads);
    {
        std::vector<std::jthread> helpers;
        const auto guarded = [&](std::size_t t) {
            try {
                work(*runs[t]);
            } catch (...) {
                errors[t] = std::current_exception();
                next = tasks;  // the others finish their current segment and stop
            }
        };
        for (std::size_t t = 1; t < threads; ++t) helpers.emplace_back(guarded, t);
        guarded(0);
    }
    for (const auto& e : errors) {
        if (e) std::rethrow_exception(e);
    }
    PartialResult out = runs[0]->take();
    for (std::size_t t = 1; t < threads; ++t) out.merge(runs[t]->take());
    return out;
}

// Runs the remaining commands on either events or table rows.
struct Reducer {
    const Plan& plan;
    const SearchLimits& limits;
    bool is_events;
    std::vector<Hit> hits;
    Table table;
    mutable EventFields fields{};

    std::size_t size() const { return is_events ? hits.size() : table.rows.size(); }

    // Calls fn(raw text, field getter) for row i.
    template <class Fn>
    auto with_row(std::size_t i, Fn fn) const {
        if (is_events) {
            EventView v;
            v.assign(hits[i].event);
            fields.reset(v);
            const auto get = [&](std::string_view name) { return fields.get(name); };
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

    // Rows are taken in their current order. Text columns name the series, so that
    // "timechart count by host | anomalies" judges every host by its own history.
    void operator()(const AnomaliesCommand& c) {
        if (is_events) throw BadPipeline("anomalies needs a table, for example from timechart");
        const auto column = c.field.empty() ? std::prev(table.columns.end())
                                            : std::find(table.columns.begin(), table.columns.end(), c.field);
        if (column == table.columns.end()) throw BadPipeline("anomalies: there is no column '" + c.field + "'");
        const auto index = static_cast<std::size_t>(column - table.columns.begin());
        std::map<std::string, RollingMad> detectors;
        for (auto& row : table.rows) {
            ByteWriter series;
            for (std::size_t i = 0; i < row.size(); ++i) {
                if (const auto* s = std::get_if<std::string>(&row[i]); s && i != index) series.str(*s);
            }
            const auto value = as_number(row[index]);
            RollingMad::Score s;
            if (value) s = detectors.try_emplace(series.take(), c.window).first->second.next(*value);
            row.push_back(s.valid ? Value(s.expected) : Value());
            row.push_back(s.valid ? Value(std::round(s.score * 100) / 100) : Value());
            row.push_back(s.valid && std::fabs(s.score) > c.threshold ? 1.0 : 0.0);
        }
        for (const char* name : {"expected", "score", "anomaly"}) table.columns.emplace_back(name);
    }

    void operator()(const StatsCommand& c) {
        Aggregator agg(c, std::make_shared<MemoryBudget>(limits.memory_bytes));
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
            std::visit([this](const auto& c) { (*this)(c); }, plan.query_.commands[i]);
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
        out.trace = std::move(p.trace);
        std::sort(out.trace.begin(), out.trace.end(), [](const ScanTrace& a, const ScanTrace& b) {
            return std::tie(a.node, b.gen) < std::tie(b.node, a.gen);  // newest segment first
        });
        return out;
    }

    static SearchResult reduce(const Plan& plan, PartialResult&& p, const SearchLimits& limits) {
        Reducer r{plan, limits, plan.stats_ == nullptr, {}, {}, {}};
        if (plan.stats_) {
            r.table = p.aggregator_.finish(limits.max_rows);
        } else {
            r.hits = std::move(p.hits_);
            std::sort(r.hits.begin(), r.hits.end(), newer);
        }
        return r.run(std::move(p));
    }
};

SearchResult run_reduce(const Plan& plan, PartialResult&& partial, const SearchLimits& limits, Clock::time_point start) {
    using Ms = std::chrono::duration<double, std::milli>;
    const auto mapped = Clock::now();
    SearchResult r = Reducer::reduce(plan, std::move(partial), limits);
    r.map_ms = Ms(mapped - start).count();
    r.reduce_ms = Ms(Clock::now() - mapped).count();
    return r;
}

SearchResult search(const SearchRequest& r, const Snapshot& s, const SearchLimits& l) {
    const Plan plan(r);
    const auto start = Clock::now();
    return run_reduce(plan, run_map(plan, s, l), l, start);
}

}  // namespace mobs
