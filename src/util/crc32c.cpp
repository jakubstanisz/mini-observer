#include "util/crc32c.hpp"

#include <array>
#include <cstring>

namespace mobs {
namespace {

constexpr auto make_tables() {
    std::array<std::array<std::uint32_t, 256>, 8> t{};
    for (std::uint32_t i = 0; i < 256; ++i) {
        std::uint32_t c = i;
        for (int k = 0; k < 8; ++k) c = (c >> 1) ^ ((c & 1) ? 0x82F63B78u : 0u);
        t[0][i] = c;
    }
    for (std::size_t s = 1; s < 8; ++s) {
        for (std::size_t i = 0; i < 256; ++i) t[s][i] = (t[s - 1][i] >> 8) ^ t[0][t[s - 1][i] & 0xff];
    }
    return t;
}
constexpr auto kT = make_tables();

}  // namespace

std::uint32_t crc32c(std::string_view data) noexcept {
    std::uint32_t c = ~0u;
    const char* p = data.data();
    std::size_t n = data.size();
    for (; n >= 8; n -= 8, p += 8) {
        std::uint64_t v;
        std::memcpy(&v, p, 8);
        v ^= c;
        c = kT[7][v & 0xff] ^ kT[6][(v >> 8) & 0xff] ^ kT[5][(v >> 16) & 0xff] ^ kT[4][(v >> 24) & 0xff] ^
            kT[3][(v >> 32) & 0xff] ^ kT[2][(v >> 40) & 0xff] ^ kT[1][(v >> 48) & 0xff] ^ kT[0][v >> 56];
    }
    for (; n > 0; --n, ++p) c = (c >> 8) ^ kT[0][(c ^ static_cast<unsigned char>(*p)) & 0xff];
    return ~c;
}

}  // namespace mobs
