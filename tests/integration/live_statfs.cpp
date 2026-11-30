// Prints cluster capacity summed over mapped storage targets.
#include "beegfs/client/client.h"

#include <cstdio>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    const char* host = argc > 1 ? argv[1] : "192.0.2.10";
    beegfs::client::Client client;
    std::string error;
    if (!client.connect(host, 8008, 5000, error)) {
        std::fprintf(stderr, "connect: %s\n", error.c_str());
        return 1;
    }
    std::vector<beegfs::client::Client::TargetStats> targets;
    if (!client.statfs_details(targets, error)) {
        std::fprintf(stderr, "statfs: %s\n", error.c_str());
        return 1;
    }
    for (const auto& t : targets) {
        std::printf(
            "target=%u total=%lld free=%lld (%.2f GiB free) inodes_total=%lld inodes_free=%lld\n",
            t.target_id, static_cast<long long>(t.stats.size_total),
            static_cast<long long>(t.stats.size_free),
            static_cast<double>(t.stats.size_free) / (1024.0 * 1024.0 * 1024.0),
            static_cast<long long>(t.stats.inodes_total),
            static_cast<long long>(t.stats.inodes_free));
    }
    int64_t total = 0;
    int64_t free_bytes = 0;
    if (!client.statfs(total, free_bytes, error)) return 1;
    std::printf("sum total=%lld free=%lld\n", static_cast<long long>(total),
                static_cast<long long>(free_bytes));
    return 0;
}
