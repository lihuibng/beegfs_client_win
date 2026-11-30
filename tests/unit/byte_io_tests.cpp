#include "beegfs/protocol/byte_io.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace {

using namespace beegfs::protocol;

std::span<const uint8_t> span_of(const std::vector<uint8_t>& v) {
    return std::span<const uint8_t>(v.data(), v.size());
}

size_t string4_size(size_t length) {
    const size_t raw = 4 + length + 1;
    return raw + (4 - raw % 4) % 4;
}

}  // namespace

TEST(ByteIO, WriterPrimitivesGolden) {
    Writer writer;
    writer.u8(0x12);
    writer.u16(0x3456);
    writer.u32(0x789ABCDE);
    writer.u64(0x1122334455667788ULL);
    writer.i32(-1);
    writer.i64(-2);

    const std::vector<uint8_t> expected = {
        0x12,
        0x56, 0x34,
        0xDE, 0xBC, 0x9A, 0x78,
        0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11,
        0xFF, 0xFF, 0xFF, 0xFF,
        0xFE, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    };
    EXPECT_EQ(writer.buffer(), expected);
}

TEST(ByteIO, ReaderPrimitives) {
    const std::vector<uint8_t> data = {
        0x12,
        0x56, 0x34,
        0xDE, 0xBC, 0x9A, 0x78,
        0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11,
        0xFF, 0xFF, 0xFF, 0xFF,
        0xFE, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    };
    Reader reader(span_of(data));
    EXPECT_EQ(reader.u8(), 0x12);
    EXPECT_EQ(reader.u16(), 0x3456);
    EXPECT_EQ(reader.u32(), 0x789ABCDE);
    EXPECT_EQ(reader.u64(), 0x1122334455667788ULL);
    EXPECT_EQ(reader.i32(), -1);
    EXPECT_EQ(reader.i64(), -2);
    EXPECT_TRUE(reader.ok());
    EXPECT_EQ(reader.remaining(), 0u);
}

TEST(ByteIO, ReaderTruncatedPrimitives) {
    uint8_t buffer[8] = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08};

    for (size_t n = 0; n < 1; ++n) {
        Reader reader(buffer, n);
        EXPECT_EQ(reader.u8(), 0);
        EXPECT_FALSE(reader.ok());
        EXPECT_EQ(reader.offset(), 0u);
    }
    for (size_t n = 0; n < 2; ++n) {
        Reader reader(buffer, n);
        EXPECT_EQ(reader.u16(), 0);
        EXPECT_FALSE(reader.ok());
        EXPECT_EQ(reader.offset(), 0u);
    }
    for (size_t n = 0; n < 4; ++n) {
        Reader reader(buffer, n);
        EXPECT_EQ(reader.u32(), 0u);
        EXPECT_FALSE(reader.ok());
        EXPECT_EQ(reader.offset(), 0u);
    }
    for (size_t n = 0; n < 8; ++n) {
        Reader reader(buffer, n);
        EXPECT_EQ(reader.u64(), 0u);
        EXPECT_FALSE(reader.ok());
        EXPECT_EQ(reader.offset(), 0u);
    }
}

TEST(ByteIO, ReaderStickyFailure) {
    uint8_t buffer[2] = {0x01, 0x02};
    Reader reader(buffer, sizeof buffer);
    EXPECT_EQ(reader.u32(), 0u);
    EXPECT_FALSE(reader.ok());
    EXPECT_EQ(reader.u8(), 0);
    EXPECT_FALSE(reader.ok());
    EXPECT_EQ(reader.offset(), 0u);
}

TEST(ByteIO, SkipAndReadBytes) {
    uint8_t buffer[4] = {1, 2, 3, 4};
    Reader reader(buffer, sizeof buffer);
    reader.skip(2);
    EXPECT_EQ(reader.u8(), 3);
    reader.skip(0);
    EXPECT_TRUE(reader.ok());
    reader.skip(10);
    EXPECT_FALSE(reader.ok());
    EXPECT_EQ(reader.offset(), 3u);

    uint8_t output[2] = {};
    Reader short_reader(buffer, 1);
    EXPECT_FALSE(short_reader.read_bytes(output, 2));
    EXPECT_FALSE(short_reader.ok());
    EXPECT_EQ(short_reader.offset(), 0u);
}

