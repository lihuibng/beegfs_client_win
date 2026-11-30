#pragma once

// Parsing for mount.conf (the service-mode configuration next to beegfs_mount.exe).
// Kept free of WinFsp and of the filesystem code so unit tests can cover the exact input
// handling that a service start depends on.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdint>
#include <string>
#include <string_view>

namespace beegfs::winfsp::config {

inline std::string trim(std::string_view text) {
    const size_t begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string_view::npos) return {};
    const size_t end = text.find_last_not_of(" \t\r\n");
    return std::string(text.substr(begin, end - begin + 1));
}

// All digits, no sign, no "0x..", no trailing junk, fits in 32 bits.
inline bool parse_u32(std::string_view text, uint32_t& out) {
    if (text.empty() || text.size() > 10) return false;
    uint64_t value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') return false;
        value = value * 10 + static_cast<uint64_t>(c - '0');
        if (value > 0xFFFFFFFFull) return false;
    }
    out = static_cast<uint32_t>(value);
    return true;
}

// 0 asks the meta for its default chunk; anything else must meet the BeeGFS 64 KiB
// STRIPEPATTERN_MIN_CHUNKSIZE, or every create using it fails later.
inline bool valid_create_chunk(uint32_t bytes) { return bytes == 0 || bytes >= 65536; }

// All digits, 1..65535. Rejects a trailing "junk", a sign, "0x.." and an empty value.
inline bool parse_port(const std::string& text, uint32_t& port) {
    uint32_t value = 0;
    if (!parse_u32(text, value) || value == 0 || value > 65535) return false;
    port = value;
    return true;
}

struct ServiceConfig {
    std::string mountpoint;  // UTF-8
    std::string host;
    uint32_t port = 8008;
};

// Parses mount.conf text. Keys and values are trimmed, a leading UTF-8 BOM is ignored,
// lines without '=' (comments, blanks) are skipped, and a later key wins. Missing mount
// or host and an invalid port are errors; the port defaults to 8008 when absent.
inline bool parse_service_config(std::string_view text, ServiceConfig& out,
                                 std::string& error) {
    out = ServiceConfig{};
    if (text.rfind("\xEF\xBB\xBF", 0) == 0) text.remove_prefix(3);
    size_t start = 0;
    while (start <= text.size()) {
        const size_t newline = text.find('\n', start);
        const size_t end = newline == std::string_view::npos ? text.size() : newline;
        const std::string line = trim(text.substr(start, end - start));
        if (!line.empty()) {
            const size_t equals = line.find('=');
            if (equals != std::string::npos) {
                const std::string key = trim(std::string_view(line).substr(0, equals));
                const std::string value = trim(std::string_view(line).substr(equals + 1));
                if (key == "mount") {
                    out.mountpoint = value;
                } else if (key == "host") {
                    out.host = value;
                } else if (key == "port" && !parse_port(value, out.port)) {
                    error = "port is invalid: " + value;
                    return false;
                }
            }
        }
        if (newline == std::string_view::npos) break;
        start = newline + 1;
    }
    if (out.mountpoint.empty()) {
        error = "mount point is missing";
        return false;
    }
    if (out.host.empty()) {
        error = "host is missing";
        return false;
    }
    return true;
}

// Strict UTF-8 -> UTF-16 for the mount point; an invalid byte sequence fails instead of
// mounting an empty or replacement-character path.
inline bool mountpoint_wstring(const std::string& utf8, std::wstring& out) {
    out.clear();
    if (utf8.empty()) return false;
    const int need =
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.c_str(), -1, nullptr, 0);
    if (need <= 1) return false;
    std::wstring wide(static_cast<size_t>(need), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.c_str(), -1, wide.data(),
                            need) != need) {
        return false;
    }
    wide.resize(static_cast<size_t>(need - 1));
    out = std::move(wide);
    return true;
}

}  // namespace beegfs::winfsp::config
