// Live metadata mutation smoke test against the lab BeeGFS server.
// Creates and removes disposable entries under root: win-mut/rw-<pid>.
#include "beegfs/client/client.h"

#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <string>

namespace {

using beegfs::Error;
using beegfs::client::Client;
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
    std::printf("connected to %s, root id=%s\n", host, client.root().entry_id.c_str());

    EntryInfo base;
    if (!client.mkdir(client.root(), "win-mut", 0755, base, error)) {
        if (client.last_error() != Error::AlreadyExists) return fail("mkdir win-mut", error);
        if (!client.lookup(client.root(), "win-mut", base, error)) {
            return fail("lookup win-mut", error);
        }
    }
    std::printf("base dir id=%s type=%u\n", base.entry_id.c_str(), base.entry_type);

    const std::string dir_name =
        "rw-" + std::to_string(static_cast<long>(std::time(nullptr))) + "-" +
        std::to_string(static_cast<long>(std::rand()));
    EntryInfo dir;
    if (!client.mkdir(base, dir_name, 0755, dir, error)) return fail("mkdir rw", error);
    std::printf("created %s/%s id=%s\n", base.file_name.c_str(), dir_name.c_str(),
                dir.entry_id.c_str());

    EntryInfo file;
    if (!client.create_file(dir, "a.txt", 0644, file, error)) return fail("create a.txt", error);
    std::printf("created a.txt id=%s type=%u\n", file.entry_id.c_str(), file.entry_type);

    if (!client.rename(dir, "a.txt", dir, "b.txt", file.entry_type, error)) {
        return fail("rename a.txt -> b.txt", error);
    }
    std::printf("renamed a.txt -> b.txt\n");

    EntryInfo renamed;
    if (!client.lookup(dir, "b.txt", renamed, error)) return fail("lookup b.txt", error);
    std::printf("lookup b.txt id=%s (same=%d)\n", renamed.entry_id.c_str(),
                renamed.entry_id == file.entry_id ? 1 : 0);

    if (!client.unlink(dir, "b.txt", error)) return fail("unlink b.txt", error);
    std::printf("unlinked b.txt\n");

    if (!client.rmdir(base, dir_name, error)) return fail("rmdir", error);
    std::printf("removed %s\n", dir_name.c_str());

    std::printf("live mutation OK\n");
    return 0;
}
