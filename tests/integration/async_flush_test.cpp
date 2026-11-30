// Flush must wait for a queued async write.
// Start the mount AND this test with BEEGFS_ASYNC_WRITE_DELAY_MS=<N> (the test refuses to
// run when the variable is unset, so it cannot pass without exercising the barrier). The test
// issues an overlapped 128 KiB write (the async path), immediately flushes the same handle,
// and requires the flush to take at least most of N milliseconds. Without the IO barrier the
// flush returns while the worker is still sleeping.
// usage: async_flush_test X:
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {
constexpr DWORD kSize = 128 * 1024;
}

int wmain(int argc, wchar_t** argv) {
    const std::wstring drive = argc > 1 ? argv[1] : L"X:";
    const std::wstring path = drive + L"\\win-mut\\async-flush-" +
                              std::to_wstring(static_cast<unsigned long>(GetCurrentProcessId())) +
                              L".bin";
    const char* delay_env = std::getenv("BEEGFS_ASYNC_WRITE_DELAY_MS");
    const int delay_ms = delay_env ? std::atoi(delay_env) : 0;
    if (delay_ms <= 0 || delay_ms > 10000) {
        // The mount reads this variable when it starts and clamps it to 1..10000 ms. If the
        // test process cannot see the same value, the barrier assertion would pass vacuously.
        std::fprintf(stderr,
                     "BEEGFS_ASYNC_WRITE_DELAY_MS must be set (and inherited by the mount), "
                     "range 1..10000\n");
        return 2;
    }

    HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        std::fprintf(stderr, "CreateFile failed gle=%lu\n", GetLastError());
        return 1;
    }

    OVERLAPPED write{};
    write.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    std::vector<char> data(kSize, 'Q');
    DWORD written = 0;
    const auto write_start = std::chrono::steady_clock::now();
    const BOOL started = WriteFile(handle, data.data(), kSize, &written, &write);
    const DWORD write_error = started ? ERROR_SUCCESS : GetLastError();
    if (!started && write_error != ERROR_IO_PENDING) {
        std::fprintf(stderr, "WriteFile failed gle=%lu\n", write_error);
        CloseHandle(handle);
        return 1;
    }

    const auto before = std::chrono::steady_clock::now();
    const BOOL flushed = FlushFileBuffers(handle);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - before)
                             .count();

    const DWORD waited = WaitForSingleObject(write.hEvent, 30000);
    const auto write_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() - write_start)
                                   .count();
    DWORD transferred = 0;
    const BOOL completed = GetOverlappedResult(handle, &write, &transferred, FALSE);
    CloseHandle(write.hEvent);
    CloseHandle(handle);
    DeleteFileW(path.c_str());

    std::printf("delay_ms=%d flush_ms=%lld write_ms=%lld flush_ok=%d write_completed=%d "
                "wait=%lu written=%lu\n",
                delay_ms, static_cast<long long>(elapsed),
                static_cast<long long>(write_elapsed), flushed ? 1 : 0, completed ? 1 : 0,
                waited, transferred);

    const auto threshold = static_cast<long long>(delay_ms) * 3 / 4;
    // Both the write completion and the flush wait must show the injected delay. This proves
    // the mount (not just this process) was started with the variable; otherwise a slow flush
    // could satisfy the old check without any queued write existing.
    const bool write_delayed = write_elapsed >= threshold;
    const bool flush_delayed = elapsed >= threshold;
    const bool ok = flushed && waited == WAIT_OBJECT_0 && completed && transferred == kSize &&
                    write_delayed && flush_delayed;
    std::printf("async flush barrier: %s\n", ok ? "OK" : "FAILED");
    return ok ? 0 : 1;
}
