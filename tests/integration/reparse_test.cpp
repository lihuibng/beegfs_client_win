// Mounted-drive symlink reparse test: verifies a BeeGFS symlink is exposed as
// an NT symlink reparse point and that following it returns the target data.
// Usage: reparse_test X: win-mut\dir\rel-link.txt [expected-text]
#include <windows.h>

#include <cstddef>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>

#ifndef IO_REPARSE_TAG_SYMLINK
#define IO_REPARSE_TAG_SYMLINK 0xA000000CL
#endif
#ifndef SYMLINK_FLAG_RELATIVE
#define SYMLINK_FLAG_RELATIVE 1
#endif

struct SymlinkReparseHeader {
    ULONG tag;
    USHORT data_length;
    USHORT reserved;
    USHORT substitute_offset;
    USHORT substitute_length;
    USHORT print_offset;
    USHORT print_length;
    ULONG flags;
    WCHAR path[1];
};

namespace {

std::wstring widen(const char* text) {
    const int need = MultiByteToWideChar(CP_ACP, 0, text, -1, nullptr, 0);
    std::wstring out(static_cast<size_t>(need > 0 ? need - 1 : 0), 0);
    if (need > 1) MultiByteToWideChar(CP_ACP, 0, text, -1, out.data(), need);
    return out;
}

int fail(const char* what, DWORD error = 0) {
    if (error) {
        std::fprintf(stderr, "%s failed (gle=%lu)\n", what, error);
    } else {
        std::fprintf(stderr, "%s failed\n", what);
    }
    return 1;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: reparse_test <drive>: <dir\\link> [expected-text]\n");
        return 2;
    }
    const std::wstring path = widen(argv[1]) + L"\\" + widen(argv[2]);

    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              nullptr, OPEN_EXISTING,
                              FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) return fail("CreateFile(OPEN_REPARSE_POINT)", GetLastError());
    BY_HANDLE_FILE_INFORMATION handle_info{};
    if (!GetFileInformationByHandle(file, &handle_info)) {
        CloseHandle(file);
        return fail("GetFileInformationByHandle", GetLastError());
    }
    if ((handle_info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
        CloseHandle(file);
        return fail("FILE_ATTRIBUTE_REPARSE_POINT missing on OPEN_REPARSE_POINT handle");
    }

    std::vector<BYTE> buffer(16 * 1024);
    DWORD returned = 0;
    if (!DeviceIoControl(file, FSCTL_GET_REPARSE_POINT, nullptr, 0, buffer.data(),
                         static_cast<DWORD>(buffer.size()), &returned, nullptr)) {
        const DWORD error = GetLastError();
        CloseHandle(file);
        return fail("FSCTL_GET_REPARSE_POINT", error);
    }
    CloseHandle(file);

    auto* reparse = reinterpret_cast<SymlinkReparseHeader*>(buffer.data());
    if (reparse->tag != IO_REPARSE_TAG_SYMLINK) {
        std::fprintf(stderr, "unexpected reparse tag 0x%08lX\n", reparse->tag);
        return 1;
    }
    constexpr size_t kHeaderBytes = offsetof(SymlinkReparseHeader, path);
    const size_t substitute_end = kHeaderBytes + reparse->substitute_offset +
                                  reparse->substitute_length;
    const size_t print_end = kHeaderBytes + reparse->print_offset + reparse->print_length;
    if (substitute_end > returned || print_end > returned || reparse->substitute_length == 0 ||
        reparse->print_length == 0) {
        std::fprintf(stderr, "reparse name offsets out of range\n");
        return 1;
    }
    const WCHAR* substitute = reparse->path + reparse->substitute_offset / sizeof(WCHAR);
    const WCHAR* print_name = reparse->path + reparse->print_offset / sizeof(WCHAR);
    std::printf("reparse tag=0x%08lX flags=0x%lX target=%ls print=%ls\n", reparse->tag,
                reparse->flags, substitute, print_name);
    if ((reparse->flags & SYMLINK_FLAG_RELATIVE) == 0 &&
        reparse->print_length >= 4 * sizeof(WCHAR) &&
        wcsncmp(print_name, L"\\??\\", 4) == 0) {
        std::fprintf(stderr, "absolute link PrintName still carries the \\??\\ prefix\n");
        return 1;
    }

    file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                       FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return fail("CreateFile(follow)", GetLastError());
    char data[256] = {};
    DWORD read = 0;
    if (!ReadFile(file, data, sizeof(data), &read, nullptr)) {
        const DWORD error = GetLastError();
        CloseHandle(file);
        return fail("ReadFile", error);
    }
    CloseHandle(file);
    const std::string content(data, read);
    std::printf("follow read %lu bytes: %s\n", read, content.c_str());

    if (argc > 3 && content != argv[3]) {
        std::fprintf(stderr, "content mismatch: expected '%s'\n", argv[3]);
        return 1;
    }
    std::printf("reparse test OK\n");
    return 0;
}
