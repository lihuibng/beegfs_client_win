// Windows filesystem semantics comparison harness (docs/COMPATIBILITY.md).
//
// Runs the same Win32 cases against any target root (NTFS, BeeGFS mount, SMB) and
// reports PASS / FAIL / SKIP / UNSUPPORTED / INCONCLUSIVE / TIMEOUT per case as JSONL
// and JUnit XML. Exit code is non-zero if any case FAILs or TIMEOUTs.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <aclapi.h>
#include <winioctl.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

enum class Status { Pass, Fail, Skip, Unsupported, Inconclusive, Timeout };

const char* status_name(Status status) {
    switch (status) {
        case Status::Pass: return "PASS";
        case Status::Fail: return "FAIL";
        case Status::Skip: return "SKIP";
        case Status::Unsupported: return "UNSUPPORTED";
        case Status::Inconclusive: return "INCONCLUSIVE";
        case Status::Timeout: return "TIMEOUT";
    }
    return "FAIL";
}

struct CaseStatus {
    Status status;
    std::string message;
};

[[noreturn]] void stop(Status status, std::string message) {
    throw CaseStatus{status, std::move(message)};
}
[[noreturn]] void fail(std::string message) { stop(Status::Fail, std::move(message)); }
[[noreturn]] void skip(std::string message) { stop(Status::Skip, std::move(message)); }
[[noreturn]] void unsupported(std::string message) {
    stop(Status::Unsupported, std::move(message));
}

std::string utf8(const std::wstring& text) {
    if (text.empty()) return {};
    const int need = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                         nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(need), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), need,
                        nullptr, nullptr);
    return out;
}

std::wstring wide(const std::string& text) {
    if (text.empty()) return {};
    const int need = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                         nullptr, 0);
    std::wstring out(static_cast<size_t>(need), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), need);
    return out;
}

std::string win32_text(DWORD code) {
    wchar_t* buffer = nullptr;
    const DWORD length = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, code, 0, reinterpret_cast<wchar_t*>(&buffer), 0, nullptr);
    std::string text = length && buffer ? utf8(std::wstring(buffer, length)) : std::string();
    if (buffer) LocalFree(buffer);
    while (!text.empty() && (text.back() == '\r' || text.back() == '\n')) text.pop_back();
    return text.empty() ? "error " + std::to_string(code) : text;
}

struct Options {
    std::string target = "ntfs";
    std::wstring root;
    std::string suite = "all";
    std::string filter;
    std::wstring jsonl;
    std::wstring junit;
    uint64_t seed = 1;
    int timeout_seconds = 120;
    int stress_seconds = 5;
    int size_mb = 4;
    bool keep_all = false;
    bool list = false;
    bool worker = false;
    std::vector<std::wstring> worker_args;
};

struct Ctx {
    const Options* options = nullptr;
    std::wstring dir;
    std::chrono::steady_clock::time_point deadline;
    std::mt19937_64 rng{1};

    bool beegfs() const { return options && options->target == "beegfs"; }
};

void check_deadline(const Ctx& ctx) {
    if (std::chrono::steady_clock::now() > ctx.deadline) {
        stop(Status::Timeout, "case deadline exceeded");
    }
}

struct Handles {
    HANDLE h = INVALID_HANDLE_VALUE;
    Handles() = default;
    explicit Handles(HANDLE handle) : h(handle) {}
    Handles(const Handles&) = delete;
    Handles& operator=(const Handles&) = delete;
    Handles(Handles&& other) noexcept : h(other.h) { other.h = INVALID_HANDLE_VALUE; }
    Handles& operator=(Handles&& other) noexcept {
        if (this != &other) {
            reset();
            h = other.h;
            other.h = INVALID_HANDLE_VALUE;
        }
        return *this;
    }
    ~Handles() { reset(); }
    void reset() {
        if (h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
            h = INVALID_HANDLE_VALUE;
        }
    }
};

std::wstring join(const std::wstring& dir, const std::wstring& name) {
    if (dir.empty()) return name;
    if (dir.back() == L'\\' || dir.back() == L'/') return dir + name;
    return dir + L"\\" + name;
}

HANDLE open_file(const std::wstring& path, DWORD access, DWORD share, DWORD disposition,
                 DWORD flags = FILE_ATTRIBUTE_NORMAL) {
    return CreateFileW(path.c_str(), access, share, nullptr, disposition, flags, nullptr);
}

[[noreturn]] void fail_win32(const std::string& what, DWORD code) {
    fail(what + ": " + win32_text(code) + " (" + std::to_string(code) + ")");
}

Handles require_open(const std::wstring& path, DWORD access,
                     DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                     DWORD disposition = OPEN_EXISTING, DWORD flags = FILE_ATTRIBUTE_NORMAL) {
    HANDLE handle = open_file(path, access, share, disposition, flags);
    if (handle == INVALID_HANDLE_VALUE) {
        fail_win32("CreateFile " + utf8(path), GetLastError());
    }
    return Handles(handle);
}

void write_all(HANDLE handle, const void* data, size_t length) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    size_t done = 0;
    while (done < length) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(length - done, 1u << 30));
        DWORD written = 0;
        if (!WriteFile(handle, bytes + done, chunk, &written, nullptr)) {
            fail_win32("WriteFile", GetLastError());
        }
        if (written == 0) fail("WriteFile wrote zero bytes");
        done += written;
    }
}

std::vector<uint8_t> read_exact(Ctx& ctx, HANDLE handle, uint64_t offset, size_t length) {
    check_deadline(ctx);
    if (length == 0) return {};
    LARGE_INTEGER position{};
    position.QuadPart = static_cast<LONGLONG>(offset);
    if (!SetFilePointerEx(handle, position, nullptr, FILE_BEGIN)) {
        fail_win32("SetFilePointerEx", GetLastError());
    }
    std::vector<uint8_t> out(length);
    size_t done = 0;
    while (done < length) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(length - done, 1u << 30));
        DWORD got = 0;
        if (!ReadFile(handle, out.data() + done, chunk, &got, nullptr)) {
            fail_win32("ReadFile", GetLastError());
        }
        if (got == 0) out.resize(done);
        if (got == 0) break;
        done += got;
    }
    out.resize(done);
    return out;
}

uint64_t handle_size(HANDLE handle) {
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(handle, &size)) fail_win32("GetFileSizeEx", GetLastError());
    return static_cast<uint64_t>(size.QuadPart);
}

void set_size(HANDLE handle, uint64_t size) {
    LARGE_INTEGER position{};
    position.QuadPart = static_cast<LONGLONG>(size);
    if (!SetFilePointerEx(handle, position, nullptr, FILE_BEGIN) || !SetEndOfFile(handle)) {
        fail_win32("SetEndOfFile", GetLastError());
    }
}

void flush_file(HANDLE handle) {
    if (!FlushFileBuffers(handle)) fail_win32("FlushFileBuffers", GetLastError());
}

std::vector<uint8_t> make_pattern(size_t length, uint64_t seed) {
    std::vector<uint8_t> out(length);
    std::mt19937_64 rng(seed);
    for (auto& byte : out) byte = static_cast<uint8_t>(rng() & 0xFF);
    return out;
}

void verify_bytes(const std::vector<uint8_t>& got, const std::vector<uint8_t>& expected,
                  const std::string& what) {
    if (got.size() != expected.size()) {
        fail(what + ": size " + std::to_string(got.size()) + ", expected " +
             std::to_string(expected.size()));
    }
    for (size_t i = 0; i < got.size(); ++i) {
        if (got[i] != expected[i]) {
            fail(what + ": byte mismatch at " + std::to_string(i));
        }
    }
}

bool directory_exists(const std::wstring& path) {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
}

void ensure_directory(const std::wstring& path) {
    if (directory_exists(path)) return;
    if (!CreateDirectoryW(path.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
        fail_win32("CreateDirectory " + utf8(path), GetLastError());
    }
}

void remove_tree(const std::wstring& path) {
    WIN32_FIND_DATAW data{};
    HANDLE find = FindFirstFileW(join(path, L"*").c_str(), &data);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(data.cFileName, L".") == 0 || wcscmp(data.cFileName, L"..") == 0) continue;
            const std::wstring child = join(path, data.cFileName);
            if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                remove_tree(child);
            } else {
                SetFileAttributesW(child.c_str(), FILE_ATTRIBUTE_NORMAL);
                DeleteFileW(child.c_str());
            }
        } while (FindNextFileW(find, &data));
        FindClose(find);
    }
    RemoveDirectoryW(path.c_str());
}

std::wstring sanitize(std::string name) {
    std::wstring out;
    for (char c : name) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_') {
            out.push_back(static_cast<wchar_t>(c));
        } else if (c == '.') {
            out.push_back(L'_');
        }
    }
    if (out.size() > 48) out.resize(48);
    return out;
}

struct ScopedCwd {
    std::wstring previous;
    explicit ScopedCwd(const std::wstring& dir) {
        wchar_t buffer[MAX_PATH];
        if (GetCurrentDirectoryW(MAX_PATH, buffer)) previous = buffer;
        if (!SetCurrentDirectoryW(dir.c_str())) fail_win32("SetCurrentDirectory", GetLastError());
    }
    ~ScopedCwd() {
        if (!previous.empty()) SetCurrentDirectoryW(previous.c_str());
    }
};

// ---------------------------------------------------------------------------
// Cases
// ---------------------------------------------------------------------------

struct Case {
    std::string suite;
    std::string name;
    std::function<void(Ctx&)> run;
};

void add(std::vector<Case>& cases, const char* suite, const char* name,
         std::function<void(Ctx&)> run) {
    cases.push_back(Case{suite, name, std::move(run)});
}

