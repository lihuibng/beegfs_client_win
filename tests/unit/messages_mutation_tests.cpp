#include "support/wire_builders.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace {

using namespace beegfs::protocol;
using namespace beegfs::test;

EntryInfo root_entry() {
    EntryInfo entry;
    entry.entry_type = 1;
    entry.entry_id = "root";
    entry.owner_node = 1;
    return entry;
}

EntryInfo file_entry() {
    EntryInfo entry;
    entry.entry_type = 2;
    entry.parent_id = "root";
    entry.entry_id = "id";
    entry.file_name = "a";
    entry.owner_node = 1;
    return entry;
}

std::vector<uint8_t> root_entry_bytes() {
    Writer writer;
    write_entry_info(writer, root_entry());
    return writer.buffer();
}

}  // namespace

TEST(MkDir, RequestGolden) {
    MkDirRequest request;
    request.mode = 0755;
    request.umask = 022;
    request.parent = root_entry();
    request.name = "d";

    Writer writer;
    write_mk_dir(writer, request);

    std::vector<uint8_t> expected = {
        0x00, 0x00, 0x00, 0x00,  // userID
        0x00, 0x00, 0x00, 0x00,  // groupID
        0xED, 0x01, 0x00, 0x00,  // mode 0755
        0x12, 0x00, 0x00, 0x00,  // umask 022
    };
    const auto entry = root_entry_bytes();
    expected.insert(expected.end(), entry.begin(), entry.end());
    const std::vector<uint8_t> name = {0x01, 0x00, 0x00, 0x00, 'd', 0x00, 0x00, 0x00};
    expected.insert(expected.end(), name.begin(), name.end());
    const std::vector<uint8_t> empty_list = {0x08, 0x00, 0x00, 0x00,
                                             0x00, 0x00, 0x00, 0x00};
    expected.insert(expected.end(), empty_list.begin(), empty_list.end());

    EXPECT_EQ(writer.buffer(), expected);
}

TEST(MkFile, RequestGoldenWithPreferredTargets) {
    MkFileRequest request;
    request.mode = 0644;
    request.umask = 022;
    request.parent = root_entry();
    request.name = "f";
    request.preferred_targets = {1, 2};

    Writer writer;
    write_mk_file(writer, request);

    std::vector<uint8_t> expected = {
        0x00, 0x00, 0x00, 0x00,  // userID
        0x00, 0x00, 0x00, 0x00,  // groupID
        0xA4, 0x01, 0x00, 0x00,  // mode 0644
        0x12, 0x00, 0x00, 0x00,  // umask 022
    };
    const auto entry = root_entry_bytes();
    expected.insert(expected.end(), entry.begin(), entry.end());
    const std::vector<uint8_t> name = {0x01, 0x00, 0x00, 0x00, 'f', 0x00, 0x00, 0x00};
    expected.insert(expected.end(), name.begin(), name.end());
    const std::vector<uint8_t> targets = {0x0C, 0x00, 0x00, 0x00,  // total = 8 + 2*2
                                          0x02, 0x00, 0x00, 0x00,
                                          0x01, 0x00, 0x02, 0x00};
    expected.insert(expected.end(), targets.begin(), targets.end());

    EXPECT_EQ(writer.buffer(), expected);
}

TEST(RmDir, RequestGolden) {
    RmDirRequest request;
    request.parent = root_entry();
    request.name = "d";

    Writer writer;
    write_rm_dir(writer, request);

    std::vector<uint8_t> expected = root_entry_bytes();
    const std::vector<uint8_t> name = {0x01, 0x00, 0x00, 0x00, 'd', 0x00, 0x00, 0x00};
    expected.insert(expected.end(), name.begin(), name.end());
    EXPECT_EQ(writer.buffer(), expected);
}

