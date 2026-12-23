#include "net/cluster.hpp"

#include <algorithm>
#include <optional>
#include <thread>

#include "net/http_client.hpp"
#include "util/json.hpp"

namespace mobs {
namespace {
constexpr std::string_view kRequestMagic = "MOBSMAP2";
constexpr std::string_view kResponseMagic = "MOBSPRT2";
constexpr std::chrono::milliseconds kNetworkAllowance{2000};
}  // namespace

std::vector<NodeAddress> parse_nodes(const std::string& text) {
    std::vector<NodeAddress> out;
    for (std::size_t p = 0; p <= text.size();) {
        const std::size_t end = std::min(text.find(',', p), text.size());
        const std::string item = text.substr(p, end - p);
        const auto colon = item.rfind(':');
        const auto port = colon == std::string::npos ? std::nullopt : parse_number(std::string_view(item).substr(colon + 1));
        if (!port || colon == 0 || *port < 1 || *port > 65535) throw std::invalid_argument("bad node address '" + item + "'");
        out.push_back({item.substr(0, colon), static_cast<std::uint16_t>(*port)});
        p = end + 1;
    }
    return out;
}

std::string encode_map_request(const SearchRequest& r, std::chrono::milliseconds timeout) {
    ByteWriter w;
    w.raw(kRequestMagic);
    w.str(r.query);
    w.fixed(r.earliest_ms);
    w.fixed(r.latest_ms);
    w.varint(r.limit);
    w.fixed<std::uint8_t>(r.use_index);
    w.fixed<std::uint8_t>(r.trace);
    w.varint(static_cast<std::uint64_t>(timeout.count()));
    return w.take();
}

std::string handle_map_request(std::string_view body, const Snapshot& snapshot, SearchLimits limits) {
    ByteReader r(body);
    if (r.bytes(kRequestMagic.size()) != kRequestMagic) throw CorruptData("unknown node protocol version");
    SearchRequest q;
    q.query = r.str();
    q.earliest_ms = r.fixed<std::int64_t>();
    q.latest_ms = r.fixed<std::int64_t>();
    q.limit = r.varint();
    q.use_index = r.fixed<std::uint8_t>() != 0;
    q.trace = r.fixed<std::uint8_t>() != 0;
    limits.timeout = std::min(limits.timeout, std::chrono::milliseconds(std::min<std::uint64_t>(r.varint(), 86'400'000)));
    const Plan plan(q);
    return std::string(kResponseMagic) + run_map(plan, snapshot, limits).encode();
}

SearchBackend cluster_backend(std::vector<NodeAddress> nodes, SearchLimits limits) {
    // Asks every node at the same time.
    struct Answer {
        std::optional<HttpResponse> response;
        std::string error;
    };
    const auto ask_all = [nodes](std::string_view method, std::string_view path, const std::string& body,
                                 std::chrono::milliseconds timeout) {
        std::vector<Answer> answers(nodes.size());
        std::vector<std::jthread> threads;
        for (std::size_t i = 0; i < nodes.size(); ++i) {
            threads.emplace_back([&, i] {
                try {
                    answers[i].response = HttpClient(nodes[i].host, nodes[i].port).request(method, path, body, timeout);
                } catch (const std::exception& e) {
                    answers[i].error = e.what();
                }
            });
        }
        threads.clear();  // joins
        return answers;
    };

    SearchBackend b;
    b.search = [nodes, limits, ask_all](const SearchRequest& r) {
        const auto start = std::chrono::steady_clock::now();
        const Plan plan(r);  // reports syntax errors without asking anybody
        const auto answers = ask_all("POST", kMapPath, encode_map_request(r, limits.timeout), limits.timeout + kNetworkAllowance);

        PartialResult merged(plan, std::make_shared<MemoryBudget>(limits.memory_bytes));
        std::vector<std::string> failures;
        for (std::size_t i = 0; i < nodes.size(); ++i) {
            const auto& [response, error] = answers[i];
            std::string why = error;
            if (response) {
                const std::string_view body = response->body;
                if (response->status == 200 && body.starts_with(kResponseMagic)) {
                    // Decode on the side first: a damaged answer must not be merged halfway.
                    try {
                        PartialResult one(plan, std::make_shared<MemoryBudget>(limits.memory_bytes));
                        one.merge_encoded(body.substr(kResponseMagic.size()), i);
                        merged.merge(std::move(one));
                        continue;
                    } catch (const CorruptData& e) {
                        why = e.what();
                    }
                } else if (body.find("\"memory_limit\"") != std::string_view::npos) {
                    throw MemoryLimitExceeded();
                } else {
                    why = "HTTP " + std::to_string(response->status);
                }
            }
            failures.push_back("node " + nodes[i].name() + " is missing from this result: " + why);
        }
        if (failures.size() == nodes.size()) throw ClusterUnavailable(failures.front());
        merged.warnings.insert(merged.warnings.end(), failures.begin(), failures.end());
        return run_reduce(plan, std::move(merged), limits, start);
    };
    b.stats_json = [nodes, ask_all] {
        const auto answers = ask_all("GET", "/api/v1/stats", "", kNetworkAllowance);
        std::string out = R"({"nodes":[)";
        for (std::size_t i = 0; i < nodes.size(); ++i) {
            JsonWriter name, error;
            name.string(nodes[i].name());
            const bool ok = answers[i].response && answers[i].response->status == 200;
            if (!ok) error.string(answers[i].error);
            out += std::string(i ? "," : "") + R"({"node":)" + name.take() +
                   (ok ? R"(,"stats":)" + answers[i].response->body : R"(,"error":)" + error.take()) + "}";
        }
        return out + "]}";
    };
    return b;
}

}  // namespace mobs
