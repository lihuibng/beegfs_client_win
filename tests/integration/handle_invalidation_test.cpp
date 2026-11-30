// Open-handle cache-coherence test: a mounted read handle has prefetched bytes cached;
// another client overwrites the file and the same handle must observe the new bytes
// after the meta invalidation reaches the mount (no reopen).
// usage: handle_invalidation_test X: [host]
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "beegfs/client/client.h"

#include <chrono>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace beegfs;

constexpr size_t kSize = 128 * 1024;

int fail(const char* what, const std::string& error) {
    std::fprintf(stderr, "%s failed: %s\n", what, error.c_str());
    return 1;
}

bool all_byte(const std::vector<uint8_t>& data, uint8_t value) {
    for (uint8_t b : data) {
        if (b != value) return false;
    }
    return true;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    const std::wstring drive = argc > 1 ? argv[1] : L"X:";
    std::string host = "192.0.2.10";
    if (argc > 2) {
        const int need = WideCharToMultiByte(CP_UTF8, 0, argv[2], -1, nullptr, 0, nullptr, nullptr);
        host.resize(static_cast<size_t>(need - 1));
        WideCharToMultiByte(CP_UTF8, 0, argv[2], -1, host.data(), need, nullptr, nullptr);
    }

    client::Client a;
    std::string error;
    if (!a.connect(host, 8008, 5000, error)) return fail("connect", error);
    protocol::EntryInfo base;
    if (!a.lookup(a.root(), "win-mut", base, error)) return fail("lookup win-mut", error);
    const std::string name =
        "hinval-" + std::to_string(static_cast<unsigned long>(GetCurrentProcessId())) + ".bin";
    protocol::EntryInfo file;
    if (!a.create_file(base, name, 0644, file, error)) return fail("create", error);

    protocol::OpenFileResp open;
    if (!a.open_file(file, open, error, protocol::kAccessReadWrite)) return fail("open", error);
    std::vector<uint8_t> old_data(kSize, 'a');
    int64_t written = 0;
    if (!a.write_file(open, 0, old_data, written, error) || written != (int64_t)kSize) {
        return fail("write a", error);
    }
    a.close_file(file, open.file_handle, error, 0);

    const std::wstring path = drive + L"\\win-mut\\" + std::wstring(name.begin(), name.end());
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        std::fprintf(stderr, "CreateFile failed gle=%lu\n", GetLastError());
        a.unlink(base, name, error);
        return 1;
    }

    std::vector<uint8_t> buffer(kSize);
    DWORD read = 0;
    if (!ReadFile(handle, buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr) ||
        read != kSize || !all_byte(buffer, 'a')) {
        std::fprintf(stderr, "initial read: read=%lu (expected %zu of 'a')\n",
                     static_cast<unsigned long>(read), kSize);
        CloseHandle(handle);
        a.unlink(base, name, error);
        return 1;
    }
    std::printf("mounted handle prefetched %zu bytes of 'a'\n", kSize);

    if (!a.open_file(file, open, error, protocol::kAccessReadWrite)) return fail("open b", error);
    std::vector<uint8_t> new_data(kSize, 'b');
    if (!a.write_file(open, 0, new_data, written, error) || written != (int64_t)kSize) {
        return fail("write b", error);
    }
    a.close_file(file, open.file_handle, error, 0);
    // A same-size truncate is a meta operation, so the server pushes an invalidation for
    // this entry even if data-write version bumps are not queued to the watcher.
    if (!a.truncate(file, kSize, error)) return fail("truncate", error);
    std::printf("second client overwrote the file with 'b'\n");

    bool observed = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        if (SetFilePointer(handle, 0, nullptr, FILE_BEGIN) == INVALID_SET_FILE_POINTER) break;
        DWORD got = 0;
        if (!ReadFile(handle, buffer.data(), 8192, &got, nullptr) || got != 8192) break;
        bool fresh = true;
        for (DWORD i = 0; i < got; ++i) fresh = fresh && buffer[i] == 'b';
        if (fresh) {
            observed = true;
            break;
        }
    }
    const bool stale = !observed;
    std::printf("same handle saw the new data: %s\n", observed ? "yes" : "NO (stale cache)");
    CloseHandle(handle);
    a.unlink(base, name, error);
    return stale ? 1 : 0;
}
