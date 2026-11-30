#include "beegfs/protocol/messages.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace {

using namespace beegfs::protocol;

EntryInfo root_entry() {
    EntryInfo entry;
    entry.entry_type = 1;  // DIRECTORY
    entry.entry_id = "root";
    entry.owner_node = 1;
    return entry;
}

}  // namespace

// Derived from 3rd/beegfs SetXAttrMsg.h + Serialization.h: EntryInfo, plain string,
// CharVector (u32 count + raw bytes), i32 flags. Payload is 64 bytes for the root entry.
TEST(XAttrCodec, SetRequestMatchesDerivedLayout) {
    const std::vector<uint8_t> value{1, 2, 3};
    Writer w;
    write_set_xattr(w, root_entry(), "user.k", value, 0);

    const auto& body = w.buffer();
    ASSERT_EQ(body.size(), 64u);
    ASSERT_EQ(body[0], 1);  // entryType DIRECTORY
    // name at offset 42: len 6, "user.k", NUL
    const std::string name(body.begin() + 42, body.begin() + 53);
    EXPECT_EQ(name, std::string("\x06\0\0\0user.k\0", 11));
    // value: count 3 then bytes
    EXPECT_EQ(body[53], 3);  // value count, then raw bytes
    EXPECT_EQ(body[54], 0);
    EXPECT_EQ(body[55], 0);
    EXPECT_EQ(body[56], 0);
    EXPECT_EQ(body[57], 1);
    EXPECT_EQ(body[58], 2);
    EXPECT_EQ(body[59], 3);
    // flags
    for (int i = 60; i < 64; ++i) EXPECT_EQ(body[i], 0);
}

TEST(XAttrCodec, GetListRemoveRequests) {
    Writer get;
    write_get_xattr(get, root_entry(), "user.k", 61441);
    ASSERT_EQ(get.size(), 42u + 11u + 4u);
    EXPECT_EQ(get.buffer()[53], 0x01);  // 61441 = 0x0000F001 little-endian
    EXPECT_EQ(get.buffer()[54], 0xf0);
    EXPECT_EQ(get.buffer()[55], 0x00);
    EXPECT_EQ(get.buffer()[56], 0x00);

    Writer list;
    write_list_xattr(list, root_entry(), 0);
    EXPECT_EQ(list.size(), 46u);

    Writer remove;
    write_remove_xattr(remove, root_entry(), "user.k");
    EXPECT_EQ(remove.size(), 53u);
    EXPECT_EQ(std::vector<uint8_t>(remove.buffer().begin() + 42, remove.buffer().end()),
              std::vector<uint8_t>(get.buffer().begin() + 42, get.buffer().begin() + 53));
}

TEST(XAttrCodec, ParsesValueResponse) {
    Writer w;
    const std::vector<uint8_t> value{0xde, 0xad, 0x00, 0xbe};
    w.u32(static_cast<uint32_t>(value.size()));
    w.bytes(value);
    w.i32(4);
    w.i32(0);

    Reader r(w.buffer());
    XAttrValueResp out;
    ASSERT_TRUE(parse_xattr_value_resp(r, out));
    EXPECT_EQ(out.value, value);  // embedded NUL preserved
    EXPECT_EQ(out.size, 4);
    EXPECT_EQ(out.result, 0);
}

TEST(XAttrCodec, ParsesErrorValueResponseAndRejectsTruncation) {
    Writer w;
    w.u32(0);
    w.i32(0);
    w.i32(29);  // NOTSUPP
    Reader r(w.buffer());
    XAttrValueResp out;
    ASSERT_TRUE(parse_xattr_value_resp(r, out));
    EXPECT_EQ(out.result, 29);

    for (size_t n = 0; n < w.size(); ++n) {
        Reader cut(w.buffer().data(), n);
        XAttrValueResp ignored;
        EXPECT_FALSE(parse_xattr_value_resp(cut, ignored)) << "prefix " << n;
    }
    Writer huge;
    huge.u32(1000);
    huge.u8(1);
    Reader hr(huge.buffer());
    XAttrValueResp ignored;
    EXPECT_FALSE(parse_xattr_value_resp(hr, ignored));
}

TEST(XAttrCodec, ParsesListResponse) {
    Writer w;
    const std::string names = std::string("user.a\0user.b\0", 14);
    w.u32(8 + 14);
    w.u32(2);
    w.bytes(names);
    w.i32(14);
    w.i32(0);

    Reader r(w.buffer());
    ListXAttrResp out;
    ASSERT_TRUE(parse_list_xattr_resp(r, out));
    ASSERT_EQ(out.names.size(), 2u);
    EXPECT_EQ(out.names[0], "user.a");
    EXPECT_EQ(out.names[1], "user.b");
    EXPECT_EQ(out.size, 14);

    // Error shape: empty list, totalLen still 8.
    Writer empty;
    empty.u32(8);
    empty.u32(0);
    empty.i32(0);
    empty.i32(29);
    Reader er(empty.buffer());
    ASSERT_TRUE(parse_list_xattr_resp(er, out));
    EXPECT_TRUE(out.names.empty());
    EXPECT_EQ(out.result, 29);
}

TEST(XAttrCodec, ListRejectsCardinalityMismatch) {
    Writer w;
    w.u32(8 + 7);  // room for one name
    w.u32(2);      // claims two
    w.bytes(std::string_view("user.a\0", 7));
    w.i32(7);
    w.i32(0);
    Reader r(w.buffer());
    ListXAttrResp out;
    EXPECT_FALSE(parse_list_xattr_resp(r, out));
}
