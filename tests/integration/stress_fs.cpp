// Filesystem-engine stress: same load as stress.cpp but through Filesystem, which
// adds lazy sessions and transient-failure recovery. stress_fs <host> [threads] [s]
#include "beegfs/client/client.h"
#include "beegfs/filesystem/filesystem.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <process.h>
#include <string>
#include <thread>
#include <vector>

namespace {

using beegfs::client::Client;
using beegfs::filesystem::Filesystem;
using beegfs::filesystem::OpenHandle;

size_t build_pattern(std::vector<uint8_t>& data, uint32_t seed, uint32_t op) {
    for (size_t i = 0; i < data.size(); ++i) {
        data[i] = static_cast<uint8_t>((i * 13 + seed * 7 + op * 31) & 0xff);
    }
    return data.size();
}

}  // namespace

int main(int argc, char** argv) {
    const char* host = argc > 1 ? argv[1] : "192.0.2.10";
    const int threads = argc > 2 ? std::atoi(argv[2]) : 8;
    const int seconds = argc > 3 ? std::atoi(argv[3]) : 20;
    Client client;
    std::string error;
    if (!client.connect(host, 8008, 5000, error)) {
        std::fprintf(stderr, "connect: %s\n", error.c_str());
        return 1;
    }
    Filesystem fs(client);
    beegfs::protocol::EntryInfo base;
    if (!client.lookup(client.root(), "win-mut", base, error) &&
        !client.mkdir(client.root(), "win-mut", 0755, base, error)) {
        return 1;
    }
    const std::string dir_name = "stressfs-" + std::to_string(_getpid());
    beegfs::filesystem::Node dir;
    if (!client.mkdir(base, dir_name, 0755, dir.entry, error)) return 1;
    const std::string dir_path = "win-mut/" + dir_name;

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
            const std::string base_path = dir_path + "/t" + std::to_string(t);
            beegfs::filesystem::Node files[2];
            for (int f = 0; f < 2; ++f) {
                std::string thread_error;
                if (!fs.create(base_path + "-" + std::to_string(f) + ".bin", false, 0644, files[f],
                               thread_error)) {
                    std::fprintf(stderr, "[%llds] thread %d create: %s\n", elapsed_s(), t,
                                 thread_error.c_str());
                    failures.fetch_add(1);
                    return;
                }
            }
            uint32_t op = 0;
            while (std::chrono::steady_clock::now() < deadline && failures.load() == 0) {
                ++op;
                const int f = static_cast<int>(op % 2);
                const std::string path = base_path + "-" + std::to_string(f) + ".bin";
                const int64_t offset = static_cast<int64_t>((op * 8192) % (1 << 20));
                const size_t length = 4096 + (op * 1024) % 12288;
                std::vector<uint8_t> data(length);
                build_pattern(data, static_cast<uint32_t>(t + 1), op);
                std::string thread_error;
                OpenHandle open;
                if (!fs.open(path, beegfs::protocol::kAccessReadWrite, open, thread_error)) {
                    std::fprintf(stderr, "[%llds] thread %d op %u open: %s\n", elapsed_s(), t, op,
                                 thread_error.c_str());
                    failures.fetch_add(1);
                    return;
                }
                size_t written = 0;
                if (!fs.write(open, offset, data, written, thread_error) || written != length) {
                    std::fprintf(stderr, "[%llds] thread %d op %u write (%zu/%zu): %s\n",
                                 elapsed_s(), t, op, written, length, thread_error.c_str());
                    failures.fetch_add(1);
                    return;
                }
                std::vector<uint8_t> read_back;
                if (!fs.read(open, offset, length, read_back, thread_error) ||
                    read_back != data) {
                    std::fprintf(stderr, "[%llds] thread %d op %u read: %s\n", elapsed_s(), t, op,
                                 thread_error.c_str());
                    failures.fetch_add(1);
                    return;
                }
                if (op % 4 == 0) {
                    const int64_t size = 1024 + (op * 4096) % (1 << 20);
                    if (!fs.truncate(open, size, thread_error)) {
                        std::fprintf(stderr, "[%llds] thread %d op %u truncate: %s\n", elapsed_s(),
                                     t, op, thread_error.c_str());
                        failures.fetch_add(1);
                        return;
                    }
                }
                if (!fs.close(open, thread_error)) {
                    std::fprintf(stderr, "[%llds] thread %d op %u close: %s\n", elapsed_s(), t, op,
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
        for (int f = 0; f < 2; ++f) {
            std::string ignored;
            client.unlink(dir.entry, "t" + std::to_string(t) + "-" + std::to_string(f) +
                                         ".bin", ignored);
        }
    }
    client.rmdir(base, dir_name, error);
    std::printf("stress_fs: %lld ops in %d s, %d thread(s), failures=%d\n",
                static_cast<long long>(ops.load()), seconds, threads, failed);
    return failed == 0 ? 0 : 1;
}
