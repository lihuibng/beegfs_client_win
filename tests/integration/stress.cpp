// Concurrent stress test against a live BeeGFS server.
//   stress <mgmtd-host> [threads] [seconds]
// Each thread owns two files under win-mut/stress-<pid>/ and repeatedly writes,
// reads back, truncates, renames and recreates them. Any data or metadata
// mismatch fails the run.
#include "beegfs/client/client.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <process.h>
#include <string>
#include <thread>
#include <vector>

namespace {

using beegfs::client::Client;
using beegfs::protocol::EntryInfo;
using beegfs::protocol::OpenFileResp;

constexpr int64_t kFileSize = 1 << 20;

std::vector<uint8_t> pattern(size_t size, uint32_t seed, uint32_t op) {
    std::vector<uint8_t> data(size);
    for (size_t i = 0; i < size; ++i) {
        data[i] = static_cast<uint8_t>((i * 13 + seed * 7 + op * 31) & 0xff);
    }
    return data;
}

int fail(const std::string& what, const std::string& error) {
    std::fprintf(stderr, "%s: %s\n", what.c_str(), error.c_str());
    return 1;
}

}  // namespace

int main(int argc, char** argv) {
    const char* host = argc > 1 ? argv[1] : "192.0.2.10";
    const int threads = argc > 2 ? std::atoi(argv[2]) : 8;
    const int seconds = argc > 3 ? std::atoi(argv[3]) : 20;
    if (threads < 1 || threads > 32 || seconds < 1) return fail("args", "invalid threads/seconds");

    Client client;
    std::string error;
    if (!client.connect(host, 8008, 5000, error)) return fail("connect", error);

    EntryInfo base;
    if (!client.lookup(client.root(), "win-mut", base, error) &&
        !client.mkdir(client.root(), "win-mut", 0755, base, error)) {
        return fail("win-mut", error);
    }
    const std::string dir_name = "stress-" + std::to_string(_getpid());
    EntryInfo dir;
    if (!client.mkdir(base, dir_name, 0755, dir, error)) return fail("mkdir", error);

    std::atomic<int64_t> ops{0};
    std::atomic<int> failures{0};
    const auto started = std::chrono::steady_clock::now();
    const auto deadline = started + std::chrono::seconds(seconds);
    auto elapsed_s = [&started] {
        return std::chrono::duration_cast<std::chrono::seconds>(
                   std::chrono::steady_clock::now() - started).count();
    };

    std::vector<std::thread> workers;
    workers.reserve(static_cast<size_t>(threads));
    for (int t = 0; t < threads; ++t) {
        workers.emplace_back([&, t] {
            const uint32_t seed = static_cast<uint32_t>(t + 1);
            std::string names[2] = {"t" + std::to_string(t) + "-a.bin",
                                    "t" + std::to_string(t) + "-b.bin"};
            EntryInfo files[2];
            for (int f = 0; f < 2; ++f) {
                if (!client.create_file(dir, names[f], 0644, files[f], error)) {
                    failures.fetch_add(1);
                    return;
                }
            }
            uint32_t op = 0;
            while (std::chrono::steady_clock::now() < deadline && failures.load() == 0) {
                ++op;
                const int f = static_cast<int>(op % 2);
                const int64_t offset = static_cast<int64_t>((op * 8192) % (kFileSize - 32768));
                const size_t length = 4096 + (op * 1024) % 12288;
                const std::vector<uint8_t> data =
                    pattern(length, seed, op);

                OpenFileResp open;
                std::string thread_error;
                if (!client.open_file(files[f], open, thread_error,
                                      beegfs::protocol::kAccessReadWrite)) {
                    std::fprintf(stderr, "[%llds] thread %d op %u: open: %s\n", elapsed_s(), t, op,
                                 thread_error.c_str());
                    failures.fetch_add(1);
                    return;
                }
                int64_t written = 0;
                if (!client.write_file(open, offset, data, written, thread_error) ||
                    written != static_cast<int64_t>(length)) {
                    std::fprintf(stderr, "[%llds] thread %d op %u: write (%lld/%zu): %s\n", elapsed_s(), t, op,
                                 static_cast<long long>(written), length, thread_error.c_str());
                    failures.fetch_add(1);
                    return;
                }
                std::vector<uint8_t> read_back;
                if (!client.read_file(open, offset, static_cast<int64_t>(length), read_back,
                                      thread_error) ||
                    read_back != data) {
                    std::fprintf(stderr, "[%llds] thread %d op %u: read-back mismatch: %s\n", elapsed_s(), t, op,
                                 thread_error.c_str());
                    failures.fetch_add(1);
                    return;
                }

                switch (op % 4) {
                    case 0: {  // truncate and verify size
                        const int64_t size = 1024 + (op * 4096) % kFileSize;
                        beegfs::protocol::StatData stat;
                        if (!client.truncate(files[f], size, thread_error) ||
                            !client.stat(files[f], stat, thread_error) ||
                            stat.file_size != size) {
                            std::fprintf(stderr, "[%llds] thread %d op %u: truncate/stat: %s\n", elapsed_s(), t, op,
                                         thread_error.c_str());
                            failures.fetch_add(1);
                            return;
                        }
                        break;
                    }
                    case 1: {  // rename back and forth
                        const std::string other = names[f] + ".tmp";
                        if (!client.rename(dir, names[f], dir, other, files[f].entry_type,
                                           thread_error) ||
                            !client.rename(dir, other, dir, names[f], files[f].entry_type,
                                           thread_error)) {
                            failures.fetch_add(1);
                            return;
                        }
                        break;
                    }
                    case 2: {  // lookup
                        EntryInfo again;
                        if (!client.lookup(dir, names[f], again, thread_error)) {
                            std::fprintf(stderr, "[%llds] thread %d op %u: lookup: %s\n", elapsed_s(), t, op,
                                         thread_error.c_str());
                            failures.fetch_add(1);
                            return;
                        }
                        break;
                    }
                    default:  // flush
                        if (!client.flush(open, thread_error)) {
                            std::fprintf(stderr, "[%llds] thread %d op %u: flush: %s\n", elapsed_s(), t, op,
                                         thread_error.c_str());
                            failures.fetch_add(1);
                            return;
                        }
                        break;
                }
                if (!client.close_file(files[f], open.file_handle, thread_error)) {
                    std::fprintf(stderr, "[%llds] thread %d op %u: close: %s\n", elapsed_s(), t, op,
                                 thread_error.c_str());
                    failures.fetch_add(1);
                    return;
                }
                ops.fetch_add(1);
            }
        });
    }
    for (auto& worker : workers) worker.join();

    const int failed = failures.load();
    for (int t = 0; t < threads; ++t) {
        for (const char* suffix : {"-a.bin", "-b.bin"}) {
            const std::string name = "t" + std::to_string(t) + suffix;
            client.unlink(dir, name, error);
        }
    }
    client.rmdir(base, dir_name, error);
    std::printf("stress: %lld ops in %d s, %d thread(s), failures=%d\n",
                static_cast<long long>(ops.load()), seconds, threads, failed);
    return failed == 0 ? 0 : 1;
}
