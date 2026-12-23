// What can be learned from one line of a log file.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mobs {

// First timestamp near the start of the line, as Unix milliseconds. Known forms:
//   2026-12-23T10:11:12.345+01:00   (also with ' ' or '/', without fraction or zone)
//   23/Dec/2026:10:11:12 +0100      (web servers)
//   Dec 23 10:11:12                 (syslog; the year is the latest one not in the future)
// Times without a zone are local. Times more than a day ahead of `now_ms` are ignored.
std::optional<std::int64_t> find_timestamp(std::string_view line, std::int64_t now_ms);

// client, method, path, status, bytes and user_agent of a line in the common or combined
// log format of Apache and nginx; empty for any other line.
std::vector<std::pair<std::string_view, std::string_view>> access_log_fields(std::string_view line);

// Copy in which every byte that is not part of valid UTF-8 is replaced by U+FFFD.
std::string to_utf8(std::string_view s);

}  // namespace mobs
