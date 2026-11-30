#include "support/wire_builders.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace {

using namespace beegfs::protocol;
using namespace beegfs::test;

EntryInfo file_entry() {
    EntryInfo entry;
    entry.entry_type = 2;
    entry.parent_id = "parent-id";
    entry.entry_id = "entry-id";
    entry.file_name = "hello.txt";
    entry.owner_node = 1;
    return entry;
}

Bytes make_open_response(int32_t result, const std::string& handle, const Bytes& path_info,
                         const Bytes& pattern, uint32_t version, int file_state = -1) {
    Writer writer;
    writer.i32(result);
    writer.string4(handle);
    writer.bytes(span_of(path_info));
    writer.bytes(span_of(pattern));
    writer.u32(version);
    if (file_state >= 0) writer.u8(static_cast<uint8_t>(file_state));
    return writer.buffer();
}

}  // namespace

TEST(StripePattern, Raid0WithPoolGolden) {
    const Bytes bytes = make_raid0_pattern(524288, {1});
    ASSERT_EQ(bytes.size(), 28u);
    Reader reader(span_of(bytes));
    StripePattern pattern;
    ASSERT_TRUE(read_stripe_pattern(reader, pattern));
    EXPECT_EQ(reader.remaining(), 0u);
    EXPECT_EQ(pattern.type, 1u);
    EXPECT_EQ(pattern.chunk_size, 524288u);
    EXPECT_EQ(pattern.pool_id, 1);
    EXPECT_EQ(pattern.default_num_targets, 4u);
    ASSERT_EQ(pattern.target_ids.size(), 1u);
    EXPECT_EQ(pattern.target_ids[0], 1);
}

TEST(StripePattern, Raid0WithoutPool) {
    const Bytes bytes = make_raid0_pattern(65536, {1, 2}, 0, 0, false);
    Reader reader(span_of(bytes));
    StripePattern pattern;
    ASSERT_TRUE(read_stripe_pattern(reader, pattern));
    EXPECT_EQ(pattern.type, 1u);
    EXPECT_EQ(pattern.chunk_size, 65536u);
    EXPECT_EQ(pattern.pool_id, 0);
    EXPECT_EQ(pattern.target_ids.size(), 2u);
}

TEST(StripePattern, Raid10NeedsTwoListsAndBuddyMirrorDecodesGroupIds) {
    {  // A Raid0-shaped body labelled Raid10 is missing the mirror list.
        const Bytes bytes = make_raid0_pattern(65536, {1}, 4, 1, true, 2);
        Reader reader(span_of(bytes));
        StripePattern pattern;
        EXPECT_FALSE(read_stripe_pattern(reader, pattern));
    }
    {  // BuddyMirror carries one list of buddy group IDs (not storage targets).
        const Bytes bytes = make_raid0_pattern(65536, {1}, 4, 1, true, 3);
        Reader reader(span_of(bytes));
        StripePattern pattern;
        ASSERT_TRUE(read_stripe_pattern(reader, pattern));
        EXPECT_EQ(pattern.type, 3u);
        EXPECT_EQ(pattern.target_ids, (std::vector<uint16_t>{1}));
        EXPECT_TRUE(pattern.mirror_target_ids.empty());
        EXPECT_EQ(reader.remaining(), 0u);
    }
}

TEST(StripePattern, TruncatedPrefixes) {
    const Bytes bytes = make_raid0_pattern(65536, {1});
    for (size_t n = 0; n < bytes.size(); ++n) {
        Reader reader(bytes.data(), n);
        StripePattern pattern;
        EXPECT_FALSE(read_stripe_pattern(reader, pattern)) << "prefix=" << n;
    }
}

TEST(StripePattern, TotalTooSmall) {
    Writer writer;
    writer.u32(3);
    Reader reader(span_of(writer.buffer()));
    StripePattern pattern;
    EXPECT_FALSE(read_stripe_pattern(reader, pattern));
}

