// Mounted-drive writer-exclusion test: one writer PROCESS per file per mount; several
// write handles from the same process are allowed, and readers stay concurrent.
// Usage: share_policy_test X:
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <string>

namespace {

int fail(const char* what, DWORD error = 0) {
    std::fprintf(stderr, "%s failed (gle=%lu)\n", what, error);
    return 1;
}

std::wstring file_path(const std::wstring& drive, DWORD owner_pid) {
    return drive + L"\\win-mut\\share-" + std::to_wstring(owner_pid) + L".txt";
}

HANDLE open_writer(const std::wstring& path, DWORD* error) {
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    if (error) *error = GetLastError();
    return handle;
}

// Child mode: try a second writer from another process. Exit 10 when refused, 3 when the
// cross-process rule let it through; anything else is a setup failure.
int try_second_from_child(const std::wstring& drive, DWORD owner_pid) {
    DWORD error = 0;
    HANDLE second = open_writer(file_path(drive, owner_pid), &error);
    if (second == INVALID_HANDLE_VALUE) {
        std::printf("child writer refused (gle=%lu)\n", error);
        return 10;
    }
    CloseHandle(second);
    std::fprintf(stderr, "child writer was allowed\n");
    return 3;
}

// Child mode: try a truncating open (CREATE_ALWAYS) from another process. It must be refused
// without changing the existing contents. Exit 10 when refused, 11 when it was allowed.
int try_truncate_from_child(const std::wstring& drive, DWORD owner_pid) {
    HANDLE second = CreateFileW(file_path(drive, owner_pid).c_str(),
                                GENERIC_READ | GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    if (second == INVALID_HANDLE_VALUE) {
        std::printf("child truncating open refused (gle=%lu)\n", GetLastError());
        return 10;
    }
    CloseHandle(second);
    std::fprintf(stderr, "child truncating open was allowed\n");
    return 11;
}

bool spawn_and_wait(const std::wstring& exe, std::wstring command, DWORD& exit_code) {
    STARTUPINFOW startup{};
    startup.cb = sizeof startup;
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr,
                        nullptr, &startup, &process)) {
        return false;
    }
    const DWORD waited = WaitForSingleObject(process.hProcess, 30000);
    GetExitCodeProcess(process.hProcess, &exit_code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return waited == WAIT_OBJECT_0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: share_policy_test <drive>:\n");
        return 2;
    }
    const int need = MultiByteToWideChar(CP_ACP, 0, argv[1], -1, nullptr, 0);
    std::wstring drive(static_cast<size_t>(need > 0 ? need - 1 : 0), 0);
    if (need > 1) MultiByteToWideChar(CP_ACP, 0, argv[1], -1, drive.data(), need);

    if (argc == 4 && std::strcmp(argv[2], "--try-second") == 0) {
        return try_second_from_child(drive, static_cast<DWORD>(std::stoul(argv[3])));
    }
    if (argc == 4 && std::strcmp(argv[2], "--try-truncate") == 0) {
        return try_truncate_from_child(drive, static_cast<DWORD>(std::stoul(argv[3])));
    }

    const DWORD owner_pid = GetCurrentProcessId();
    const std::wstring path = file_path(drive, owner_pid);
    HANDLE writer = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    if (writer == INVALID_HANDLE_VALUE) return fail("CreateFile(writer)", GetLastError());
    const char payload[] = "share-policy";
    DWORD written = 0;
    WriteFile(writer, payload, sizeof(payload) - 1, &written, nullptr);

    // Several write handles from one process are allowed (LMDB, parquet writers).
    DWORD same_process_error = 0;
    HANDLE same_process = open_writer(path, &same_process_error);
    if (same_process == INVALID_HANDLE_VALUE) {
        CloseHandle(writer);
        return fail("same-process second writer was refused", same_process_error);
    }
    CloseHandle(same_process);
    std::printf("same-process second writer allowed\n");

    // A writer from another process must be refused.
    wchar_t exe[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, exe, MAX_PATH) == 0 ||
        GetModuleFileNameW(nullptr, exe, MAX_PATH) >= MAX_PATH) {
        CloseHandle(writer);
        return fail("GetModuleFileName", GetLastError());
    }
    std::wstring command = L"\"" + std::wstring(exe) + L"\" \"" + drive + L"\" --try-second " +
                           std::to_wstring(owner_pid);
    DWORD child_exit = 0;
    if (!spawn_and_wait(exe, command, child_exit)) {
        CloseHandle(writer);
        return fail("CreateProcess(child writer)", GetLastError());
    }
    if (child_exit != 10) {
        CloseHandle(writer);
        return fail("cross-process second writer was allowed", child_exit);
    }
    std::printf("cross-process second writer refused\n");

    // A refused truncating open must not have emptied the file. Before this check the
    // adapter truncated first and reported the sharing violation afterwards.
    std::wstring truncate_command = L"\"" + std::wstring(exe) + L"\" \"" + drive +
                                    L"\" --try-truncate " + std::to_wstring(owner_pid);
    DWORD truncate_exit = 0;
    if (!spawn_and_wait(exe, truncate_command, truncate_exit)) {
        CloseHandle(writer);
        return fail("CreateProcess(truncating writer)", GetLastError());
    }
    if (truncate_exit != 10) {
        CloseHandle(writer);
        return fail("cross-process truncating open was allowed", truncate_exit);
    }
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(writer, &size)) {
        const DWORD error = GetLastError();
        CloseHandle(writer);
        return fail("GetFileSizeEx after refused truncating open", error);
    }
    if (size.QuadPart != static_cast<LONGLONG>(sizeof(payload) - 1)) {
        CloseHandle(writer);
        std::fprintf(stderr, "refused truncating open changed the size to %lld\n",
                     static_cast<long long>(size.QuadPart));
        return 1;
    }
    std::printf("refused truncating open left the contents intact\n");

    HANDLE reader = CreateFileW(path.c_str(), GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (reader == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        CloseHandle(writer);
        return fail("reader while writer open", error);
    }
    char data[32] = {};
    DWORD read = 0;
    if (!ReadFile(reader, data, sizeof(data), &read, nullptr) || read != sizeof(payload) - 1) {
        const DWORD error = GetLastError();
        CloseHandle(reader);
        CloseHandle(writer);
        return fail("read while writer open", error);
    }
    std::printf("concurrent reader ok: %.*s\n", static_cast<int>(read), data);
    CloseHandle(reader);
    CloseHandle(writer);

    DWORD after_error = 0;
    HANDLE after = open_writer(path, &after_error);
    if (after == INVALID_HANDLE_VALUE) return fail("writer after close", after_error);
    CloseHandle(after);
    DeleteFileW(path.c_str());
    std::printf("share policy test OK\n");
    return 0;
}
