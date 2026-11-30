// Mapped-file write/read test against a mounted BeeGFS drive.
// Writes a deterministic pattern through a Windows file mapping, flushes, then
// verifies the bytes through the BeeGFS protocol (a path independent of the cache).
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include "beegfs/client/client.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

using beegfs::client::Client;
using beegfs::protocol::EntryInfo;
using beegfs::protocol::OpenFileResp;

constexpr DWORD kSize = 65536;

std::vector<uint8_t> make_pattern() {
    std::vector<uint8_t> data(kSize);
    for (DWORD i = 0; i < kSize; ++i) data[i] = static_cast<uint8_t>((i * 17 + 3) & 0xff);
    return data;
}

int fail(const char* what, const std::string& error) {
    std::fprintf(stderr, "%s failed: %s\n", what, error.c_str());
    return 1;
}

std::string utf8(const std::wstring& wide) {
    if (wide.empty()) return {};
    const int need = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(need - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), -1, out.data(), need, nullptr, nullptr);
    return out;
}

bool mmap_write(const std::wstring& path, const std::vector<uint8_t>& data) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READWRITE, 0, kSize, nullptr);
    if (!mapping) {
        std::fprintf(stderr, "CreateFileMapping failed gle=%lu\n", GetLastError());
        CloseHandle(file);
        return false;
    }
    void* view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, kSize);
    bool ok = view != nullptr;
    if (ok) {
        std::memcpy(view, data.data(), data.size());
        if (!FlushViewOfFile(view, kSize)) {
            std::fprintf(stderr, "FlushViewOfFile failed gle=%lu\n", GetLastError());
            ok = false;
        }
        UnmapViewOfFile(view);
    } else {
        std::fprintf(stderr, "MapViewOfFile failed gle=%lu\n", GetLastError());
    }
    if (!FlushFileBuffers(file)) {
        std::fprintf(stderr, "FlushFileBuffers failed gle=%lu\n", GetLastError());
        ok = false;
    }
    CloseHandle(mapping);
    CloseHandle(file);
    return ok;
}

bool mmap_read(const std::wstring& path, const std::vector<uint8_t>& expected) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    bool ok = mapping != nullptr;
    if (ok) {
        const void* view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, kSize);
        ok = view != nullptr && std::memcmp(view, expected.data(), kSize) == 0;
        if (view) UnmapViewOfFile(view);
        CloseHandle(mapping);
    }
    CloseHandle(file);
    return ok;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    const wchar_t* drive = argc > 1 ? argv[1] : L"X:";
    const char* host = "192.0.2.10";
    const std::wstring path = std::wstring(drive) + L"\\win-mut\\mmap-cpp.bin";
    const std::vector<uint8_t> data = make_pattern();

    if (!mmap_write(path, data)) {
        std::fprintf(stderr, "mmap write failed (gle=%lu)\n", GetLastError());
        return 1;
    }
    std::printf("mapped write: %u bytes flushed\n", kSize);
    if (!mmap_read(path, data)) {
        std::fprintf(stderr, "mmap read-back mismatch\n");
        return 1;
    }
    std::printf("mapped read-back: match\n");

    Client client;
    std::string error;
    if (!client.connect(host, 8008, 5000, error)) return fail("connect", error);
    EntryInfo base;
    EntryInfo file;
    if (!client.lookup(client.root(), "win-mut", base, error)) return fail("lookup win-mut", error);
    if (!client.lookup(base, "mmap-cpp.bin", file, error)) return fail("lookup file", error);
    OpenFileResp open;
    if (!client.open_file(file, open, error)) return fail("open", error);
    std::vector<uint8_t> server;
    if (!client.read_file(open, 0, kSize, server, error)) return fail("read", error);
    client.close_file(file, open.file_handle, error);
    std::printf("protocol read-back: %zu bytes, match=%d\n", server.size(),
                server == data ? 1 : 0);
    if (server != data) return fail("verify", "content mismatch");
    std::printf("mmap test OK\n");
    return 0;
}
