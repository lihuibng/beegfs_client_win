// Cross-client memory-mapping visibility probe.
// A mounted client maps a file read/write; a second protocol client overwrites it and then
// the test reports whether the mapped view observed the new bytes. It also reports whether
// a mapped write becomes visible to the second client after FlushViewOfFile/FlushFileBuffers.
// usage: mmap_cross_client_test X: [host]
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "beegfs/client/client.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

using namespace beegfs;

namespace {
constexpr size_t kSize = 64 * 1024;

int fail(const char* what, const std::string& error) {
    std::fprintf(stderr, "%s failed: %s\n", what, error.c_str());
    return 1;
}
}  // namespace

int wmain(int argc, wchar_t** argv) {
    const std::wstring drive = argc > 1 ? argv[1] : L"X:";
    std::string host = "192.0.2.20";
    if (argc > 2) {
        const int need = WideCharToMultiByte(CP_UTF8, 0, argv[2], -1, nullptr, 0, nullptr, nullptr);
        host.resize(static_cast<size_t>(need > 0 ? need - 1 : 0));
        if (need > 1) {
            WideCharToMultiByte(CP_UTF8, 0, argv[2], -1, host.data(), need, nullptr, nullptr);
        }
    }

    client::Client b;
    std::string error;
    if (!b.connect(host, 8008, 5000, error)) return fail("connect", error);
    protocol::EntryInfo base;
    if (!b.lookup(b.root(), "win-mut", base, error)) return fail("lookup win-mut", error);
    const std::string name =
        "mmapcross-" + std::to_string(static_cast<unsigned long>(GetCurrentProcessId())) + ".bin";
    protocol::EntryInfo file;
    if (!b.create_file(base, name, 0644, file, error)) return fail("create", error);
    protocol::OpenFileResp open;
    if (!b.open_file(file, open, error, protocol::kAccessReadWrite)) return fail("open", error);
    std::vector<uint8_t> data(kSize, 'a');
    int64_t written = 0;
    if (!b.write_file(open, 0, data, written, error) || written != (int64_t)kSize) {
        return fail("write a", error);
    }
    b.close_file(file, open.file_handle, error, 0);

    const std::wstring path = drive + L"\\win-mut\\" + std::wstring(name.begin(), name.end());
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        std::fprintf(stderr, "CreateFile failed gle=%lu\n", GetLastError());
        return 1;
    }
    HANDLE mapping = CreateFileMappingW(handle, nullptr, PAGE_READWRITE, 0, kSize, nullptr);
    auto* view = mapping ? static_cast<uint8_t*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0,
                                                               kSize))
                         : nullptr;
    if (!view) {
        std::fprintf(stderr, "mapping failed gle=%lu\n", GetLastError());
        CloseHandle(handle);
        return 1;
    }
    std::printf("mapped view initial byte='%c'\n", view[0]);
    // BeeGFS stat times have one-second resolution: a same-size overwrite inside the same
    // second is invisible to the coherence poll, so let the clock move first.
    if (const char* delay = std::getenv("BEEGFS_MMAP_TEST_DELAY_MS")) {
        std::this_thread::sleep_for(std::chrono::milliseconds(std::atoi(delay)));
    }

    // Second client overwrites the file and truncates to force a meta invalidation.
    if (!b.open_file(file, open, error, protocol::kAccessReadWrite)) return fail("open b", error);
    std::vector<uint8_t> newer(kSize, 'b');
    if (!b.write_file(open, 0, newer, written, error) || written != (int64_t)kSize) {
        return fail("write b", error);
    }
    b.close_file(file, open.file_handle, error, 0);
    // A size change makes the meta push an invalidation for the entry. With
    // BEEGFS_MMAP_TEST_SAMESIZE=1 the overwrite keeps the size; this lab's meta still pushes
    // because the mtime moves, and without push the mount's coherence poll (default on,
    // BEEGFS_MMAP_COHERENCE_MS) can refresh the mapped view.
    const bool same_size = std::getenv("BEEGFS_MMAP_TEST_SAMESIZE") != nullptr;
    if (!same_size && !b.truncate(file, kSize / 2, error)) return fail("truncate", error);

    auto deadline = std::chrono::steady_clock::now() +
                    std::chrono::seconds(same_size ? 20 : 5);
    bool reads_updated = false;
    while (std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        if (*static_cast<volatile uint8_t*>(view) == 'b') {
            reads_updated = true;
            break;
        }
    }
    std::printf("mapped view after remote overwrite (%s): byte='%c' (%s)\n",
                same_size ? "same-size (no truncate)" : "truncated, meta push",
                *static_cast<volatile uint8_t*>(view), reads_updated ? "fresh" : "STALE");

    // Local WriteFile on the same handle, then FlushFileBuffers: does the mapped view update?
    {
        const char fresh_byte = 'd';
        DWORD done = 0;
        SetFilePointer(handle, 0, nullptr, FILE_BEGIN);
        const BOOL wrote = WriteFile(handle, &fresh_byte, 1, &done, nullptr);
        FlushFileBuffers(handle);
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        const uint8_t mapped_byte = *static_cast<volatile uint8_t*>(view);
        std::printf("local WriteFile ok=%d; mapped view byte='%c' (%s)\n", wrote ? 1 : 0,
                    mapped_byte, mapped_byte == 'd' ? "updated" : "stale");
    }

    // Mapped write -> full flush; check whether the second client sees it.
    view[0] = 'c';
    FlushViewOfFile(view, kSize);
    FlushFileBuffers(handle);
    protocol::OpenFileResp reader;
    std::vector<uint8_t> check;
    bool mapped_write_visible = false;
    if (b.open_file(file, reader, error, protocol::kAccessRead)) {
        if (b.read_file(reader, 0, 16, check, error) && !check.empty()) {
            mapped_write_visible = check[0] == 'c';
        }
        b.close_file(file, reader.file_handle, error, 0);
    }
    std::printf("mapped write visible to second client after flush: %s\n",
                mapped_write_visible ? "yes" : "no");

    UnmapViewOfFile(view);
    CloseHandle(mapping);
    CloseHandle(handle);
    b.unlink(base, name, error);
    return 0;
}
