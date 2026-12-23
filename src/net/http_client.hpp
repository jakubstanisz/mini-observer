// Small blocking HTTP/1.1 client with an overall deadline per request. Used between
// cluster nodes, by the load generator and in tests.
#pragma once

#include <chrono>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "util/file.hpp"

namespace mobs {

struct HttpError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct HttpResponse {
    int status = 0;
    std::string body;
};

class HttpClient {
public:
    using Headers = std::vector<std::pair<std::string, std::string>>;

    HttpClient(std::string host, std::uint16_t port) : host_(std::move(host)), port_(port) {}

    // Keeps the connection open for the next request. Never retries: after an HttpError the
    // server may or may not have processed the request.
    HttpResponse request(std::string_view method, std::string_view path, std::string_view body,
                         std::chrono::milliseconds timeout, const Headers& headers = {});
    // For servers that are not ours: reads only the status, because request() understands neither
    // HTTP/1.0 nor bodies without a Content-Length. Closes the connection.
    int request_status(std::string_view method, std::string_view path, std::string_view body,
                       std::chrono::milliseconds timeout, const Headers& headers = {});

private:
    using Clock = std::chrono::steady_clock;
    // Sends a request and reads at least the headers of the answer into `in`. Returns their length.
    std::size_t exchange(std::string_view method, std::string_view path, std::string_view body, Clock::time_point deadline,
                         const Headers& headers, std::string& in);
    void connect(Clock::time_point deadline);
    void wait(short events, Clock::time_point deadline) const;
    std::size_t read_some(std::string& into, Clock::time_point deadline);

    std::string host_;
    std::uint16_t port_;
    UniqueFd fd_;
};

}  // namespace mobs
