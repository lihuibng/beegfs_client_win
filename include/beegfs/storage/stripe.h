#pragma once

#include "beegfs/protocol/messages.h"

#include <cstdint>
#include <string>
#include <vector>

namespace beegfs::storage {

struct ReadSegment {
    uint16_t target_id = 0;
    int64_t target_offset = 0;  // offset within the storage target's chunk file
    int64_t length = 0;
    int64_t file_offset = 0;    // logical offset in the file
    uint32_t target_slot = 0;   // index into target_ids / mirror_target_ids
};

// Splits a logical read into per-target segments using real Raid0 striping:
//   chunk index       = offset / chunk_size
//   target index      = chunk index % target count
//   target chunk      = chunk index / target count
//   target offset     = target chunk * chunk_size + offset % chunk_size
bool plan_read(const protocol::StripePattern& pattern, int64_t file_offset, int64_t count,
               std::vector<ReadSegment>& out, std::string& error);

}  // namespace beegfs::storage