void basic_suite(std::vector<Case>& cases) {
    add(cases, "basic", "create_new_missing", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"new.bin");
        auto h = require_open(path, GENERIC_READ | GENERIC_WRITE, 0, CREATE_NEW);
        if (handle_size(h.h) != 0) fail("new file is not empty");
        h.reset();
        if (!DeleteFileW(path.c_str())) fail_win32("DeleteFile", GetLastError());
    });
    add(cases, "basic", "create_new_existing_fails", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"dup.bin");
        { auto h = require_open(path, GENERIC_WRITE, 0, CREATE_NEW); }
        HANDLE again = open_file(path, GENERIC_WRITE, 0, CREATE_NEW);
        if (again != INVALID_HANDLE_VALUE) {
            CloseHandle(again);
            fail("CREATE_NEW on an existing file succeeded");
        }
        const DWORD error = GetLastError();
        if (error != ERROR_FILE_EXISTS && error != ERROR_ALREADY_EXISTS) {
            fail_win32("CREATE_NEW duplicate", error);
        }
    });
    add(cases, "basic", "create_always_truncates", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"trunc.bin");
        { auto h = require_open(path, GENERIC_WRITE, 0, CREATE_ALWAYS);
          write_all(h.h, "data", 4); }
        { auto h = require_open(path, GENERIC_WRITE, 0, CREATE_ALWAYS);
          if (handle_size(h.h) != 0) fail("CREATE_ALWAYS did not truncate"); }
    });
    add(cases, "basic", "open_existing_missing", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"missing.bin");
        HANDLE h = open_file(path, GENERIC_READ, 0, OPEN_EXISTING);
        if (h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
            fail("OPEN_EXISTING on a missing file succeeded");
        }
        if (GetLastError() != ERROR_FILE_NOT_FOUND && GetLastError() != ERROR_PATH_NOT_FOUND) {
            fail_win32("OPEN_EXISTING missing", GetLastError());
        }
    });
    add(cases, "basic", "open_always_creates", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"always.bin");
        auto h = require_open(path, GENERIC_READ | GENERIC_WRITE, 0, OPEN_ALWAYS);
        if (handle_size(h.h) != 0) fail("OPEN_ALWAYS created a non-empty file");
    });
    add(cases, "basic", "truncate_existing", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"trunc2.bin");
        { auto h = require_open(path, GENERIC_WRITE, 0, CREATE_ALWAYS);
          write_all(h.h, "hello", 5); }
        auto h = require_open(path, GENERIC_READ | GENERIC_WRITE, 0, TRUNCATE_EXISTING);
        if (handle_size(h.h) != 0) fail("TRUNCATE_EXISTING left data");
    });
    add(cases, "basic", "read_empty", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"empty.bin");
        auto h = require_open(path, GENERIC_READ | GENERIC_WRITE, 0, CREATE_ALWAYS);
        const auto data = read_exact(ctx, h.h, 0, 16);
        if (!data.empty()) fail("read on an empty file returned data");
    });
    add(cases, "basic", "read_at_and_beyond_eof", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"eof.bin");
        auto h = require_open(path, GENERIC_READ | GENERIC_WRITE, 0, CREATE_ALWAYS);
        write_all(h.h, "abcd", 4);
        if (!read_exact(ctx, h.h, 4, 8).empty()) fail("read at EOF returned data");
        if (!read_exact(ctx, h.h, 4096, 8).empty()) fail("read beyond EOF returned data");
    });
    add(cases, "basic", "read_middle", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"middle.bin");
        const auto pattern = make_pattern(4096, 7);
        { auto h = require_open(path, GENERIC_WRITE, 0, CREATE_ALWAYS);
          write_all(h.h, pattern.data(), pattern.size()); }
        auto h = require_open(path, GENERIC_READ, 0, OPEN_EXISTING);
        const auto got = read_exact(ctx, h.h, 1024, 512);
        verify_bytes(got, std::vector<uint8_t>(pattern.begin() + 1024,
                                               pattern.begin() + 1536),
                     "middle read");
    });
    add(cases, "basic", "overwrite_in_place", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"overwrite.bin");
        const auto first = make_pattern(4096, 11);
        const auto second = make_pattern(512, 12);
        {
            auto h = require_open(path, GENERIC_WRITE, 0, CREATE_ALWAYS);
            write_all(h.h, first.data(), first.size());
            LARGE_INTEGER position{};
            position.QuadPart = 1024;
            SetFilePointerEx(h.h, position, nullptr, FILE_BEGIN);
            write_all(h.h, second.data(), second.size());
            flush_file(h.h);
        }
        auto h = require_open(path, GENERIC_READ, 0, OPEN_EXISTING);
        auto expected = first;
        std::copy(second.begin(), second.end(), expected.begin() + 1024);
        verify_bytes(read_exact(ctx, h.h, 0, expected.size()), expected, "overwrite read");
    });
    add(cases, "basic", "append_and_extend_gap", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"gap.bin");
        auto h = require_open(path, GENERIC_READ | GENERIC_WRITE, 0, CREATE_ALWAYS);
        write_all(h.h, "head", 4);
        LARGE_INTEGER position{};
        position.QuadPart = 4;
        SetFilePointerEx(h.h, position, nullptr, FILE_BEGIN);
        write_all(h.h, "tail", 4);
        if (handle_size(h.h) != 8) fail("append size is wrong");
        position.QuadPart = 100;
        SetFilePointerEx(h.h, position, nullptr, FILE_BEGIN);
        write_all(h.h, "end", 3);
        if (handle_size(h.h) != 103) fail("extended size is wrong");
        const auto gap = read_exact(ctx, h.h, 8, 92);
        for (uint8_t byte : gap) {
            if (byte != 0) fail("gap contains non-zero bytes");
        }
    });
    add(cases, "basic", "truncate_shrink", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"shrink.bin");
        const auto pattern = make_pattern(4096, 13);
        auto h = require_open(path, GENERIC_READ | GENERIC_WRITE, 0, CREATE_ALWAYS);
        write_all(h.h, pattern.data(), pattern.size());
        set_size(h.h, 10);
        if (handle_size(h.h) != 10) fail("truncate size is wrong");
        verify_bytes(read_exact(ctx, h.h, 0, 10),
                     std::vector<uint8_t>(pattern.begin(), pattern.begin() + 10),
                     "truncate prefix");
    });
    add(cases, "basic", "zero_byte_write", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"zero.bin");
        auto h = require_open(path, GENERIC_READ | GENERIC_WRITE, 0, CREATE_ALWAYS);
        write_all(h.h, "abc", 3);
        DWORD written = 123;
        if (!WriteFile(h.h, "", 0, &written, nullptr)) fail_win32("zero WriteFile", GetLastError());
        if (written != 0) fail("zero-byte write reported bytes");
        if (handle_size(h.h) != 3) fail("zero-byte write changed the size");
    });
    add(cases, "basic", "delete_open_with_share_delete", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"del.bin");
        { auto h = require_open(path, GENERIC_WRITE, 0, CREATE_ALWAYS);
          write_all(h.h, "keep", 4); }
        auto h = require_open(path, GENERIC_READ | DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE |
                                                           FILE_SHARE_DELETE, OPEN_EXISTING);
        if (!DeleteFileW(path.c_str())) fail_win32("DeleteFile while open", GetLastError());
        verify_bytes(read_exact(ctx, h.h, 0, 4),
                     {'k', 'e', 'e', 'p'}, "read after delete");
        if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
            fail("name still resolves after delete-pending");
        }
        h.reset();
        auto again = require_open(path, GENERIC_WRITE, 0, CREATE_NEW);
        (void)again;
        again.reset();
        if (!DeleteFileW(path.c_str())) fail_win32("DeleteFile recreated", GetLastError());
    });
    add(cases, "basic", "delete_open_without_share_delete", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"del2.bin");
        { auto h = require_open(path, GENERIC_WRITE, 0, CREATE_ALWAYS); }
        auto h = require_open(path, GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING);
        if (DeleteFileW(path.c_str())) {
            fail("DeleteFile succeeded without FILE_SHARE_DELETE");
        }
        const DWORD error = GetLastError();
        if (error != ERROR_SHARING_VIOLATION && error != ERROR_ACCESS_DENIED) {
            fail_win32("DeleteFile without share delete", error);
        }
        h.reset();
        if (!DeleteFileW(path.c_str())) fail_win32("DeleteFile after close", GetLastError());
    });
}

void consistency_suite(std::vector<Case>& cases) {
    add(cases, "consistency", "single_process_sequence", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"seq.bin");
        auto h = require_open(path, GENERIC_READ | GENERIC_WRITE, 0, CREATE_ALWAYS);
        write_all(h.h, "AAAA", 4);
        verify_bytes(read_exact(ctx, h.h, 0, 4), {'A', 'A', 'A', 'A'}, "first read");
        LARGE_INTEGER position{};
        position.QuadPart = 1;
        SetFilePointerEx(h.h, position, nullptr, FILE_BEGIN);
        write_all(h.h, "BB", 2);
        verify_bytes(read_exact(ctx, h.h, 0, 4), {'A', 'B', 'B', 'A'}, "second read");
        set_size(h.h, 2);
        flush_file(h.h);
        h.reset();
        auto reopen = require_open(path, GENERIC_READ, 0, OPEN_EXISTING);
        verify_bytes(read_exact(ctx, reopen.h, 0, 2), {'A', 'B'}, "reopen read");
    });
    add(cases, "consistency", "flush_then_reopen", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"flush.bin");
        const auto pattern = make_pattern(64 * 1024, 21);
        {
            auto h = require_open(path, GENERIC_READ | GENERIC_WRITE, 0, CREATE_ALWAYS);
            write_all(h.h, pattern.data(), pattern.size());
            flush_file(h.h);
        }
        auto h = require_open(path, GENERIC_READ, 0, OPEN_EXISTING);
        verify_bytes(read_exact(ctx, h.h, 0, pattern.size()), pattern, "flush reopen");
    });
    add(cases, "consistency", "two_handles_after_flush", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"twohandles.bin");
        { auto h = require_open(path, GENERIC_WRITE, 0, CREATE_ALWAYS);
          write_all(h.h, "0000", 4); }
        auto reader = require_open(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   OPEN_EXISTING);
        {
            auto writer = require_open(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                       OPEN_EXISTING);
            write_all(writer.h, "WXYZ", 4);
            flush_file(writer.h);
        }
        verify_bytes(read_exact(ctx, reader.h, 0, 4), {'W', 'X', 'Y', 'Z'},
                     "second handle after flush");
    });
    add(cases, "consistency", "truncate_visible_to_second_handle", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"trunc-visible.bin");
        { auto h = require_open(path, GENERIC_WRITE, 0, CREATE_ALWAYS);
          write_all(h.h, "0123456789", 10); }
        auto reader = require_open(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   OPEN_EXISTING);
        {
            auto writer = require_open(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                       OPEN_EXISTING);
            set_size(writer.h, 3);
            flush_file(writer.h);
        }
        const auto got = read_exact(ctx, reader.h, 0, 10);
        if (got.size() != 3) fail("second handle sees stale size " + std::to_string(got.size()));
        verify_bytes(got, {'0', '1', '2'}, "truncate visibility");
    });
    add(cases, "consistency", "write_then_truncate_grow", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"grow.bin");
        auto h = require_open(path, GENERIC_READ | GENERIC_WRITE, 0, CREATE_ALWAYS);
        write_all(h.h, make_pattern(8192, 22).data(), 8192);
        set_size(h.h, 4);
        const auto baseline = make_pattern(8192, 22);
        verify_bytes(read_exact(ctx, h.h, 0, 4),
                     std::vector<uint8_t>(baseline.begin(), baseline.begin() + 4),
                     "shrink prefix");
        set_size(h.h, 16);
        const auto tail = read_exact(ctx, h.h, 4, 12);
        if (!tail.empty()) {
            for (uint8_t byte : tail) {
                if (byte != 0) fail("extended region is not zero");
            }
        }
    });
}

