// Windows extended-attribute set/query test through a mounted BeeGFS drive.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winternl.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {
typedef NTSTATUS(NTAPI* NtSetEaFileFn)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG);
typedef NTSTATUS(NTAPI* NtQueryEaFileFn)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, BOOLEAN,
                                         PVOID, ULONG, PULONG, BOOLEAN);
}  // namespace

int wmain(int argc, wchar_t** argv) {
    const wchar_t* drive = argc > 1 ? argv[1] : L"X:";
    const std::wstring mode = argc > 2 ? argv[2] : L"roundtrip";
    const bool persist = mode == L"set" || mode == L"check";
    const std::wstring file_name = persist ? L"ea-persist.txt" : L"ea-test.txt";
    const std::wstring path = std::wstring(drive) + L"\\win-mut\\" + file_name;
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                              mode == L"check" ? OPEN_EXISTING : CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        std::fprintf(stderr, "CreateFile failed gle=%lu\n", GetLastError());
        return 1;
    }

    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    auto set_ea = reinterpret_cast<NtSetEaFileFn>(GetProcAddress(ntdll, "NtSetEaFile"));
    auto query_ea = reinterpret_cast<NtQueryEaFileFn>(GetProcAddress(ntdll, "NtQueryEaFile"));
    if (!set_ea || !query_ea) {
        std::fprintf(stderr, "missing ntdll EA APIs\n");
        CloseHandle(file);
        return 1;
    }

    // One FILE_FULL_EA_INFORMATION: "test" = "abc".
    const char name[] = "test";
    const char value[] = "abc";
    const size_t entry_size = 8 + sizeof(name) + sizeof(value);
    std::vector<uint8_t> buffer(entry_size, 0);
    buffer[5] = static_cast<uint8_t>(sizeof(name) - 1);  // EaNameLength
    buffer[6] = static_cast<uint8_t>(sizeof(value) - 1); // EaValueLength low byte
    std::memcpy(buffer.data() + 8, name, sizeof(name));
    std::memcpy(buffer.data() + 8 + sizeof(name), value, sizeof(value));

    IO_STATUS_BLOCK iosb{};
    NTSTATUS status = set_ea(file, &iosb, buffer.data(), static_cast<ULONG>(entry_size));
    if (status != 0) {
        std::fprintf(stderr, "NtSetEaFile status=0x%08lX\n", static_cast<unsigned long>(status));
        CloseHandle(file);
        return 1;
    }

    std::vector<uint8_t> queried(1024);
    IO_STATUS_BLOCK iosb2{};
    status = query_ea(file, &iosb2, queried.data(), static_cast<ULONG>(queried.size()), FALSE,
                      nullptr, 0, nullptr, FALSE);
    if (status != 0) {
        std::fprintf(stderr, "NtQueryEaFile status=0x%08lX\n", static_cast<unsigned long>(status));
        CloseHandle(file);
        return 1;
    }
    const auto end = queried.begin() + iosb2.Information;
    const bool found = std::search(queried.begin(), end, value, value + sizeof(value) - 1) != end;
    std::printf("EA set/query: information=%llu value_found=%d\n",
                static_cast<unsigned long long>(iosb2.Information), found ? 1 : 0);
    CloseHandle(file);
    if (!persist) DeleteFileW(path.c_str());
    return found ? 0 : 1;
}