TEST(UnlinkFile, RequestGolden) {
    UnlinkFileRequest request;
    request.parent = root_entry();
    request.name = "a";

    Writer writer;
    write_unlink_file(writer, request);

    std::vector<uint8_t> expected = root_entry_bytes();
    const std::vector<uint8_t> name = {0x01, 0x00, 0x00, 0x00, 'a', 0x00, 0x00, 0x00};
    expected.insert(expected.end(), name.begin(), name.end());
    EXPECT_EQ(writer.buffer(), expected);
}

TEST(TruncFile, SizePrecedesEntryInfo) {
    TruncFileRequest request;
    request.size = 0x0102030405060708;
    request.entry = file_entry();

    Writer writer;
    write_trunc_file(writer, request);

    const auto& bytes = writer.buffer();
    ASSERT_GE(bytes.size(), 8u);
    const std::vector<uint8_t> size = {0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01};
    EXPECT_EQ(std::vector<uint8_t>(bytes.begin(), bytes.begin() + 8), size);

    Writer entry_writer;
    write_entry_info(entry_writer, request.entry);
    EXPECT_EQ(std::vector<uint8_t>(bytes.begin() + 8, bytes.end()), entry_writer.buffer());
}

TEST(Rename, FieldOrderGolden) {
    RenameRequest request;
    request.entry_type = 2;
    request.from_dir = root_entry();
    request.to_dir = root_entry();
    request.old_name = "a";
    request.new_name = "b";

    Writer writer;
    write_rename(writer, request);

    std::vector<uint8_t> expected = {0x02, 0x00, 0x00, 0x00};
    const auto entry = root_entry_bytes();
    expected.insert(expected.end(), entry.begin(), entry.end());
    expected.insert(expected.end(), entry.begin(), entry.end());
    const std::vector<uint8_t> names = {0x01, 0x00, 0x00, 0x00, 'a', 0x00, 0x00, 0x00,
                                        0x01, 0x00, 0x00, 0x00, 'b', 0x00, 0x00, 0x00};
    expected.insert(expected.end(), names.begin(), names.end());
    EXPECT_EQ(writer.buffer(), expected);
}

TEST(SetAttr, WireOrderIsModeTimeUidGid) {
    SetAttrRequest request;
    request.valid_attribs = kSetAttrMode | kSetAttrModificationTime | kSetAttrUserId;
    request.mode = 0600;
    request.modification_time = 0x0102030405060708;
    request.last_access_time = 0x1112131415161718;
    request.user_id = 1000;
    request.group_id = 100;
    request.entry = file_entry();

    Writer writer;
    write_set_attr(writer, request);

    std::vector<uint8_t> expected = {
        0x0B, 0x00, 0x00, 0x00,  // validAttribs: MODE|USERID|MODIFICATIONTIME
        0x80, 0x01, 0x00, 0x00,  // mode 0600
        0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01,  // mtime
        0x18, 0x17, 0x16, 0x15, 0x14, 0x13, 0x12, 0x11,  // atime
        0xE8, 0x03, 0x00, 0x00,  // uid 1000
        0x64, 0x00, 0x00, 0x00,  // gid 100
    };
    Writer entry_writer;
    write_entry_info(entry_writer, request.entry);
    expected.insert(expected.end(), entry_writer.buffer().begin(), entry_writer.buffer().end());
    EXPECT_EQ(writer.buffer(), expected);
}

TEST(EntryResponse, SuccessCarriesEntryInfo) {
    Writer writer;
    writer.i32(0);
    write_entry_info(writer, file_entry());

    Reader reader(span_of(writer.buffer()));
    int32_t result = -1;
    EntryInfo entry;
    ASSERT_TRUE(parse_entry_resp(reader, result, entry));
    EXPECT_EQ(result, 0);
    EXPECT_EQ(entry.entry_id, "id");
    EXPECT_EQ(reader.remaining(), 0u);
}

TEST(EntryResponse, ErrorWithoutBodyIsAccepted) {
    Writer writer;
    writer.i32(7);

    Reader reader(span_of(writer.buffer()));
    int32_t result = 0;
    EntryInfo entry;
    ASSERT_TRUE(parse_entry_resp(reader, result, entry));
    EXPECT_EQ(result, 7);
}