TEST(StripePattern, RejectsUnknownTypeAndChunkBelowFloor) {
    const Bytes unknown = make_raid0_pattern(65536, {1}, 4, 1, true, 4);
    Reader unknown_reader(span_of(unknown));
    StripePattern pattern;
    EXPECT_FALSE(read_stripe_pattern(unknown_reader, pattern));

    const Bytes small = make_raid0_pattern(65535, {1});
    Reader small_reader(span_of(small));
    EXPECT_FALSE(read_stripe_pattern(small_reader, pattern));
}

TEST(StripePattern, TotalBeyondBuffer) {
    Writer writer;
    writer.u32(100);
    writer.u32(1);
    Reader reader(span_of(writer.buffer()));
    StripePattern pattern;
    EXPECT_FALSE(read_stripe_pattern(reader, pattern));
}

TEST(StripePattern, TotalExactlyLengthField) {
    Writer writer;
    writer.u32(4);
    Reader reader(span_of(writer.buffer()));
    StripePattern pattern;
    EXPECT_FALSE(read_stripe_pattern(reader, pattern));
}

TEST(StripePattern, TargetCountBeyondData) {
    Writer writer;
    writer.u32(28);
    writer.u32(1);
    writer.u32(65536);
    writer.u16(1);
    writer.u32(4);
    writer.u32(10);
    writer.u32(2);  // promises two targets
    writer.u16(1);
    Reader reader(span_of(writer.buffer()));
    StripePattern pattern;
    EXPECT_FALSE(read_stripe_pattern(reader, pattern));
}

TEST(PathInfo, FlagsZero) {
    const Bytes bytes = make_path_info(0);
    Reader reader(span_of(bytes));
    PathInfo path;
    ASSERT_TRUE(read_path_info(reader, path));
    EXPECT_EQ(path.flags, 0);
    EXPECT_EQ(path.orig_uid, 0u);
    EXPECT_TRUE(path.orig_parent_id.empty());
    EXPECT_EQ(reader.remaining(), 0u);
}

TEST(PathInfo, FlagsOrig) {
    const Bytes bytes = make_path_info(1, 42, "orig-parent");
    Reader reader(span_of(bytes));
    PathInfo path;
    ASSERT_TRUE(read_path_info(reader, path));
    EXPECT_EQ(path.flags, 1);
    EXPECT_EQ(path.orig_uid, 42u);
    EXPECT_EQ(path.orig_parent_id, "orig-parent");
    EXPECT_EQ(reader.remaining(), 0u);
}

TEST(PathInfo, FlagsWithoutOrigDoNotConsumeExtra) {
    for (int32_t flags : {2, 4, 5, 7}) {
        const Bytes bytes = make_path_info(flags);
        Reader reader(span_of(bytes));
        PathInfo path;
        ASSERT_TRUE(read_path_info(reader, path));
        EXPECT_EQ(path.flags, flags);
        EXPECT_TRUE(path.orig_parent_id.empty());
        EXPECT_EQ(reader.remaining(), 0u);
    }
}

TEST(PathInfo, TruncatedOrig) {
    std::vector<uint8_t> bytes = make_path_info(1, 42, "orig-parent");
    bytes.pop_back();
    Reader reader(span_of(bytes));
    PathInfo path;
    EXPECT_FALSE(read_path_info(reader, path));
}

TEST(OpenFile, RequestGolden) {
    OpenFileRequest request;
    request.client_id = 1000;
    request.access_flags = kAccessRead;
    request.file = file_entry();

    Writer writer;
    write_open_file(writer, request);
    Reader reader(span_of(writer.buffer()));
    EXPECT_EQ(reader.u32(), 1000u);
    EXPECT_EQ(reader.u32(), kAccessRead);
    EntryInfo entry;
    ASSERT_TRUE(read_entry_info(reader, entry));
    EXPECT_EQ(entry.entry_id, "entry-id");
    EXPECT_EQ(entry.file_name, "hello.txt");
    EXPECT_EQ(reader.remaining(), 0u);
}

