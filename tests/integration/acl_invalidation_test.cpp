// Mount-level ACL cache probe: a remote xattr change plus a meta invalidation must make the
// mount reload the persisted Windows ACL on the next open, not keep the old in-memory copy.
// usage: acl_invalidation_test X: [host]
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <winternl.h>

#include "beegfs/client/client.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <span>
#include <string>
#include <thread>
#include <vector>

using namespace beegfs;

namespace {

// winternl.h does not expose the EA layouts; these match the DDK definitions.
struct EaFull {
    ULONG NextEntryOffset;
    UCHAR Flags;
    UCHAR EaNameLength;
    USHORT EaValueLength;
    CHAR EaName[1];
};
struct EaGet {
    ULONG NextEntryOffset;
    UCHAR EaNameLength;
    CHAR EaName[1];
};

int fail(const char* what, const std::string& error = {}) {
    std::fprintf(stderr, "%s failed%s%s\n", what, error.empty() ? "" : ": ", error.c_str());
    return 1;
}

PSECURITY_DESCRIPTOR make_sd(const wchar_t* sddl) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &sd,
                                                              nullptr)) {
        return nullptr;
    }
    return sd;
}

// Access mask granted to Everyone by the file's DACL, or 0 when absent.
ACCESS_MASK everyone_mask(HANDLE file) {
    PSECURITY_DESCRIPTOR sd = nullptr;
    PSID owner = nullptr;
    PSID group = nullptr;
    PACL dacl = nullptr;
    if (GetSecurityInfo(file, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, &owner, &group, &dacl,
                        nullptr, &sd) != ERROR_SUCCESS) {
        return 0;
    }
    ACCESS_MASK mask = 0;
    PSID everyone = nullptr;
    SID_IDENTIFIER_AUTHORITY authority = SECURITY_WORLD_SID_AUTHORITY;
    if (AllocateAndInitializeSid(&authority, 1, SECURITY_WORLD_RID, 0, 0, 0, 0, 0, 0, 0,
                                 &everyone)) {
        if (dacl) {
            for (DWORD i = 0; i < dacl->AceCount; ++i) {
                LPVOID ace = nullptr;
                if (!GetAce(dacl, i, &ace)) continue;
                auto* header = static_cast<ACE_HEADER*>(ace);
                if (header->AceType != ACCESS_ALLOWED_ACE_TYPE) continue;
                auto* allowed = static_cast<ACCESS_ALLOWED_ACE*>(ace);
                if (EqualSid(reinterpret_cast<PSID>(&allowed->SidStart), everyone)) {
                    mask = allowed->Mask;
                }
            }
        }
        FreeSid(everyone);
    }
    LocalFree(sd);
    return mask;
}

using NtSetEaFileFn = NTSTATUS(NTAPI*)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG);
using NtQueryEaFileFn = NTSTATUS(NTAPI*)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, BOOLEAN,
                                         PVOID, ULONG, PULONG, BOOLEAN);

void* nt_proc(const char* name) {
    return reinterpret_cast<void*>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), name));
}

// EaFull blob the adapter persists as user.windows.eas.
std::vector<uint8_t> make_ea(const char* name, const char* value) {
    const size_t name_len = std::strlen(name);
    const size_t value_len = std::strlen(value);
    const size_t total = offsetof(EaFull, EaName) + name_len + 1 + value_len;
    std::vector<uint8_t> buffer(total, 0);
    auto* ea = reinterpret_cast<EaFull*>(buffer.data());
    ea->NextEntryOffset = 0;
    ea->Flags = 0;
    ea->EaNameLength = static_cast<UCHAR>(name_len);
    ea->EaValueLength = static_cast<USHORT>(value_len);
    std::memcpy(ea->EaName, name, name_len + 1);
    std::memcpy(ea->EaName + name_len + 1, value, value_len);
    return buffer;
}

