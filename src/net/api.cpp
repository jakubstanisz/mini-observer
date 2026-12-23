#include "net/api.hpp"

#include <simdjson.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <iterator>

#include "alert/alerts.hpp"
#include "net/cluster.hpp"
#include "net/hec.hpp"
#include "net/web_assets.hpp"
#include "util/json.hpp"
#include "util/number.hpp"
#include "util/text.hpp"

namespace mobs {
namespace {

constexpr std::string_view kJson = "application/json";
constexpr std::string_view kAlertsPath = "/api/v1/alerts";

void reply(httpd::Response& r, int status, std::string body) {
    r.status = status;
    r.content_type = kJson;
    r.set_body(std::move(body));
}

void reply_hec(httpd::Response& r, const HecStatus& s, std::optional<std::size_t> event = std::nullopt) {
    reply(r, s.http, hec_json(s, event));
}

void reply_error(httpd::Response& r, int status, std::string_view code, std::string_view message,
                 std::optional<std::size_t> position = std::nullopt) {
    JsonWriter j;
    j.begin_object().key("error").begin_object();
    j.key("code").string(code).key("message").string(message);
    if (position) j.key("position").number(static_cast<double>(*position));
    j.end_object().end_object();
    reply(r, status, j.take());
}

void write_value(JsonWriter& j, const Value& v) {
    if (const auto* d = std::get_if<double>(&v)) j.number(*d);
    else if (const auto* s = std::get_if<std::string>(&v)) j.string(*s);
    else j.null();
}

double round3(double v) { return std::round(v * 1000) / 1000; }

void write_trace(JsonWriter& j, const SearchResult& r) {
    j.begin_object();
    j.key("map_ms").number(round3(r.map_ms)).key("reduce_ms").number(round3(r.reduce_ms));
    j.key("parts").begin_array();
    for (const ScanTrace& t : r.trace) {
        j.begin_object();
        j.key("kind").string(t.buffer ? "buffer" : "segment");
        const auto n = [&](std::string_view k, double v) { j.key(k).number(v); };
        n("node", static_cast<double>(t.node));
        n("number", static_cast<double>(t.gen));
        n("events", static_cast<double>(t.events));
        n("thread", static_cast<double>(t.thread));
        n("start_ms", round3(t.start_ms));
        n("end_ms", round3(t.end_ms));
        if (!t.buffer) {
            n("earliest", static_cast<double>(t.min_time) / 1000);
            n("latest", static_cast<double>(t.max_time) / 1000);
            j.key("blocks").string(t.blocks);
        }
        j.end_object();
    }
    j.end_array().end_object();
}

std::string to_json(const SearchResult& r, bool trace, double elapsed_ms) {
    JsonWriter j;
    j.begin_object();
    j.key("type").string(r.events ? "events" : "table");
    j.key("columns").begin_array();
    for (const auto& c : r.table.columns) j.string(c);
    j.end_array().key("rows").begin_array();
    for (const auto& row : r.table.rows) {
        j.begin_array();
        for (const Value& v : row) write_value(j, v);
        j.end_array();
    }
    j.end_array();
    j.key("truncated").boolean(r.truncated);
    j.key("partial").boolean(!r.warnings.empty());
    j.key("warnings").begin_array();
    for (const auto& w : r.warnings) j.string(w);
    j.end_array().key("stats").begin_object();
    const auto n = [&](std::string_view k, std::uint64_t v) { j.key(k).number(static_cast<double>(v)); };
    n("segments", r.stats.segments);
    n("segments_skipped_by_time", r.stats.segments_skipped_by_time);
    n("segments_skipped_by_index", r.stats.segments_skipped_by_index);
    n("blocks", r.stats.blocks);
    n("blocks_read", r.stats.blocks_read);
    n("events_scanned", r.stats.events_scanned);
    n("events_matched", r.stats.events_matched);
    j.key("elapsed_ms").number(round3(elapsed_ms));
    j.end_object();
    if (trace) {
        j.key("trace");
        write_trace(j, r);
    }
    j.end_object();
    return j.take();
}

struct BadRequest : std::runtime_error {
    using std::runtime_error::runtime_error;
};

SearchRequest parse_search_request(std::string_view body) {
    thread_local simdjson::dom::parser parser;
    simdjson::dom::object obj;
    if (parser.parse(body.data(), body.size()).get(obj)) throw BadRequest("the body must be a JSON object");
    SearchRequest r;
    const std::int64_t now = now_ms();
    bool has_query = false;
    for (const auto [key, v] : obj) {
        if (key == "query") {
            std::string_view s;
            if (v.get(s)) throw BadRequest("'query' must be a string");
            r.query = s;
            has_query = true;
        } else if (key == "earliest" || key == "latest") {
            std::string_view s;
            const std::string text = v.get(s) ? simdjson::minify(v) : std::string(s);
            const auto t = parse_time(text, now);
            if (!t) throw BadRequest("'" + std::string(key) + "' must be Unix seconds, \"now\" or a time such as \"-15m\"");
            (key == "earliest" ? r.earliest_ms : r.latest_ms) = *t;
        } else if (key == "use_index") {
            if (v.get(r.use_index)) throw BadRequest("'use_index' must be true or false");
        } else if (key == "trace") {
            if (v.get(r.trace)) throw BadRequest("'trace' must be true or false");
        } else if (key == "limit") {
            std::int64_t n;
            if (v.get(n) || n < 1 || n > 10'000) throw BadRequest("'limit' must be between 1 and 10000");
            r.limit = static_cast<std::size_t>(n);
        } else {
            throw BadRequest("unknown key '" + std::string(key) + "'");
        }
    }
    if (!has_query) throw BadRequest("'query' is required");
    return r;
}

// Runs fn and turns its exceptions into error replies.
template <class Fn>
void guarded(httpd::Response& resp, Fn fn) {
    try {
        fn();
    } catch (const ParseError& e) {
        reply_error(resp, 400, "bad_query", e.what(), e.position);
    } catch (const BadPipeline& e) {
        reply_error(resp, 400, "bad_query", e.what());
    } catch (const BadRequest& e) {
        reply_error(resp, 400, "bad_request", e.what());
    } catch (const BadAlert& e) {
        reply_error(resp, 400, "bad_request", e.what());
    } catch (const CorruptData& e) {
        reply_error(resp, 400, "bad_request", e.what());
    } catch (const MemoryLimitExceeded& e) {
        reply_error(resp, 400, "memory_limit", e.what());
    } catch (const std::length_error& e) {
        reply_error(resp, 400, "too_many_rows", e.what());
    } catch (const QueryTimeout& e) {
        reply_error(resp, 504, "timeout", e.what());
    } catch (const ClusterUnavailable& e) {
        reply_error(resp, 502, "cluster_unavailable", e.what());
    } catch (const std::exception& e) {
        std::fprintf(stderr, "search: %s\n", e.what());
        reply_error(resp, 500, "internal", "internal error, see the server log");
    }
}

void handle_search(const SearchBackend& backend, const httpd::Request& req, httpd::Response& resp) {
    guarded(resp, [&] {
        const auto start = std::chrono::steady_clock::now();
        const auto r = parse_search_request({req.body.data(), req.body.size()});
        const SearchResult result = backend.search(r);
        const std::chrono::duration<double, std::milli> elapsed = std::chrono::steady_clock::now() - start;
        reply(resp, 200, to_json(result, r.trace, elapsed.count()));
    });
}

// True if the method is allowed; otherwise the reply is 405.
bool require_method(const httpd::Request& req, httpd::Response& resp, std::string_view method) {
    if (req.method == method || (method == "GET" && req.method == "HEAD")) return true;
    reply_error(resp, 405, "method_not_allowed", "use " + std::string(method));
    return false;
}

// Changes answer with the new list.
void handle_alerts(Alerts& alerts, const httpd::Request& req, httpd::Response& resp) {
    const std::string_view id_text = req.path.substr(std::min(req.path.size(), kAlertsPath.size() + 1));
    const bool one = !id_text.empty(), reads = req.method == "GET" || req.method == "HEAD";
    if (one ? req.method != "PUT" && req.method != "DELETE" : !reads && req.method != "POST") {
        return reply_error(resp, 405, "method_not_allowed", one ? "use PUT or DELETE" : "use GET or POST");
    }
    guarded(resp, [&] {
        if (!reads && req.method != "DELETE") {
            // Browsers ask before they send this type to another site, and we never agree. So
            // a page the user happens to visit cannot create alerts here.
            const auto type = req.find_header("Content-Type");
            if (!type || !istarts_with(*type, kJson)) throw BadRequest("Content-Type must be application/json");
        }
        const std::string_view body(req.body.data(), req.body.size());
        bool found = true;
        if (one) {
            const auto id = parse_number(id_text);
            found = id && *id >= 1 && *id < 1e15 &&
                    (req.method == "PUT" ? alerts.change(static_cast<std::uint64_t>(*id), parse_alert_rule(body))
                                         : alerts.remove(static_cast<std::uint64_t>(*id)));
        } else if (req.method == "POST") {
            alerts.add(parse_alert_rule(body));
        }
        if (!found) return reply_error(resp, 404, "not_found", "no such alert");
        reply(resp, 200, alerts.json());
    });
}

}  // namespace

std::int64_t now_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

std::optional<std::int64_t> parse_time(std::string_view text, std::int64_t now) {
    if (text == "now") return now;
    if (text.size() >= 3 && text.front() == '-') {
        const char u = text.back();
        const double unit = u == 's' ? 1e3 : u == 'm' ? 6e4 : u == 'h' ? 3.6e6 : u == 'd' ? 8.64e7 : 0;
        const auto n = parse_number(text.substr(1, text.size() - 2));
        if (unit > 0 && n && *n >= 0 && *n < 1e8) return now - static_cast<std::int64_t>(*n * unit);
    }
    const auto n = parse_number(text);
    if (!n || *n < 0 || *n > 1e11) return std::nullopt;
    return std::llround(*n * 1000);
}

HttpHandler ingest_handler(Store& store, std::string token) {
    return [&store, token = std::move(token)](const httpd::Request& req, httpd::Response& resp) {
        if (req.path == "/services/collector/health" || req.path == "/services/collector/health/1.0") {
            if (require_method(req, resp, "GET")) reply_hec(resp, store.busy() ? hec::kQueuesFull : hec::kHealthy);
            return;
        }
        if (req.path != "/services/collector" && req.path != "/services/collector/event" &&
            req.path != "/services/collector/event/1.0") {
            return reply_error(resp, 404, "not_found", "no such endpoint");
        }
        if (!require_method(req, resp, "POST")) return;
        if (const auto denied = check_hec_auth(req.find_header("Authorization"), token)) return reply_hec(resp, *denied);
        try {
            HecResult r = parse_hec_body({req.body.data(), req.body.size()}, now_ms());
            if (r.status.code != 0) return reply_hec(resp, r.status, r.invalid_event);
            if (store.append(std::move(r.events)) == Store::Append::Busy) return reply_hec(resp, hec::kBusy);
            reply_hec(resp, hec::kSuccess);
        } catch (const std::exception& e) {
            std::fprintf(stderr, "ingest: %s\n", e.what());
            reply_hec(resp, hec::kInternalError);
        }
    };
}

HttpHandler search_handler(SearchBackend backend, Alerts* alerts) {
    return [backend = std::move(backend), alerts](const httpd::Request& req, httpd::Response& resp) {
        if (req.path == "/api/v1/search") {
            if (require_method(req, resp, "POST")) handle_search(backend, req, resp);
        } else if (req.path == "/api/v1/stats") {
            if (require_method(req, resp, "GET")) reply(resp, 200, backend.stats_json());
        } else if (alerts && (req.path == kAlertsPath || req.path.starts_with(std::string(kAlertsPath) + "/"))) {
            handle_alerts(*alerts, req, resp);
        } else if (req.path == kMapPath && backend.map) {
            if (!require_method(req, resp, "POST")) return;
            guarded(resp, [&] {
                reply(resp, 200, backend.map({req.body.data(), req.body.size()}));
                resp.content_type = "application/octet-stream";
            });
        } else if (req.path == "/healthz") {
            if (require_method(req, resp, "GET")) reply(resp, 200, R"({"status":"ok"})");
        } else if (const auto* asset = std::find_if(std::begin(kWebAssets), std::end(kWebAssets),
                                                    [&](const WebAsset& a) { return a.path == req.path; });
                   asset != std::end(kWebAssets)) {
            if (!require_method(req, resp, "GET")) return;
            resp.content_type = asset->content_type;
            resp.set_body_view(asset->body);
        } else {
            reply_error(resp, 404, "not_found", "no such endpoint");
        }
    };
}

SearchBackend local_backend(const Store& store, SearchLimits limits) {
    SearchBackend b;
    b.search = [&store, limits](const SearchRequest& r) { return search(r, store.snapshot(), limits); };
    b.map = [&store, limits](std::string_view body) { return handle_map_request(body, store.snapshot(), limits); };
    b.stats_json = [&store] {
        const StoreStats s = store.stats();
        JsonWriter j;
        j.begin_object();
        const auto n = [&](std::string_view k, std::uint64_t v) { j.key(k).number(static_cast<double>(v)); };
        n("events", s.events);
        n("segments", s.segments);
        n("segment_bytes", s.segment_bytes);
        n("segment_raw_bytes", s.segment_raw_bytes);
        n("buffered_events", s.buffered_events);
        n("buffered_bytes", s.buffered_bytes);
        n("sealed_buffers", s.sealed_buffers);
        n("unreadable_segments", s.unreadable_segments);
        n("flush_failures", s.flush_failures);
        j.end_object();
        return j.take();
    };
    return b;
}

}  // namespace mobs
