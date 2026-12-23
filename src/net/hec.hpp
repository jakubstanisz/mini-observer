// Splunk HTTP Event Collector request parsing (JSON event endpoint).
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "util/event.hpp"

namespace mobs {

// Codes and texts from "Troubleshoot HTTP Event Collector" in the Splunk documentation.
struct HecStatus {
    int code;
    int http;
    std::string_view text;
};
namespace hec {
inline constexpr HecStatus kSuccess{0, 200, "Success"};
inline constexpr HecStatus kTokenRequired{2, 401, "Token is required"};
inline constexpr HecStatus kInvalidAuthorization{3, 401, "Invalid authorization"};
inline constexpr HecStatus kInvalidToken{4, 403, "Invalid token"};
inline constexpr HecStatus kNoData{5, 400, "No data"};
inline constexpr HecStatus kInvalidFormat{6, 400, "Invalid data format"};
inline constexpr HecStatus kInternalError{8, 500, "Internal server error"};
inline constexpr HecStatus kBusy{9, 503, "Server is busy"};
inline constexpr HecStatus kEventRequired{12, 400, "Event field is required"};
inline constexpr HecStatus kEventBlank{13, 400, "Event field cannot be blank"};
inline constexpr HecStatus kFieldsError{15, 400, "Error in handling indexed fields"};
inline constexpr HecStatus kHealthy{17, 200, "HEC is healthy"};
inline constexpr HecStatus kQueuesFull{18, 503, "HEC is unhealthy, queues are full"};
}  // namespace hec

struct HecResult {
    HecStatus status = hec::kSuccess;
    std::vector<Event> events;                // empty unless status is success
    std::optional<std::size_t> invalid_event;  // zero-based position of the rejected event
};

// Body: one or more JSON objects, with or without whitespace between them. The request is
// accepted or rejected as a whole. Events without "time" get `now_ms`.
HecResult parse_hec_body(std::string_view body, std::int64_t now_ms);

// nullopt when `authorization` is exactly "Splunk <token>" (scheme in any case).
std::optional<HecStatus> check_hec_auth(std::optional<std::string_view> authorization, std::string_view token);

std::string hec_json(const HecStatus& s, std::optional<std::size_t> invalid_event = std::nullopt);

}  // namespace mobs
