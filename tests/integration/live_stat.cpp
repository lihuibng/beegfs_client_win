// Prints server-side entry metadata and checks that the POSIX type bits in mode agree
// with the BeeGFS entry type (Linux clients derive the type from mode).
// Usage: live_stat [mgmtd-host] [path...]
#include "beegfs/client/client.h"

#include <cstdio>
#include <string>
#include <vector>

using namespace beegfs;

int main(int argc, char** argv) {
    const char* host = argc > 1 ? argv[1] : "192.0.2.20";
    client::Client client;
    std::string error;
    if (!client.connect(host, 8008, 5000, error)) {
        std::fprintf(stderr, "connect: %s\n", error.c_str());
        return 1;
    }

    std::vector<std::string> paths;
    for (int i = 2; i < argc; ++i) paths.emplace_back(argv[i]);
    if (paths.empty()) paths.emplace_back("win-mut");

    int rc = 0;
    for (const auto& path : paths) {
        std::vector<std::string> parts;
        std::string part;
        for (char c : path) {
            if (c == '/') {
                if (!part.empty()) parts.push_back(part);
                part.clear();
            } else {
                part.push_back(c);
            }
        }
        if (!part.empty()) parts.push_back(part);

        protocol::EntryInfo current = client.root();
        bool ok = true;
        for (const auto& name : parts) {
            protocol::EntryInfo next;
            if (!client.lookup(current, name, next, error)) {
                std::printf("%s: lookup %s failed: %s\n", path.c_str(), name.c_str(),
                            error.c_str());
                rc = 1;
                ok = false;
                break;
            }
            current = next;
        }
        if (!ok) continue;

        protocol::StatData stat;
        if (!client.stat(current, stat, error)) {
            std::printf("%s: stat failed: %s\n", path.c_str(), error.c_str());
            rc = 1;
            continue;
        }
        const uint32_t type_bits = stat.mode & 0170000;
        const uint32_t expected = current.entry_type == 1 ? 0040000u
                                 : current.entry_type == 3 ? 0120000u
                                                           : 0100000u;
        std::printf("%s: entry_type=%u mode=%04o nlink=%u uid=%u gid=%u size=%lld "
                    "mtime=%lld type=%s\n",
                    path.c_str(), current.entry_type, stat.mode, stat.nlink, stat.user_id,
                    stat.group_id, static_cast<long long>(stat.file_size),
                    static_cast<long long>(stat.modification_time),
                    type_bits == expected ? "OK" : "MISMATCH");
        if (type_bits != expected) rc = 1;
    }
    return rc;
}
