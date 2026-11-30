#include "support/wire_builders.h"

#include <gtest/gtest.h>

#include <climits>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace {

using namespace beegfs::protocol;
using namespace beegfs::test;

size_t string4_size(size_t length) {
    const size_t raw = 4 + length + 1;
    return raw + (4 - raw % 4) % 4;
}

EntryInfo root_entry() {
    EntryInfo entry;
    entry.entry_type = 1;
    entry.parent_id = "";
    entry.entry_id = "root";
    entry.file_name = "";
    entry.owner_node = 1;
    return entry;
}

EntryInfo file_entry() {
    EntryInfo entry;
    entry.entry_type = 2;
    entry.parent_id = "parent-id";
    entry.entry_id = "entry-id";
    entry.file_name = "hello.txt";
    entry.owner_node = 1;
    return entry;
}

}  // namespace

TEST(EntryInfo, EmptyAllStringsGolden) {
    EntryInfo entry;
    entry.entry_type = 1;
    entry.feature_flags = 0;
    entry.owner_node = 1;

    Writer writer;
    write_entry_info(writer, entry);

    const std::vector<uint8_t> expected = {
        0x01, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00,
        0x01, 0x00, 0x00, 0x00,
        0x00, 0x00,
    };
    ASSERT_EQ(writer.buffer().size(), 38u);
    EXPECT_EQ(writer.buffer(), expected);
}

TEST(EntryInfo, RootGolden) {
    Writer writer;
    write_entry_info(writer, root_entry());
    const std::vector<uint8_t> expected = {
        0x01, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00,
        0x04, 0x00, 0x00, 0x00,
        'r', 'o', 'o', 't',
        0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00,
        0x01, 0x00, 0x00, 0x00,
        0x00, 0x00,
    };
    ASSERT_EQ(writer.buffer().size(), 42u);
    EXPECT_EQ(writer.buffer(), expected);
}

TEST(EntryInfo, StringLengthBuckets) {
    for (size_t length = 0; length <= 7; ++length) {
        EntryInfo entry;
        entry.parent_id = "";
        entry.entry_id = std::string(length, 'e');
        entry.file_name = "";
        entry.owner_node = 7;
        entry.feature_flags = -3;
        entry.entry_type = 2;

        Writer writer;
        write_entry_info(writer, entry);
        EXPECT_EQ(writer.buffer().size(), 30 + string4_size(length)) << "len=" << length;

        Reader reader(span_of(writer.buffer()));
        EntryInfo parsed;
        ASSERT_TRUE(read_entry_info(reader, parsed)) << "len=" << length;
        EXPECT_EQ(parsed.entry_type, 2u);
        EXPECT_EQ(parsed.feature_flags, -3);
        EXPECT_EQ(parsed.entry_id, std::string(length, 'e'));
        EXPECT_EQ(parsed.owner_node, 7u);
        EXPECT_EQ(reader.remaining(), 0u);
    }
}

TEST(EntryInfo, RoundTripAllFields) {
    EntryInfo entry = file_entry();
    entry.feature_flags = INT32_MIN;
    Writer writer;
    write_entry_info(writer, entry);

    Reader reader(span_of(writer.buffer()));
    EntryInfo parsed;
    ASSERT_TRUE(read_entry_info(reader, parsed));
    EXPECT_EQ(parsed.entry_type, entry.entry_type);
    EXPECT_EQ(parsed.feature_flags, entry.feature_flags);
    EXPECT_EQ(parsed.parent_id, entry.parent_id);
    EXPECT_EQ(parsed.entry_id, entry.entry_id);
    EXPECT_EQ(parsed.file_name, entry.file_name);
    EXPECT_EQ(parsed.owner_node, entry.owner_node);
}

TEST(EntryInfo, TruncatedPrefixes) {
    Writer writer;
    write_entry_info(writer, file_entry());
    const std::vector<uint8_t> bytes = writer.buffer();
    for (size_t n = 0; n < bytes.size(); ++n) {
        Reader reader(bytes.data(), n);
        EntryInfo parsed;
        EXPECT_FALSE(read_entry_info(reader, parsed)) << "prefix=" << n;
    }
}

