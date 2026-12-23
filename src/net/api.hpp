// HTTP handlers for ingest and search.
#pragma once

#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include "httpd/connection.hpp"
#include "query/executor.hpp"
#include "storage/store.hpp"

namespace mobs {

using HttpHandler = httpd::Connection::Handler;

// Answers searches: this node's own data, or a cluster behind it.
struct SearchBackend {
    std::function<SearchResult(const SearchRequest&)> search;
    std::function<std::string()> stats_json;
};

// POST /services/collector[/event[/1.0]], GET /services/collector/health
HttpHandler ingest_handler(Store& store, std::string token);

// POST /api/v1/search, GET /api/v1/stats, GET /healthz
HttpHandler search_handler(SearchBackend backend);

SearchBackend local_backend(const Store& store, SearchLimits limits);

// "now", a relative time such as "-15m", or Unix seconds. nullopt if none of these.
std::optional<std::int64_t> parse_time(std::string_view text, std::int64_t now_ms);

std::int64_t now_ms();

}  // namespace mobs
