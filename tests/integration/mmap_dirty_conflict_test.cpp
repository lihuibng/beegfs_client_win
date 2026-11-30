// Diagnostic: what happens when a remote client truncates a file while the mounted client has
// dirty memory-mapped pages? The meta pushes an invalidation; the patched driver flushes and
// purges the section, so the dirty pages may be written back after the truncate and re-extend
// the file. Prints the server size after the invalidation and after the local close.
// usage: mmap_dirty_conflict_test X: [host]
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

bool server_size(client::Client& b, const protocol::EntryInfo& file, int64_t& size) {
    protocol::StatData stat;
    std::string error;
    if (!b.stat(file, stat, error)) {
        std::fprintf(stderr, "stat failed: %s\n", error.c_str());
        return false;
    }
    size = stat.file_size;
    return true;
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
    protocol::EntryInfo dir;
    if (!b.lookup(b.root(), "win-mut", dir, error)) return fail("lookup win-mut", error);
    const std::string name =
        "dirtyconf-" + std::to_string(static_cast<unsigned long>(GetCurrentProcessId())) + ".bin";
    protocol::EntryInfo file;
    if (!b.create_file(dir, name, 0644, file, error)) return fail("create", error);
    protocol::OpenFileResp open;
    if (!b.open_file(file, open, error, protocol::kAccessReadWrite)) return fail("open", error);
    std::vector<uint8_t> data(kSize, 'a');
    int64_t written = 0;
    if (!b.write_file(open, 0, data, written, error) || written != static_cast<int64_t>(kSize)) {
        return fail("write", error);
    }
    b.close_file(file, open.file_handle, error, 0);

    const std::wstring wide_name(name.begin(), name.end());
    const std::wstring path = drive + L"\\win-mut\\" + wide_name;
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

    // Dirty two pages through the mapping without flushing them.
    view[0] = 'x';
    view[4096] = 'y';
    std::printf("dirty pages written at offsets 0 and 4096 (not flushed)\n");

    const char* size_env = std::getenv("BEEGFS_DIRTY_TRUNCATE_SIZE");
    const int64_t truncate_to = size_env ? std::strtoll(size_env, nullptr, 10) : 0;
    if (!b.truncate(file, truncate_to, error)) return fail("truncate", error);
    std::printf("second client truncated to %lld\n", static_cast<long long>(truncate_to));

    // Give the push invalidation time to flush/purge the section.
    std::this_thread::sleep_for(std::chrono::seconds(2));
    int64_t after_invalidation = -1;
    if (!server_size(b, file, after_invalidation)) return 1;
    std::printf("server size after invalidation/purge: %lld\n",
                static_cast<long long>(after_invalidation));

    // Closing the mapping may flush dirty pages again.
    UnmapViewOfFile(view);
    CloseHandle(mapping);
    CloseHandle(handle);
    std::this_thread::sleep_for(std::chrono::seconds(1));
    int64_t after_close = -1;
    if (!server_size(b, file, after_close)) return 1;
    std::printf("server size after local close: %lld\n", static_cast<long long>(after_close));
    const bool preserved = after_invalidation == truncate_to && after_close == truncate_to;
    std::printf("remote truncate preserved: %s\n", preserved ? "yes" : "NO (size changed)");
    if (after_close > 0) {
        protocol::OpenFileResp reader;
        std::vector<uint8_t> first;
        if (b.open_file(file, reader, error, protocol::kAccessRead)) {
            if (b.read_file(reader, 0, 1, first, error) && !first.empty()) {
                std::printf("first byte after close: '%c'\n", first[0]);
            }
            b.close_file(file, reader.file_handle, error, 0);
        }
    }

    std::string ignored;
    b.unlink(dir, name, ignored);
    return preserved ? 0 : 1;
}
