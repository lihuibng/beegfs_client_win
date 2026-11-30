// Stale-lock qualification. Modes:
//   hold <file>  : take the exclusive write lock and sleep (kill it to simulate a crash)
//   try <file>   : single attempt to take the lock (LOCKED / ACQUIRED)
//   wait <file> [seconds] : poll until acquired (default 360 s, every 30 s)
#include "beegfs/client/client.h"
#include "beegfs/filesystem/filesystem.h"

#include <chrono>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

using namespace beegfs;

namespace {

int connect_client(client::Client& client, const char* host) {
    std::string error;
    if (!client.connect(host, 8008, 5000, error)) {
        std::fprintf(stderr, "connect: %s\n", error.c_str());
        return 1;
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    const char* host = argc > 1 ? argv[1] : "192.0.2.10";
    const std::string mode = argc > 2 ? argv[2] : "";
    if (argc < 4 || (mode != "hold" && mode != "try" && mode != "wait")) {
        std::fprintf(stderr, "usage: live_lock_stale <host> hold|try|wait <file> [seconds]\n");
        return 2;
    }
    const std::string path = std::string("win-mut/") + argv[3];
    client::Client client;
    if (connect_client(client, host)) return 1;

    filesystem::Filesystem fs(client);
    fs.set_write_locks(true);
    if (mode == "hold") {
        protocol::EntryInfo base;
        std::string error;
        if (!client.lookup(client.root(), "win-mut", base, error) &&
            !client.mkdir(client.root(), "win-mut", 0755, base, error)) {
            return 1;
        }
        protocol::EntryInfo file;
        if (!client.create_file(base, argv[3], 0644, file, error)) {
            std::fprintf(stderr, "create: %s\n", error.c_str());
            return 1;
        }
        filesystem::OpenHandle handle;
        if (!fs.open(path, protocol::kAccessReadWrite, handle, error)) {
            std::fprintf(stderr, "open: %s\n", error.c_str());
            return 1;
        }
        std::vector<uint8_t> none;
        if (!fs.read(handle, 0, 0, none, error)) {
            std::fprintf(stderr, "lock: %s\n", error.c_str());
            return 1;
        }
        std::printf("HOLDING client=%u file=%s\n", client.client_num_id(), argv[3]);
        std::fflush(stdout);
        std::this_thread::sleep_for(std::chrono::seconds(600));
        fs.close(handle, error);
        client.unlink(base, argv[3], error);
        return 0;
    }

    const int seconds = argc > 4 ? std::atoi(argv[4]) : 360;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    for (;;) {
        std::string error;
        filesystem::OpenHandle handle;
        if (!fs.open(path, protocol::kAccessReadWrite, handle, error)) {
            std::printf("OPEN_FAILED %s\n", error.c_str());
            return 2;
        }
        std::vector<uint8_t> none;
        const auto started = std::chrono::steady_clock::now();
        const bool ok = fs.read(handle, 0, 0, none, error);
        const auto waited = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now() - started);
        if (ok) {
            std::printf("ACQUIRED after %llds (client=%u)\n",
                        static_cast<long long>(waited.count()), client.client_num_id());
            fs.close(handle, error);
            return 0;
        }
        std::printf("LOCKED after %llds (client=%u)\n", static_cast<long long>(waited.count()),
                    client.client_num_id());
        std::fflush(stdout);
        if (mode == "try") return 1;
        if (std::chrono::steady_clock::now() + std::chrono::seconds(30) > deadline) return 1;
        std::this_thread::sleep_for(std::chrono::seconds(30));
    }
}
