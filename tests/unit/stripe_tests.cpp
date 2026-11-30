#include "beegfs/storage/stripe.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace {

using beegfs::protocol::StripePattern;
using beegfs::storage::ReadSegment;
using beegfs::storage::plan_read;

StripePattern make_pattern(uint32_t chunk, std::vector<uint16_t> targets) {
    StripePattern pattern;
    pattern.type = 1;
    pattern.chunk_size = chunk;
    pattern.pool_id = 1;
    pattern.default_num_targets = static_cast<uint32_t>(targets.size());
    pattern.target_ids = std::move(targets);
    return pattern;
}

void check_invariants(const StripePattern& pattern, int64_t offset, int64_t count,
                      const std::vector<ReadSegment>& segments) {
    int64_t expected_file_offset = offset;
    int64_t total = 0;
    for (const auto& segment : segments) {
        EXPECT_EQ(segment.file_offset, expected_file_offset);
        EXPECT_GT(segment.length, 0);
        EXPECT_GE(segment.target_offset, 0);
        bool found = false;
        for (uint16_t target : pattern.target_ids) {
            if (target == segment.target_id) found = true;
        }
        EXPECT_TRUE(found);
        expected_file_offset += segment.length;
        total += segment.length;
    }
    EXPECT_LE(total, count);
}

}  // namespace

TEST(StripePlan, SingleTargetContiguous) {
    const StripePattern pattern = make_pattern(1024, {1});
    std::vector<ReadSegment> segments;
    std::string error;
    ASSERT_TRUE(plan_read(pattern, 0, 3000, segments, error));
    ASSERT_EQ(segments.size(), 3u);
    EXPECT_EQ(segments[0].target_id, 1);
    EXPECT_EQ(segments[0].target_offset, 0);
    EXPECT_EQ(segments[0].length, 1024);
    EXPECT_EQ(segments[0].file_offset, 0);
    EXPECT_EQ(segments[1].target_offset, 1024);
    EXPECT_EQ(segments[1].length, 1024);
    EXPECT_EQ(segments[2].target_offset, 2048);
    EXPECT_EQ(segments[2].length, 952);
    check_invariants(pattern, 0, 3000, segments);
}

TEST(StripePlan, TwoTargetsCrossChunk) {
    const StripePattern pattern = make_pattern(1024, {1, 2});
    std::vector<ReadSegment> segments;
    std::string error;
    ASSERT_TRUE(plan_read(pattern, 0, 3000, segments, error));
    ASSERT_EQ(segments.size(), 3u);
    EXPECT_EQ(segments[0].target_id, 1);
    EXPECT_EQ(segments[0].target_offset, 0);
    EXPECT_EQ(segments[1].target_id, 2);
    EXPECT_EQ(segments[1].target_offset, 0);
    EXPECT_EQ(segments[2].target_id, 1);
    EXPECT_EQ(segments[2].target_offset, 1024);
    EXPECT_EQ(segments[2].length, 952);
    check_invariants(pattern, 0, 3000, segments);
}

TEST(StripePlan, MidChunkStart) {
    const StripePattern pattern = make_pattern(1024, {1, 2});
    std::vector<ReadSegment> segments;
    std::string error;
    ASSERT_TRUE(plan_read(pattern, 512, 1024, segments, error));
    ASSERT_EQ(segments.size(), 2u);
    EXPECT_EQ(segments[0].target_id, 1);
    EXPECT_EQ(segments[0].target_offset, 512);
    EXPECT_EQ(segments[0].length, 512);
    EXPECT_EQ(segments[1].target_id, 2);
    EXPECT_EQ(segments[1].target_offset, 0);
    EXPECT_EQ(segments[1].length, 512);
    check_invariants(pattern, 512, 1024, segments);
}