void concurrency_suite(std::vector<Case>& cases) {
    add(cases, "concurrency", "threads_disjoint_same_process", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"threads.bin");
        { auto h = require_open(path, GENERIC_WRITE, 0, CREATE_ALWAYS); set_size(h.h, 0); }
        constexpr int kThreads = 4;
        constexpr size_t kChunk = 256 * 1024;
        std::vector<std::vector<uint8_t>> patterns;
        for (int i = 0; i < kThreads; ++i) patterns.push_back(make_pattern(kChunk, 100 + i));
        std::atomic<int> failures{0};
        std::vector<std::thread> threads;
        for (int i = 0; i < kThreads; ++i) {
            threads.emplace_back([&, i] {
                HANDLE h = open_file(path, GENERIC_READ | GENERIC_WRITE,
                                     FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING);
                if (h == INVALID_HANDLE_VALUE) {
                    ++failures;
                    return;
                }
                LARGE_INTEGER position{};
                position.QuadPart = static_cast<LONGLONG>(i) * kChunk;
                SetFilePointerEx(h, position, nullptr, FILE_BEGIN);
                DWORD written = 0;
                if (!WriteFile(h, patterns[i].data(), static_cast<DWORD>(kChunk), &written,
                               nullptr) || written != kChunk) {
                    ++failures;
                }
                if (!FlushFileBuffers(h)) ++failures;
                CloseHandle(h);
            });
        }
        for (auto& thread : threads) thread.join();
        if (failures.load() != 0) fail("concurrent write failures: " + std::to_string(failures));
        auto h = require_open(path, GENERIC_READ, 0, OPEN_EXISTING);
        for (int i = 0; i < kThreads; ++i) {
            verify_bytes(read_exact(ctx, h.h, static_cast<uint64_t>(i) * kChunk, kChunk),
                         patterns[i], "thread " + std::to_string(i));
        }
    });
    add(cases, "concurrency", "threads_create_distinct", [](Ctx& ctx) {
        constexpr int kThreads = 8;
        constexpr int kFiles = 25;
        std::atomic<int> failures{0};
        std::vector<std::thread> threads;
        for (int t = 0; t < kThreads; ++t) {
            threads.emplace_back([&, t] {
                for (int i = 0; i < kFiles; ++i) {
                    const auto name = L"c-" + std::to_wstring(t) + L"-" + std::to_wstring(i);
                    HANDLE h = open_file(join(ctx.dir, name), GENERIC_WRITE, 0, CREATE_NEW);
                    if (h == INVALID_HANDLE_VALUE) {
                        ++failures;
                        continue;
                    }
                    CloseHandle(h);
                }
            });
        }
        for (auto& thread : threads) thread.join();
        if (failures.load() != 0) fail("concurrent create failures: " + std::to_string(failures));
        const auto probe = join(ctx.dir, L"c-7-24");
        if (GetFileAttributesW(probe.c_str()) == INVALID_FILE_ATTRIBUTES) {
            fail("concurrently created file is missing");
        }
    });
    add(cases, "concurrency", "threads_create_same_name", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"same-name.bin");
        constexpr int kThreads = 8;
        std::atomic<int> successes{0};
        std::atomic<int> collisions{0};
        std::atomic<int> other{0};
        std::vector<std::thread> threads;
        for (int i = 0; i < kThreads; ++i) {
            threads.emplace_back([&] {
                HANDLE h = open_file(path, GENERIC_WRITE, 0, CREATE_NEW);
                if (h != INVALID_HANDLE_VALUE) {
                    ++successes;
                    CloseHandle(h);
                    return;
                }
                const DWORD error = GetLastError();
                if (error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS ||
                    error == ERROR_SHARING_VIOLATION || error == ERROR_ACCESS_DENIED) {
                    ++collisions;  // exists; the winner holds it without sharing
                } else {
                    ++other;
                }
            });
        }
        for (auto& thread : threads) thread.join();
        if (successes.load() != 1 || collisions.load() != kThreads - 1) {
            fail("expected exactly one creator, got " + std::to_string(successes.load()) +
                 " successes, " + std::to_string(collisions.load()) + " collisions, " +
                 std::to_string(other.load()) + " other errors");
        }
    });
    add(cases, "concurrency", "handle_count_stable", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"handles.bin");
        { auto h = require_open(path, GENERIC_WRITE, 0, CREATE_ALWAYS); }
        DWORD before = 0;
        GetProcessHandleCount(GetCurrentProcess(), &before);
        for (int i = 0; i < 500; ++i) {
            check_deadline(ctx);
            HANDLE h = open_file(path, GENERIC_READ | GENERIC_WRITE,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING);
            if (h == INVALID_HANDLE_VALUE) fail_win32("open in handle loop", GetLastError());
            CloseHandle(h);
        }
        DWORD after = 0;
        GetProcessHandleCount(GetCurrentProcess(), &after);
        if (after > before + 32) {
            fail("handle count grew from " + std::to_string(before) + " to " +
                 std::to_string(after));
        }
    });
}

void namespace_suite(std::vector<Case>& cases) {
    add(cases, "namespace", "delete_reparse_on_regular_file", [](Ctx& ctx) {
        // FSCTL_DELETE_REPARSE_POINT on a file without a reparse point must fail and keep the
        // data (NTFS: ERROR_NOT_A_REPARSE_POINT).
        const auto path = join(ctx.dir, L"not-a-link.bin");
        {
            auto h = require_open(path, GENERIC_WRITE, 0, CREATE_ALWAYS);
            write_all(h.h, "keep-me", 7);
        }
        auto handle = require_open(
            path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS);
        struct {
            DWORD tag;
            WORD data_length;
            WORD reserved;
            GUID guid;
        } input{};
        input.tag = IO_REPARSE_TAG_SYMLINK;
        DWORD returned = 0;
        const BOOL ok = DeviceIoControl(handle.h, FSCTL_DELETE_REPARSE_POINT, &input,
                                        sizeof input, nullptr, 0, &returned, nullptr);
        const DWORD error = ok ? 0 : GetLastError();
        if (ok) fail("FSCTL_DELETE_REPARSE_POINT succeeded on a regular file");
        if (error != ERROR_NOT_A_REPARSE_POINT) {
            fail_win32("FSCTL_DELETE_REPARSE_POINT on a regular file", error);
        }
        handle.reset();
        auto read = require_open(path, GENERIC_READ, 0, OPEN_EXISTING);
        verify_bytes(read_exact(ctx, read.h, 0, 7), {'k', 'e', 'e', 'p', '-', 'm', 'e'},
                     "file after the refused IOCTL");
    });
    add(cases, "namespace", "rename_basic", [](Ctx& ctx) {
        const auto from = join(ctx.dir, L"old.bin");
        const auto to = join(ctx.dir, L"new.bin");
        { auto h = require_open(from, GENERIC_WRITE, 0, CREATE_ALWAYS);
          write_all(h.h, "rename", 6); }
        if (!MoveFileW(from.c_str(), to.c_str())) fail_win32("MoveFile", GetLastError());
        if (GetFileAttributesW(from.c_str()) != INVALID_FILE_ATTRIBUTES) fail("old name remains");
        auto h = require_open(to, GENERIC_READ, 0, OPEN_EXISTING);
        verify_bytes(read_exact(ctx, h.h, 0, 6), {'r', 'e', 'n', 'a', 'm', 'e'}, "renamed data");
    });
    add(cases, "namespace", "rename_no_replace_existing", [](Ctx& ctx) {
        const auto from = join(ctx.dir, L"src.bin");
        const auto to = join(ctx.dir, L"dst.bin");
        { auto h = require_open(from, GENERIC_WRITE, 0, CREATE_ALWAYS);
          write_all(h.h, "SRC", 3); }
        { auto h = require_open(to, GENERIC_WRITE, 0, CREATE_ALWAYS);
          write_all(h.h, "DST", 3); }
        if (MoveFileExW(from.c_str(), to.c_str(), 0)) {
            fail("MoveFileEx without replace overwrote the destination");
        }
        const DWORD error = GetLastError();
        if (error != ERROR_ALREADY_EXISTS && error != ERROR_FILE_EXISTS) {
            fail_win32("MoveFileEx no-replace", error);
        }
        auto dst = require_open(to, GENERIC_READ, 0, OPEN_EXISTING);
        verify_bytes(read_exact(ctx, dst.h, 0, 3), {'D', 'S', 'T'}, "destination intact");
    });
    add(cases, "namespace", "rename_replace_existing", [](Ctx& ctx) {
        const auto from = join(ctx.dir, L"src2.bin");
        const auto to = join(ctx.dir, L"dst2.bin");
        { auto h = require_open(from, GENERIC_WRITE, 0, CREATE_ALWAYS);
          write_all(h.h, "SRC", 3); }
        { auto h = require_open(to, GENERIC_WRITE, 0, CREATE_ALWAYS);
          write_all(h.h, "DST", 3); }
        if (!MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            fail_win32("MoveFileEx replace", GetLastError());
        }
        auto dst = require_open(to, GENERIC_READ, 0, OPEN_EXISTING);
        verify_bytes(read_exact(ctx, dst.h, 0, 3), {'S', 'R', 'C'}, "replacement data");
    });
    add(cases, "namespace", "enumerate_directory", [](Ctx& ctx) {
        std::set<std::wstring> expected;
        for (int i = 0; i < 20; ++i) {
            const auto name = L"e-" + std::to_wstring(i) + L".bin";
            expected.insert(name);
            auto h = require_open(join(ctx.dir, name), GENERIC_WRITE, 0, CREATE_ALWAYS);
        }
        std::set<std::wstring> seen;
        WIN32_FIND_DATAW data{};
        HANDLE find = FindFirstFileW(join(ctx.dir, L"*").c_str(), &data);
        if (find == INVALID_HANDLE_VALUE) fail_win32("FindFirstFile", GetLastError());
        do {
            if (wcscmp(data.cFileName, L".") == 0 || wcscmp(data.cFileName, L"..") == 0) continue;
            seen.insert(data.cFileName);
        } while (FindNextFileW(find, &data));
        FindClose(find);
        if (seen != expected) {
            fail("enumeration mismatch: expected " + std::to_string(expected.size()) + ", got " +
                 std::to_string(seen.size()));
        }
    });
    add(cases, "namespace", "wildcard_search", [](Ctx& ctx) {
        for (const wchar_t* name : {L"alpha.txt", L"beta.txt", L"gamma.log",
                                    L"a1.txt", L"a2.log"}) {
            auto h = require_open(join(ctx.dir, name), GENERIC_WRITE, 0, CREATE_ALWAYS);
        }
        auto search = [&](const std::wstring& pattern) {
            std::set<std::wstring> found;
            WIN32_FIND_DATAW data{};
            HANDLE find = FindFirstFileW(join(ctx.dir, pattern).c_str(), &data);
            if (find == INVALID_HANDLE_VALUE) {
                if (GetLastError() == ERROR_FILE_NOT_FOUND) return found;
                fail_win32("FindFirstFile pattern", GetLastError());
            }
            do {
                found.insert(data.cFileName);
            } while (FindNextFileW(find, &data));
            FindClose(find);
            return found;
        };
        if (search(L"*.txt") !=
            std::set<std::wstring>{L"a1.txt", L"alpha.txt", L"beta.txt"}) {
            fail("*.txt search mismatch");
        }
        if (search(L"a?.txt") != std::set<std::wstring>{L"a1.txt"}) {
            fail("a?.txt search mismatch");
        }
        if (search(L"a*") !=
            std::set<std::wstring>{L"a1.txt", L"a2.log", L"alpha.txt"}) {
            fail("a* search mismatch");
        }
        if (!search(L"*.none").empty()) fail("*.none matched an entry");
    });
    add(cases, "namespace", "unicode_name", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"测试-数据-😀.bin");
        {
            auto h = require_open(path, GENERIC_WRITE, 0, CREATE_ALWAYS);
            write_all(h.h, "unicode", 7);
        }
        auto h = require_open(path, GENERIC_READ, 0, OPEN_EXISTING);
        verify_bytes(read_exact(ctx, h.h, 0, 7), {'u', 'n', 'i', 'c', 'o', 'd', 'e'},
                     "unicode read");
        h.reset();
        if (!DeleteFileW(path.c_str())) fail_win32("DeleteFile unicode", GetLastError());
    });
    add(cases, "namespace", "name_length_limits", [](Ctx& ctx) {
        // Use a short directory so a long name still stays under MAX_PATH.
        const std::wstring short_dir = join(ctx.options->root, L"lng");
        ensure_directory(short_dir);
        ScopedCwd cwd(short_dir);
        const std::string ok_name(232, 'a');  // 236 bytes including ".bin"
        const std::wstring ok = wide(ok_name + ".bin");
        {
            HANDLE h = open_file(ok, GENERIC_WRITE, 0, CREATE_ALWAYS);
            if (h == INVALID_HANDLE_VALUE) {
                remove_tree(short_dir);
                fail_win32("236-byte name", GetLastError());
            }
            CloseHandle(h);
        }
        // 100 CJK characters are 300 UTF-8 bytes. NTFS (255 UTF-16 units) accepts them;
        // BeeGFS must reject (>255 bytes) with a name-too-long status, not INTERNAL.
        std::string cjk;
        for (int i = 0; i < 100; ++i) cjk += "测";
        const std::wstring bad = wide(cjk) + L".bin";
        HANDLE h = open_file(bad, GENERIC_WRITE, 0, CREATE_ALWAYS);
        if (h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
            DeleteFileW(bad.c_str());
            if (ctx.beegfs()) fail("300-byte UTF-8 name was accepted");
        } else {
            const DWORD error = GetLastError();
            if (ctx.beegfs()) {
                if (error != ERROR_FILENAME_EXCED_RANGE && error != ERROR_INVALID_PARAMETER) {
                    remove_tree(short_dir);
                    fail_win32("300-byte name rejection", error);
                }
            } else if (error != ERROR_FILENAME_EXCED_RANGE && error != ERROR_INVALID_NAME) {
                remove_tree(short_dir);
                fail_win32("300-byte name on NTFS", error);
            }
        }
        DeleteFileW(ok.c_str());
        remove_tree(short_dir);
    });
    add(cases, "namespace", "case_sensitivity", [](Ctx& ctx) {
        const auto upper = join(ctx.dir, L"CaseTest.bin");
        { auto h = require_open(upper, GENERIC_WRITE, 0, CREATE_ALWAYS);
          write_all(h.h, "case", 4); }
        const auto lower = join(ctx.dir, L"casetest.bin");
        HANDLE h = open_file(lower, GENERIC_READ, 0, OPEN_EXISTING);
        if (h == INVALID_HANDLE_VALUE) {
            const DWORD error = GetLastError();
            if (ctx.beegfs() && error == ERROR_FILE_NOT_FOUND) {
                stop(Status::Inconclusive,
                     "BeeGFS preserves Linux case sensitivity; NTFS default is insensitive");
            }
            fail_win32("case-insensitive open", error);
        }
        CloseHandle(h);
    });
    add(cases, "namespace", "delete_pending_name_reuse", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"pending.bin");
        { auto h = require_open(path, GENERIC_WRITE, 0, CREATE_ALWAYS); }
        auto holder = require_open(path, GENERIC_READ | DELETE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   OPEN_EXISTING);
        if (!DeleteFileW(path.c_str())) fail_win32("DeleteFile pending", GetLastError());
        HANDLE recreate = open_file(path, GENERIC_READ | GENERIC_WRITE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    CREATE_NEW);
        const bool recreated = recreate != INVALID_HANDLE_VALUE;
        DWORD error = recreated ? ERROR_SUCCESS : GetLastError();
        if (recreated) CloseHandle(recreate);
        holder.reset();
        if (recreated) {
            // Windows allows the create when the handle shared delete; the old file object
            // is still pending. Document the observed behaviour as a pass for both.
            return;
        }
        if (error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION) {
            fail_win32("recreate delete-pending", error);
        }
        auto after = require_open(path, GENERIC_WRITE, 0, CREATE_NEW);
    });
}

