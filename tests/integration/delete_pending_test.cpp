// Mounted-drive delete-pending test: an open reader must still read after the
// name is unlinked (POSIX unlink semantics with Windows handle lifetimes).
// Usage: delete_pending_test X:
#include <windows.h>

#include <cstdio>
#include <string>

namespace {

int fail(const char* what, DWORD error = 0) {
    std::fprintf(stderr, "%s failed (gle=%lu)\n", what, error);
    return 1;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: delete_pending_test <drive>:\n");
        return 2;
    }
    const int need = MultiByteToWideChar(CP_ACP, 0, argv[1], -1, nullptr, 0);
    std::wstring drive(static_cast<size_t>(need > 0 ? need - 1 : 0), 0);
    if (need > 1) MultiByteToWideChar(CP_ACP, 0, argv[1], -1, drive.data(), need);
    const std::wstring path = drive + L"\\win-mut\\delete-pending-" +
                              std::to_wstring(GetCurrentProcessId()) + L".txt";
    const char payload[] = "delete-pending-data";

    HANDLE writer = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ,
                                nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (writer == INVALID_HANDLE_VALUE) return fail("CreateFile(writer)", GetLastError());
    DWORD written = 0;
    if (!WriteFile(writer, payload, sizeof(payload) - 1, &written, nullptr)) {
        return fail("WriteFile", GetLastError());
    }

    HANDLE reader = CreateFileW(path.c_str(), GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (reader == INVALID_HANDLE_VALUE) return fail("CreateFile(reader)", GetLastError());

    CloseHandle(writer);
    if (!DeleteFileW(path.c_str())) return fail("DeleteFile", GetLastError());

    char data[64] = {};
    DWORD read = 0;
    if (!ReadFile(reader, data, sizeof(data), &read, nullptr)) {
        const DWORD error = GetLastError();
        CloseHandle(reader);
        return fail("ReadFile after delete", error);
    }
    CloseHandle(reader);
    const std::string content(data, read);
    std::printf("read %lu bytes after delete: %s\n", read, content.c_str());
    if (content != payload) {
        std::fprintf(stderr, "content mismatch\n");
        return 1;
    }
    std::printf("delete-pending test OK\n");
    return 0;
}