TEST(StripePlan, ChunkBoundary) {
    const StripePattern pattern = make_pattern(1024, {1, 2});
    std::vector<ReadSegment> segments;
    std::string error;
    ASSERT_TRUE(plan_read(pattern, 1023, 2, segments, error));
    ASSERT_EQ(segments.size(), 2u);
    EXPECT_EQ(segments[0].length, 1);
    EXPECT_EQ(segments[0].target_offset, 1023);
    EXPECT_EQ(segments[1].target_offset, 0);
    EXPECT_EQ(segments[1].target_id, 2);
}

TEST(StripePlan, ThreeTargets) {
    const StripePattern pattern = make_pattern(4, {1, 2, 3});
    std::vector<ReadSegment> segments;
    std::string error;
    ASSERT_TRUE(plan_read(pattern, 0, 13, segments, error));
    ASSERT_EQ(segments.size(), 4u);
    EXPECT_EQ(segments[0].target_id, 1);
    EXPECT_EQ(segments[1].target_id, 2);
    EXPECT_EQ(segments[2].target_id, 3);
    EXPECT_EQ(segments[3].target_id, 1);
    EXPECT_EQ(segments[3].target_offset, 4);
    check_invariants(pattern, 0, 13, segments);
}

TEST(StripePlan, SevenTargetsNonPowerOfTwoCount) {
    const StripePattern pattern = make_pattern(8, {1, 2, 3, 4, 5, 6, 7});
    std::vector<ReadSegment> segments;
    std::string error;
    ASSERT_TRUE(plan_read(pattern, 0, 100, segments, error));
    EXPECT_EQ(segments.size(), 13u);
    EXPECT_EQ(segments[7].target_id, 1);
    EXPECT_EQ(segments[7].target_offset, 8);
    check_invariants(pattern, 0, 100, segments);
}

TEST(StripePlan, ChunkSizeOne) {
    const StripePattern pattern = make_pattern(1, {4, 5, 6});
    std::vector<ReadSegment> segments;
    std::string error;
    ASSERT_TRUE(plan_read(pattern, 0, 10, segments, error));
    ASSERT_EQ(segments.size(), 10u);
    for (size_t i = 0; i < segments.size(); ++i) {
        EXPECT_EQ(segments[i].target_id, static_cast<uint16_t>(4 + i % 3));
        EXPECT_EQ(segments[i].target_offset, static_cast<int64_t>(i / 3));
        EXPECT_EQ(segments[i].length, 1);
    }
    check_invariants(pattern, 0, 10, segments);
}

TEST(StripePlan, LargeChunkSize) {
    const StripePattern pattern =
        make_pattern(std::numeric_limits<uint32_t>::max(), {1, 2});
    std::vector<ReadSegment> segments;
    std::string error;
    ASSERT_TRUE(plan_read(pattern, 0, 10, segments, error));
    ASSERT_EQ(segments.size(), 1u);
    EXPECT_EQ(segments[0].length, 10);
}

TEST(StripePlan, UnsupportedPatternType) {
    StripePattern pattern = make_pattern(1024, {1});
    pattern.type = 2;
    std::vector<ReadSegment> segments;
    std::string error;
    EXPECT_FALSE(plan_read(pattern, 0, 1, segments, error));
    EXPECT_TRUE(segments.empty());
}

TEST(StripePlan, OutputClearedOnFailure) {
    const StripePattern pattern = make_pattern(1024, {1});
    std::vector<ReadSegment> segments = {{99, 99, 99, 99}};
    std::string error;
    EXPECT_FALSE(plan_read(pattern, std::numeric_limits<int64_t>::max() - 10, 20, segments,
                           error));
    EXPECT_TRUE(segments.empty());
}

TEST(StripePlan, ZeroCount) {
    const StripePattern pattern = make_pattern(1024, {1});
    std::vector<ReadSegment> segments;
    std::string error;
    ASSERT_TRUE(plan_read(pattern, 0, 0, segments, error));
    EXPECT_TRUE(segments.empty());
}