TEST(ByteIO, CStrEmptyAndEmbeddedNul) {
    Writer writer;
    writer.cstr("");
    writer.cstr(std::string_view("a\0b", 3));
    const std::vector<uint8_t> expected = {
        0x00, 0x00, 0x00, 0x00, 0x00,
        0x03, 0x00, 0x00, 0x00, 'a', 0x00, 'b', 0x00,
    };
    EXPECT_EQ(writer.buffer(), expected);

    Reader reader(span_of(writer.buffer()));
    EXPECT_EQ(reader.cstr(), "");
    EXPECT_EQ(reader.cstr(), std::string("a\0b", 3));
    EXPECT_TRUE(reader.ok());
}

TEST(ByteIO, CStrMalformed) {
    {
        const std::vector<uint8_t> no_terminator = {0x01, 0x00, 0x00, 0x00, 'a'};
        Reader reader(span_of(no_terminator));
        reader.cstr();
        EXPECT_FALSE(reader.ok());
    }
    {
        const std::vector<uint8_t> nonzero_terminator = {0x01, 0x00, 0x00, 0x00, 'a', 0xFF};
        Reader reader(span_of(nonzero_terminator));
        EXPECT_EQ(reader.cstr(), "a");
        EXPECT_FALSE(reader.ok());
    }
    {
        const std::vector<uint8_t> length_overflow = {0x05, 0x00, 0x00, 0x00, 'a'};
        Reader reader(span_of(length_overflow));
        EXPECT_EQ(reader.cstr(), "");
        EXPECT_FALSE(reader.ok());
    }
}

TEST(ByteIO, RawCStr) {
    {
        const std::vector<uint8_t> data = {'a', 'b', 'c', 0x00};
        Reader reader(span_of(data));
        EXPECT_EQ(reader.raw_cstr(), "abc");
        EXPECT_TRUE(reader.ok());
        EXPECT_EQ(reader.offset(), 4u);
    }
    {
        const std::vector<uint8_t> data = {0x00, 'x'};
        Reader reader(span_of(data));
        EXPECT_EQ(reader.raw_cstr(), "");
        EXPECT_TRUE(reader.ok());
        EXPECT_EQ(reader.offset(), 1u);
    }
    {
        const std::vector<uint8_t> data = {'a', 'b', 'c'};
        Reader reader(span_of(data));
        EXPECT_EQ(reader.raw_cstr(), "abc");
        EXPECT_FALSE(reader.ok());
        EXPECT_EQ(reader.offset(), 3u);
    }
}

TEST(ByteIO, String4ExactSizes) {
    for (size_t length = 0; length <= 9; ++length) {
        Writer writer;
        writer.string4(std::string(length, 'x'));
        EXPECT_EQ(writer.size(), string4_size(length)) << "len=" << length;
    }
}

TEST(ByteIO, String4FieldLocalPadding) {
    Writer writer;
    writer.u8(0xAA);
    writer.string4("test");
    writer.u32(0x11223344);

    const std::vector<uint8_t> expected = {
        0xAA,
        0x04, 0x00, 0x00, 0x00,
        't', 'e', 's', 't',
        0x00,
        0x00, 0x00, 0x00,
        0x44, 0x33, 0x22, 0x11,
    };
    EXPECT_EQ(writer.buffer(), expected);
}

TEST(ByteIO, String4Truncation) {
    Writer writer;
    writer.string4("test");
    const std::vector<uint8_t> valid = writer.buffer();
    ASSERT_EQ(valid.size(), 12u);

    for (size_t n = 0; n < valid.size(); ++n) {
        Reader reader(valid.data(), n);
        reader.string4();
        EXPECT_FALSE(reader.ok()) << "prefix=" << n;
    }

    Reader full(span_of(valid));
    EXPECT_EQ(full.string4(), "test");
    EXPECT_TRUE(full.ok());
    EXPECT_EQ(full.remaining(), 0u);
}

TEST(ByteIO, String4NonZeroPaddingAccepted) {
    std::vector<uint8_t> data = {
        0x04, 0x00, 0x00, 0x00, 't', 'e', 's', 't', 0x00,
        0xAA, 0xBB, 0xCC,
    };
    Reader reader(span_of(data));
    EXPECT_EQ(reader.string4(), "test");
    EXPECT_TRUE(reader.ok());
    EXPECT_EQ(reader.remaining(), 0u);
}

TEST(ByteIO, EmptyInputs) {
    Reader reader(nullptr, 0);
    EXPECT_TRUE(reader.ok());
    EXPECT_EQ(reader.remaining(), 0u);
    reader.skip(0);
    EXPECT_TRUE(reader.ok());

    Writer writer;
    EXPECT_TRUE(writer.buffer().empty());
    writer.bytes(std::span<const uint8_t>());
    EXPECT_TRUE(writer.buffer().empty());
}
