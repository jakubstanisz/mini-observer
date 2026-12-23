#include "net/http_client.hpp"

#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <memory>

#include "util/number.hpp"
#include "util/text.hpp"

namespace mobs {
namespace {
constexpr std::size_t kMaxHead = 64 * 1024;
constexpr std::size_t kMaxBody = 512u << 20;
#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;  // SO_NOSIGPIPE is set instead
#endif

[[noreturn]] void fail(const std::string& what) { throw HttpError(what + ": " + std::strerror(errno)); }
}  // namespace

void HttpClient::wait(short events, Clock::time_point deadline) const {
    while (true) {
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (left <= 0) throw HttpError("timed out");
        pollfd p{fd_.get(), events, 0};
        const int n = ::poll(&p, 1, static_cast<int>(std::min<long long>(left, 1'000'000)));
        if (n > 0) return;
        if (n < 0 && errno != EINTR) fail("poll");
    }
}

void HttpClient::connect(Clock::time_point deadline) {
    addrinfo hints{};
    hints.ai_family = AF_INET;  // httpd listens on IPv4 only
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* list = nullptr;
    if (const int rc = ::getaddrinfo(host_.c_str(), std::to_string(port_).c_str(), &hints, &list); rc != 0) {
        throw HttpError("cannot resolve " + host_ + ": " + ::gai_strerror(rc));
    }
    const std::unique_ptr<addrinfo, decltype(&::freeaddrinfo)> guard(list, &::freeaddrinfo);

    fd_ = UniqueFd(::socket(AF_INET, SOCK_STREAM, 0));
    if (!fd_) fail("socket");
    ::fcntl(fd_.get(), F_SETFD, FD_CLOEXEC);
    ::fcntl(fd_.get(), F_SETFL, O_NONBLOCK);
    const int one = 1;
    ::setsockopt(fd_.get(), IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef SO_NOSIGPIPE
    ::setsockopt(fd_.get(), SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
    if (::connect(fd_.get(), list->ai_addr, list->ai_addrlen) == 0) return;
    if (errno != EINPROGRESS) fail("connect");
    wait(POLLOUT, deadline);
    int err = 0;
    socklen_t len = sizeof err;
    ::getsockopt(fd_.get(), SOL_SOCKET, SO_ERROR, &err, &len);
    if (err != 0) {
        errno = err;
        fail("connect");
    }
}

std::size_t HttpClient::read_some(std::string& into, Clock::time_point deadline) {
    char buf[64 * 1024];
    while (true) {
        const ssize_t n = ::recv(fd_.get(), buf, sizeof buf, 0);
        if (n > 0) {
            into.append(buf, static_cast<std::size_t>(n));
            return static_cast<std::size_t>(n);
        }
        if (n == 0) throw HttpError("connection closed by the server");
        if (errno == EAGAIN || errno == EWOULDBLOCK) wait(POLLIN, deadline);
        else if (errno != EINTR) fail("recv");
    }
}

std::size_t HttpClient::exchange(std::string_view method, std::string_view path, std::string_view body,
                                 Clock::time_point deadline, const Headers& headers, std::string& in) {
    if (!fd_) connect(deadline);

    std::string out;
    out.append(method).append(" ").append(path).append(" HTTP/1.1\r\nHost: ").append(host_);
    out += "\r\nContent-Length: " + std::to_string(body.size());
    for (const auto& [k, v] : headers) out.append("\r\n").append(k).append(": ").append(v);
    out.append("\r\n\r\n").append(body);
    for (std::string_view left = out; !left.empty();) {
        const ssize_t n = ::send(fd_.get(), left.data(), left.size(), kSendFlags);
        if (n >= 0) left.remove_prefix(static_cast<std::size_t>(n));
        else if (errno == EAGAIN || errno == EWOULDBLOCK) wait(POLLOUT, deadline);
        else if (errno != EINTR) fail("send");
    }

    std::size_t head_end;
    while ((head_end = in.find("\r\n\r\n")) == std::string::npos) {
        if (in.size() > kMaxHead) throw HttpError("response headers are too long");
        read_some(in, deadline);
    }
    return head_end;
}

int HttpClient::request_status(std::string_view method, std::string_view path, std::string_view body,
                               std::chrono::milliseconds timeout, const Headers& headers) {
    try {
        std::string in;
        exchange(method, path, body, Clock::now() + timeout, headers, in);
        const auto code = in.starts_with("HTTP/1.1 ") || in.starts_with("HTTP/1.0 ")
                              ? parse_number(std::string_view(in).substr(9, 3)) : std::nullopt;
        if (!code) throw HttpError("not an HTTP response");
        fd_ = {};
        return static_cast<int>(*code);
    } catch (...) {
        fd_ = {};
        throw;
    }
}

HttpResponse HttpClient::request(std::string_view method, std::string_view path, std::string_view body,
                                 std::chrono::milliseconds timeout, const Headers& headers) {
    const auto deadline = Clock::now() + timeout;
    try {
        std::string in;
        const std::size_t head_end = exchange(method, path, body, deadline, headers, in);
        const std::string_view head = std::string_view(in).substr(0, head_end + 2);
        HttpResponse r;
        const auto code = head.starts_with("HTTP/1.1 ") ? parse_number(head.substr(9, 3)) : std::nullopt;
        if (!code) throw HttpError("not an HTTP response");
        r.status = static_cast<int>(*code);

        std::optional<double> length;
        bool close = false;
        for (std::size_t p = head.find("\r\n") + 2; p < head.size();) {
            const std::size_t end = head.find("\r\n", p);
            const auto line = head.substr(p, end - p);
            const auto colon = line.find(':');
            if (colon != std::string_view::npos) {
                auto value = line.substr(colon + 1);
                while (value.starts_with(' ')) value.remove_prefix(1);
                if (iequals(line.substr(0, colon), "content-length")) length = parse_number(value);
                if (iequals(line.substr(0, colon), "connection")) close = iequals(value, "close");
            }
            p = end + 2;
        }
        if (!length || *length < 0 || *length > static_cast<double>(kMaxBody)) throw HttpError("bad Content-Length");
        const auto want = static_cast<std::size_t>(*length);
        r.body = in.substr(head_end + 4);
        while (r.body.size() < want) read_some(r.body, deadline);
        if (r.body.size() != want) throw HttpError("unexpected data after the response");
        if (close) fd_ = {};
        return r;
    } catch (...) {
        fd_ = {};  // the stream is in an unknown state
        throw;
    }
}

}  // namespace mobs
