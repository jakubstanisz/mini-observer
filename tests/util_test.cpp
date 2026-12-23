#include <gtest/gtest.h>

#include "util/bytes.hpp"
#include "util/crc32c.hpp"
#include "util/number.hpp"

using namespace mobs;

TEST(Crc32c, KnownVectors) {
    EXPECT_EQ(crc32c("123456789"), 0xE3069283u);
    EXPECT_EQ(crc32c(std::string(32, '\0')), 0x8A9136AAu);  // RFC 3720
    EXPECT_EQ(crc32c(""), 0u);
}

TEST(Bytes, RoundTrip) {
    ByteWriter w;
    for (std::uint64_t v : {0ull, 127ull, 128ull, 300ull, ~0ull}) w.varint(v);
    w.str("abc");
    w.fixed<std::int64_t>(-5);
    ByteReader r(w.data());
    for (std::uint64_t v : {0ull, 127ull, 128ull, 300ull, ~0ull}) EXPECT_EQ(r.varint(), v);
    EXPECT_EQ(r.str(), "abc");
    EXPECT_EQ(r.fixed<std::int64_t>(), -5);
    EXPECT_TRUE(r.empty());
    EXPECT_THROW(r.fixed<char>(), CorruptData);
}

TEST(Bytes, RejectsImpossibleLengths) {
    ByteWriter w;
    w.varint(~0ull);
    EXPECT_THROW(ByteReader(w.data()).str(), CorruptData);
    EXPECT_THROW(ByteReader(w.data()).count(1), CorruptData);
    EXPECT_THROW(ByteReader(std::string(11, '\xff')).varint(), CorruptData);
}

TEST(Number, Parse) {
    EXPECT_EQ(parse_number("12"), 12.0);
    EXPECT_EQ(parse_number("-0.5"), -0.5);
    EXPECT_EQ(parse_number("1e3"), 1000.0);
    for (auto s : {"", " 1", "1 ", "0x10", "inf", "nan", "1.2.3", "-", ".", "1e999", "10ms"}) {
        EXPECT_FALSE(parse_number(s)) << s;
    }
}

TEST(Number, Format) {
    EXPECT_EQ(format_number(3), "3");
    EXPECT_EQ(format_number(-2.5), "-2.5");
    EXPECT_EQ(format_number(0.1), "0.1");
}