TEST(EntryResponse, ErrorWithEmptyEntryInfoIsAccepted) {
    Writer writer;
    writer.i32(7);
    write_entry_info(writer, EntryInfo{});

    Reader reader(span_of(writer.buffer()));
    int32_t result = 0;
    EntryInfo entry;
    ASSERT_TRUE(parse_entry_resp(reader, result, entry));
    EXPECT_EQ(result, 7);
}

TEST(EntryResponse, TruncatedResultFails) {
    const std::vector<uint8_t> bytes = {0x00, 0x00};
    Reader reader(span_of(bytes));
    int32_t result = 0;
    EntryInfo entry;
    EXPECT_FALSE(parse_entry_resp(reader, result, entry));
}

TEST(EntryResponse, TruncatedEntryInfoFails) {
    Writer writer;
    writer.i32(0);
    writer.u32(1);
    Reader reader(span_of(writer.buffer()));
    int32_t result = 0;
    EntryInfo entry;
    EXPECT_FALSE(parse_entry_resp(reader, result, entry));
}

TEST(ResultResponse, ParsesResultCode) {
    const std::vector<uint8_t> bytes = {0x07, 0x00, 0x00, 0x00};
    Reader reader(span_of(bytes));
    int32_t result = 0;
    ASSERT_TRUE(parse_result_resp(reader, result));
    EXPECT_EQ(result, 7);

    const std::vector<uint8_t> empty;
    Reader empty_reader(span_of(empty));
    EXPECT_FALSE(parse_result_resp(empty_reader, result));
}

TEST(MkFileWithPattern, RequestAndRaid0PatternLayout) {
    beegfs::protocol::MkFileWithPatternRequest request;
    request.user_id = 1001;
    request.group_id = 1002;
    request.mode = 0644;
    request.umask = 022;
    request.parent.entry_id = "parent-id";
    request.parent.owner_node = 1;
    request.name = "pattern.bin";
    request.chunk_size = 4u << 20;
    request.target_ids = {1};

    beegfs::protocol::Writer writer;
    beegfs::protocol::write_mk_file_with_pattern(writer, request);

    beegfs::protocol::Reader reader(writer.buffer());
    EXPECT_EQ(reader.u32(), 1001u);
    EXPECT_EQ(reader.u32(), 1002u);
    EXPECT_EQ(reader.i32(), 0644);
    EXPECT_EQ(reader.i32(), 022);
    beegfs::protocol::EntryInfo parent;
    ASSERT_TRUE(beegfs::protocol::read_entry_info(reader, parent));
    EXPECT_EQ(parent.entry_id, "parent-id");
    EXPECT_EQ(reader.string4(), "pattern.bin");

    EXPECT_EQ(reader.u32(), 26u);                 // Raid0 total incl. length
    EXPECT_EQ(reader.u32(), 1u | (1u << 24));     // Raid0 | HasNoPoolFlag
    EXPECT_EQ(reader.u32(), 4u << 20);            // chunk size
    EXPECT_EQ(reader.u32(), 1u);                  // defaultNumTargets
    EXPECT_EQ(reader.u32(), 10u);                 // u16 list total
    EXPECT_EQ(reader.u32(), 1u);                  // count
    EXPECT_EQ(reader.u16(), 1);                   // target
    EXPECT_EQ(reader.u8(), 0);                    // RST major
    EXPECT_EQ(reader.u8(), 0);                    // RST minor
    EXPECT_EQ(reader.u16(), 0);                   // cooldown
    EXPECT_EQ(reader.u16(), 0);                   // reserved
    EXPECT_EQ(reader.u16(), 0);                   // policies
    EXPECT_EQ(reader.u32(), 8u);                  // empty u32 vector total
    EXPECT_EQ(reader.u32(), 0u);                  // count
    EXPECT_TRUE(reader.ok());
}
