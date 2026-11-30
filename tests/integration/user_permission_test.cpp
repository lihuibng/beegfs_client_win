// Windows-user permission probe for an identity.conf-mapped BeeGFS mount.
// Logs on as a local user, impersonates it, then reads and writes through the drive.
// usage: user_permission_test X: username password read|write [relative-path]
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <cstdio>
#include <cwchar>
#include <string>
#include <vector>

namespace {

std::wstring widen(const char* text) {
    const int need = MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
    std::wstring out(static_cast<size_t>(need > 0 ? need - 1 : 0), L'\0');
    if (need > 1) MultiByteToWideChar(CP_UTF8, 0, text, -1, out.data(), need);
    return out;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 5) {
        std::fprintf(stderr,
                     "usage: user_permission_test X: user password read|write [relative-path]\n");
        return 2;
    }
    const std::wstring drive = argv[1];
    const std::wstring user = argv[2];
    const std::wstring password = argv[3];
    const std::wstring mode = argv[4];
    const std::wstring relative = argc > 5 ? argv[5] : L"win-mut\\userperm.txt";
    const std::wstring path = drive + L"\\" + relative;

    HANDLE token = nullptr;
    if (!LogonUserW(user.c_str(), L".", password.c_str(), LOGON32_LOGON_INTERACTIVE,
                    LOGON32_PROVIDER_DEFAULT, &token)) {
        std::fprintf(stderr, "LogonUser(%ls) failed gle=%lu\n", user.c_str(), GetLastError());
        return 3;
    }
    if (!ImpersonateLoggedOnUser(token)) {
        std::fprintf(stderr, "ImpersonateLoggedOnUser failed gle=%lu\n", GetLastError());
        CloseHandle(token);
        return 3;
    }

    int result = 1;
    if (mode == L"probe") {
        HANDLE probe = CreateFileW(L"C:\\Windows\\win.ini", GENERIC_READ,
                                   FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
        std::printf("probe win.ini: %s gle=%lu\n",
                    probe == INVALID_HANDLE_VALUE ? "denied" : "allowed", GetLastError());
        if (probe != INVALID_HANDLE_VALUE) CloseHandle(probe);
        result = 0;
    } else if (mode == L"write") {
        HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        const DWORD create_error = GetLastError();
        if (file == INVALID_HANDLE_VALUE) {
            std::printf("write-open denied: gle=%lu\n", create_error);
            result = create_error == ERROR_ACCESS_DENIED ? 0 : 1;
        } else {
            const char payload[] = "permission-payload";
            DWORD written = 0;
            const BOOL ok = WriteFile(file, payload, sizeof(payload) - 1, &written, nullptr);
            std::printf("write-open allowed: %lu bytes\n",
                        static_cast<unsigned long>(written));
            CloseHandle(file);
            result = ok ? 0 : 1;
        }
    } else {
        HANDLE file = CreateFileW(path.c_str(), GENERIC_READ,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            std::printf("read-open failed: gle=%lu\n", GetLastError());
            result = 1;
        } else {
            char buffer[64] = {};
            DWORD got = 0;
            const BOOL ok = ReadFile(file, buffer, sizeof(buffer) - 1, &got, nullptr);
            std::printf("read-open allowed: read=%lu\n", static_cast<unsigned long>(got));
            CloseHandle(file);
            result = ok ? 0 : 1;
        }
    }

    RevertToSelf();
    CloseHandle(token);
    return result;
}
