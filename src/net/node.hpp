// A running MiniObserver node: store, ingest server and search server.
#pragma once

#include <memory>
#include <optional>
#include <string>
#include <thread>

#include "alert/alerts.hpp"
#include "httpd/server.hpp"
#include "net/api.hpp"

namespace mobs {

// Runs an httpd::Server on its own thread. The port is known after construction.
class BackgroundServer {
public:
    BackgroundServer(httpd::ServerConfig cfg, HttpHandler handler);
    ~BackgroundServer();
    std::uint16_t port() const noexcept { return server_.port(); }

private:
    httpd::Server server_;
    std::jthread thread_;
};

struct NodeConfig {
    StoreConfig store;
    SearchLimits limits;
    std::string token;
    std::string bind = "127.0.0.1";
    std::uint16_t ingest_port = 8088, search_port = 8089;  // 0 = any free port
    std::optional<Webhook> webhook;  // told about alerts, which are kept in <store.dir>/alerts.json
    std::size_t ingest_workers = 4, search_workers = 4;
};

class Node {
public:
    explicit Node(NodeConfig cfg);
    Store& store() noexcept { return store_; }
    std::uint16_t ingest_port() const noexcept { return ingest_.port(); }
    std::uint16_t search_port() const noexcept { return search_.port(); }

private:
    Store store_;  // outlives everything below
    Alerts alerts_;
    BackgroundServer ingest_, search_;
};

}  // namespace mobs
