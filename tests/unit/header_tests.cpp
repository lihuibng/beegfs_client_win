#include "beegfs/protocol/messages.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <span>
#include <vector>

namespace {

using namespace beegfs::protocol;

std::span<const uint8_t> span_of(const std::vector<uint8_t>& v) {
    return std::span<const uint8_t>(v.data(), v.size());
}

void set_u32(std::vector<uint8_t>& data, uint32_t value) {
    data[0] = static_cast<uint8_t>(value);
    data[1] = static_cast<uint8_t>(value >> 8);
    data[2] = static_cast<uint8_t>(value >> 16);
    data[3] = static_cast<uint8_t>(value >> 24);
}

}  // namespace

TEST(Header, EmptyBodyGolden) {
    Writer body;
    const std::vector<uint8_t> message = make_message(msg_id::GetNodes, body);
    ASSERT_EQ(message.size(), 40u);
    EXPECT_EQ(message[0], 40);
    EXPECT_EQ(message[1], 0);
    EXPECT_EQ(message[2], 0);
    EXPECT_EQ(message[3], 0);
    EXPECT_EQ(message[8], 0x00);
    EXPECT_EQ(message[9], 0x00);
    EXPECT_EQ(message[10], 0x00);
    EXPECT_EQ(message[11], 0x00);
    EXPECT_EQ(message[12], 0x53);
    EXPECT_EQ(message[13], 0x46);
    EXPECT_EQ(message[14], 0x47);
    EXPECT_EQ(message[15], 0x42);
    EXPECT_EQ(message[16], 0xF9);  // 1017
    EXPECT_EQ(message[17], 0x03);
}

TEST(Header, BodyAppended) {
    Writer body;
    body.u32(1);
    const std::vector<uint8_t> message = make_message(msg_id::GetNodes, body);
    ASSERT_EQ(message.size(), 44u);
    EXPECT_EQ(message[0], 44);
    EXPECT_EQ(message[40], 1);
    EXPECT_EQ(message[41], 0);
    EXPECT_EQ(message[42], 0);
    EXPECT_EQ(message[43], 0);

    Reader reader(span_of(message));
    Header header;
    ASSERT_TRUE(read_header(reader, header));
    EXPECT_EQ(header.length, 44u);
    EXPECT_EQ(header.type, msg_id::GetNodes);
    EXPECT_EQ(reader.offset(), 40u);
    EXPECT_EQ(reader.remaining(), 4u);
    EXPECT_EQ(reader.u32(), 1u);
}

TEST(Header, HeaderFieldsRoundTrip) {
    Writer body;
    const std::vector<uint8_t> message =
        make_message(msg_id::LookupIntent, body, 0x1234, 0x56, 0x78, 0xAABBCCDD);
    Reader reader(span_of(message));
    Header header;
    ASSERT_TRUE(read_header(reader, header));
    EXPECT_EQ(header.length, 40u);
    EXPECT_EQ(header.feature_flags, 0x1234);
    EXPECT_EQ(header.compat_flags, 0x56);
    EXPECT_EQ(header.flags, 0x78);
    EXPECT_EQ(header.type, msg_id::LookupIntent);
    EXPECT_EQ(header.target_id, 0);
    EXPECT_EQ(header.user_id, 0xAABBCCDD);
    EXPECT_EQ(header.sequence, 0u);
    EXPECT_EQ(header.sequence_done, 0u);
}

TEST(Header, TruncatedPrefixes) {
    Writer body;
    const std::vector<uint8_t> message = make_message(msg_id::GetNodes, body);
    for (size_t n = 0; n < message.size(); ++n) {
        Reader reader(message.data(), n);
        Header header;
        EXPECT_FALSE(read_header(reader, header)) << "prefix=" << n;
    }

    Reader full(span_of(message));
    Header header;
    EXPECT_TRUE(read_header(full, header));
}

TEST(Header, BadPrefix) {
    Writer body;
    std::vector<uint8_t> message = make_message(msg_id::GetNodes, body);
    message[12] ^= 0x01;
    Reader reader(span_of(message));
    Header header;
    EXPECT_FALSE(read_header(reader, header));
}

TEST(Header, LengthTooSmall) {
    Writer body;
    std::vector<uint8_t> message = make_message(msg_id::GetNodes, body);
    set_u32(message, 0);
    {
        Reader reader(span_of(message));
        Header header;
        EXPECT_FALSE(read_header(reader, header));
    }
    set_u32(message, 39);
    {
        Reader reader(span_of(message));
        Header header;
        EXPECT_FALSE(read_header(reader, header));
    }
    set_u32(message, 40);
    {
        Reader reader(span_of(message));
        Header header;
        EXPECT_TRUE(read_header(reader, header));
        EXPECT_EQ(header.length, 40u);
    }
}

TEST(Header, HugeLengthAcceptedByHeaderParser) {
    Writer body;
    std::vector<uint8_t> message = make_message(msg_id::GetNodes, body);
    set_u32(message, 0xFFFFFFFFu);
    Reader reader(span_of(message));
    Header header;
    EXPECT_TRUE(read_header(reader, header));
    EXPECT_EQ(header.length, 0xFFFFFFFFu);
}

TEST(Header, TrailingBytesIgnored) {
    Writer body;
    std::vector<uint8_t> message = make_message(msg_id::GetNodes, body);
    message.push_back(0xAA);
    Reader reader(span_of(message));
    Header header;
    EXPECT_TRUE(read_header(reader, header));
    EXPECT_EQ(reader.offset(), 40u);
    EXPECT_EQ(reader.remaining(), 1u);
}
