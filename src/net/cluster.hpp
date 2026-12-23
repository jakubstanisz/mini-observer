// Scatter-gather search: the coordinator sends a query to every node, each node runs the
// map half on its own data, the coordinator merges the partial results and reduces them.
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "net/api.hpp"

namespace mobs {

struct NodeAddress {
    std::string host;
    std::uint16_t port = 0;
    std::string name() const { return host + ":" + std::to_string(port); }
};
// "host:port,host:port". Throws std::invalid_argument.
std::vector<NodeAddress> parse_nodes(const std::string& text);

// No node could answer.
struct ClusterUnavailable : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// A node that fails or is too slow is left out: the result then carries a warning and is
// marked partial. Holds no data and no connections between queries.
SearchBackend cluster_backend(std::vector<NodeAddress> nodes, SearchLimits limits);

// Node protocol, POST /internal/v1/map. Binary and versioned; both ends are MiniObserver.
inline constexpr std::string_view kMapPath = "/internal/v1/map";
std::string encode_map_request(const SearchRequest& r, std::chrono::milliseconds timeout);
// Runs the request on a snapshot. Throws CorruptData for a malformed request.
std::string handle_map_request(std::string_view body, const Snapshot& snapshot, SearchLimits limits);

}  // namespace mobs
