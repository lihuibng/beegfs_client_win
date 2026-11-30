// Two-client FLockRange test: A holds an exclusive range (NOWAIT), B is refused, then B's
// blocking request is granted through the meta UDP LockGranted notification after A unlocks.
#include "beegfs/client/client.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

namespace protocol = beegfs::protocol;
using beegfs::Error;

namespace {

protocol::EntryInfo root_entry(const beegfs::client::Client& client) {
    protocol::EntryInfo root;
    root.owner_node = client.cluster().root_num_id;
    root.entry_id = "root";
    root.entry_type = 1;
    return root;
}

int fail(const char* what, const std::string& error) {
    std::fprintf(stderr, "%s: %s\n", what, error.c_str());
    return 1;
}

}  // namespace

int main(int argc, char** argv) {
    const char* host = argc > 1 ? argv[1] : "192.0.2.10";
    _putenv_s("BEEGFS_RANGE_LOCKS", "1");

    beegfs::client::Client a;
    beegfs::client::Client b;
    std::string error;
    if (!a.connect(host, 8008, 5000, error)) return fail("connect A", error);
    if (!b.connect(host, 8008, 5000, error)) return fail("connect B", error);

    const protocol::EntryInfo root = root_entry(a);
    protocol::EntryInfo dir;
    if (!a.mkdir(root, "win-range-lock", 0755, dir, error) &&
        !a.lookup(root, "win-range-lock", dir, error)) {
        return fail("create/lookup dir", error);
    }
    const std::string name =
        "lock-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    protocol::EntryInfo file;
    if (!a.create_file(dir, name, 0644, file, error)) return fail("create file", error);

    protocol::OpenFileResp open_a;
    protocol::OpenFileResp open_b;
    if (!a.open_file(file, open_a, error, protocol::kAccessReadWrite)) {
        return fail("open A", error);
    }
    if (!b.open_file(file, open_b, error, protocol::kAccessReadWrite)) {
        return fail("open B", error);
    }

    auto cleanup = [&] {
        std::string ignored;
        a.close_file(file, open_a.file_handle, ignored);
        b.close_file(file, open_b.file_handle, ignored);
        a.unlink(dir, name, ignored);
    };

    constexpr int32_t kExclusiveNowait =
        protocol::kEntryLockExclusive | protocol::kEntryLockNowait;
    if (!a.range_lock(file, open_a.file_handle, 0, 1024, kExclusiveNowait, 0, error)) {
        cleanup();
        return fail("A exclusive lock", error);
    }
    if (b.range_lock(file, open_b.file_handle, 0, 1024, kExclusiveNowait, 0, error)) {
        cleanup();
        return fail("B should have been refused", "lock unexpectedly granted");
    }
    if (b.last_error() != Error::Locked) {
        cleanup();
        return fail("B refusal", std::string("unexpected error ") +
                                    beegfs::to_string(b.last_error()));
    }
    std::printf("B refused with %s\n", beegfs::to_string(b.last_error()));

    std::thread unlocker([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(1500));
        std::string unlock_error;
        if (!a.range_lock(file, open_a.file_handle, 0, 1024, protocol::kEntryLockUnlock, 0,
                          unlock_error)) {
            std::fprintf(stderr, "A unlock: %s\n", unlock_error.c_str());
        }
    });
    const bool granted =
        b.range_lock(file, open_b.file_handle, 0, 1024, protocol::kEntryLockExclusive, 15000,
                     error);
    unlocker.join();
    if (!granted) {
        cleanup();
        return fail("B blocking lock", error);
    }
    std::printf("B got the range after the UDP grant\n");

    if (!b.range_lock(file, open_b.file_handle, 0, 1024, protocol::kEntryLockUnlock, 0, error)) {
        cleanup();
        return fail("B unlock", error);
    }
    cleanup();
    std::printf("range lock OK\n");
    return 0;
}
