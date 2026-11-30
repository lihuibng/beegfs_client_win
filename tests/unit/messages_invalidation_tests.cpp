// Golden-byte tests for the meta invalidation watcher codecs (Handshake 1073/1074,
// ReadInvalidations 1075/1076). Layout per 3rd/beegfs/common/source/common/net/message/
// nodes/HandshakeMsg.h and storage/attribs/ReadInvalidations{,Resp}Msg.h.
#include "beegfs/protocol/messages.h"

#include <gtest/gtest.h>

#include <cstring>
#include <vector>

namespace {

using namespace beegfs::protocol;

std::vector<uint8_t> bytes(std::initializer_list<uint8_t> values) {
    return std::vector<uint8_t>(values);
}

void append_u32(std::vector<uint8_t>& out, uint32_t value) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(value >> (8 * i)));
}

}  // namespace

TEST(InvalidationCodec, HandshakeRequestIsClientIdLE) {
    Writer writer;
    write_handshake(writer, 0x01020304);
    EXPECT_EQ(writer.buffer(), (bytes({0x04, 0x03, 0x02, 0x01})));
}

TEST(InvalidationCodec, HandshakeRespParsesResult) {
    const auto body = bytes({0x09, 0x00, 0x00, 0x00});
    Reader reader(body);
    int32_t result = -1;
    EXPECT_TRUE(parse_handshake_resp(reader, result));
    EXPECT_EQ(result, 9);
}

TEST(InvalidationCodec, HandshakeRespRejectsTruncation) {
    const auto body = bytes({0x00, 0x00, 0x00});
    Reader reader(body);
    int32_t result = 0;
    EXPECT_FALSE(parse_handshake_resp(reader, result));
}

TEST(InvalidationCodec, ReadRequestLayout) {
    Writer writer;
    write_read_invalidations(writer, 0x11223344, true);
    EXPECT_EQ(writer.buffer(), (bytes({0x44, 0x33, 0x22, 0x11, 0x01})));

    Writer plain;
    write_read_invalidations(plain, 0, false);
    EXPECT_EQ(plain.buffer(), (bytes({0x00, 0x00, 0x00, 0x00, 0x00})));
}

TEST(InvalidationCodec, ReadRespParsesFlagsCountAndEntryIds) {
    std::vector<uint8_t> body;
    append_u32(body, kInvalidationResyncNeeded);  // error_flags
    append_u32(body, 2);                          // count
    append_u32(body, 7);                          // end_pos
    append_u32(body, 1);                          // InodeId a
    append_u32(body, 2);                          // InodeId b
    append_u32(body, 3);                          // InodeId c
    for (int i = 0; i < 12; ++i) body.push_back(0);  // all-zero InodeId -> root

    Reader reader(body);
    InvalidationBatch batch;
    ASSERT_TRUE(parse_read_invalidations_resp(reader, batch));
    EXPECT_EQ(batch.error_flags, kInvalidationResyncNeeded);
    EXPECT_EQ(batch.end_pos, 7u);
    ASSERT_EQ(batch.entry_ids.size(), 2u);
    EXPECT_EQ(batch.entry_ids[0], "1-2-3");
    EXPECT_EQ(batch.entry_ids[1], "root");
}

TEST(InvalidationCodec, ReadRespParsesEmptyBatch) {
    std::vector<uint8_t> body;
    append_u32(body, 0);
    append_u32(body, 0);
    append_u32(body, 42);
    Reader reader(body);
    InvalidationBatch batch;
    ASSERT_TRUE(parse_read_invalidations_resp(reader, batch));
    EXPECT_EQ(batch.error_flags, 0u);
    EXPECT_EQ(batch.end_pos, 42u);
    EXPECT_TRUE(batch.entry_ids.empty());
}

TEST(InvalidationCodec, ReadRespRejectsTruncationAndHugeCount) {
    std::vector<uint8_t> body;
    append_u32(body, 0);
    append_u32(body, 2);  // count claims two IDs
    append_u32(body, 0);
    append_u32(body, 1);  // only one ID present
    append_u32(body, 0);
    append_u32(body, 0);
    Reader reader(body);
    InvalidationBatch batch;
    EXPECT_FALSE(parse_read_invalidations_resp(reader, batch));

    std::vector<uint8_t> huge;
    append_u32(huge, 0);
    append_u32(huge, 0xFFFFFFFF);
    append_u32(huge, 0);
    Reader huge_reader(huge);
    EXPECT_FALSE(parse_read_invalidations_resp(huge_reader, batch));

    const auto short_body = bytes({0x00, 0x00, 0x00, 0x00});
    Reader short_reader(short_body);
    EXPECT_FALSE(parse_read_invalidations_resp(short_reader, batch));

    std::vector<uint8_t> extra;  // one ID plus one unexplained trailing byte
    append_u32(extra, 0);
    append_u32(extra, 1);
    append_u32(extra, 0);
    for (int i = 0; i < 13; ++i) extra.push_back(0);
    Reader extra_reader(extra);
    EXPECT_FALSE(parse_read_invalidations_resp(extra_reader, batch));
}

TEST(AuthCodec, HashMatchesHashTkAndMessageIsU64LE) {
    // sha256("abc") = ba7816bf8f01cfea..., first 8 bytes little-endian.
    const std::vector<uint8_t> secret{'a', 'b', 'c'};
    EXPECT_EQ(beegfs::protocol::auth_hash_bytes(secret), 0xeacf018fbf1678baull);

    beegfs::protocol::Writer writer;
    beegfs::protocol::write_authenticate_channel(writer, 0x0102030405060708ull);
    EXPECT_EQ(writer.buffer(), (bytes({0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01})));
}
