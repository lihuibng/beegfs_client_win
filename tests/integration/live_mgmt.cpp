// Prints storage pools and quota views from mgmtd (read-only management queries).
#include "beegfs/client/client.h"

#include <cstdio>
#include <string>
#include <vector>

namespace protocol = beegfs::protocol;

namespace {

void print_quota(beegfs::client::Client& client, protocol::QuotaDataType type,
                 const char* label) {
    protocol::QuotaQuery query;
    query.query = protocol::QuotaQueryType::AllId;
    query.type = type;
    protocol::QuotaInfo info;
    std::string error;
    if (!client.get_quota_info(query, info, error)) {
        std::printf("quota(%s): %s\n", label, error.c_str());
        return;
    }
    std::printf("quota(%s): inode_support=%u entries=%zu\n", label, info.inode_support,
                info.entries.size());
    for (size_t i = 0; i < info.entries.size() && i < 8; ++i) {
        const auto& e = info.entries[i];
        std::printf("  id=%u size=%llu inodes=%llu valid=%d\n", e.id,
                    static_cast<unsigned long long>(e.size),
                    static_cast<unsigned long long>(e.inodes), e.valid ? 1 : 0);
    }
}

}  // namespace

int main(int argc, char** argv) {
    const char* host = argc > 1 ? argv[1] : "192.0.2.10";
    beegfs::client::Client client;
    std::string error;
    if (!client.connect(host, 8008, 5000, error)) {
        std::fprintf(stderr, "connect: %s\n", error.c_str());
        return 1;
    }

    std::vector<protocol::StoragePoolInfo> pools;
    if (!client.get_storage_pools(pools, error)) {
        std::fprintf(stderr, "storage pools: %s\n", error.c_str());
        return 1;
    }
    std::printf("storage pools: %zu\n", pools.size());
    for (const auto& pool : pools) {
        std::printf("  pool=%u description=\"%s\" targets=", pool.id,
                    pool.description.c_str());
        for (const uint16_t target : pool.targets) std::printf("%u,", target);
        std::printf(" buddy_groups=");
        for (const uint16_t group : pool.buddy_groups) std::printf("%u,", group);
        std::printf("\n");
    }

    std::vector<protocol::BuddyGroup> groups;
    if (client.get_mirror_buddy_groups(2, groups, error)) {  // storage groups
        std::printf("storage buddy groups: %zu\n", groups.size());
        for (const auto& group : groups) {
            std::printf("  group=%u primary=%u secondary=%u\n", group.group_id,
                        group.primary_target, group.secondary_target);
        }
    } else {
        std::printf("buddy groups: %s\n", error.c_str());
    }

    print_quota(client, protocol::QuotaDataType::User, "user");
    print_quota(client, protocol::QuotaDataType::Group, "group");
    return 0;
}