TEST(EntryInfo, NonZeroPaddingAccepted) {
    Writer writer;
    write_entry_info(writer, file_entry());
    std::vector<uint8_t> bytes = writer.buffer();
    bytes[bytes.size() - 1] = 0xAA;
    bytes[bytes.size() - 2] = 0xBB;

    Reader reader(span_of(bytes));
    EntryInfo parsed;
    EXPECT_TRUE(read_entry_info(reader, parsed));
    EXPECT_EQ(parsed.entry_id, "entry-id");
}

TEST(StatData, NetLayout) {
    const Bytes bytes = make_stat_data(6);
    ASSERT_EQ(bytes.size(), 72u);

    Reader reader(span_of(bytes));
    StatData stat;
    ASSERT_TRUE(read_stat_data_net(reader, stat));
    EXPECT_TRUE(reader.ok());
    EXPECT_EQ(reader.remaining(), 0u);
    EXPECT_EQ(stat.flags, 0u);
    EXPECT_EQ(stat.mode, 0644u);
    EXPECT_EQ(stat.num_blocks, 1u);
    EXPECT_EQ(stat.creation_time, 11);
    EXPECT_EQ(stat.last_access_time, 22);
    EXPECT_EQ(stat.modification_time, 33);
    EXPECT_EQ(stat.attrib_change_time, 44);
    EXPECT_EQ(stat.file_size, 6);
    EXPECT_EQ(stat.nlink, 1u);
    EXPECT_EQ(stat.meta_version, 7u);
    EXPECT_EQ(stat.user_id, 1000u);
    EXPECT_EQ(stat.group_id, 1000u);
}

TEST(StatData, TruncatedPrefixes) {
    const Bytes bytes = make_stat_data(6);
    for (size_t n = 0; n < bytes.size(); ++n) {
        Reader reader(bytes.data(), n);
        StatData stat;
        EXPECT_FALSE(read_stat_data_net(reader, stat)) << "prefix=" << n;
    }
}

TEST(StatData, StatRespWithoutParentInfo) {
    Writer writer;
    writer.i32(0);
    writer.bytes(span_of(make_stat_data(6)));
    Reader reader(span_of(writer.buffer()));
    int32_t result = 1;
    StatData stat;
    ASSERT_TRUE(parse_stat_resp(reader, result, stat));
    EXPECT_EQ(result, 0);
    EXPECT_EQ(stat.file_size, 6);
    EXPECT_EQ(reader.remaining(), 0u);
}

TEST(StatData, StatRespWithParentInfo) {
    Writer writer;
    writer.i32(0);
    writer.bytes(span_of(make_stat_data(6)));
    writer.string4("parent-id");
    writer.u32(9);

    Reader reader(span_of(writer.buffer()));
    int32_t result = 1;
    StatData stat;
    ASSERT_TRUE(parse_stat_resp(reader, result, stat, true));
    EXPECT_EQ(result, 0);
    EXPECT_EQ(stat.file_size, 6);
    EXPECT_EQ(reader.remaining(), 0u);
}

TEST(StatData, StatRespTruncatedParentInfo) {
    Writer writer;
    writer.i32(0);
    writer.bytes(span_of(make_stat_data(6)));
    writer.string4("parent-id");
    writer.u32(9);
    std::vector<uint8_t> bytes = writer.buffer();
    bytes.pop_back();

    Reader reader(span_of(bytes));
    int32_t result = 1;
    StatData stat;
    EXPECT_FALSE(parse_stat_resp(reader, result, stat, true));
}

TEST(StatData, StatRespNonZeroResultWithFullBody) {
    Writer writer;
    writer.i32(8);
    writer.bytes(span_of(make_stat_data(6)));
    Reader reader(span_of(writer.buffer()));
    int32_t result = 0;
    StatData stat;
    ASSERT_TRUE(parse_stat_resp(reader, result, stat));
    EXPECT_EQ(result, 8);
    EXPECT_EQ(stat.file_size, 6);
}

TEST(StatData, ResultOnlyErrorBody) {
    Writer writer;
    writer.i32(8);
    Reader reader(span_of(writer.buffer()));
    int32_t result = 0;
    StatData stat;
    ASSERT_TRUE(parse_stat_resp(reader, result, stat));
    EXPECT_EQ(result, 8);
    EXPECT_EQ(stat.file_size, 0);
    EXPECT_EQ(reader.remaining(), 0u);
}

