// Live symlink test: create a target and relative/absolute BeeGFS symlinks,
// then resolve them through the filesystem engine.
#include "beegfs/client/client.h"
#include "beegfs/filesystem/filesystem.h"

#include <cstdio>
#include <ctime>
#include <string>
#include <vector>

namespace {

using beegfs::client::Client;
using beegfs::filesystem::Filesystem;
using beegfs::protocol::EntryInfo;

int fail(const char* what, const std::string& error) {
    std::fprintf(stderr, "%s failed: %s\n", what, error.c_str());
    return 1;
}

}  // namespace

int main(int argc, char** argv) {
    const char* host = argc > 1 ? argv[1] : "192.0.2.10";
    Client client;
    std::string error;
    if (!client.connect(host, 8008, 5000, error)) return fail("connect", error);

    EntryInfo base;
    if (!client.lookup(client.root(), "win-mut", base, error) &&
        !client.mkdir(client.root(), "win-mut", 0755, base, error)) {
        return fail("win-mut", error);
    }
    const std::string dir_name =
        "sym-" + std::to_string(static_cast<long>(std::time(nullptr)));
    EntryInfo dir;
    if (!client.mkdir(base, dir_name, 0755, dir, error)) return fail("mkdir", error);

    EntryInfo target;
    if (!client.create_file(dir, "target.txt", 0644, target, error)) {
        return fail("create target", error);
    }
    beegfs::protocol::OpenFileResp open;
    if (!client.open_file(target, open, error, beegfs::protocol::kAccessReadWrite)) {
        return fail("open target", error);
    }
    const std::string content = "symlink-target-data";
    int64_t written = 0;
    if (!client.write_file(open, 0,
                           std::span<const uint8_t>(
                               reinterpret_cast<const uint8_t*>(content.data()),
                               content.size()),
                           written, error) ||
        written != static_cast<int64_t>(content.size())) {
        return fail("write target", error);
    }
    client.close_file(target, open.file_handle, error, 0);

    EntryInfo rel;
    if (!client.create_symlink(dir, "rel-link.txt", "target.txt", rel, error)) {
        return fail("create relative symlink", error);
    }
    const std::string abs_target = "/win-mut/" + dir_name + "/target.txt";
    EntryInfo abs;
    if (!client.create_symlink(dir, "abs-link.txt", abs_target, abs, error)) {
        return fail("create absolute symlink", error);
    }

    Filesystem fs(client);
    const std::string base_path = "win-mut/" + dir_name;
    for (const char* link : {"rel-link.txt", "abs-link.txt"}) {
        beegfs::filesystem::Node node;
        if (!fs.resolve(base_path + "/" + link, node, error)) {
            return fail("resolve symlink", error);
        }
        beegfs::protocol::StatData stat;
        if (!fs.stat(node, stat, error)) return fail("stat symlink", error);
        beegfs::filesystem::OpenHandle handle;
        if (!fs.open(base_path + "/" + link, beegfs::protocol::kAccessRead, handle, error)) {
            return fail("open symlink", error);
        }
        std::vector<uint8_t> data;
        if (!fs.read(handle, 0, static_cast<int64_t>(content.size()), data, error)) {
            return fail("read symlink", error);
        }
        fs.close(handle, error);
        std::printf("%s -> id=%s size=%lld content=%s\n", link, node.entry.entry_id.c_str(),
                    static_cast<long long>(stat.file_size),
                    std::string(data.begin(), data.end()).c_str());
        if (std::string(data.begin(), data.end()) != content) {
            return fail("content", "mismatch");
        }
    }

    if (!(argc > 2 && std::string(argv[2]) == "keep")) {
        client.unlink(dir, "rel-link.txt", error);
        client.unlink(dir, "abs-link.txt", error);
        client.unlink(dir, "target.txt", error);
        client.rmdir(base, dir_name, error);
    } else {
        std::printf("kept win-mut/%s/ for mount-side inspection\n", dir_name.c_str());
    }
    std::printf("live symlink OK\n");
    return 0;
}
