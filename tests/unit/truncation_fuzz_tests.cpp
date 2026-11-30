#include "beegfs/storage/stripe.h"
#include "support/wire_builders.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <functional>
#include <random>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace beegfs::protocol;
using namespace beegfs::test;

using Parser = std::function<bool(Reader&)>;

struct Fixture {
    std::string name;
    Bytes bytes;
    Parser parse;
};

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
    entry.parent_id = "parent";
    entry.entry_id = "entry";
    entry.file_name = "file.txt";
    entry.owner_node = 1;
    return entry;
}

std::vector<Fixture> make_fixtures() {
    std::vector<Fixture> fixtures;

    fixtures.push_back({"header", make_message(msg_id::GetNodes, Writer{}),
                        [](Reader& reader) {
                            Header header;
                            return read_header(reader, header);
                        }});

    NodeSpec node;
    node.alias = "m";
    node.nics.push_back(make_nic_v4(0x01020304, "eth0"));
    node.id = 1;
    node.port = 8005;
    node.type = 1;
    fixtures.push_back({"get_nodes", make_get_nodes_resp({node}, 1, 0),
                        [](Reader& reader) {
                            GetNodesResp response;
                            return parse_get_nodes_resp(reader, response);
                        }});

    fixtures.push_back({"target_mappings", make_target_mappings({{1, 1}}),
                        [](Reader& reader) {
                            std::vector<TargetMapping> mappings;
                            return parse_target_mappings_resp(reader, mappings);
                        }});

    fixtures.push_back({"entry_info", make_entry_info(file_entry()),
                        [](Reader& reader) {
                            EntryInfo entry;
                            return read_entry_info(reader, entry);
                        }});

    fixtures.push_back({"stat_data", make_stat_data(6), [](Reader& reader) {
                            StatData stat;
                            return read_stat_data_net(reader, stat);
                        }});

    {
        Writer writer;
        writer.i32(0);
        writer.bytes(span_of(make_stat_data(6)));
        fixtures.push_back({"stat_resp", writer.buffer(), [](Reader& reader) {
                                int32_t result = 0;
                                StatData stat;
                                return parse_stat_resp(reader, result, stat);
                            }});
    }

    {
        Writer writer;
        writer.i32(0);
        writer.i32(0);
        write_entry_info(writer, file_entry());
        fixtures.push_back({"lookup_resp", writer.buffer(), [](Reader& reader) {
                                LookupIntentResp response;
                                return parse_lookup_intent_resp(reader, response);
                            }});
    }

    fixtures.push_back({"list_dir",
                        make_list_dir_resp(1, {10}, 0, {2}, {"id"}, {"name"}),
                        [](Reader& reader) {
                            ListDirResp response;
                            return parse_list_dir_resp(reader, response);
                        }});

    fixtures.push_back({"stripe_pattern", make_raid0_pattern(65536, {1}),
                        [](Reader& reader) {
                            StripePattern pattern;
                            return read_stripe_pattern(reader, pattern);
                        }});

    fixtures.push_back({"path_info", make_path_info(1, 42, "parent"),
                        [](Reader& reader) {
                            PathInfo path;
                            return read_path_info(reader, path);
                        }});

    {
        Writer writer;
        writer.i32(0);
        writer.string4("handle");
        writer.bytes(span_of(make_path_info(0)));
        writer.bytes(span_of(make_raid0_pattern(65536, {1})));
        writer.u32(0);
        fixtures.push_back({"open_file_resp", writer.buffer(), [](Reader& reader) {
                                OpenFileResp response;
                                return parse_open_file_resp(reader, 0, response);
                            }});
    }

    {
        Writer writer;
        writer.i32(0);
        fixtures.push_back({"close_file_resp", writer.buffer(), [](Reader& reader) {
                                int32_t result = 0;
                                return parse_close_file_resp(reader, result);
                            }});
    }

    {
        Writer pool;
        pool.u16(5);
        pool.cstr("pool");
        pool.u32(10);  // targets: totalLen, count, one u16
        pool.u32(1);
        pool.u16(1);
        pool.u32(8);  // buddy groups: empty
        pool.u32(0);
        pool.u32(8);  // capacity pools: skip
        pool.u32(0);
        pool.u32(8);  // grouped targets: skip
        pool.u32(0);
        pool.u32(0);  // target -> node map
        pool.u32(8);  // buddy capacity pools: skip
        pool.u32(0);
        Writer writer;
        writer.u32(static_cast<uint32_t>(8 + pool.size()));
        writer.u32(1);
        writer.bytes(pool.buffer());
        fixtures.push_back({"storage_pools_resp", writer.buffer(), [](Reader& reader) {
                                std::vector<StoragePoolInfo> pools;
                                return parse_storage_pools_resp(reader, pools);
                            }});
    }

    {
        Writer writer;
        writer.u32(1);  // quota inode support
        writer.u32(1);  // count (no totalLen)
        writer.u64(1);
        writer.u64(2);
        writer.u32(3);
        writer.i32(1);
        writer.u8(1);
        fixtures.push_back({"quota_info_resp", writer.buffer(), [](Reader& reader) {
                                QuotaInfo info;
                                return parse_get_quota_info_resp(reader, info);
                            }});
    }

    {
        Writer writer;
        auto list = [](Writer& w, uint16_t value) {
            w.u32(10);
            w.u32(1);
            w.u16(value);
        };
        list(writer, 7);
        list(writer, 1);
        list(writer, 2);
        fixtures.push_back({"mirror_buddy_groups_resp", writer.buffer(), [](Reader& reader) {
                                std::vector<BuddyGroup> groups;
                                return parse_mirror_buddy_groups_resp(reader, groups);
                            }});
    }

    {
        Writer writer;
        writer.string4("lock-ack");
        writer.string4("meta-ack");
        writer.u32(42);
        fixtures.push_back({"lock_granted", writer.buffer(), [](Reader& reader) {
                                LockGranted granted;
                                return parse_lock_granted(reader, granted);
                            }});
    }

    {
        Writer writer;
        writer.u32(36);  // pattern total: header 16 + two 10-byte lists
        writer.u32(2u | (1u << 24));  // Raid10 | HasNoPool
        writer.u32(65536);
        writer.u32(1);
        writer.u32(10);
        writer.u32(1);
        writer.u16(3);
        writer.u32(10);
        writer.u32(1);
        writer.u16(4);
        fixtures.push_back({"raid10_pattern", writer.buffer(), [](Reader& reader) {
                                StripePattern pattern;
                                return read_stripe_pattern(reader, pattern);
                            }});
    }

    return fixtures;
}

}  // namespace