void mapping_suite(std::vector<Case>& cases) {
    add(cases, "memory_mapping", "map_write_read", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"map.bin");
        constexpr size_t kSize = 1u << 20;
        auto h = require_open(path, GENERIC_READ | GENERIC_WRITE, 0, CREATE_ALWAYS);
        set_size(h.h, kSize);
        HANDLE mapping = CreateFileMappingW(h.h, nullptr, PAGE_READWRITE, 0, 0, nullptr);
        if (!mapping) fail_win32("CreateFileMapping", GetLastError());
        auto* view = static_cast<uint8_t*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, 0));
        if (!view) {
            CloseHandle(mapping);
            fail_win32("MapViewOfFile", GetLastError());
        }
        const auto pattern = make_pattern(kSize, 31);
        std::memcpy(view, pattern.data(), pattern.size());
        if (!FlushViewOfFile(view, kSize)) fail_win32("FlushViewOfFile", GetLastError());
        UnmapViewOfFile(view);
        CloseHandle(mapping);
        flush_file(h.h);
        verify_bytes(read_exact(ctx, h.h, 0, kSize), pattern, "mapped bytes");
    });
    add(cases, "memory_mapping", "map_two_views_same_process", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"map2.bin");
        constexpr size_t kSize = 64 * 1024;
        auto h = require_open(path, GENERIC_READ | GENERIC_WRITE, 0, CREATE_ALWAYS);
        set_size(h.h, kSize);
        HANDLE mapping = CreateFileMappingW(h.h, nullptr, PAGE_READWRITE, 0, 0, nullptr);
        if (!mapping) fail_win32("CreateFileMapping", GetLastError());
        auto* first = static_cast<uint8_t*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, 0));
        auto* second = static_cast<uint8_t*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, 0));
        if (!first || !second) fail("MapViewOfFile failed");
        std::memset(first, 0x5A, kSize);
        for (size_t i = 0; i < kSize; ++i) {
            if (second[i] != 0x5A) fail("second view is incoherent");
        }
        UnmapViewOfFile(first);
        UnmapViewOfFile(second);
        CloseHandle(mapping);
    });
    add(cases, "memory_mapping", "map_empty_file_fails", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"map0.bin");
        auto h = require_open(path, GENERIC_READ | GENERIC_WRITE, 0, CREATE_ALWAYS);
        HANDLE mapping = CreateFileMappingW(h.h, nullptr, PAGE_READWRITE, 0, 0, nullptr);
        if (mapping) {
            CloseHandle(mapping);
            fail("mapping an empty file succeeded");
        }
    });
    add(cases, "memory_mapping", "map_persists_after_close", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"map3.bin");
        constexpr size_t kSize = 4096;
        const auto pattern = make_pattern(kSize, 32);
        {
            auto h = require_open(path, GENERIC_READ | GENERIC_WRITE, 0, CREATE_ALWAYS);
            set_size(h.h, kSize);
            HANDLE mapping = CreateFileMappingW(h.h, nullptr, PAGE_READWRITE, 0, 0, nullptr);
            if (!mapping) fail_win32("CreateFileMapping", GetLastError());
            auto* view = static_cast<uint8_t*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, 0));
            if (!view) fail_win32("MapViewOfFile", GetLastError());
            std::memcpy(view, pattern.data(), kSize);
            FlushViewOfFile(view, kSize);
            UnmapViewOfFile(view);
            CloseHandle(mapping);
            flush_file(h.h);
        }
        auto h = require_open(path, GENERIC_READ, 0, OPEN_EXISTING);
        verify_bytes(read_exact(ctx, h.h, 0, kSize), pattern, "mapped persistence");
    });
}

