// Opt-in cross-client write lock test (BEEGFS_WRITE_LOCKS semantics).
// Uses zero-length reads to start the data session, so storage data I/O is not needed.
#include "beegfs/client/client.h"
#include "beegfs/filesystem/filesystem.h"

#include <cstdio>
#include <ctime>
#include <string>
#include <vector>

using namespace beegfs;

namespace {

int fail(const char* what, const std::string& error) {
    std::fprintf(stderr, "%s failed: %s\n", what, error.c_str());
    return 1;
}

bool start_session(filesystem::Filesystem& fs, filesystem::OpenHandle& handle,
                   std::string& error) {
    std::vector<uint8_t> none;
    return fs.read(handle, 0, 0, none, error);
}

}  // namespace

int main(int argc, char** argv) {
    const char* host = argc > 1 ? argv[1] : "192.0.2.10";
    client::Client a;
    client::Client b;
    std::string error;
    if (!a.connect(host, 8008, 5000, error)) return fail("connect A", error);
    if (!b.connect(host, 8008, 5000, error)) return fail("connect B", error);

    protocol::EntryInfo base;
    if (!a.lookup(a.root(), "win-mut", base, error) &&
        !a.mkdir(a.root(), "win-mut", 0755, base, error)) {
        return fail("win-mut", error);
    }
    const std::string name =
        "lock-" + std::to_string(static_cast<long>(std::time(nullptr))) + ".txt";
    protocol::EntryInfo file;
    if (!a.create_file(base, name, 0644, file, error)) return fail("create", error);

    filesystem::Filesystem fs_a(a);
    filesystem::Filesystem fs_b(b);
    fs_a.set_write_locks(true);
    fs_b.set_write_locks(true);

    filesystem::OpenHandle a_handle;
    if (!fs_a.open("win-mut/" + name, protocol::kAccessReadWrite, a_handle, error)) {
        return fail("A open", error);
    }
    if (!start_session(fs_a, a_handle, error)) return fail("A lock", error);
    std::printf("A holds the exclusive write lock\n");

    filesystem::OpenHandle b_handle;
    if (!fs_b.open("win-mut/" + name, protocol::kAccessReadWrite, b_handle, error)) {
        return fail("B open", error);
    }
    std::vector<uint8_t> none;
    if (fs_b.read(b_handle, 0, 0, none, error)) {
        std::fprintf(stderr, "B acquired a second exclusive lock\n");
        return 1;
    }
    std::printf("B write session refused: last_error=%s\n",
                to_string(fs_b.last_error()));

    fs_a.close(a_handle, error);
    std::printf("A released the lock\n");
    if (!start_session(fs_b, b_handle, error)) {
        return fail("B retry", error);
    }
    std::printf("B acquired the lock after A closed\n");
    fs_b.close(b_handle, error);
    a.unlink(base, name, error);
    std::printf("live locks OK\n");
    return 0;
}
