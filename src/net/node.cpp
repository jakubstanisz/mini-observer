#include "net/node.hpp"

#include <cstdio>

namespace mobs {

BackgroundServer::BackgroundServer(httpd::ServerConfig cfg, HttpHandler handler)
    : server_(std::move(cfg), std::move(handler)) {
    server_.bind();  // here, so that "port in use" reaches the caller
    thread_ = std::jthread([this] {
        try {
            server_.run();
        } catch (const std::exception& e) {
            std::fprintf(stderr, "server: %s\n", e.what());
        }
    });
}

BackgroundServer::~BackgroundServer() {
    server_.request_stop();
    if (thread_.joinable()) thread_.join();
}

namespace {
httpd::ServerConfig server_config(const std::string& bind, std::uint16_t port, std::size_t workers) {
    httpd::ServerConfig c;
    c.bind_address = bind;
    c.port = port;
    c.workers = workers;
    return c;
}
}  // namespace

Node::Node(NodeConfig cfg)
    : store_(cfg.store),
      alerts_({cfg.store.dir / "alerts.json", cfg.webhook}, local_backend(store_, cfg.limits).search),
      ingest_(server_config(cfg.bind, cfg.ingest_port, cfg.ingest_workers), ingest_handler(store_, cfg.token)),
      search_(server_config(cfg.bind, cfg.search_port, cfg.search_workers),
              search_handler(local_backend(store_, cfg.limits), &alerts_)) {}

}  // namespace mobs
