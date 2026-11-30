#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace beegfs::winfsp {

// Decision for one open file in the opt-in periodic coherence poll.
// seen_size < 0 means the handle has not been sampled yet: seed without purging.
enum class CoherenceDecision { Seed, Unchanged, Changed };

inline CoherenceDecision classify_coherence(int64_t seen_size, int64_t seen_mtime,
                                            int64_t size, int64_t mtime) {
    if (seen_size < 0) return CoherenceDecision::Seed;
    if (size != seen_size || mtime != seen_mtime) return CoherenceDecision::Changed;
    return CoherenceDecision::Unchanged;
}

// Effective poll interval in ms; 0 disables. An explicit setting wins; otherwise the poll is
// the primary fallback at 1 s without push and a 5 s safety net with push.
inline int coherence_interval_ms(bool configured, int configured_ms, bool push_available) {
    if (configured) return configured_ms;
    return push_available ? 5000 : 1000;
}

// One cycle's slice of the open-handle list. A mount with many open files must not stat all
// of them every cycle: the window advances by `count` and wraps, so each handle is still
// checked, just every ceil(handles / budget) cycles. The push invalidation path is unaffected.
struct PollBatch {
    std::size_t begin = 0;
    std::size_t count = 0;
    std::size_t next = 0;
};

inline PollBatch plan_poll_batch(std::size_t handles, std::size_t cursor, std::size_t budget) {
    if (handles == 0 || budget == 0) return PollBatch{};
    const std::size_t begin = cursor % handles;
    const std::size_t count = std::min(budget, handles);
    return PollBatch{begin, count, (begin + count) % handles};
}

}  // namespace beegfs::winfsp
