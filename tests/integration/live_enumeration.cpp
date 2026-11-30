// Directory enumeration regression test (mount required).
//   1. Creates N files (default 2300, three page boundaries at the current 256-entry page).
//   2. Enumerates with FindFirstFileW/FindNextFileW and checks every name exactly once.
//   3. Calls NtQueryDirectoryFile with RestartScan=TRUE twice on one directory handle;
//      both calls must return the same first entry (an empty marker restarts the query).
// usage: live_enumeration X: [count] [threads]
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

namespace {
constexpr ULONG kFileDirectoryInformation = 1;
struct IoStatusBlock {
    LONG Status;
    ULONG_PTR Information;
};
struct UnicodeString {
    USHORT length;
    USHORT maximum_length;
    PWSTR buffer;
};
struct FileDirectoryInformation {
    ULONG next_entry_offset;
    ULONG file_index;
    LARGE_INTEGER creation_time;
    LARGE_INTEGER last_access_time;
    LARGE_INTEGER last_write_time;
    LARGE_INTEGER change_time;
    LARGE_INTEGER end_of_file;
    LARGE_INTEGER allocation_size;
    ULONG file_attributes;
    ULONG file_name_length;
    WCHAR file_name[1];
};
using NtQueryDirectoryFileFn = LONG(NTAPI*)(HANDLE, HANDLE, PVOID, PVOID, IoStatusBlock*, PVOID,
                                            ULONG, ULONG, BOOLEAN, UnicodeString*, BOOLEAN);

bool restart_first_name(HANDLE dir, NtQueryDirectoryFileFn query, std::wstring& name) {
    std::vector<unsigned char> buffer(4096);
    IoStatusBlock iosb{};
    const LONG status =
        query(dir, nullptr, nullptr, nullptr, &iosb, buffer.data(),
              static_cast<ULONG>(buffer.size()), kFileDirectoryInformation, TRUE, nullptr, TRUE);
    if (status < 0) {
        std::fprintf(stderr, "NtQueryDirectoryFile status=0x%lx\n",
                     static_cast<unsigned long>(status));
        return false;
    }
    const auto* info = reinterpret_cast<const FileDirectoryInformation*>(buffer.data());
    name.assign(info->file_name, info->file_name_length / sizeof(WCHAR));
    return true;
}

bool next_name(HANDLE dir, NtQueryDirectoryFileFn query, std::wstring& name) {
    std::vector<unsigned char> buffer(4096);
    IoStatusBlock iosb{};
    const LONG status =
        query(dir, nullptr, nullptr, nullptr, &iosb, buffer.data(),
              static_cast<ULONG>(buffer.size()), kFileDirectoryInformation, TRUE, nullptr, FALSE);
    if (status < 0) return false;  // end of directory or error
    const auto* info = reinterpret_cast<const FileDirectoryInformation*>(buffer.data());
    name.assign(info->file_name, info->file_name_length / sizeof(WCHAR));
    return true;
}
}  // namespace

int wmain(int argc, wchar_t** argv) {
    const std::wstring drive = argc > 1 ? argv[1] : L"X:";
    const int count = argc > 2 ? _wtoi(argv[2]) : 2300;
    const int threads = argc > 3 ? _wtoi(argv[3]) : 8;
    const std::wstring dir = drive + L"\\win-mut\\enum-" +
                             std::to_wstring(static_cast<unsigned long>(GetCurrentProcessId()));

    if (!CreateDirectoryW(dir.c_str(), nullptr)) {
        std::fprintf(stderr, "CreateDirectory failed gle=%lu\n", GetLastError());
        return 1;
    }

    std::atomic<int> next{0};
    std::atomic<int> created{0};
    std::vector<std::thread> workers;
    for (int t = 0; t < threads; ++t) {
        workers.emplace_back([&] {
            for (;;) {
                const int i = next.fetch_add(1);
                if (i >= count) return;
                const std::wstring path = dir + L"\\f-" + std::to_wstring(i) + L".dat";
                HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                       FILE_ATTRIBUTE_NORMAL, nullptr);
                if (h == INVALID_HANDLE_VALUE) {
                    std::fprintf(stderr, "create %d failed gle=%lu\n", i, GetLastError());
                    continue;
                }
                CloseHandle(h);
                ++created;
            }
        });
    }
    for (auto& worker : workers) worker.join();
    std::printf("created %d/%d files in %ls\n", created.load(), count, dir.c_str());

    // Full enumeration.
    std::unordered_set<std::wstring> seen;
    size_t listed = 0;
    WIN32_FIND_DATAW data{};
    HANDLE find = FindFirstFileW((dir + L"\\*").c_str(), &data);
    if (find == INVALID_HANDLE_VALUE) {
        std::fprintf(stderr, "FindFirstFile failed gle=%lu\n", GetLastError());
        return 1;
    }
    do {
        const std::wstring name = data.cFileName;
        if (name == L"." || name == L"..") continue;
        ++listed;
        seen.insert(name);
    } while (FindNextFileW(find, &data));
    FindClose(find);
    const bool enum_ok = listed == static_cast<size_t>(created.load()) && seen.size() == listed;
    std::printf("enumerated %zu entries, %zu unique: %s\n", listed, seen.size(),
                enum_ok ? "OK" : "FAILED");

    // Restart on one directory handle: an empty marker must restart, not return EOF.
    bool restart_ok = false;
    HANDLE dir_handle = CreateFileW(
        dir.c_str(), FILE_LIST_DIRECTORY | SYNCHRONIZE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    auto query = reinterpret_cast<NtQueryDirectoryFileFn>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryDirectoryFile"));
    if (dir_handle != INVALID_HANDLE_VALUE && query) {
        std::wstring first;
        std::wstring again;
        std::wstring second;
        restart_ok = restart_first_name(dir_handle, query, first) &&
                     restart_first_name(dir_handle, query, again) && first == again &&
                     next_name(dir_handle, query, second) && second != first;
        std::printf("restart scan: first=%ls again=%ls second=%ls %s\n", first.c_str(),
                    again.c_str(), second.c_str(), restart_ok ? "OK" : "FAILED");
    } else {
        std::fprintf(stderr, "directory handle or NtQueryDirectoryFile unavailable\n");
    }
    if (dir_handle != INVALID_HANDLE_VALUE) CloseHandle(dir_handle);

    // Clean up only on success; a failure keeps the tree as evidence.
    if (enum_ok && restart_ok) {
        for (int i = 0; i < count; ++i) {
            const std::wstring path = dir + L"\\f-" + std::to_wstring(i) + L".dat";
            DeleteFileW(path.c_str());
        }
        RemoveDirectoryW(dir.c_str());
    } else {
        std::printf("test data kept under %ls\n", dir.c_str());
    }
    std::printf("live enumeration: %s\n", (enum_ok && restart_ok) ? "OK" : "FAILED");
    return (enum_ok && restart_ok) ? 0 : 1;
}