TEST(Fuzz, TruncatedPrefixesFail) {
    for (const auto& fixture : make_fixtures()) {
        for (size_t n = 0; n < fixture.bytes.size(); ++n) {
            Reader reader(fixture.bytes.data(), n);
            EXPECT_FALSE(fixture.parse(reader)) << fixture.name << " prefix=" << n;
        }
        Reader full(span_of(fixture.bytes));
        EXPECT_TRUE(fixture.parse(full)) << fixture.name;
        EXPECT_TRUE(full.ok()) << fixture.name;
    }
}

TEST(Fuzz, MutationsDoNotCrash) {
    std::mt19937_64 random(0xDEADBEEFULL);
    for (const auto& fixture : make_fixtures()) {
        for (int iteration = 0; iteration < 500; ++iteration) {
            Bytes mutated = fixture.bytes;
            const int changes = static_cast<int>(random() % 8) + 1;
            for (int c = 0; c < changes && !mutated.empty(); ++c) {
                const size_t index = static_cast<size_t>(random() % mutated.size());
                mutated[index] ^= static_cast<uint8_t>(random() & 0xFF);
            }
            if (!mutated.empty() && (random() % 4) == 0) {
                mutated.resize(static_cast<size_t>(random() % mutated.size()));
            }
            if ((random() % 5) == 0) {
                mutated.push_back(static_cast<uint8_t>(random() & 0xFF));
            }

            SCOPED_TRACE(fixture.name + " iteration=" + std::to_string(iteration));
            Reader reader(span_of(mutated));
            if (fixture.parse(reader)) EXPECT_TRUE(reader.ok()) << fixture.name;
            EXPECT_LE(reader.offset(), reader.size());
        }
    }
}

