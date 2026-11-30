#pragma once

#include <cstdint>
#include <new>

namespace beegfs::winfsp {

// Runs an asynchronous operation body. An exception must never escape a WinFsp callback or
// terminate a worker thread, so the caller turns it into a status it can send. Returns 0 when
// the body finished, bad_alloc_status for an allocation failure and error_status for anything
// else. The body may have partially run; the caller reports the failure and Windows retries.
template <typename Body>
std::int32_t run_async_guarded(Body&& body, std::int32_t bad_alloc_status,
                               std::int32_t error_status) {
    try {
        body();
        return 0;
    } catch (const std::bad_alloc&) {
        return bad_alloc_status;
    } catch (...) {
        return error_status;
    }
}

}  // namespace beegfs::winfsp
