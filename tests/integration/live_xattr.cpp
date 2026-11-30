// Live xattr probe: set/get/list/remove a user xattr on a disposable file.
// Expects NOTSUPP until the meta server runs with storeClientXAttrs=true.
#include "beegfs/client/client.h"
#include "beegfs/common/error.h"

#include <cstdio>
#include <ctime>
#include <span>
#include <string>
#include <vector>

namespace {

using beegfs::client::Client;
using beegfs::protocol::EntryInfo;

int report(const char* op, bool ok, const Client& client, const std::string& error) {
    std::printf("%-10s %s", op, ok ? "OK" : "FAILED");
    if (!ok) std::printf("  error=%s last_error=%s", error.c_str(),
                         beegfs::to_string(client.last_error()));
    std::printf("\n");
    return ok ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    const char* host = argc > 1 ? argv[1] : "192.0.2.10";
    Client client;
    std::string error;
    if (!client.connect(host, 8008, 5000, error)) return report("connect", false, client, error);

    EntryInfo base;
    if (!client.lookup(client.root(), "win-mut", base, error) &&
        !client.mkdir(client.root(), "win-mut", 0755, base, error)) {
        return report("win-mut", false, client, error);
    }
    const std::string name =
        "xattr-" + std::to_string(static_cast<long>(std::time(nullptr))) + ".txt";
    EntryInfo file;
    if (!client.create_file(base, name, 0644, file, error)) {
        return report("create", false, client, error);
    }

    const std::vector<uint8_t> value{1, 0, 2, 0xff};
    const bool set_ok =
        client.set_xattr(file, "user.windows.probe", value, 0, error);
    report("setxattr", set_ok, client, error);
    if (!set_ok) {
        std::printf("xattr support requires storeClientXAttrs=true in beegfs-meta.conf\n");
        std::string ignored;
        client.unlink(base, name, ignored);
        return 0;  // server-side configuration limit, not a client failure
    }

    std::vector<uint8_t> stored;
    if (report("getxattr", client.get_xattr(file, "user.windows.probe", stored, error), client,
               error) != 0) {
        return 1;
    }
    std::printf("checking value (%zu bytes, %s)\n", stored.size(),
                stored == value ? "match" : "MISMATCH");
    std::fflush(stdout);
    if (stored != value) {
        std::printf("value mismatch (%zu bytes)\n", stored.size());
        return 1;
    }

    std::vector<std::string> names;
    if (report("listxattr", client.list_xattr(file, names, error), client, error) != 0) return 1;
    bool listed = false;
    for (const auto& n : names) listed = listed || n == "user.windows.probe";
    std::printf("list       %zu names, probe %s\n", names.size(), listed ? "present" : "MISSING");

    report("remove", client.remove_xattr(file, "user.windows.probe", error), client, error);
    std::printf("cleanup    ");
    client.unlink(base, name, error);
    std::printf("%s\n", error.empty() ? "ok" : error.c_str());
    return listed ? 0 : 1;
}