TEST(OpenFile, ResponseWithoutOrigPath) {
    const Bytes pattern = make_raid0_pattern(524288, {1});
    const Bytes bytes = make_open_response(0, "handle", make_path_info(0), pattern, 3);
    Reader reader(span_of(bytes));
    OpenFileResp response;
    ASSERT_TRUE(parse_open_file_resp(reader, 0, response));
    EXPECT_EQ(response.result, 0);
    EXPECT_EQ(response.file_handle, "handle");
    EXPECT_EQ(response.path.flags, 0);
    EXPECT_EQ(response.pattern.chunk_size, 524288u);
    EXPECT_EQ(response.file_version, 3u);
    EXPECT_EQ(response.file_state, 0);
    EXPECT_EQ(reader.remaining(), 0u);
}

TEST(OpenFile, ResponseWithOrigPathAndFileState) {
    const Bytes pattern = make_raid0_pattern(65536, {1, 2});
    const Bytes bytes =
        make_open_response(0, "H#1", make_path_info(1, 7, "orig-parent"), pattern, 4, 5);
    Reader reader(span_of(bytes));
    OpenFileResp response;
    ASSERT_TRUE(parse_open_file_resp(reader, 1, response));
    EXPECT_EQ(response.path.flags, 1);
    EXPECT_EQ(response.path.orig_uid, 7u);
    EXPECT_EQ(response.path.orig_parent_id, "orig-parent");
    EXPECT_EQ(response.file_state, 5);
    EXPECT_EQ(response.pattern.target_ids.size(), 2u);
}

TEST(OpenFile, CompatZeroLeavesTrailingFileStateUnconsumed) {
    const Bytes pattern = make_raid0_pattern(65536, {1});
    Bytes bytes = make_open_response(0, "h", make_path_info(0), pattern, 0);
    bytes.push_back(0xAA);  // fileState present but compat flag says absent

    Reader reader(span_of(bytes));
    OpenFileResp response;
    ASSERT_TRUE(parse_open_file_resp(reader, 0, response));
    EXPECT_EQ(response.file_state, 0);
    EXPECT_EQ(reader.remaining(), 1u);
}

TEST(OpenFile, NonZeroResultWithFullBody) {
    const Bytes pattern = make_raid0_pattern(65536, {1});
    const Bytes bytes = make_open_response(8, "", make_path_info(0), pattern, 0);
    Reader reader(span_of(bytes));
    OpenFileResp response;
    ASSERT_TRUE(parse_open_file_resp(reader, 0, response));
    EXPECT_EQ(response.result, 8);
}

TEST(OpenFile, ResultOnlyErrorBody) {
    Writer writer;
    writer.i32(8);
    Reader reader(span_of(writer.buffer()));
    OpenFileResp response;
    ASSERT_TRUE(parse_open_file_resp(reader, 0, response));
    EXPECT_EQ(response.result, 8);
    EXPECT_TRUE(response.file_handle.empty());
    EXPECT_EQ(reader.remaining(), 0u);
}

TEST(OpenFile, TruncatedPrefixes) {
    const Bytes pattern = make_raid0_pattern(65536, {1});
    const Bytes bytes = make_open_response(0, "handle", make_path_info(1, 0, "p"), pattern, 0);
    for (size_t n = 0; n < bytes.size(); ++n) {
        Reader reader(bytes.data(), n);
        OpenFileResp response;
        EXPECT_FALSE(parse_open_file_resp(reader, 0, response)) << "prefix=" << n;
    }
}

TEST(CloseFile, RequestGolden) {
    CloseFileRequest request;
    request.client_id = 1000;
    request.file_handle = "H#1";
    request.file = file_entry();
    request.max_used_node_index = -1;

    Writer writer;
    write_close_file(writer, request);
    Reader reader(span_of(writer.buffer()));
    EXPECT_EQ(reader.u32(), 1000u);
    EXPECT_EQ(reader.string4(), "H#1");
    EntryInfo entry;
    ASSERT_TRUE(read_entry_info(reader, entry));
    EXPECT_EQ(entry.entry_id, "entry-id");
    EXPECT_EQ(reader.i32(), -1);
    EXPECT_EQ(reader.remaining(), 0u);
}

