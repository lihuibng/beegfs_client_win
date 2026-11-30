// Golden-byte tests for the management-side codecs decoded from the BeeGFS 8.4 C++ serializers:
// FLockRange/FLockAppend/LockGranted, GetStoragePools, and GetQuotaInfo.

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <vector>

#include "beegfs/protocol/byte_io.h"
#include "beegfs/protocol/messages.h"

namespace beegfs::protocol {
namespace {

EntryInfo sample_entry() {
    EntryInfo entry;
    entry.entry_type = 2;
    entry.parent_id = "p";
    entry.entry_id = "e";
    entry.file_name = "f";
    entry.owner_node = 9;
    return entry;
}

void write_u16_set(Writer& w, const std::vector<uint16_t>& values) {
    w.u32(static_cast<uint32_t>(8 + values.size() * 2));
    w.u32(static_cast<uint32_t>(values.size()));
    for (const uint16_t value : values) w.u16(value);
}

void write_empty_capacity_pools(Writer& w) {
    w.u32(8);  // capacity pools: totalLen, count
    w.u32(0);
    w.u32(8);  // targets grouped by node: totalLen, count
    w.u32(0);
    w.u32(0);  // target -> node map: count only
    w.u32(8);  // buddy capacity pools: totalLen, count
    w.u32(0);
}

TEST(LockMessages, FlockRangeFieldOrder) {
    Writer w;
    write_flock_range(w, 1000, 4096, 8191, 7, kEntryLockExclusive | kEntryLockNowait,
                      sample_entry(), "handle-1", "ack-1");
    Reader r(w.buffer());
    EXPECT_EQ(r.u32(), 1000u);
    EXPECT_EQ(r.u64(), 4096u);
    EXPECT_EQ(r.u64(), 8191u);
    EXPECT_EQ(r.i32(), 7);
    EXPECT_EQ(r.i32(), kEntryLockExclusive | kEntryLockNowait);
    EntryInfo entry;
    ASSERT_TRUE(read_entry_info(r, entry));
    EXPECT_EQ(entry.entry_id, "e");
    EXPECT_EQ(r.string4(), "handle-1");
    EXPECT_EQ(r.string4(), "ack-1");
    EXPECT_TRUE(r.ok());
    EXPECT_EQ(r.remaining(), 0u);
}

TEST(LockMessages, FlockAppendFieldOrder) {
    Writer w;
    write_flock_append(w, 1000, 42, 7, kEntryLockShared, sample_entry(), "handle-1", "ack-2");
    Reader r(w.buffer());
    EXPECT_EQ(r.u32(), 1000u);
    EXPECT_EQ(r.i64(), 42);
    EXPECT_EQ(r.i32(), 7);
    EXPECT_EQ(r.i32(), kEntryLockShared);
    EntryInfo entry;
    ASSERT_TRUE(read_entry_info(r, entry));
    EXPECT_EQ(entry.entry_id, "e");
    EXPECT_EQ(r.string4(), "handle-1");
    EXPECT_EQ(r.string4(), "ack-2");
    EXPECT_EQ(r.remaining(), 0u);
}

TEST(LockMessages, LockGrantedDecodesUdpNotification) {
    Writer w;
    w.string4("lock-ack-1");
    w.string4("meta-ack-1");
    w.u32(42);
    Reader r(w.buffer());
    LockGranted granted;
    ASSERT_TRUE(parse_lock_granted(r, granted));
    EXPECT_EQ(granted.lock_ack_id, "lock-ack-1");
    EXPECT_EQ(granted.ack_id, "meta-ack-1");
    EXPECT_EQ(granted.granter_node_id, 42u);
    EXPECT_EQ(r.remaining(), 0u);

    Reader truncated(w.buffer().data(), w.size() - 1);
    EXPECT_FALSE(parse_lock_granted(truncated, granted));
}

TEST(LockMessages, AckIsPlainString) {
    Writer w;
    write_ack(w, "ack-1");
    ASSERT_EQ(w.size(), 10u);  // u32 len + 5 bytes + NUL
    Reader r(w.buffer());
    EXPECT_EQ(r.cstr(), "ack-1");
    EXPECT_EQ(r.remaining(), 0u);
}

std::vector<uint8_t> storage_pools_response() {
    Writer pool1;
    pool1.u16(3);
    pool1.cstr("pool-a");
    write_u16_set(pool1, {1, 2});
    write_u16_set(pool1, {});
    write_empty_capacity_pools(pool1);

    Writer pool2;
    pool2.u16(4);
    pool2.cstr("");
    write_u16_set(pool2, {});
    write_u16_set(pool2, {7});
    write_empty_capacity_pools(pool2);

    Writer w;
    w.u32(static_cast<uint32_t>(8 + pool1.size() + pool2.size()));
    w.u32(2);
    w.bytes(pool1.buffer());
    w.bytes(pool2.buffer());
    return w.buffer();
}

TEST(StoragePools, ParsesPoolsAndSkipsCapacityDetails) {
    const std::vector<uint8_t> bytes = storage_pools_response();
    Reader r(bytes);
    std::vector<StoragePoolInfo> pools;
    ASSERT_TRUE(parse_storage_pools_resp(r, pools));
    ASSERT_EQ(pools.size(), 2u);
    EXPECT_EQ(pools[0].id, 3);
    EXPECT_EQ(pools[0].description, "pool-a");
    EXPECT_EQ(pools[0].targets, (std::vector<uint16_t>{1, 2}));
    EXPECT_TRUE(pools[0].buddy_groups.empty());
    EXPECT_EQ(pools[1].id, 4);
    EXPECT_TRUE(pools[1].description.empty());
    EXPECT_TRUE(pools[1].targets.empty());
    EXPECT_EQ(pools[1].buddy_groups, (std::vector<uint16_t>{7}));
    EXPECT_EQ(r.remaining(), 0u);
}

TEST(StoragePools, RejectsTruncatedAndBadLengths) {
    const std::vector<uint8_t> bytes = storage_pools_response();
    std::vector<StoragePoolInfo> pools;
    for (size_t cut = 0; cut < bytes.size(); cut += 3) {
        Reader r(bytes.data(), cut);
        EXPECT_FALSE(parse_storage_pools_resp(r, pools)) << "cut=" << cut;
    }
    Reader r(bytes.data(), bytes.size() - 1);
    EXPECT_FALSE(parse_storage_pools_resp(r, pools));

    std::vector<uint8_t> bad = bytes;
    bad[0] = static_cast<uint8_t>(bad[0] + 1);  // outer totalLen no longer matches
    Reader bad_reader(bad);
    EXPECT_FALSE(parse_storage_pools_resp(bad_reader, pools));
}

TEST(QuotaMessages, RequestsMatchSourceFieldOrder) {
    QuotaQuery all;
    all.query = QuotaQueryType::AllId;
    all.type = QuotaDataType::User;
    all.pool_id = 2;
    Writer w;
    write_get_quota_info(w, all);
    Reader r(w.buffer());
    EXPECT_EQ(r.i32(), 4);
    EXPECT_EQ(r.i32(), 1);
    EXPECT_EQ(r.u32(), 0u);  // targetSelection
    EXPECT_EQ(r.u16(), 0);
    EXPECT_EQ(r.u16(), 2);
    EXPECT_EQ(r.remaining(), 0u);

    QuotaQuery single;
    single.query = QuotaQueryType::SingleId;
    single.id_start = 5;
    Writer w2;
    write_get_quota_info(w2, single);
    Reader r2(w2.buffer());
    EXPECT_EQ(r2.i32(), 1);
    EXPECT_EQ(r2.i32(), 1);
    EXPECT_EQ(r2.u32(), 5u);
    EXPECT_EQ(r2.u32(), 0u);
    EXPECT_EQ(r2.u16(), 0);
    EXPECT_EQ(r2.u16(), 0);

    QuotaQuery list;
    list.query = QuotaQueryType::IdList;
    list.ids = {7, 9};
    Writer w3;
    write_get_quota_info(w3, list);
    Reader r3(w3.buffer());
    EXPECT_EQ(r3.i32(), 3);
    EXPECT_EQ(r3.i32(), 1);
    EXPECT_EQ(r3.u32(), 16u);  // list totalLen includes itself: 8 + 2 * 4
    EXPECT_EQ(r3.u32(), 2u);
    EXPECT_EQ(r3.u32(), 7u);
    EXPECT_EQ(r3.u32(), 9u);
    EXPECT_EQ(r3.u32(), 0u);
    EXPECT_EQ(r3.u16(), 0);
    EXPECT_EQ(r3.u16(), 0);
    EXPECT_EQ(r3.remaining(), 0u);
}

TEST(QuotaMessages, ResponseOmitsListTotalLen) {
    Writer w;
    w.u32(1);  // inode support: all block devices
    w.u32(2);  // count, no totalLen
    w.u64(1ull << 40);
    w.u64(100);
    w.u32(1001);
    w.i32(1);
    w.u8(1);
    w.u64(0);
    w.u64(5);
    w.u32(1002);
    w.i32(2);
    w.u8(0);

    Reader r(w.buffer());
    QuotaInfo info;
    ASSERT_TRUE(parse_get_quota_info_resp(r, info));
    EXPECT_EQ(info.inode_support, 1u);
    ASSERT_EQ(info.entries.size(), 2u);
    EXPECT_EQ(info.entries[0].size, 1ull << 40);
    EXPECT_EQ(info.entries[0].inodes, 100u);
    EXPECT_EQ(info.entries[0].id, 1001u);
    EXPECT_EQ(info.entries[0].type, QuotaDataType::User);
    EXPECT_TRUE(info.entries[0].valid);
    EXPECT_EQ(info.entries[1].type, QuotaDataType::Group);
    EXPECT_FALSE(info.entries[1].valid);
    EXPECT_EQ(r.remaining(), 0u);

    Reader truncated(w.buffer().data(), w.size() - 1);
    EXPECT_FALSE(parse_get_quota_info_resp(truncated, info));

    Writer huge;
    huge.u32(0);
    huge.u32(0xFFFFFFFFu);
    Reader huge_reader(huge.buffer());
    EXPECT_FALSE(parse_get_quota_info_resp(huge_reader, info));
}

TEST(StripePattern, Raid10DecodesBothLegs) {
    constexpr uint32_t stripe_len = 8 + 2;  // totalLen + count + one u16
    constexpr uint32_t mirror_len = 8 + 2;
    const uint32_t total = 4 + 4 + 4 + 4 + stripe_len + mirror_len;
    Writer w;
    w.u32(total);
    w.u32(2u | (1u << 24));  // Raid10 | HasNoPool
    w.u32(65536);
    w.u32(1);  // defaultNumTargets
    w.u32(stripe_len);
    w.u32(1);
    w.u16(3);
    w.u32(mirror_len);
    w.u32(1);
    w.u16(4);

    Reader r(w.buffer());
    StripePattern pattern;
    ASSERT_TRUE(read_stripe_pattern(r, pattern));
    EXPECT_EQ(pattern.type, 2u);
    EXPECT_EQ(pattern.chunk_size, 65536u);
    EXPECT_EQ(pattern.target_ids, (std::vector<uint16_t>{3}));
    EXPECT_EQ(pattern.mirror_target_ids, (std::vector<uint16_t>{4}));
    EXPECT_EQ(r.remaining(), 0u);

    Reader truncated(w.buffer().data(), w.size() - 1);
    StripePattern incomplete;
    EXPECT_FALSE(read_stripe_pattern(truncated, incomplete));
}

TEST(MirrorBuddyGroups, RequestAndResponseLayout) {
    Writer request;
    write_get_mirror_buddy_groups(request, 2);  // storage
    Reader request_reader(request.buffer());
    EXPECT_EQ(request_reader.i32(), 2);

    auto write_list = [](Writer& w, const std::vector<uint16_t>& values) {
        w.u32(static_cast<uint32_t>(8 + values.size() * 2));
        w.u32(static_cast<uint32_t>(values.size()));
        for (const uint16_t value : values) w.u16(value);
    };
    Writer w;
    write_list(w, {7, 8});
    write_list(w, {1, 2});
    write_list(w, {3, 4});
    Reader r(w.buffer());
    std::vector<BuddyGroup> groups;
    ASSERT_TRUE(parse_mirror_buddy_groups_resp(r, groups));
    ASSERT_EQ(groups.size(), 2u);
    EXPECT_EQ(groups[0].group_id, 7);
    EXPECT_EQ(groups[0].primary_target, 1);
    EXPECT_EQ(groups[0].secondary_target, 3);
    EXPECT_EQ(groups[1].group_id, 8);
    EXPECT_EQ(groups[1].secondary_target, 4);

    Writer mismatch;
    write_list(mismatch, {7});
    write_list(mismatch, {1, 2});
    write_list(mismatch, {3});
    Reader mismatch_reader(mismatch.buffer());
    EXPECT_FALSE(parse_mirror_buddy_groups_resp(mismatch_reader, groups));

    Reader truncated(w.buffer().data(), w.size() - 1);
    EXPECT_FALSE(parse_mirror_buddy_groups_resp(truncated, groups));
}

}  // namespace
}  // namespace beegfs::protocol