void attributes_suite(std::vector<Case>& cases) {
    add(cases, "attributes", "archive_bit_after_write", [](Ctx& ctx) {
        // NTFS sets ARCHIVE on every modification; the adapter must too (Cleanup asks for it).
        const auto path = join(ctx.dir, L"archive-bit.bin");
        {
            auto h = require_open(path, GENERIC_WRITE, 0, CREATE_ALWAYS);
            write_all(h.h, "one", 3);
        }
        if (!SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL)) {
            fail_win32("SetFileAttributes(NORMAL)", GetLastError());
        }
        if ((GetFileAttributesW(path.c_str()) & FILE_ATTRIBUTE_ARCHIVE) != 0) {
            fail("archive bit was not cleared");
        }
        {
            auto h = require_open(path, GENERIC_WRITE, 0, OPEN_EXISTING);
            write_all(h.h, "two", 3);
        }
        const DWORD attributes = GetFileAttributesW(path.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES) {
            fail_win32("GetFileAttributes after write", GetLastError());
        }
        if ((attributes & FILE_ATTRIBUTE_ARCHIVE) == 0) {
            fail("archive bit is not set after a write");
        }
    });
    add(cases, "attributes", "copy_file_preserves_write_time", [](Ctx& ctx) {
        // CopyFile sets creation, access and write time in one call. Creation time is not
        // stored by BeeGFS, but the write time must still be applied.
        const auto source = join(ctx.dir, L"copy-time-src.bin");
        const auto dest = join(ctx.dir, L"copy-time-dst.bin");
        {
            auto h = require_open(source, GENERIC_WRITE, 0, CREATE_ALWAYS);
            write_all(h.h, "time", 4);
        }
        SYSTEMTIME system{};
        system.wYear = 2020;
        system.wMonth = 1;
        system.wDay = 2;
        system.wHour = 3;
        system.wMinute = 4;
        system.wSecond = 5;
        FILETIME stamp{};
        if (!SystemTimeToFileTime(&system, &stamp)) {
            fail_win32("SystemTimeToFileTime", GetLastError());
        }
        {
            auto h = require_open(source, GENERIC_WRITE, 0, OPEN_EXISTING);
            if (!SetFileTime(h.h, nullptr, nullptr, &stamp)) {
                fail_win32("SetFileTime(source)", GetLastError());
            }
        }
        if (!CopyFileW(source.c_str(), dest.c_str(), FALSE)) {
            fail_win32("CopyFile", GetLastError());
        }
        auto h = require_open(dest, GENERIC_READ, 0, OPEN_EXISTING);
        FILETIME write{};
        if (!GetFileTime(h.h, nullptr, nullptr, &write)) {
            fail_win32("GetFileTime(dest)", GetLastError());
        }
        ULARGE_INTEGER got{};
        ULARGE_INTEGER expected{};
        got.LowPart = write.dwLowDateTime;
        got.HighPart = write.dwHighDateTime;
        expected.LowPart = stamp.dwLowDateTime;
        expected.HighPart = stamp.dwHighDateTime;
        if (got.QuadPart != expected.QuadPart) {
            fail("CopyFile did not preserve the write time");
        }
    });
    add(cases, "attributes", "readonly_attribute", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"ro.bin");
        { auto h = require_open(path, GENERIC_WRITE, 0, CREATE_ALWAYS);
          write_all(h.h, "ro", 2); }
        if (!SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_READONLY)) {
            fail_win32("SetFileAttributes", GetLastError());
        }
        HANDLE h = open_file(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             OPEN_EXISTING);
        if (h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
            fail("write open succeeded on a read-only file");
        }
        if (GetLastError() != ERROR_ACCESS_DENIED) {
            fail_win32("read-only write open", GetLastError());
        }
        SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
        auto write = require_open(path, GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING);
    });
    add(cases, "attributes", "directory_attributes", [](Ctx& ctx) {
        const auto dir = join(ctx.dir, L"dir-attributes");
        if (!CreateDirectoryW(dir.c_str(), nullptr)) {
            fail_win32("CreateDirectory", GetLastError());
        }
        const DWORD attributes = GetFileAttributesW(dir.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES) {
            fail_win32("GetFileAttributes(directory)", GetLastError());
        }
        if ((attributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            fail("directory lacks FILE_ATTRIBUTE_DIRECTORY");
        }
        if ((attributes & FILE_ATTRIBUTE_ARCHIVE) != 0) {
            fail("directory carries FILE_ATTRIBUTE_ARCHIVE");
        }
    });
    add(cases, "attributes", "symlink_attributes", [](Ctx& ctx) {
        const auto target_dir = join(ctx.dir, L"link-target");
        const auto target_file = join(ctx.dir, L"link-target.txt");
        const auto dir_link = join(ctx.dir, L"dir-link");
        const auto file_link = join(ctx.dir, L"file-link");
        if (!CreateDirectoryW(target_dir.c_str(), nullptr)) {
            fail_win32("CreateDirectory(target)", GetLastError());
        }
        {
            auto h = require_open(target_file, GENERIC_WRITE, 0, CREATE_ALWAYS);
            write_all(h.h, "link", 4);
        }
        if (!CreateSymbolicLinkW(dir_link.c_str(), target_dir.c_str(),
                                 SYMBOLIC_LINK_FLAG_DIRECTORY)) {
            const DWORD error = GetLastError();
            if (error == ERROR_PRIVILEGE_NOT_HELD) {
                skip("symlink creation requires SeCreateSymbolicLinkPrivilege");
            }
            fail_win32("CreateSymbolicLink(directory)", error);
        }
        if (!CreateSymbolicLinkW(file_link.c_str(), target_file.c_str(), 0)) {
            fail_win32("CreateSymbolicLink(file)", GetLastError());
        }

        const DWORD dir_attributes = GetFileAttributesW(dir_link.c_str());
        if (dir_attributes == INVALID_FILE_ATTRIBUTES) {
            fail_win32("GetFileAttributes(directory link)", GetLastError());
        }
        if ((dir_attributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
            fail("directory link lacks FILE_ATTRIBUTE_REPARSE_POINT");
        }
        if ((dir_attributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            fail("directory link lacks FILE_ATTRIBUTE_DIRECTORY");
        }
        if ((dir_attributes & FILE_ATTRIBUTE_ARCHIVE) != 0) {
            fail("directory link carries FILE_ATTRIBUTE_ARCHIVE");
        }

        const DWORD file_attributes = GetFileAttributesW(file_link.c_str());
        if (file_attributes == INVALID_FILE_ATTRIBUTES) {
            fail_win32("GetFileAttributes(file link)", GetLastError());
        }
        if ((file_attributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
            fail("file link lacks FILE_ATTRIBUTE_REPARSE_POINT");
        }
        if ((file_attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            fail("file link carries FILE_ATTRIBUTE_DIRECTORY");
        }

        // A literal-name query and a directory listing must both describe the link itself.
        WIN32_FIND_DATAW direct{};
        HANDLE direct_find = FindFirstFileW(dir_link.c_str(), &direct);
        if (direct_find == INVALID_HANDLE_VALUE) {
            fail_win32("FindFirstFile(directory link)", GetLastError());
        }
        FindClose(direct_find);
        if ((direct.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 ||
            (direct.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            fail("FindFirstFile on a directory link did not report a reparse directory");
        }

        bool listed = false;
        WIN32_FIND_DATAW entry{};
        HANDLE find = FindFirstFileW(join(ctx.dir, L"*").c_str(), &entry);
        if (find == INVALID_HANDLE_VALUE) fail_win32("FindFirstFile(list)", GetLastError());
        do {
            if (wcscmp(entry.cFileName, L"dir-link") != 0) continue;
            listed = true;
            if ((entry.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0 ||
                (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                FindClose(find);
                fail("directory listing did not report the folder link as a reparse directory");
            }
        } while (FindNextFileW(find, &entry));
        FindClose(find);
        if (!listed) fail("directory listing did not include the folder link");
    });
    add(cases, "attributes", "symlink_form_survives_rename", [](Ctx& ctx) {
        // Windows fixes a link's file/directory form at creation. A rename (which produces
        // an invalidation) must not re-derive it from the target.
        const auto target_dir = join(ctx.dir, L"form-target-dir");
        const auto target_file = join(ctx.dir, L"form-target.bin");
        const auto moved = join(ctx.dir, L"form-moved");
        if (!CreateDirectoryW(target_dir.c_str(), nullptr)) {
            fail_win32("CreateDirectory(target)", GetLastError());
        }
        if (!CreateDirectoryW(moved.c_str(), nullptr)) {
            fail_win32("CreateDirectory(moved)", GetLastError());
        }
        {
            auto h = require_open(target_file, GENERIC_WRITE, 0, CREATE_ALWAYS);
            write_all(h.h, "x", 1);
        }
        const auto file_form = join(ctx.dir, L"form-flink");  // file form, directory target
        const auto dir_form = join(ctx.dir, L"form-dlink");   // directory form, file target
        if (!CreateSymbolicLinkW(file_form.c_str(), target_dir.c_str(), 0)) {
            const DWORD error = GetLastError();
            if (error == ERROR_PRIVILEGE_NOT_HELD) {
                skip("symlink creation requires SeCreateSymbolicLinkPrivilege");
            }
            fail_win32("CreateSymbolicLink(file form)", error);
        }
        if (!CreateSymbolicLinkW(dir_form.c_str(), target_file.c_str(),
                                 SYMBOLIC_LINK_FLAG_DIRECTORY)) {
            fail_win32("CreateSymbolicLink(directory form)", GetLastError());
        }

        auto attributes = [](const std::wstring& path) -> DWORD {
            const DWORD value = GetFileAttributesW(path.c_str());
            if (value == INVALID_FILE_ATTRIBUTES) {
                fail_win32("GetFileAttributes " + utf8(path), GetLastError());
            }
            return value;
        };
        const DWORD file_before = attributes(file_form);
        const DWORD dir_before = attributes(dir_form);
        if ((file_before & FILE_ATTRIBUTE_REPARSE_POINT) == 0 ||
            (file_before & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            fail("file-form link did not start as a file reparse point");
        }
        if ((dir_before & FILE_ATTRIBUTE_REPARSE_POINT) == 0 ||
            (dir_before & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            fail("directory-form link did not start as a directory reparse point");
        }

        const auto file_after = join(moved, L"form-flink");
        const auto dir_after = join(moved, L"form-dlink");
        if (!MoveFileExW(file_form.c_str(), file_after.c_str(), 0)) {
            fail_win32("MoveFileEx(file-form link)", GetLastError());
        }
        if (!MoveFileExW(dir_form.c_str(), dir_after.c_str(), 0)) {
            fail_win32("MoveFileEx(directory-form link)", GetLastError());
        }
        // Push invalidation arrives asynchronously; keep checking long enough to see it.
        for (int i = 0; i < 10; ++i) {
            const DWORD file_now = attributes(file_after);
            const DWORD dir_now = attributes(dir_after);
            if ((file_now & FILE_ATTRIBUTE_REPARSE_POINT) == 0 ||
                (file_now & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                fail("file-form link changed type after a rename");
            }
            if ((dir_now & FILE_ATTRIBUTE_REPARSE_POINT) == 0 ||
                (dir_now & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                fail("directory-form link changed type after a rename");
            }
            Sleep(100);
        }
    });
    add(cases, "attributes", "last_write_time", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"time.bin");
        auto h = require_open(path, GENERIC_READ | GENERIC_WRITE, 0, CREATE_ALWAYS);
        SYSTEMTIME system{};
        system.wYear = 2020;
        system.wMonth = 5;
        system.wDay = 6;
        FILETIME stamp{};
        SystemTimeToFileTime(&system, &stamp);
        if (!SetFileTime(h.h, nullptr, nullptr, &stamp)) {
            fail_win32("SetFileTime last write", GetLastError());
        }
        FILETIME got{};
        if (!GetFileTime(h.h, nullptr, nullptr, &got)) {
            fail_win32("GetFileTime", GetLastError());
        }
        FILETIME local{};
        SYSTEMTIME out{};
        FileTimeToLocalFileTime(&got, &local);
        FileTimeToSystemTime(&local, &out);
        if (out.wYear != 2020 || out.wMonth != 5 || out.wDay != 6) {
            fail("last-write time did not round-trip");
        }
    });
    add(cases, "attributes", "creation_time_change", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"ctime.bin");
        auto h = require_open(path, GENERIC_READ | GENERIC_WRITE, 0, CREATE_ALWAYS);
        SYSTEMTIME system{};
        system.wYear = 2020;
        system.wMonth = 1;
        system.wDay = 2;
        FILETIME stamp{};
        SystemTimeToFileTime(&system, &stamp);
        if (!SetFileTime(h.h, &stamp, nullptr, nullptr)) {
            if (ctx.beegfs()) unsupported("creation-time changes are declared unsupported");
            fail_win32("SetFileTime creation", GetLastError());
        }
        FILETIME got{};
        GetFileTime(h.h, &got, nullptr, nullptr);
        FILETIME local{};
        SYSTEMTIME out{};
        FileTimeToLocalFileTime(&got, &local);
        FileTimeToSystemTime(&local, &out);
        if (out.wYear != 2020) {
            if (ctx.beegfs()) unsupported("creation-time changes are not persisted");
            fail("creation time did not round-trip");
        }
    });
    add(cases, "attributes", "hidden_attribute_persistence", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"hidden.bin");
        { auto h = require_open(path, GENERIC_WRITE, 0, CREATE_ALWAYS); }
        if (!SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_HIDDEN)) {
            fail_win32("SetFileAttributes hidden", GetLastError());
        }
        const DWORD attributes = GetFileAttributesW(path.c_str());
        if ((attributes & FILE_ATTRIBUTE_HIDDEN) == 0) {
            if (ctx.beegfs()) unsupported("Windows-only attributes are not persisted");
            fail("hidden attribute did not persist");
        }
        SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
    });
    add(cases, "attributes", "file_id_stable_across_rename", [](Ctx& ctx) {
        const auto from = join(ctx.dir, L"id-a.bin");
        const auto to = join(ctx.dir, L"id-b.bin");
        auto h = require_open(from, GENERIC_WRITE, 0, CREATE_ALWAYS);
        BY_HANDLE_FILE_INFORMATION before{};
        if (!GetFileInformationByHandle(h.h, &before)) {
            fail_win32("GetFileInformation", GetLastError());
        }
        h.reset();
        if (!MoveFileW(from.c_str(), to.c_str())) fail_win32("MoveFile", GetLastError());
        auto renamed = require_open(to, GENERIC_READ, 0, OPEN_EXISTING);
        BY_HANDLE_FILE_INFORMATION after{};
        if (!GetFileInformationByHandle(renamed.h, &after)) {
            fail_win32("GetFileInformation", GetLastError());
        }
        if (before.nFileIndexHigh != after.nFileIndexHigh ||
            before.nFileIndexLow != after.nFileIndexLow) {
            fail("file ID changed across rename");
        }
    });
    add(cases, "attributes", "security_roundtrip", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"sec.bin");
        { auto h = require_open(path, GENERIC_WRITE, 0, CREATE_ALWAYS); }
        PSECURITY_DESCRIPTOR descriptor = nullptr;
        DWORD needed = 0;
        if (!GetFileSecurityW(path.c_str(), DACL_SECURITY_INFORMATION, nullptr, 0, &needed) &&
            GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
            fail_win32("GetFileSecurity size", GetLastError());
        }
        descriptor = LocalAlloc(LPTR, needed);
        if (!descriptor) fail("LocalAlloc failed");
        if (!GetFileSecurityW(path.c_str(), DACL_SECURITY_INFORMATION, descriptor, needed,
                              &needed)) {
            LocalFree(descriptor);
            fail_win32("GetFileSecurity", GetLastError());
        }
        const BOOL ok = SetFileSecurityW(path.c_str(), DACL_SECURITY_INFORMATION, descriptor);
        LocalFree(descriptor);
        if (!ok) fail_win32("SetFileSecurity", GetLastError());
    });
    add(cases, "attributes", "hardlink_supported", [](Ctx& ctx) {
        const auto target = join(ctx.dir, L"hl.bin");
        const auto link = join(ctx.dir, L"hl-link.bin");
        { auto h = require_open(target, GENERIC_WRITE, 0, CREATE_ALWAYS); }
        if (!CreateHardLinkW(link.c_str(), target.c_str(), nullptr)) {
            if (ctx.beegfs()) unsupported("hardlinks are not exposed by the WinFsp adapter");
            fail_win32("CreateHardLink", GetLastError());
        }
    });
    add(cases, "attributes", "alternate_data_stream", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"ads.bin");
        { auto h = require_open(path, GENERIC_WRITE, 0, CREATE_ALWAYS); }
        const auto stream = path + L":meta";
        HANDLE h = open_file(stream, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             OPEN_ALWAYS);
        if (h == INVALID_HANDLE_VALUE) {
            if (ctx.beegfs()) unsupported("alternate data streams are rejected by design");
            fail_win32("ADS create", GetLastError());
        }
        CloseHandle(h);
    });
}

void win32_api_suite(std::vector<Case>& cases) {
    add(cases, "win32_api", "replace_file", [](Ctx& ctx) {
        const auto target = join(ctx.dir, L"replace-target.bin");
        const auto source = join(ctx.dir, L"replace-source.bin");
        const auto backup = join(ctx.dir, L"replace-backup.bin");
        { auto h = require_open(target, GENERIC_WRITE, 0, CREATE_ALWAYS);
          write_all(h.h, "old", 3); flush_file(h.h); }
        { auto h = require_open(source, GENERIC_WRITE, 0, CREATE_ALWAYS);
          write_all(h.h, "new-content", 11); flush_file(h.h); }
        DeleteFileW(backup.c_str());
        if (!ReplaceFileW(target.c_str(), source.c_str(), backup.c_str(),
                          REPLACEFILE_IGNORE_MERGE_ERRORS, nullptr, nullptr)) {
            const DWORD code = GetLastError();
            if (ctx.beegfs()) {
                unsupported("ReplaceFileW refused: " + win32_text(code) + " (" +
                            std::to_string(code) + ")");
            }
            fail_win32("ReplaceFile", code);
        }
        auto h = require_open(target, GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING);
        const auto data = read_exact(ctx, h.h, 0, 11);
        if (std::string(data.begin(), data.end()) != "new-content") {
            fail("ReplaceFileW left the wrong content");
        }
        DeleteFileW(backup.c_str());
    });
    add(cases, "win32_api", "handle_information_ex", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"info-ex.bin");
        auto h = require_open(path, GENERIC_READ | GENERIC_WRITE, 0, CREATE_ALWAYS);
        write_all(h.h, "0123456789", 10);
        flush_file(h.h);
        FILE_STANDARD_INFO standard{};
        if (!GetFileInformationByHandleEx(h.h, FileStandardInfo, &standard,
                                          sizeof(standard))) {
            fail_win32("GetFileInformationByHandleEx standard", GetLastError());
        }
        if (standard.EndOfFile.QuadPart != 10) {
            fail("FileStandardInfo EndOfFile " +
                 std::to_string(standard.EndOfFile.QuadPart) + " != 10");
        }
        if (standard.Directory) fail("FileStandardInfo says directory");
        if (standard.AllocationSize.QuadPart < standard.EndOfFile.QuadPart) {
            fail("FileStandardInfo allocation below EOF");
        }
        FILE_BASIC_INFO basic{};
        if (!GetFileInformationByHandleEx(h.h, FileBasicInfo, &basic, sizeof(basic))) {
            fail_win32("GetFileInformationByHandleEx basic", GetLastError());
        }
        if (basic.LastWriteTime.QuadPart == 0) fail("FileBasicInfo has no write time");
        FILE_ATTRIBUTE_TAG_INFO tag{};
        if (!GetFileInformationByHandleEx(h.h, FileAttributeTagInfo, &tag, sizeof(tag))) {
            fail_win32("GetFileInformationByHandleEx tags", GetLastError());
        }
        if (tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            fail("FileAttributeTagInfo says directory");
        }
    });
    add(cases, "win32_api", "stream_enumeration", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"streams.bin");
        { auto h = require_open(path, GENERIC_WRITE, 0, CREATE_ALWAYS);
          write_all(h.h, "s", 1); }
        WIN32_FIND_STREAM_DATA data{};
        HANDLE find = FindFirstStreamW(path.c_str(), FindStreamInfoStandard, &data, 0);
        if (find == INVALID_HANDLE_VALUE) {
            const DWORD code = GetLastError();
            // WinFsp answers a stream query with STATUS_INVALID_PARAMETER when the
            // underlying filesystem exposes no stream information (the adapter's case).
            if (ctx.beegfs() && (code == ERROR_HANDLE_EOF || code == ERROR_NOT_SUPPORTED ||
                                 code == ERROR_INVALID_FUNCTION ||
                                 code == ERROR_INVALID_PARAMETER ||
                                 code == ERROR_CALL_NOT_IMPLEMENTED)) {
                unsupported("stream enumeration is not exposed: " + win32_text(code));
            }
            fail_win32("FindFirstStream", code);
        }
        bool saw_default = false;
        do {
            if (wcscmp(data.cStreamName, L"::$DATA") == 0) {
                saw_default = true;
            } else if (ctx.beegfs()) {
                FindClose(find);
                fail("unexpected named stream " + utf8(data.cStreamName));
            }
        } while (FindNextStreamW(find, &data));
        FindClose(find);
        if (!saw_default) fail("stream enumeration did not report ::$DATA");
    });
    add(cases, "win32_api", "volume_label", [](Ctx& ctx) {
        if (ctx.dir.size() < 3 || ctx.dir[1] != L':') skip("test root is not on a drive");
        const std::wstring volume = ctx.dir.substr(0, 2) + L"\\";
        wchar_t label[MAX_PATH + 1] = {};
        if (!GetVolumeInformationW(volume.c_str(), label, MAX_PATH, nullptr, nullptr, nullptr,
                                   nullptr, 0)) {
            fail_win32("GetVolumeInformation", GetLastError());
        }
        if (ctx.beegfs()) {
            if (std::wstring(label) != L"BeeGFS") {
                fail("BeeGFS volume label is " + utf8(label));
            }
            // The adapter has no SetVolumeInformation. Success here would be a silent lie.
            if (SetVolumeLabelW(volume.c_str(), L"semantics")) {
                SetVolumeLabelW(volume.c_str(), L"BeeGFS");
                fail("SetVolumeLabelW reported success");
            }
            const DWORD code = GetLastError();
            if (code != ERROR_NOT_SUPPORTED && code != ERROR_INVALID_FUNCTION &&
                code != ERROR_ACCESS_DENIED && code != ERROR_CALL_NOT_IMPLEMENTED) {
                fail_win32("SetVolumeLabel", code);
            }
        }
    });
}

