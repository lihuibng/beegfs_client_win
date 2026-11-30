// Push-invalidation test: B caches a file stat with a long TTL, A truncates it,
// and B must see the new size before the TTL expires because meta pushed the entry ID.
#include "beegfs/client/client.h"
#include "beegfs/filesystem/filesystem.h"

#include <chrono>
#include <cstdio>
#include <ctime>
#include <string>
#include <thread>
#include <vector>

using namespace beegfs;

namespace {

int fail(const char* what, const std::string& error) {
    std::fprintf(stderr, "%s failed: %s\n", what, error.c_str());
    return 1;
}

}  // namespace

int main(int argc, char** argv) {
    const char* host = argc > 1 ? argv[1] : "192.0.2.10";
    client::Client a;
    client::Client b;
    std::string error;
    if (!a.connect(host, 8008, 5000, error)) return fail("connect A", error);
    if (!b.connect(host, 8008, 5000, error)) return fail("connect B", error);

    filesystem::Filesystem fs_b(b);
    fs_b.set_metadata_cache_ttl_ms(60000);  // only an invalidation can refresh it
    if (!fs_b.enable_invalidation()) {
        std::printf("SKIP: meta does not support invalidations (sysRemoteInvalEnabled=false)\n");
        return 0;
    }
    std::printf("invalidation watcher enabled\n");

    protocol::EntryInfo base;
    if (!a.lookup(a.root(), "win-mut", base, error) &&
        !a.mkdir(a.root(), "win-mut", 0755, base, error)) {
        return fail("win-mut", error);
    }
    const std::string name =
        "inval-" + std::to_string(static_cast<long>(std::time(nullptr))) + ".txt";
    protocol::EntryInfo file;
    if (!a.create_file(base, name, 0644, file, error)) return fail("create", error);
    protocol::OpenFileResp open;
    if (!a.open_file(file, open, error, protocol::kAccessReadWrite)) return fail("open", error);
    std::vector<uint8_t> data(11, 0x61);
    int64_t written = 0;
    if (!a.write_file(open, 0, data, written, error) || written != 11) {
        return fail("write", error);
    }
    a.close_file(file, open.file_handle, error, 0);

    filesystem::Node node;
    protocol::StatData stat;
    if (!fs_b.resolve("win-mut/" + name, node, error)) return fail("B resolve", error);
    if (!fs_b.stat(node, stat, error)) return fail("B stat", error);
    std::printf("B cached size=%lld\n", static_cast<long long>(stat.file_size));

    if (!a.truncate(file, 3, error)) return fail("A truncate", error);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    bool observed = false;
    while (std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        protocol::StatData current;
        if (!fs_b.stat(node, current, error)) return fail("B restat", error);
        if (current.file_size == 3) {
            observed = true;
            break;
        }
    }
    std::printf("B observed size=3 via invalidation: %s\n", observed ? "yes" : "NO");
    a.unlink(base, name, error);
    return observed ? 0 : 1;
}