TEST(CloseFile, Response) {
    Writer writer;
    writer.i32(8);
    Reader reader(span_of(writer.buffer()));
    int32_t result = 0;
    ASSERT_TRUE(parse_close_file_resp(reader, result));
    EXPECT_EQ(result, 8);

    Reader empty(nullptr, 0);
    EXPECT_FALSE(parse_close_file_resp(empty, result));
}

TEST(ReadLocalFile, RequestWithOrigPath) {
    ReadLocalFileRequest request;
    request.offset = 10;
    request.count = 20;
    request.access_flags = kAccessRead;
    request.file_handle = "H#1";
    request.client_id = 1000;
    request.path.flags = 1;
    request.path.orig_uid = 42;
    request.path.orig_parent_id = "parent";
    request.target_id = 1;

    Writer writer;
    write_read_local_file(writer, request);
    Reader reader(span_of(writer.buffer()));
    EXPECT_EQ(reader.i64(), 10);
    EXPECT_EQ(reader.i64(), 20);
    EXPECT_EQ(reader.u32(), kAccessRead);
    EXPECT_EQ(reader.string4(), "H#1");
    EXPECT_EQ(reader.u32(), 1000u);
    EXPECT_EQ(reader.i32(), 1);
    EXPECT_EQ(reader.u32(), 42u);
    EXPECT_EQ(reader.string4(), "parent");
    EXPECT_EQ(reader.u16(), 1);
    EXPECT_EQ(reader.remaining(), 0u);
}

TEST(ReadLocalFile, RequestWithoutOrigPath) {
    ReadLocalFileRequest request;
    request.offset = -1;
    request.count = -2;
    request.file_handle = "";
    request.client_id = 1000;
    request.path.flags = 0;
    request.target_id = 65535;

    Writer writer;
    write_read_local_file(writer, request);
    Reader reader(span_of(writer.buffer()));
    EXPECT_EQ(reader.i64(), -1);
    EXPECT_EQ(reader.i64(), -2);
    EXPECT_EQ(reader.u32(), kAccessRead);
    EXPECT_EQ(reader.string4(), "");
    EXPECT_EQ(reader.u32(), 1000u);
    EXPECT_EQ(reader.i32(), 0);
    EXPECT_EQ(reader.u16(), 65535);
    EXPECT_EQ(reader.remaining(), 0u);
}

TEST(WriteLocalFile, RequestGolden) {
    WriteLocalFileRequest request;
    request.offset = 0x0000000100000008;
    request.count = 3;
    request.access_flags = kAccessWrite;
    request.file_handle = "H";
    request.client_id = 1000;
    request.target_id = 7;

    Writer writer;
    write_write_local_file(writer, request);

    const std::vector<uint8_t> expected = {
        0x08, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,  // offset
        0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,  // count
        0x02, 0x00, 0x00, 0x00,                          // accessFlags
        0x01, 0x00, 0x00, 0x00, 'H', 0x00, 0x00, 0x00,   // fileHandleID
        0xE8, 0x03, 0x00, 0x00,                          // clientNumID
        0x00, 0x00, 0x00, 0x00,                          // PathInfo flags
        0x07, 0x00,                                      // targetID
    };
    EXPECT_EQ(writer.buffer(), expected);
}

