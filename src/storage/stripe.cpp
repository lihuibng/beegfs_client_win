#include "beegfs/storage/stripe.h"

#include <algorithm>
#include <limits>
#include <utility>

namespace beegfs::storage {

bool plan_read(const protocol::StripePattern& pattern, int64_t file_offset, int64_t count,
               std::vector<ReadSegment>& out, std::string& error) {
    out.clear();
    if (file_offset < 0 || count < 0) {
        error = "negative offset or count";
        return false;
    }
    if (count == 0) return true;
    if (pattern.type != 1 && pattern.type != 2 && pattern.type != 3) {
        error = "unsupported stripe pattern type";
        return false;
    }
    if (pattern.chunk_size == 0) {
        error = "stripe pattern has zero chunk size";
        return false;
    }
    if (pattern.target_ids.empty()) {
        error = "stripe pattern has no targets";
        return false;
    }
    if ((pattern.type == 2 || pattern.type == 3) &&
        pattern.mirror_target_ids.size() != pattern.target_ids.size()) {
        error = "mirrored target list does not match the stripe target list";
        return false;
    }

    const int64_t chunk = pattern.chunk_size;
    const int64_t num_targets = static_cast<int64_t>(pattern.target_ids.size());
    constexpr size_t kMaxSegments = 1u << 20;  // bound a tiny-chunk request's memory
    int64_t offset = file_offset;
    int64_t remaining = count;
    std::vector<ReadSegment> planned;

    while (remaining > 0) {
        if (planned.size() >= kMaxSegments) {
            error = "too many stripe segments";
            return false;
        }
        const int64_t chunk_index = offset / chunk;
        const int64_t within_chunk = offset % chunk;
        const int64_t target_index = chunk_index % num_targets;
        const int64_t target_chunk = chunk_index / num_targets;

        if (target_chunk > (std::numeric_limits<int64_t>::max() - within_chunk) / chunk) {
            error = "stripe target offset overflow";
            return false;
        }
        const int64_t target_offset = target_chunk * chunk + within_chunk;
        const int64_t length = std::min(chunk - within_chunk, remaining);
        if (offset > std::numeric_limits<int64_t>::max() - length) {
            error = "file offset overflow";
            return false;
        }

        planned.push_back(ReadSegment{
            pattern.target_ids[static_cast<size_t>(target_index)],
            target_offset,
            length,
            offset,
            static_cast<uint32_t>(target_index),
        });

        offset += length;
        remaining -= length;
    }

    out = std::move(planned);
    return true;
}

}  // namespace beegfs::storage