TEST(LookupIntent, UnsupportedResponseFlags) {
    Writer writer;
    writer.i32(1);  // revalidate section, which this client does not request
    writer.i32(0);
    write_entry_info(writer, file_entry());
    Reader reader(span_of(writer.buffer()));
    LookupIntentResp response;
    EXPECT_FALSE(parse_lookup_intent_resp(reader, response));
}

TEST(LookupIntent, RequestGolden) {
    LookupIntentRequest request;
    request.parent = root_entry();
    request.name = "hello.txt";

    Writer writer;
    write_lookup_intent(writer, request);
    Reader reader(span_of(writer.buffer()));
    EXPECT_EQ(reader.i32(), 0);
    EntryInfo parent;
    ASSERT_TRUE(read_entry_info(reader, parent));
    EXPECT_EQ(parent.entry_id, "root");
    EXPECT_EQ(reader.string4(), "hello.txt");
    EXPECT_EQ(reader.remaining(), 0u);
}

TEST(LookupIntent, NameLengthBuckets) {
    for (size_t length = 0; length <= 5; ++length) {
        LookupIntentRequest request;
        request.parent = root_entry();
        request.name = std::string(length, 'n');
        Writer writer;
        write_lookup_intent(writer, request);
        Reader reader(span_of(writer.buffer()));
        EXPECT_EQ(reader.i32(), 0);
        EntryInfo parent;
        EXPECT_TRUE(read_entry_info(reader, parent));
        EXPECT_EQ(reader.string4(), request.name);
        EXPECT_EQ(reader.remaining(), 0u);
    }
}

TEST(LookupIntent, SuccessResponse) {
    Writer writer;
    writer.i32(0);
    writer.i32(0);
    write_entry_info(writer, file_entry());
    Reader reader(span_of(writer.buffer()));
    LookupIntentResp response;
    ASSERT_TRUE(parse_lookup_intent_resp(reader, response));
    EXPECT_EQ(response.result, 0);
    EXPECT_TRUE(response.has_entry);
    EXPECT_EQ(response.entry.entry_id, "entry-id");
    EXPECT_EQ(response.entry.file_name, "hello.txt");
    EXPECT_EQ(reader.remaining(), 0u);
}

TEST(LookupIntent, ErrorResponseWithoutEntry) {
    Writer writer;
    writer.i32(0);
    writer.i32(8);
    Reader reader(span_of(writer.buffer()));
    LookupIntentResp response;
    ASSERT_TRUE(parse_lookup_intent_resp(reader, response));
    EXPECT_EQ(response.result, 8);
    EXPECT_FALSE(response.has_entry);
    EXPECT_EQ(reader.remaining(), 0u);
}

TEST(LookupIntent, TruncatedSuccessResponse) {
    Writer writer;
    writer.i32(0);
    writer.i32(0);
    write_entry_info(writer, file_entry());
    const std::vector<uint8_t> bytes = writer.buffer();
    for (size_t n = 0; n < bytes.size(); ++n) {
        Reader reader(bytes.data(), n);
        LookupIntentResp response;
        EXPECT_FALSE(parse_lookup_intent_resp(reader, response)) << "prefix=" << n;
    }
}

TEST(ListDir, RequestGolden) {
    ListDirRequest request;
    request.server_offset = 0;
    request.limit = 100;
    request.dir = root_entry();
    request.filter_dots = true;

    Writer writer;
    write_list_dir(writer, request);
    Reader reader(span_of(writer.buffer()));
    EXPECT_EQ(reader.i64(), 0);
    EXPECT_EQ(reader.u32(), 100u);
    EntryInfo dir;
    ASSERT_TRUE(read_entry_info(reader, dir));
    EXPECT_EQ(dir.entry_id, "root");
    EXPECT_EQ(reader.u8(), 1);
    EXPECT_EQ(reader.remaining(), 0u);

    request.filter_dots = false;
    Writer second;
    write_list_dir(second, request);
    Reader second_reader(span_of(second.buffer()));
    second_reader.i64();
    second_reader.u32();
    EntryInfo second_dir;
    read_entry_info(second_reader, second_dir);
    EXPECT_EQ(second_reader.u8(), 0);
}