TEST(WriteLocalFile, PathInfoWithOriginalParent) {
    WriteLocalFileRequest request;
    request.file_handle = "H";
    request.path.flags = 1;
    request.path.orig_uid = 42;
    request.path.orig_parent_id = "p";
    request.target_id = 2;

    Writer writer;
    write_write_local_file(writer, request);
    Reader reader(span_of(writer.buffer()));
    EXPECT_EQ(reader.i64(), 0);
    EXPECT_EQ(reader.i64(), 0);
    EXPECT_EQ(reader.u32(), kAccessWrite);
    EXPECT_EQ(reader.string4(), "H");
    EXPECT_EQ(reader.u32(), 1000u);
    EXPECT_EQ(reader.i32(), 1);
    EXPECT_EQ(reader.u32(), 42u);
    EXPECT_EQ(reader.string4(), "p");
    EXPECT_EQ(reader.u16(), 2);
    EXPECT_EQ(reader.remaining(), 0u);
}

TEST(WriteLocalFile, HeaderCarriesTargetId) {
    Writer body;
    const auto message = make_message(msg_id::WriteLocalFile, body, 0, 0, 0, 0, 9);
    Reader reader(span_of(message));
    Header header;
    ASSERT_TRUE(read_header(reader, header));
    EXPECT_EQ(header.type, msg_id::WriteLocalFile);
    EXPECT_EQ(header.target_id, 9);
}

TEST(FSyncLocalFile, RequestGolden) {
    FSyncLocalFileRequest request;
    request.session_id = 1000;
    request.file_handle = "H";
    request.target_id = 7;

    Writer writer;
    write_fsync_local_file(writer, request);
    const std::vector<uint8_t> expected = {
        0xE8, 0x03, 0x00, 0x00,                          // sessionID
        0x01, 0x00, 0x00, 0x00, 'H', 0x00, 0x00, 0x00,   // fileHandleID
        0x07, 0x00,                                      // targetID
    };
    EXPECT_EQ(writer.buffer(), expected);
}

TEST(WriteLocalFile, ParsesSignedResult) {
    Writer writer;
    writer.i64(-25);
    Reader reader(span_of(writer.buffer()));
    int64_t result = 0;
    ASSERT_TRUE(parse_i64_result(reader, result));
    EXPECT_EQ(result, -25);

    const std::vector<uint8_t> bytes = {0x01};
    Reader truncated(span_of(bytes));
    EXPECT_FALSE(parse_i64_result(truncated, result));
}
TEST(StatStoragePath, RequestAndResponseLayout) {
    Writer request;
    write_stat_storage_path(request, 7);
    EXPECT_EQ(request.buffer(), (std::vector<uint8_t>{0x07, 0x00}));

    Writer body;
    body.i32(0);
    body.i64(1000);
    body.i64(250);
    body.i64(500);
    body.i64(400);
    Reader reader(span_of(body.buffer()));
    StatStoragePathResp resp;
    ASSERT_TRUE(parse_stat_storage_path_resp(reader, resp));
    EXPECT_EQ(resp.result, 0);
    EXPECT_EQ(resp.size_total, 1000);
    EXPECT_EQ(resp.size_free, 250);
    EXPECT_EQ(resp.inodes_total, 500);
    EXPECT_EQ(resp.inodes_free, 400);
    EXPECT_EQ(reader.remaining(), 0u);

    body.i32(0);
    body.i64(1000);
    EXPECT_FALSE(parse_stat_storage_path_resp(reader, resp));
}

TEST(FileVersion, EntryOnlyAndVersionResponse) {
    const EntryInfo entry = file_entry();
    Writer request;
    write_entry_only(request, entry);
    Writer expected;
    write_entry_info(expected, entry);
    EXPECT_EQ(request.buffer(), expected.buffer());

    Writer body;
    body.i32(0);
    body.u32(42);
    Reader reader(span_of(body.buffer()));
    int32_t result = -1;
    uint32_t version = 0;
    ASSERT_TRUE(parse_get_file_version_resp(reader, result, version));
    EXPECT_EQ(result, 0);
    EXPECT_EQ(version, 42u);
    EXPECT_EQ(reader.remaining(), 0u);

    const std::vector<uint8_t> truncated = {0x00};
    Reader bad(span_of(truncated));
    EXPECT_FALSE(parse_get_file_version_resp(bad, result, version));
}
