// Concurrent append writes must not reuse an offset. Two phases:
//   1. both threads use one FILE_APPEND_DATA handle;
//   2. each thread uses its own FILE_APPEND_DATA handle (same process).
// Each thread appends 8 x 128 KiB blocks. The final size and the byte counts must equal
// the combined writes in both phases.
// usage: append_race_test X:
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <atomic>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

namespace {
constexpr DWORD kBlock = 128 * 1024;
constexpr int kRounds = 8;

bool write_block(HANDLE handle, char value, std::string& error) {
    std::vector<char> buffer(kBlock, value);
    DWORD done = 0;
    if (!WriteFile(handle, buffer.data(), kBlock, &done, nullptr) || done != kBlock) {
        error = "WriteFile failed gle=" + std::to_string(GetLastError()) +
                " done=" + std::to_string(done);
        return false;
    }
    return true;
}

HANDLE open_append(const std::wstring& path, DWORD disposition) {
    return CreateFileW(path.c_str(), FILE_APPEND_DATA,
                       FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, disposition,
                       FILE_ATTRIBUTE_NORMAL, nullptr);
}

bool run_phase(const std::wstring& path, bool two_handles) {
    HANDLE first = open_append(path, CREATE_ALWAYS);
    if (first == INVALID_HANDLE_VALUE) {
        std::fprintf(stderr, "CreateFile failed gle=%lu\n", GetLastError());
        return false;
    }
    HANDLE second = first;
    if (two_handles) {
        second = open_append(path, OPEN_EXISTING);
        if (second == INVALID_HANDLE_VALUE) {
            std::fprintf(stderr, "second CreateFile failed gle=%lu\n", GetLastError());
            CloseHandle(first);
            return false;
        }
    }

    std::atomic<bool> go{false};
    std::string errors[2];
    std::thread a([&] {
        while (!go.load()) std::this_thread::yield();
        for (int i = 0; i < kRounds; ++i) {
            if (!write_block(first, 'A', errors[0])) return;
        }
    });
    std::thread b([&] {
        while (!go.load()) std::this_thread::yield();
        for (int i = 0; i < kRounds; ++i) {
            if (!write_block(second, 'B', errors[1])) return;
        }
    });
    go.store(true);
    a.join();
    b.join();

    LARGE_INTEGER size{};
    GetFileSizeEx(first, &size);
    if (two_handles) CloseHandle(second);
    CloseHandle(first);

    HANDLE read_handle = CreateFileW(path.c_str(), GENERIC_READ,
                                     FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                     OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (read_handle == INVALID_HANDLE_VALUE) {
        std::fprintf(stderr, "read open failed gle=%lu\n", GetLastError());
        return false;
    }
    std::vector<char> data(kBlock * 2 * kRounds);
    DWORD got = 0;
    const BOOL read_ok = ReadFile(read_handle, data.data(), static_cast<DWORD>(data.size()),
                                  &got, nullptr);
    CloseHandle(read_handle);

    size_t count_a = 0;
    size_t count_b = 0;
    for (DWORD i = 0; read_ok && i < got; ++i) {
        if (data[i] == 'A') ++count_a;
        if (data[i] == 'B') ++count_b;
    }
    const bool ok = errors[0].empty() && errors[1].empty() && read_ok && got == data.size() &&
                    size.QuadPart == static_cast<LONGLONG>(data.size()) &&
                    count_a == static_cast<size_t>(kBlock * kRounds) &&
                    count_b == static_cast<size_t>(kBlock * kRounds);
    std::printf("%s: size=%lld expected=%zu read=%lu A=%zu B=%zu a_err=%s b_err=%s %s\n",
                two_handles ? "two handles" : "one handle",
                static_cast<long long>(size.QuadPart), data.size(), got, count_a, count_b,
                errors[0].c_str(), errors[1].c_str(), ok ? "OK" : "FAILED");
    return ok;
}
}  // namespace

int wmain(int argc, wchar_t** argv) {
    const std::wstring drive = argc > 1 ? argv[1] : L"X:";
    const std::wstring path = drive + L"\\win-mut\\append-race-" +
                              std::to_wstring(static_cast<unsigned long>(GetCurrentProcessId())) +
                              L".bin";
    const bool one = run_phase(path, false);
    const bool two = run_phase(path, true);
    DeleteFileW(path.c_str());
    std::printf("append race: %s\n", (one && two) ? "OK" : "FAILED");
    return (one && two) ? 0 : 1;
}
