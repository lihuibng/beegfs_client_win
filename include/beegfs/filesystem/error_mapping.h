#pragma once

// Central BeeGFS -> Windows translation (mission §5.4). No NTSTATUS/Win32 values
// may be hard-coded outside this file and its implementation.

#include "beegfs/common/error.h"

#include <cstdint>

namespace beegfs::filesystem {

int32_t ntstatus_from_error(Error error);

}  // namespace beegfs::filesystem