TEST(StripePlan, NegativeOffsetOrCount) {
    const StripePattern pattern = make_pattern(1024, {1});
    std::vector<ReadSegment> segments;
    std::string error;
    EXPECT_FALSE(plan_read(pattern, -1, 10, segments, error));
    EXPECT_FALSE(plan_read(pattern, 0, -1, segments, error));
}

TEST(StripePlan, InvalidPattern) {
    std::vector<ReadSegment> segments;
    std::string error;

    StripePattern no_chunk = make_pattern(0, {1});
    EXPECT_FALSE(plan_read(no_chunk, 0, 1, segments, error));

    StripePattern no_targets = make_pattern(1024, {});
    EXPECT_FALSE(plan_read(no_targets, 0, 1, segments, error));
}

TEST(StripePlan, MaxOffsetBoundaries) {
    const StripePattern pattern = make_pattern(1024, {1});
    std::vector<ReadSegment> segments;
    std::string error;

    EXPECT_FALSE(plan_read(pattern, std::numeric_limits<int64_t>::max(), 2, segments, error));
    EXPECT_TRUE(plan_read(pattern, std::numeric_limits<int64_t>::max() - 1, 1, segments, error));
    ASSERT_EQ(segments.size(), 1u);
    EXPECT_EQ(segments[0].length, 1);
    EXPECT_EQ(segments[0].file_offset, std::numeric_limits<int64_t>::max() - 1);
}

TEST(StripePlan, DuplicateTargetIdsArePositional) {
    const StripePattern pattern = make_pattern(4, {7, 7});
    std::vector<ReadSegment> segments;
    std::string error;
    ASSERT_TRUE(plan_read(pattern, 0, 8, segments, error));
    ASSERT_EQ(segments.size(), 2u);
    EXPECT_EQ(segments[0].target_id, 7);
    EXPECT_EQ(segments[0].target_offset, 0);
    EXPECT_EQ(segments[1].target_id, 7);
    EXPECT_EQ(segments[1].target_offset, 0);
    check_invariants(pattern, 0, 8, segments);
}

TEST(StripePlan, ExactChunkCount) {
    const StripePattern pattern = make_pattern(1024, {1, 2});
    std::vector<ReadSegment> segments;
    std::string error;
    ASSERT_TRUE(plan_read(pattern, 0, 2048, segments, error));
    ASSERT_EQ(segments.size(), 2u);
    EXPECT_EQ(segments[0].length, 1024);
    EXPECT_EQ(segments[1].length, 1024);
    check_invariants(pattern, 0, 2048, segments);
}

TEST(StripePlan, Raid10UsesStripeLegAndExposesMirrorSlots) {
    StripePattern pattern;
    pattern.type = 2;
    pattern.chunk_size = 1024;
    pattern.target_ids = {3, 4};
    pattern.mirror_target_ids = {5, 6};
    std::vector<ReadSegment> segments;
    std::string error;
    ASSERT_TRUE(plan_read(pattern, 0, 2048, segments, error));
    ASSERT_EQ(segments.size(), 2u);
    EXPECT_EQ(segments[0].target_id, 3);
    EXPECT_EQ(segments[0].target_slot, 0u);
    EXPECT_EQ(segments[1].target_id, 4);
    EXPECT_EQ(segments[1].target_slot, 1u);

    pattern.mirror_target_ids.pop_back();
    EXPECT_FALSE(plan_read(pattern, 0, 2048, segments, error));
    EXPECT_TRUE(segments.empty());
}

TEST(StripePlan, RejectsSegmentExplosion) {
    const auto pattern = make_pattern(1, {1});
    std::vector<ReadSegment> segments;
    std::string error;
    EXPECT_FALSE(plan_read(pattern, 0, 2'000'000, segments, error));
    EXPECT_TRUE(segments.empty());
    EXPECT_NE(error.find("too many"), std::string::npos) << error;
}