TEST(ListDir, EmptyPage) {
    const Bytes bytes = make_list_dir_resp(-1, {}, 0, {}, {}, {});
    Reader reader(span_of(bytes));
    ListDirResp response;
    ASSERT_TRUE(parse_list_dir_resp(reader, response));
    EXPECT_EQ(response.new_offset, -1);
    EXPECT_TRUE(response.offsets.empty());
    EXPECT_EQ(response.result, 0);
    EXPECT_TRUE(response.types.empty());
    EXPECT_TRUE(response.ids.empty());
    EXPECT_TRUE(response.names.empty());
}

TEST(ListDir, MultipleEntries) {
    const Bytes bytes =
        make_list_dir_resp(1234, {10, 20}, 0, {2, 1}, {"id-a", "id-b"}, {"a.txt", "b"});
    Reader reader(span_of(bytes));
    ListDirResp response;
    ASSERT_TRUE(parse_list_dir_resp(reader, response));
    EXPECT_EQ(response.new_offset, 1234);
    ASSERT_EQ(response.offsets.size(), 2u);
    EXPECT_EQ(response.offsets[0], 10);
    EXPECT_EQ(response.offsets[1], 20);
    ASSERT_EQ(response.types.size(), 2u);
    EXPECT_EQ(response.types[0], 2);
    EXPECT_EQ(response.types[1], 1);
    ASSERT_EQ(response.ids.size(), 2u);
    EXPECT_EQ(response.ids[0], "id-a");
    EXPECT_EQ(response.ids[1], "id-b");
    ASSERT_EQ(response.names.size(), 2u);
    EXPECT_EQ(response.names[0], "a.txt");
    EXPECT_EQ(response.names[1], "b");
}

TEST(ListDir, NonZeroResultWithEmptyLists) {
    const Bytes bytes = make_list_dir_resp(0, {}, 8, {}, {}, {});
    Reader reader(span_of(bytes));
    ListDirResp response;
    ASSERT_TRUE(parse_list_dir_resp(reader, response));
    EXPECT_EQ(response.result, 8);
    EXPECT_TRUE(response.names.empty());
}

TEST(ListDir, TruncatedPrefixes) {
    const Bytes bytes =
        make_list_dir_resp(1, {10}, 0, {2}, {"id"}, {"name"});
    for (size_t n = 0; n < bytes.size(); ++n) {
        Reader reader(bytes.data(), n);
        ListDirResp response;
        EXPECT_FALSE(parse_list_dir_resp(reader, response)) << "prefix=" << n;
    }
}

TEST(ListDir, CardinalityMismatch) {
    const Bytes bytes =
        make_list_dir_resp(0, {1}, 0, {2, 1}, {"id1"}, {"name1"});
    Reader reader(span_of(bytes));
    ListDirResp response;
    EXPECT_FALSE(parse_list_dir_resp(reader, response));
}

TEST(ListDir, OffsetExtremes) {
    for (int64_t offset : {INT64_MIN, INT64_MAX}) {
        const Bytes bytes = make_list_dir_resp(offset, {}, 0, {}, {}, {});
        Reader reader(span_of(bytes));
        ListDirResp response;
        ASSERT_TRUE(parse_list_dir_resp(reader, response));
        EXPECT_EQ(response.new_offset, offset);
    }
}

TEST(ListDir, SequenceTotalTooSmall) {
    Writer writer;
    writer.i64(0);
    writer.u32(0);  // offsets total
    Reader reader(span_of(writer.buffer()));
    ListDirResp response;
    EXPECT_FALSE(parse_list_dir_resp(reader, response));
}

TEST(ListDir, SequenceTotalBeyondBuffer) {
    Writer writer;
    writer.i64(0);
    writer.u32(100);  // offsets total
    writer.u32(0);
    Reader reader(span_of(writer.buffer()));
    ListDirResp response;
    EXPECT_FALSE(parse_list_dir_resp(reader, response));
}

TEST(ListDir, CountBeyondElements) {
    Writer writer;
    writer.i64(0);
    writer.u32(12);  // offsets total
    writer.u32(1);   // one i64 promised, no bytes
    Reader reader(span_of(writer.buffer()));
    ListDirResp response;
    EXPECT_FALSE(parse_list_dir_resp(reader, response));
}