void share_mode_suite(std::vector<Case>& cases) {
    add(cases, "share_mode", "share_mode_matrix", [](Ctx& ctx) {
        struct Row {
            const char* label;
            DWORD access_a;
            DWORD share_a;
            DWORD access_b;
            DWORD share_b;
            bool allowed;
        };
        const Row rows[] = {
            {"read/read shared", GENERIC_READ, FILE_SHARE_READ, GENERIC_READ,
             FILE_SHARE_READ, true},
            {"read not shared", GENERIC_READ, 0, GENERIC_READ, FILE_SHARE_READ, false},
            {"write/write shared", GENERIC_WRITE, FILE_SHARE_WRITE, GENERIC_WRITE,
             FILE_SHARE_WRITE | FILE_SHARE_READ, true},
            {"write exclusive", GENERIC_READ | GENERIC_WRITE, 0, GENERIC_READ,
             FILE_SHARE_READ | FILE_SHARE_WRITE, false},
            {"write blocks reader", GENERIC_WRITE, 0, GENERIC_READ,
             FILE_SHARE_READ | FILE_SHARE_WRITE, false},
            {"read blocks writer", GENERIC_READ, 0, GENERIC_WRITE,
             FILE_SHARE_READ | FILE_SHARE_WRITE, false},
            {"delete shared", GENERIC_READ | GENERIC_WRITE,
             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, DELETE,
             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, true},
            {"delete not shared", GENERIC_READ | GENERIC_WRITE,
             FILE_SHARE_READ | FILE_SHARE_WRITE, DELETE,
             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, false},
            {"exclusive denies all", GENERIC_READ | GENERIC_WRITE, 0, DELETE,
             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, false},
        };
        for (const Row& row : rows) {
            const auto path = join(ctx.dir, L"share.bin");
            if (!DeleteFileW(path.c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND) {
                fail_win32("reset share file", GetLastError());
            }
            HANDLE a = open_file(path, row.access_a, row.share_a, CREATE_ALWAYS);
            if (a == INVALID_HANDLE_VALUE) fail_win32("first share open", GetLastError());
            HANDLE b = open_file(path, row.access_b, row.share_b, OPEN_EXISTING);
            const bool opened = b != INVALID_HANDLE_VALUE;
            const DWORD error = opened ? ERROR_SUCCESS : GetLastError();
            if (b != INVALID_HANDLE_VALUE) CloseHandle(b);
            CloseHandle(a);
            if (opened != row.allowed) {
                fail(std::string(row.label) + ": second open " +
                     (opened ? "succeeded" : "failed (error " + std::to_string(error) + ")"));
            }
            if (!opened && error != ERROR_SHARING_VIOLATION && error != ERROR_ACCESS_DENIED) {
                fail(std::string(row.label) + ": unexpected error " + std::to_string(error));
            }
            DeleteFileW(path.c_str());
        }
    });
}

void async_io_suite(std::vector<Case>& ctx_cases) {
    add(ctx_cases, "async_io", "overlapped_write_read", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"async.bin");
        HANDLE h = open_file(path, GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED);
        if (h == INVALID_HANDLE_VALUE) fail_win32("overlapped create", GetLastError());
        const auto pattern = make_pattern(64 * 1024, 51);
        OVERLAPPED write_overlap{};
        write_overlap.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        DWORD written = 0;
        const BOOL ok_write =
            WriteFile(h, pattern.data(), static_cast<DWORD>(pattern.size()), &written,
                      &write_overlap);
        if (!ok_write && GetLastError() != ERROR_IO_PENDING) {
            CloseHandle(write_overlap.hEvent);
            CloseHandle(h);
            fail_win32("overlapped write", GetLastError());
        }
        if (!ok_write) {
            WaitForSingleObject(write_overlap.hEvent, 15000);
            if (!GetOverlappedResult(h, &write_overlap, &written, FALSE)) {
                CloseHandle(write_overlap.hEvent);
                CloseHandle(h);
                fail_win32("overlapped write result", GetLastError());
            }
        }
        if (written != pattern.size()) fail("overlapped write length");
        if (!FlushFileBuffers(h)) fail_win32("overlapped flush", GetLastError());

        std::vector<uint8_t> out(pattern.size());
        OVERLAPPED read_overlap{};
        read_overlap.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        DWORD got = 0;
        const BOOL ok_read = ReadFile(h, out.data(), static_cast<DWORD>(out.size()), &got,
                                      &read_overlap);
        if (!ok_read && GetLastError() != ERROR_IO_PENDING) {
            CloseHandle(read_overlap.hEvent);
            CloseHandle(h);
            fail_win32("overlapped read", GetLastError());
        }
        if (!ok_read) {
            WaitForSingleObject(read_overlap.hEvent, 15000);
            if (!GetOverlappedResult(h, &read_overlap, &got, FALSE)) {
                CloseHandle(read_overlap.hEvent);
                CloseHandle(h);
                fail_win32("overlapped read result", GetLastError());
            }
        }
        CloseHandle(read_overlap.hEvent);
        CloseHandle(write_overlap.hEvent);
        CloseHandle(h);
        if (got != out.size()) fail("overlapped read length");
        verify_bytes(out, pattern, "overlapped data");
    });
    add(ctx_cases, "async_io", "overlapped_parallel_requests", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"async2.bin");
        HANDLE h = open_file(path, GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED);
        if (h == INVALID_HANDLE_VALUE) fail_win32("overlapped create", GetLastError());
        constexpr int kRequests = 4;
        constexpr size_t kChunk = 16 * 1024;
        std::vector<std::vector<uint8_t>> patterns;
        std::vector<OVERLAPPED> overlaps(kRequests);
        std::vector<HANDLE> events;
        for (int i = 0; i < kRequests; ++i) {
            patterns.push_back(make_pattern(kChunk, 60 + i));
            overlaps[i].Offset = static_cast<DWORD>(static_cast<uint64_t>(i) * kChunk);
            overlaps[i].OffsetHigh = 0;
            overlaps[i].hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            events.push_back(overlaps[i].hEvent);
        }
        for (int i = 0; i < kRequests; ++i) {
            DWORD written = 0;
            if (!WriteFile(h, patterns[i].data(), static_cast<DWORD>(kChunk), &written,
                           &overlaps[i]) &&
                GetLastError() != ERROR_IO_PENDING) {
                fail_win32("parallel overlapped write", GetLastError());
            }
        }
        for (int i = 0; i < kRequests; ++i) {
            WaitForSingleObject(overlaps[i].hEvent, 15000);
            DWORD written = 0;
            if (!GetOverlappedResult(h, &overlaps[i], &written, FALSE)) {
                fail_win32("parallel overlapped result", GetLastError());
            }
            if (written != kChunk) fail("parallel overlapped length");
            CloseHandle(events[i]);
        }
        flush_file(h);
        CloseHandle(h);
        auto verify = require_open(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   OPEN_EXISTING);
        for (int i = 0; i < kRequests; ++i) {
            verify_bytes(read_exact(ctx, verify.h, static_cast<uint64_t>(i) * kChunk, kChunk),
                         patterns[i], "parallel overlapped data");
        }
    });
    add(ctx_cases, "async_io", "overlapped_cancel", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"async3.bin");
        HANDLE h = open_file(path, GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED);
        if (h == INVALID_HANDLE_VALUE) fail_win32("overlapped create", GetLastError());
        const auto pattern = make_pattern(4 * 1024 * 1024, 70);
        OVERLAPPED setup{};
        setup.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        DWORD written = 0;
        if (!WriteFile(h, pattern.data(), static_cast<DWORD>(pattern.size()), &written, &setup) &&
            GetLastError() != ERROR_IO_PENDING) {
            CloseHandle(setup.hEvent);
            CloseHandle(h);
            fail_win32("cancel setup write", GetLastError());
        }
        WaitForSingleObject(setup.hEvent, 15000);
        if (!GetOverlappedResult(h, &setup, &written, FALSE) ||
            written != pattern.size()) {
            CloseHandle(setup.hEvent);
            CloseHandle(h);
            fail("cancel setup write incomplete");
        }
        CloseHandle(setup.hEvent);
        flush_file(h);
        std::vector<uint8_t> out(pattern.size());
        OVERLAPPED overlap{};
        overlap.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        DWORD got = 0;
        if (!ReadFile(h, out.data(), static_cast<DWORD>(out.size()), &got, &overlap) &&
            GetLastError() != ERROR_IO_PENDING) {
            CloseHandle(overlap.hEvent);
            CloseHandle(h);
            fail_win32("cancel read", GetLastError());
        }
        if (!CancelIoEx(h, &overlap)) {
            const DWORD error = GetLastError();
            CloseHandle(overlap.hEvent);
            CloseHandle(h);
            if (error == ERROR_NOT_FOUND) {
                skip("I/O completed before CancelIoEx");
            }
            fail_win32("CancelIoEx", error);
        }
        WaitForSingleObject(overlap.hEvent, 15000);
        DWORD ignored = 0;
        const BOOL result = GetOverlappedResult(h, &overlap, &ignored, FALSE);
        const DWORD error = result ? ERROR_SUCCESS : GetLastError();
        CloseHandle(overlap.hEvent);
        CloseHandle(h);
        if (!result && error != ERROR_OPERATION_ABORTED) {
            fail_win32("cancelled read result", error);
        }
    });
}

