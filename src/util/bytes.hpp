// Little-endian encoding helpers shared by the WAL, segments and node protocol.
#pragma once

#include <bit>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace mobs {

static_assert(std::endian::native == std::endian::little, "on-disk formats assume little-endian");

// Stored or received bytes do not follow the expected format.
struct CorruptData : std::runtime_error {
    using std::runtime_error::runtime_error;
};

class ByteWriter {
public:
    template <class T>
    void fixed(T v) {
        static_assert(std::is_trivially_copyable_v<T>);
        char tmp[sizeof(T)];
        std::memcpy(tmp, &v, sizeof v);
        out_.append(tmp, sizeof v);
    }
    void varint(std::uint64_t v) {
        while (v >= 0x80) {
            out_.push_back(static_cast<char>(v | 0x80));
            v >>= 7;
        }
        out_.push_back(static_cast<char>(v));
    }
    void str(std::string_view s) {
        varint(s.size());
        out_.append(s);
    }
    void raw(std::string_view s) { out_.append(s); }

    std::size_t size() const noexcept { return out_.size(); }
    const std::string& data() const noexcept { return out_; }
    std::string take() { return std::move(out_); }
    void clear() noexcept { out_.clear(); }

private:
    std::string out_;
};

// Bounds-checked reader. Every overrun throws CorruptData, so decoders of untrusted
// bytes do not need their own length checks.
class ByteReader {
public:
    explicit ByteReader(std::string_view in) : in_(in) {}

    template <class T>
    T fixed() {
        T v;
        std::memcpy(&v, bytes(sizeof(T)).data(), sizeof v);
        return v;
    }
    std::uint64_t varint() {
        std::uint64_t v = 0;
        for (int shift = 0; shift < 64; shift += 7) {
            const auto b = static_cast<unsigned char>(bytes(1)[0]);
            v |= static_cast<std::uint64_t>(b & 0x7f) << shift;
            if (b < 0x80) return v;
        }
        throw CorruptData("varint too long");
    }
    std::string_view str() { return bytes(varint()); }
    std::string_view bytes(std::uint64_t n) {
        if (n > in_.size()) throw CorruptData("unexpected end of data");
        const auto s = in_.substr(0, n);
        in_.remove_prefix(n);
        return s;
    }
    // Number of items that follow, each at least `min_bytes` long. Rejecting impossible
    // counts here keeps a damaged count from causing a huge allocation.
    std::size_t count(std::size_t min_bytes) {
        const auto n = varint();
        if (n > in_.size() / min_bytes) throw CorruptData("impossible item count");
        return n;
    }
    bool empty() const noexcept { return in_.empty(); }
    std::size_t remaining() const noexcept { return in_.size(); }

private:
    std::string_view in_;
};

}  // namespace mobs