TEST(Fuzz, RandomBuffersDoNotCrash) {
    std::mt19937_64 random(42);
    for (const auto& fixture : make_fixtures()) {
        for (int iteration = 0; iteration < 200; ++iteration) {
            const size_t size = static_cast<size_t>(random() % 257);
            Bytes bytes(size);
            for (auto& byte : bytes) byte = static_cast<uint8_t>(random() & 0xFF);

            SCOPED_TRACE(fixture.name + " size=" + std::to_string(size));
            Reader reader(span_of(bytes));
            if (fixture.parse(reader)) EXPECT_TRUE(reader.ok()) << fixture.name;
            EXPECT_LE(reader.offset(), reader.size());
        }
    }
}

TEST(Fuzz, HugeCountsWithTinyBodiesFail) {
    {
        Writer writer;
        writer.u32(0xFFFFFFFFu);
        Reader reader(span_of(writer.buffer()));
        GetNodesResp response;
        EXPECT_FALSE(parse_get_nodes_resp(reader, response));
    }
    {
        Writer writer;
        writer.u32(0xFFFFFFFFu);
        Reader reader(span_of(writer.buffer()));
        std::vector<TargetMapping> mappings;
        EXPECT_FALSE(parse_target_mappings_resp(reader, mappings));
    }
    {
        Writer writer;
        writer.i64(0);
        writer.u32(12);
        writer.u32(0xFFFFFFFFu);
        Reader reader(span_of(writer.buffer()));
        ListDirResp response;
        EXPECT_FALSE(parse_list_dir_resp(reader, response));
    }
}

TEST(Fuzz, StripePlanProperties) {
    std::mt19937_64 random(7);
    const std::vector<uint32_t> chunks = {1, 2, 3, 1024, 65536};
    for (int iteration = 0; iteration < 1000; ++iteration) {
        StripePattern pattern;
        pattern.type = static_cast<uint32_t>(random() % 3) + 1;
        pattern.chunk_size = chunks[random() % chunks.size()];
        const size_t target_count = static_cast<size_t>(random() % 7) + 1;
        for (size_t i = 0; i < target_count; ++i) {
            pattern.target_ids.push_back(static_cast<uint16_t>((random() % 100) + 1));
        }
        const int64_t offset = static_cast<int64_t>(random() % (1ULL << 40));
        const int64_t count = static_cast<int64_t>(random() % 100000);

        std::vector<beegfs::storage::ReadSegment> segments;
        std::string error;
        const bool ok = beegfs::storage::plan_read(pattern, offset, count, segments, error);

        SCOPED_TRACE("iteration=" + std::to_string(iteration));
        if (!ok) {
            EXPECT_TRUE(segments.empty());
            continue;
        }
        int64_t expected = offset;
        int64_t total = 0;
        for (const auto& segment : segments) {
            EXPECT_EQ(segment.file_offset, expected);
            EXPECT_GT(segment.length, 0);
            EXPECT_GE(segment.target_offset, 0);
            bool valid_target = false;
            for (uint16_t target : pattern.target_ids) {
                if (target == segment.target_id) valid_target = true;
            }
            EXPECT_TRUE(valid_target);
            expected += segment.length;
            total += segment.length;
        }
        EXPECT_LE(total, count);
    }
}