void locks_suite(std::vector<Case>& cases) {
    add(cases, "locks", "exclusive_and_shared_range_locks", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"lock.bin");
        HANDLE a = open_file(path, GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, CREATE_ALWAYS);
        if (a == INVALID_HANDLE_VALUE) fail_win32("lock create", GetLastError());
        HANDLE b = open_file(path, GENERIC_READ | GENERIC_WRITE,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING);
        if (b == INVALID_HANDLE_VALUE) {
            CloseHandle(a);
            fail_win32("lock second open", GetLastError());
        }
        OVERLAPPED range{};
        range.Offset = 0;
        range.OffsetHigh = 0;
        if (!LockFileEx(a, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 100, 0,
                        &range)) {
            fail_win32("LockFileEx exclusive", GetLastError());
        }
        OVERLAPPED other{};
        if (LockFileEx(b, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 100, 0,
                       &other)) {
            UnlockFileEx(b, 0, 100, 0, &other);
            UnlockFileEx(a, 0, 100, 0, &range);
            CloseHandle(b);
            CloseHandle(a);
            fail("conflicting exclusive lock succeeded on a second handle");
        }
        const DWORD conflict = GetLastError();
        if (conflict != ERROR_LOCK_VIOLATION) {
            UnlockFileEx(a, 0, 100, 0, &range);
            CloseHandle(b);
            CloseHandle(a);
            fail_win32("conflicting lock", conflict);
        }
        if (!UnlockFileEx(a, 0, 100, 0, &range)) {
            fail_win32("UnlockFileEx", GetLastError());
        }
        OVERLAPPED after{};
        if (!LockFileEx(b, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 100, 0,
                        &after)) {
            fail_win32("lock after unlock", GetLastError());
        }
        UnlockFileEx(b, 0, 100, 0, &after);
        CloseHandle(b);
        CloseHandle(a);
    });
}

// ---------------------------------------------------------------------------
// Multiprocess (child workers)
// ---------------------------------------------------------------------------

int run_worker(const std::vector<std::wstring>& args) {
    if (args.empty()) return 90;
    const std::wstring& mode = args[0];
    if (mode == L"write" && args.size() >= 5) {
        const std::wstring path = args[1];
        const uint64_t offset = std::stoull(args[2]);
        const size_t length = static_cast<size_t>(std::stoull(args[3]));
        const uint8_t byte = static_cast<uint8_t>(std::stoul(args[4]));
        HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, CREATE_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return 10 + static_cast<int>(GetLastError() % 50);
        LARGE_INTEGER position{};
        position.QuadPart = static_cast<LONGLONG>(offset);
        std::vector<uint8_t> data(length, byte);
        DWORD written = 0;
        SetFilePointerEx(h, position, nullptr, FILE_BEGIN);
        const bool ok = WriteFile(h, data.data(), static_cast<DWORD>(length), &written, nullptr) &&
                        written == length && FlushFileBuffers(h);
        CloseHandle(h);
        return ok ? 0 : 20;
    }
    if (mode == L"trywrite" && args.size() >= 2) {
        HANDLE h = CreateFileW(args[1].c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            const DWORD error = GetLastError();
            return (error == ERROR_SHARING_VIOLATION || error == ERROR_ACCESS_DENIED) ? 3 : 4;
        }
        CloseHandle(h);
        return 0;
    }
    if (mode == L"read" && args.size() >= 5) {
        const std::wstring path = args[1];
        const uint64_t offset = std::stoull(args[2]);
        const size_t length = static_cast<size_t>(std::stoull(args[3]));
        const uint8_t byte = static_cast<uint8_t>(std::stoul(args[4]));
        HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return 30;
        LARGE_INTEGER position{};
        position.QuadPart = static_cast<LONGLONG>(offset);
        SetFilePointerEx(h, position, nullptr, FILE_BEGIN);
        std::vector<uint8_t> data(length);
        DWORD got = 0;
        const bool ok = ReadFile(h, data.data(), static_cast<DWORD>(length), &got, nullptr) &&
                        got == length;
        CloseHandle(h);
        if (!ok) return 31;
        for (uint8_t value : data) {
            if (value != byte) return 32;
        }
        return 0;
    }
    return 91;
}

struct Child {
    PROCESS_INFORMATION info{};
    Child() = default;
    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;
    ~Child() {
        if (info.hProcess) CloseHandle(info.hProcess);
        if (info.hThread) CloseHandle(info.hThread);
    }
    int wait() {
        WaitForSingleObject(info.hProcess, INFINITE);
        DWORD code = 99;
        GetExitCodeProcess(info.hProcess, &code);
        return static_cast<int>(code);
    }
};

std::unique_ptr<Child> spawn_worker(const std::vector<std::wstring>& args) {
    wchar_t exe[MAX_PATH];
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) fail_win32("GetModuleFileName", GetLastError());
    std::wstring command = L"\"" + std::wstring(exe) + L"\" --worker";
    for (const auto& arg : args) command += L" \"" + arg + L"\"";
    std::vector<wchar_t> mutable_command(command.begin(), command.end());
    mutable_command.push_back(L'\0');
    auto child = std::make_unique<Child>();
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    if (!CreateProcessW(nullptr, mutable_command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr,
                        &startup, &child->info)) {
        fail_win32("CreateProcess worker", GetLastError());
    }
    return child;
}

void multiprocess_suite(std::vector<Case>& cases) {
    add(cases, "multiprocess", "child_write_parent_read", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"mp1.bin");
        constexpr size_t kLength = 64 * 1024;
        auto child = spawn_worker({L"write", path, L"0", std::to_wstring(kLength), L"165"});
        const int code = child->wait();
        if (code != 0) fail("child writer exited " + std::to_string(code));
        auto h = require_open(path, GENERIC_READ, 0, OPEN_EXISTING);
        const auto got = read_exact(ctx, h.h, 0, kLength);
        if (got.size() != kLength) fail("short read of child data");
        for (uint8_t byte : got) {
            if (byte != 0xA5) fail("child data mismatch");
        }
    });
    add(cases, "multiprocess", "parent_write_child_read", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"mp2.bin");
        constexpr size_t kLength = 32 * 1024;
        {
            auto h = require_open(path, GENERIC_READ | GENERIC_WRITE, 0, CREATE_ALWAYS);
            std::vector<uint8_t> data(kLength, 0x3C);
            write_all(h.h, data.data(), data.size());
            flush_file(h.h);
        }
        auto child = spawn_worker({L"read", path, L"0", std::to_wstring(kLength), L"60"});
        const int code = child->wait();
        if (code != 0) fail("child reader exited " + std::to_string(code));
    });
    add(cases, "multiprocess", "second_process_writer", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"mp3.bin");
        { auto h = require_open(path, GENERIC_WRITE, 0, CREATE_ALWAYS);
          write_all(h.h, "seed", 4); }
        auto holder = require_open(path, GENERIC_READ | GENERIC_WRITE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING);
        auto child = spawn_worker({L"trywrite", path});
        const int code = child->wait();
        if (code == 0) return;  // both processes may write when share modes allow
        if (code == 3) {
            if (ctx.beegfs()) {
                unsupported("cross-process concurrent writers are refused by the client's "
                            "single-writer-per-process policy");
            }
            fail("second process was refused despite share modes");
        }
        fail("child trywrite exited " + std::to_string(code));
    });
}

// ---------------------------------------------------------------------------
// Runner
// ---------------------------------------------------------------------------

