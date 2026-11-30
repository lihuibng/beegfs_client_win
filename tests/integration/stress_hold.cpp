// Long-held-handle stress: opens each file once per thread and loops writes/reads,
// so the BeeGFS session is not recreated per operation. stress_hold <host> [t] [s]
#include "beegfs/client/client.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <process.h>
#include <string>
#include <thread>
#include <vector>

using namespace beegfs;

namespace {

std::vector<uint8_t> pattern(size_t size, uint32_t seed, uint32_t op) {
    std::vector<uint8_t> data(size);
    for (size_t i = 0; i < size; ++i) {
        data[i] = static_cast<uint8_t>((i * 13 + seed * 7 + op * 31) & 0xff);
    }
    return data;
}

}  // namespace

int main(int argc, char** argv) {
    const char* host = argc > 1 ? argv[1] : "192.0.2.10";
    const int threads = argc > 2 ? std::atoi(argv[2]) : 8;
    const int seconds = argc > 3 ? std::atoi(argv[3]) : 60;
    client::Client client;
    std::string error;
    if (!client.connect(host, 8008, 5000, error)) {
        std::fprintf(stderr, "connect: %s\n", error.c_str());
        return 1;
    }
    protocol::EntryInfo base;
    if (!client.lookup(client.root(), "win-mut", base, error) &&
        !client.mkdir(client.root(), "win-mut", 0755, base, error)) {
        return 1;
    }
    const std::string dir_name = "hold-" + std::to_string(_getpid());
    protocol::EntryInfo dir;
    if (!client.mkdir(base, dir_name, 0755, dir, error)) return 1;

    std::atomic<int64_t> ops{0};
    std::atomic<int> failures{0};
    const auto started = std::chrono::steady_clock::now();
    const auto deadline = started + std::chrono::seconds(seconds);
    auto elapsed_s = [&started] {
        return std::chrono::duration_cast<std::chrono::seconds>(
                   std::chrono::steady_clock::now() - started).count();
    };

    std::vector<std::thread> workers;
    for (int t = 0; t < threads; ++t) {
        workers.emplace_back([&, t] {
            const uint32_t seed = static_cast<uint32_t>(t + 1);
            protocol::EntryInfo files[2];
            protocol::OpenFileResp opens[2];
            std::string thread_error;
            for (int f = 0; f < 2; ++f) {
                const std::string name = "t" + std::to_string(t) + "-" + std::to_string(f) + ".bin";
                if (!client.create_file(dir, name, 0644, files[f], thread_error) ||
                    !client.open_file(files[f], opens[f], thread_error,
                                      protocol::kAccessReadWrite)) {
                    std::fprintf(stderr, "[%llds] thread %d setup: %s\n", elapsed_s(), t,
                                 thread_error.c_str());
                    failures.fetch_add(1);
                    return;
                }
            }
            uint32_t op = 0;
            while (std::chrono::steady_clock::now() < deadline && failures.load() == 0) {
                ++op;
                const int f = static_cast<int>(op % 2);
                const int64_t offset = static_cast<int64_t>((op * 8192) % (1 << 20));
                const size_t length = 4096 + (op * 1024) % 12288;
                const std::vector<uint8_t> data = pattern(length, seed, op);
                int64_t written = 0;
                if (!client.write_file(opens[f], offset, data, written, thread_error) ||
                    written != static_cast<int64_t>(length)) {
                    std::fprintf(stderr, "[%llds] thread %d op %u write: %s\n", elapsed_s(), t, op,
                                 thread_error.c_str());
                    failures.fetch_add(1);
                    return;
                }
                std::vector<uint8_t> read_back;
                if (!client.read_file(opens[f], offset, static_cast<int64_t>(length), read_back,
                                      thread_error) ||
                    read_back != data) {
                    std::fprintf(stderr, "[%llds] thread %d op %u read: %s\n", elapsed_s(), t, op,
                                 thread_error.c_str());
                    failures.fetch_add(1);
                    return;
                }
                ops.fetch_add(1);
            }
            for (int f = 0; f < 2; ++f) {
                client.close_file(files[f], opens[f].file_handle, thread_error, 0);
            }
        });
    }
    for (auto& worker : workers) worker.join();

    const int failed = failures.load();
    for (int t = 0; t < threads; ++t) {
        for (int f = 0; f < 2; ++f) {
            client.unlink(dir, "t" + std::to_string(t) + "-" + std::to_string(f) + ".bin", error);
        }
    }
    client.rmdir(base, dir_name, error);
    std::printf("stress_hold: %lld ops in %d s, %d thread(s), failures=%d\n",
                static_cast<long long>(ops.load()), seconds, threads, failed);
    return failed == 0 ? 0 : 1;
}
