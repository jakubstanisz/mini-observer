#pragma once

#include <cstdint>
#include <string_view>

namespace mobs {
// CRC-32C (Castagnoli), software slicing-by-8.
std::uint32_t crc32c(std::string_view data) noexcept;
}  // namespace mobs