struct Result {
    std::string suite;
    std::string name;
    Status status = Status::Fail;
    std::string message;
    long long duration_ms = 0;
    std::wstring artifact;
};

std::string json_escape(const std::string& text) {
    std::string out;
    for (char c : text) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '"': out += "\\\""; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buffer[8];
                    std::snprintf(buffer, sizeof buffer, "\\u%04x", c);
                    out += buffer;
                } else {
                    out += c;
                }
        }
    }
    return out;
}

std::string xml_escape(const std::string& text) {
    std::string out;
    for (char c : text) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '"': out += "&quot;"; break;
            case '\'': out += "&apos;"; break;
            default: out += c;
        }
    }
    return out;
}

void write_jsonl(FILE* file, const Options& options, const Result& result) {
    if (!file) return;
    std::fprintf(file,
                 "{\"target\":\"%s\",\"suite\":\"%s\",\"case\":\"%s\",\"status\":\"%s\","
                 "\"duration_ms\":%lld,\"seed\":%llu,\"message\":\"%s\",\"artifact\":\"%s\"}\n",
                 json_escape(options.target).c_str(), json_escape(result.suite).c_str(),
                 json_escape(result.name).c_str(), status_name(result.status),
                 result.duration_ms, static_cast<unsigned long long>(options.seed),
                 json_escape(result.message).c_str(), json_escape(utf8(result.artifact)).c_str());
    std::fflush(file);
}

void write_junit(const std::wstring& path, const Options& options,
                 const std::vector<Result>& results) {
    if (path.empty()) return;
    FILE* file = _wfopen(path.c_str(), L"wb");
    if (!file) return;
    size_t failures = 0;
    size_t skipped = 0;
    for (const auto& result : results) {
        if (result.status == Status::Fail || result.status == Status::Timeout) ++failures;
        if (result.status == Status::Skip || result.status == Status::Unsupported ||
            result.status == Status::Inconclusive) {
            ++skipped;
        }
    }
    std::fprintf(file,
                 "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                 "<testsuite name=\"fs_semantics\" target=\"%s\" seed=\"%llu\" tests=\"%zu\" "
                 "failures=\"%zu\" skipped=\"%zu\">\n",
                 xml_escape(options.target).c_str(),
                 static_cast<unsigned long long>(options.seed), results.size(), failures,
                 skipped);
    for (const auto& result : results) {
        std::fprintf(file, "  <testcase classname=\"%s\" name=\"%s\" time=\"%.3f\">\n",
                     xml_escape(result.suite).c_str(), xml_escape(result.name).c_str(),
                     result.duration_ms / 1000.0);
        if (result.status == Status::Fail || result.status == Status::Timeout) {
            std::fprintf(file, "    <failure type=\"%s\" message=\"%s\">%s</failure>\n",
                         status_name(result.status), xml_escape(result.message).c_str(),
                         xml_escape(result.message).c_str());
        } else if (result.status == Status::Skip || result.status == Status::Unsupported ||
                   result.status == Status::Inconclusive) {
            std::fprintf(file, "    <skipped type=\"%s\" message=\"%s\"/>\n",
                         status_name(result.status), xml_escape(result.message).c_str());
        }
        std::fprintf(file, "  </testcase>\n");
    }
    std::fprintf(file, "</testsuite>\n");
    std::fclose(file);
}

std::vector<Case> build_cases() {
    std::vector<Case> cases;
    basic_suite(cases);
    consistency_suite(cases);
    concurrency_suite(cases);
    namespace_suite(cases);
    mapping_suite(cases);
    attributes_suite(cases);
    win32_api_suite(cases);
    share_mode_suite(cases);
    async_io_suite(cases);
    locks_suite(cases);
    multiprocess_suite(cases);
    add(cases, "crash_recovery", "server_restart", [](Ctx&) {
        skip("requires the external restart probe (scripts/verify/restart-probe.ps1)");
    });
    add(cases, "crash_recovery", "client_restart", [](Ctx&) {
        skip("requires service restart orchestration");
    });
    add(cases, "crash_recovery", "storage_session_loss", [](Ctx&) {
        skip("requires storage session-loss injection (see live_lost_session_flush)");
    });
    add(cases, "stress", "bounded_random_io", [](Ctx& ctx) {
        const auto path = join(ctx.dir, L"stress.bin");
        constexpr size_t kFileSize = 4u << 20;
        const auto baseline = make_pattern(kFileSize, 41);
        {
            auto h = require_open(path, GENERIC_READ | GENERIC_WRITE, 0, CREATE_ALWAYS);
            write_all(h.h, baseline.data(), baseline.size());
            flush_file(h.h);
        }
        auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::seconds(ctx.options->stress_seconds);
        std::atomic<int> errors{0};
        std::atomic<uint64_t> ops{0};
        std::vector<std::thread> threads;
        for (int t = 0; t < 4; ++t) {
            threads.emplace_back([&, t] {
                std::mt19937_64 rng(1000 + t);
                HANDLE h = open_file(path, GENERIC_READ | GENERIC_WRITE,
                                     FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING);
                if (h == INVALID_HANDLE_VALUE) {
                    ++errors;
                    return;
                }
                std::vector<uint8_t> buffer(4096);
                while (std::chrono::steady_clock::now() < deadline) {
                    const uint64_t offset = (rng() % (kFileSize / 4096)) * 4096;
                    LARGE_INTEGER position{};
                    position.QuadPart = static_cast<LONGLONG>(offset);
                    SetFilePointerEx(h, position, nullptr, FILE_BEGIN);
                    DWORD got = 0;
                    if (!ReadFile(h, buffer.data(), 4096, &got, nullptr) || got != 4096) {
                        ++errors;
                        break;
                    }
                    for (size_t i = 0; i < buffer.size(); ++i) {
                        if (buffer[i] != baseline[offset + i]) {
                            ++errors;
                            break;
                        }
                    }
                    ++ops;
                }
                CloseHandle(h);
            });
        }
        for (auto& thread : threads) thread.join();
        if (errors.load() != 0) fail("stress data errors: " + std::to_string(errors.load()));
        if (ops.load() == 0) fail("stress performed no operations");
    });
    return cases;
}

bool parse_options(int argc, wchar_t** argv, Options& options) {
    for (int i = 1; i < argc; ++i) {
        const std::wstring arg = argv[i];
        auto next = [&](std::wstring& out) {
            if (i + 1 >= argc) return false;
            out = argv[++i];
            return true;
        };
        std::wstring value;
        if (arg == L"--worker") {
            options.worker = true;
            for (int j = i + 1; j < argc; ++j) options.worker_args.push_back(argv[j]);
            return true;
        } else if (arg == L"--target" && next(value)) {
            options.target = utf8(value);
        } else if (arg == L"--root" && next(value)) {
            options.root = value;
        } else if (arg == L"--suite" && next(value)) {
            options.suite = utf8(value);
        } else if (arg == L"--case" && next(value)) {
            options.filter = utf8(value);
        } else if (arg == L"--seed" && next(value)) {
            options.seed = std::stoull(value);
        } else if (arg == L"--timeout" && next(value)) {
            options.timeout_seconds = std::stoi(value);
        } else if (arg == L"--stress-seconds" && next(value)) {
            options.stress_seconds = std::stoi(value);
        } else if (arg == L"--jsonl" && next(value)) {
            options.jsonl = value;
        } else if (arg == L"--junit" && next(value)) {
            options.junit = value;
        } else if (arg == L"--keep-all") {
            options.keep_all = true;
        } else if (arg == L"--list") {
            options.list = true;
        } else {
            std::fprintf(stderr, "unknown argument: %s\n", utf8(arg).c_str());
            return false;
        }
    }
    return true;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    Options options;
    if (!parse_options(argc, argv, options)) return 2;
    if (options.worker) return run_worker(options.worker_args);
    auto cases = build_cases();
    if (options.list) {
        for (const auto& item : cases) {
            std::printf("%s.%s\n", item.suite.c_str(), item.name.c_str());
        }
        return 0;
    }
    if (options.root.empty()) {
        std::fprintf(stderr, "--root is required\n");
        return 2;
    }
    if (!directory_exists(options.root)) {
        std::fprintf(stderr, "root does not exist: %s\n", utf8(options.root).c_str());
        return 2;
    }

    SYSTEMTIME now{};
    GetLocalTime(&now);
    char stamp[32];
    std::snprintf(stamp, sizeof stamp, "%04d%02d%02d-%02d%02d%02d", now.wYear, now.wMonth,
                  now.wDay, now.wHour, now.wMinute, now.wSecond);
    const std::wstring run_dir =
        join(options.root, L"fs_semantics") + L"\\" + wide(std::string(stamp)) + L"-" +
        std::to_wstring(GetCurrentProcessId());
    ensure_directory(join(options.root, L"fs_semantics"));
    ensure_directory(run_dir);

    FILE* jsonl = nullptr;
    if (!options.jsonl.empty()) _wfopen_s(&jsonl, options.jsonl.c_str(), L"wb");

    std::vector<Result> results;
    int index = 0;
    size_t failures = 0;
    for (const auto& item : cases) {
        if (options.suite != "all" && item.suite != options.suite) continue;
        if (!options.filter.empty() && item.name.find(options.filter) == std::string::npos) continue;
        char prefix[16];
        std::snprintf(prefix, sizeof prefix, "%03d-", index++);
        const std::wstring case_dir =
            join(run_dir, wide(prefix) + sanitize(item.name));
        ensure_directory(case_dir);
        Ctx ctx;
        ctx.options = &options;
        ctx.dir = case_dir;
        ctx.deadline = std::chrono::steady_clock::now() +
                       std::chrono::seconds(options.timeout_seconds);
        ctx.rng.seed(options.seed);
        Result result;
        result.suite = item.suite;
        result.name = item.name;
        const auto start = std::chrono::steady_clock::now();
        std::printf("[ RUN      ] %s.%s\n", item.suite.c_str(), item.name.c_str());
        std::fflush(stdout);
        try {
            item.run(ctx);
            result.status = Status::Pass;
        } catch (const CaseStatus& status) {
            result.status = status.status;
            result.message = status.message;
        } catch (const std::exception& error) {
            result.status = Status::Fail;
            result.message = error.what();
        } catch (...) {
            result.status = Status::Fail;
            result.message = "unknown exception";
        }
        result.duration_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - start)
                                 .count();
        if (result.status == Status::Fail || result.status == Status::Timeout) {
            result.artifact = case_dir;
            ++failures;
            std::printf("[ %-10s] %s.%s (%lld ms) %s\n", status_name(result.status),
                        item.suite.c_str(), item.name.c_str(), result.duration_ms,
                        result.message.c_str());
        } else {
            std::printf("[ %-10s] %s.%s (%lld ms)%s%s\n", status_name(result.status),
                        item.suite.c_str(), item.name.c_str(), result.duration_ms,
                        result.message.empty() ? "" : " ",
                        result.message.c_str());
            if (!options.keep_all) remove_tree(case_dir);
        }
        write_jsonl(jsonl, options, result);
        results.push_back(std::move(result));
    }
    if (jsonl) std::fclose(jsonl);
    write_junit(options.junit, options, results);
    if (!options.keep_all) RemoveDirectoryW(run_dir.c_str());

    size_t passed = 0;
    for (const auto& result : results) {
        if (result.status == Status::Pass) ++passed;
    }
    std::printf("\n%zu/%zu passed, %zu failed, %zu non-pass classifications\n", passed,
                results.size(), failures, results.size() - passed - failures);
    return failures == 0 ? 0 : 1;
}
