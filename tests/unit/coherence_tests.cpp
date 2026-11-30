#include "beegfs/winfsp/async_guard.h"
#include "beegfs/winfsp/coherence.h"
#include "beegfs/winfsp/enumeration.h"

#include <gtest/gtest.h>

#include <new>
#include <string>
#include <vector>

using beegfs::winfsp::classify_coherence;
using beegfs::winfsp::coherence_interval_ms;
using beegfs::winfsp::CoherenceDecision;
using beegfs::winfsp::plan_poll_batch;
using beegfs::winfsp::resume_index_after;
using beegfs::winfsp::run_async_guarded;

TEST(CoherencePoll, SeedsOnFirstSample) {
    EXPECT_EQ(classify_coherence(-1, 0, 100, 5), CoherenceDecision::Seed);
}

TEST(CoherencePoll, UnchangedWhenSizeAndMtimeMatch) {
    EXPECT_EQ(classify_coherence(100, 5, 100, 5), CoherenceDecision::Unchanged);
}

TEST(CoherencePoll, ChangedOnSizeChange) {
    EXPECT_EQ(classify_coherence(100, 5, 101, 5), CoherenceDecision::Changed);
}

TEST(CoherencePoll, ChangedOnSameSizeMtimeChange) {
    // A same-size data-only remote write moves the meta mtime (measured 2026-11-20).
    EXPECT_EQ(classify_coherence(100, 5, 100, 6), CoherenceDecision::Changed);
}

TEST(CoherencePoll, ZeroSizeSeedsThenDetects) {
    EXPECT_EQ(classify_coherence(-1, -1, 0, 0), CoherenceDecision::Seed);
    EXPECT_EQ(classify_coherence(0, 0, 0, 1), CoherenceDecision::Changed);
}

TEST(CoherencePoll, DefaultIntervalWithoutPush) {
    EXPECT_EQ(coherence_interval_ms(false, 0, false), 1000);
}

TEST(CoherencePoll, DefaultSafetyNetWithPush) {
    EXPECT_EQ(coherence_interval_ms(false, 0, true), 5000);
}

TEST(CoherencePoll, ConfiguredIntervalWinsAndZeroDisables) {
    EXPECT_EQ(coherence_interval_ms(true, 250, false), 250);
    EXPECT_EQ(coherence_interval_ms(true, 0, true), 0);
}

TEST(CoherencePoll, BatchCoversAllHandlesAndWraps) {
    // Fewer handles than the budget: every handle each cycle, cursor returns to zero.
    EXPECT_EQ(plan_poll_batch(3, 0, 256).begin, 0u);
    EXPECT_EQ(plan_poll_batch(3, 0, 256).count, 3u);
    EXPECT_EQ(plan_poll_batch(3, 0, 256).next, 0u);

    // More handles than the budget: a window advances and wraps around the list.
    const auto first = plan_poll_batch(600, 0, 256);
    EXPECT_EQ(first.begin, 0u);
    EXPECT_EQ(first.count, 256u);
    EXPECT_EQ(first.next, 256u);
    const auto second = plan_poll_batch(600, first.next, 256);
    EXPECT_EQ(second.begin, 256u);
    EXPECT_EQ(second.count, 256u);
    EXPECT_EQ(second.next, 512u);
    const auto last = plan_poll_batch(600, second.next, 256);
    EXPECT_EQ(last.begin, 512u);
    EXPECT_EQ(last.count, 256u);
    EXPECT_EQ(last.next, 168u);  // 768 % 600
    EXPECT_EQ(plan_poll_batch(0, 0, 256).count, 0u);
    EXPECT_EQ(plan_poll_batch(10, 3, 0).count, 0u);
}

TEST(Enumeration, ResumeStartsAfterTheMarker) {
    const std::vector<std::string> names{"a", "b", "c"};
    const auto name = [](const std::string& value) { return value; };
    EXPECT_EQ(resume_index_after("a", names, name), 1u);
    EXPECT_EQ(resume_index_after("b", names, name), 2u);
    EXPECT_EQ(resume_index_after("c", names, name), 3u);  // after the last entry
    EXPECT_EQ(resume_index_after("missing", names, name), 0u);  // restart, never end
    EXPECT_EQ(resume_index_after("..", names, name), 0u);
    EXPECT_EQ(resume_index_after("a", std::vector<std::string>{}, name), 0u);
}

TEST(AsyncGuard, ConvertsExceptionsToStatuses) {
    int ran = 0;
    EXPECT_EQ(run_async_guarded([&] { ++ran; }, -101, -102), 0);
    EXPECT_EQ(ran, 1);
    EXPECT_EQ(run_async_guarded([] { throw std::bad_alloc(); }, -101, -102), -101);
    EXPECT_EQ(run_async_guarded([] { throw 7; }, -101, -102), -102);
}