bool query_ea(HANDLE file, const char* name, std::string& value) {
    auto query = reinterpret_cast<NtQueryEaFileFn>(nt_proc("NtQueryEaFile"));
    if (!query) return false;
    const size_t name_len = std::strlen(name);
    std::vector<uint8_t> get(offsetof(EaGet, EaName) + name_len + 1, 0);
    auto* info = reinterpret_cast<EaGet*>(get.data());
    info->NextEntryOffset = 0;
    info->EaNameLength = static_cast<UCHAR>(name_len);
    std::memcpy(info->EaName, name, name_len + 1);
    std::vector<uint8_t> out(1024, 0);
    IO_STATUS_BLOCK io{};
    const NTSTATUS status =
        query(file, &io, out.data(), static_cast<ULONG>(out.size()), TRUE, get.data(),
              static_cast<ULONG>(get.size()), nullptr, FALSE);
    auto* ea = reinterpret_cast<EaFull*>(out.data());
    if (status < 0 || io.Information < 8) {
        std::fprintf(stderr, "NtQueryEaFile status=0x%lx info=%llu nameLen=%u\n",
                     static_cast<unsigned long>(status),
                     static_cast<unsigned long long>(io.Information), ea->EaNameLength);
        return false;
    }
    // WinFsp upper-cases EA names.
    if (ea->EaNameLength != name_len || _strnicmp(ea->EaName, name, name_len) != 0) {
        std::fprintf(stderr, "unexpected EA '%.*s' (len %u)\n", ea->EaNameLength, ea->EaName,
                     ea->EaNameLength);
        return false;
    }
    value.assign(reinterpret_cast<const char*>(ea->EaName + name_len + 1), ea->EaValueLength);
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
    protocol::EntryInfo base;
    if (!b.lookup(b.root(), "win-mut", base, error)) return fail("lookup win-mut", error);
    const std::string name =
        "acl-" + std::to_string(static_cast<unsigned long>(GetCurrentProcessId())) + ".bin";
    protocol::EntryInfo file;
    if (!b.create_file(base, name, 0644, file, error)) return fail("create", error);

    const std::wstring path = drive + L"\\win-mut\\" + std::wstring(name.begin(), name.end());

    // The adapter persists the ACL as user.windows.acl when Windows sets it.
    PSECURITY_DESCRIPTOR read_sd = make_sd(L"O:BAG:BAD:P(A;;FR;;;WD)");
    PSECURITY_DESCRIPTOR write_sd = make_sd(L"O:BAG:BAD:P(A;;FW;;;WD)");
    if (!read_sd || !write_sd) return fail("SDDL");
    {
        HANDLE handle = CreateFileW(path.c_str(), READ_CONTROL | WRITE_DAC, FILE_SHARE_READ,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE) return fail("CreateFile (set ACL)");
        BOOL present = FALSE;
        BOOL defaulted = FALSE;
        PACL dacl = nullptr;
        const BOOL got = GetSecurityDescriptorDacl(
            static_cast<SECURITY_DESCRIPTOR*>(read_sd), &present, &dacl, &defaulted);
        const DWORD rc =
            got && present
                ? SetSecurityInfo(handle, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr,
                                  nullptr, dacl, nullptr)
                : ERROR_INVALID_SECURITY_DESCR;
        CloseHandle(handle);
        if (rc != ERROR_SUCCESS) {
            std::fprintf(stderr, "SetSecurityInfo gle=%lu\n", rc);
            return 1;
        }
    }

    auto everyone_of_path = [&path](ACCESS_MASK& mask) {
        HANDLE handle = CreateFileW(path.c_str(), READ_CONTROL, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            std::fprintf(stderr, "CreateFile(%ls) gle=%lu\n", path.c_str(), GetLastError());
            return false;
        }
        mask = everyone_mask(handle);
        CloseHandle(handle);
        return true;
    };

    ACCESS_MASK before = 0;
    if (!everyone_of_path(before)) return fail("reopen after SetSecurity");
    if ((before & FILE_READ_DATA) == 0) {
        std::fprintf(stderr, "initial ACL not persisted (Everyone mask=0x%lx)\n", before);
        return 1;
    }
    std::printf("local ACL persisted: Everyone mask=0x%lx\n", before);

    // Another client replaces the persisted ACL, then changes metadata so the mount receives a
    // push invalidation for this entry (the invalidation must drop the cached ACL blob).
    const auto* bytes = static_cast<const uint8_t*>(write_sd);
    const DWORD length = GetSecurityDescriptorLength(write_sd);
    if (!b.set_xattr(file, "user.windows.acl", std::span<const uint8_t>(bytes, length), 0,
                     error)) {
        return fail("set_xattr", error);
    }
    if (!b.truncate(file, 1, error)) return fail("truncate", error);
    std::this_thread::sleep_for(std::chrono::seconds(2));

    ACCESS_MASK after = 0;
    if (!everyone_of_path(after)) return fail("reopen after remote change");
    std::printf("remote ACL after invalidation: Everyone mask=0x%lx\n", after);
    if ((after & FILE_WRITE_DATA) == 0 || (after & FILE_READ_DATA) != 0) {
        std::fprintf(stderr, "ACL cache was not refreshed\n");
        b.unlink(base, name, error);
        return 1;
    }
    std::printf("ACL cache refreshed after remote change: OK\n");

    // Same test for the persisted Windows EAs (user.windows.eas).
    const std::string ea_name =
        "ea-" + std::to_string(static_cast<unsigned long>(GetCurrentProcessId())) + ".bin";
    protocol::EntryInfo ea_file;
    if (!b.create_file(base, ea_name, 0644, ea_file, error)) return fail("create EA file", error);
    const std::wstring ea_path = drive + L"\\win-mut\\" + std::wstring(ea_name.begin(), ea_name.end());
    auto set_ea = [&](const std::vector<uint8_t>& blob) {
        HANDLE handle = CreateFileW(ea_path.c_str(), FILE_READ_EA | FILE_WRITE_EA,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE) return false;
        auto set = reinterpret_cast<NtSetEaFileFn>(nt_proc("NtSetEaFile"));
        IO_STATUS_BLOCK io{};
        const NTSTATUS status =
            set ? set(handle, &io, const_cast<uint8_t*>(blob.data()),
                      static_cast<ULONG>(blob.size()))
                : static_cast<NTSTATUS>(0xC0000002);
        CloseHandle(handle);
        if (status < 0) {
            std::fprintf(stderr, "NtSetEaFile status=0x%lx\n",
                         static_cast<unsigned long>(status));
            return false;
        }
        return true;
    };
    auto read_ea = [&](std::string& value) {
        HANDLE handle = CreateFileW(ea_path.c_str(), FILE_READ_EA, FILE_SHARE_READ,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE) return false;
        const bool ok = query_ea(handle, "user.probe", value);
        CloseHandle(handle);
        return ok;
    };

    if (!set_ea(make_ea("user.probe", "one"))) return fail("set local EA");
    std::string ea_value;
    if (!read_ea(ea_value) || ea_value != "one") return fail("local EA read-back");
    std::printf("local EA persisted: user.probe='%s'\n", ea_value.c_str());

    const std::vector<uint8_t> newer_ea = make_ea("user.probe", "two");
    if (!b.set_xattr(ea_file, "user.windows.eas",
                     std::span<const uint8_t>(newer_ea.data(), newer_ea.size()), 0, error)) {
        return fail("set EA xattr", error);
    }
    if (!b.truncate(ea_file, 1, error)) return fail("truncate EA file", error);
    std::this_thread::sleep_for(std::chrono::seconds(2));
    if (!read_ea(ea_value) || ea_value != "two") {
        std::fprintf(stderr, "EA cache was not refreshed (got '%s')\n", ea_value.c_str());
        b.unlink(base, ea_name, error);
        return 1;
    }
    std::printf("EA cache refreshed after remote change: OK\n");

    b.unlink(base, name, error);
    b.unlink(base, ea_name, error);
    LocalFree(read_sd);
    LocalFree(write_sd);
    return 0;
}

