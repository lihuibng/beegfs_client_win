// Simple throughput benchmark for the protocol client and a mounted drive.
//   bench proto <mgmtd-host> [size_mb] [threads]
//   bench drive <X:>         [size_mb] [threads]
// Files are created under win-mut/bench-* and removed afterwards.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <psapi.h>

#include "beegfs/client/client.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

namespace {

using beegfs::client::Client;
using beegfs::protocol::EntryInfo;
using beegfs::protocol::OpenFileResp;

constexpr size_t kBlock = 1u << 20;

std::vector<uint8_t> make_block(size_t index) {
    std::vector<uint8_t> data(kBlock);
    for (size_t i = 0; i < kBlock; ++i) {
        data[i] = static_cast<uint8_t>((i + index) & 0xff);
    }
    return data;
}

double seconds_since(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

void report(const char* label, int64_t bytes, double seconds, int threads) {
    const double mib = static_cast<double>(bytes) / (1024.0 * 1024.0);
    std::printf("%s: %.1f MiB in %.2f s = %.1f MiB/s (%d thread%s)\n", label, mib, seconds,
                seconds > 0 ? mib / seconds : 0.0, threads, threads == 1 ? "" : "s");
}

// Per-thread latency samples; one vector per worker avoids a lock in the hot loop.
struct LatencySamples {
    static constexpr size_t kMaxPerThread = 1u << 20;
    std::vector<std::vector<uint64_t>> per_thread;

    explicit LatencySamples(int threads) : per_thread(static_cast<size_t>(threads)) {}
    void add(int thread, uint64_t nanoseconds) {
        auto& samples = per_thread[static_cast<size_t>(thread)];
        if (samples.size() < kMaxPerThread) samples.push_back(nanoseconds);
    }
    void print(const char* label) const {
        std::vector<uint64_t> all;
        for (const auto& samples : per_thread) all.insert(all.end(), samples.begin(),
                                                          samples.end());
        if (all.empty()) return;
        std::sort(all.begin(), all.end());
        auto at = [&](double fraction) {
            const size_t index = std::min(all.size() - 1,
                                          static_cast<size_t>(fraction * all.size()));
            return static_cast<double>(all[index]) / 1e6;
        };
        std::printf("%s latency: P50=%.2f ms P95=%.2f ms P99=%.2f ms max=%.2f ms (n=%zu)\n",
                    label, at(0.50), at(0.95), at(0.99),
                    static_cast<double>(all.back()) / 1e6, all.size());
    }
};

void report_resources(double wall_seconds) {
    PROCESS_MEMORY_COUNTERS counters{};
    double peak_mib = 0;
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof(counters))) {
        peak_mib = static_cast<double>(counters.PeakWorkingSetSize) / (1024.0 * 1024.0);
    }
    FILETIME creation{}, exit_time{}, kernel{}, user{};
    double cpu_seconds = 0;
    if (GetProcessTimes(GetCurrentProcess(), &creation, &exit_time, &kernel, &user)) {
        ULARGE_INTEGER kernel_time{};
        ULARGE_INTEGER user_time{};
        kernel_time.LowPart = kernel.dwLowDateTime;
        kernel_time.HighPart = kernel.dwHighDateTime;
        user_time.LowPart = user.dwLowDateTime;
        user_time.HighPart = user.dwHighDateTime;
        cpu_seconds = static_cast<double>(kernel_time.QuadPart + user_time.QuadPart) / 1e7;
    }
    std::printf("process: peak working set %.1f MiB, CPU %.2f s, wall %.2f s\n", peak_mib,
                cpu_seconds, wall_seconds);
}

uint32_t bench_chunk() {
    const char* env = std::getenv("BEEGFS_BENCH_CHUNK");
    if (!env || !*env) return 0;
    return static_cast<uint32_t>(std::strtoul(env, nullptr, 10));
}

std::vector<uint16_t> bench_targets(const Client& client) {
    std::vector<uint16_t> targets;
    const beegfs::client::ClusterInfo cluster = client.cluster();
    for (const auto& mapping : cluster.target_mappings) {
        bool seen = false;
        for (uint16_t target : targets) seen = seen || target == mapping.target_id;
        if (!seen) targets.push_back(mapping.target_id);
    }
    return targets;
}

bool create_bench_file(Client& client, const EntryInfo& parent, const std::string& name,
                       int32_t mode, EntryInfo& out, std::string& error) {
    const uint32_t chunk = bench_chunk();
    if (chunk == 0) return client.create_file(parent, name, mode, out, error);
    return client.create_file_with_pattern(parent, name, mode, chunk, bench_targets(client),
                                           out, error);
}

int run_proto(const char* host, size_t size_mb, int threads) {
    Client client;
    std::string error;
    if (!client.connect(host, 8008, 5000, error)) {
        std::fprintf(stderr, "connect: %s\n", error.c_str());
        return 1;
    }
    EntryInfo base;
    if (!client.lookup(client.root(), "win-mut", base, error) &&
        !client.mkdir(client.root(), "win-mut", 0755, base, error)) {
        std::fprintf(stderr, "win-mut: %s\n", error.c_str());
        return 1;
    }

    const size_t total = size_mb * (1u << 20);
    std::vector<EntryInfo> files(static_cast<size_t>(threads));
    std::vector<OpenFileResp> opens(static_cast<size_t>(threads));
    for (int t = 0; t < threads; ++t) {
        const std::string name = "bench-" + std::to_string(GetCurrentProcessId()) + "-" +
                                 std::to_string(t) + ".bin";
        if (!create_bench_file(client, base, name, 0644, files[static_cast<size_t>(t)], error)) {
            std::fprintf(stderr, "create %s: %s\n", name.c_str(), error.c_str());
            return 1;
        }
        if (!client.open_file(files[static_cast<size_t>(t)], opens[static_cast<size_t>(t)], error,
                              beegfs::protocol::kAccessReadWrite)) {
            std::fprintf(stderr, "open %s: %s\n", name.c_str(), error.c_str());
            return 1;
        }
    }

    std::atomic<int> failures{0};
    LatencySamples write_latency(threads);
    const auto write_start = std::chrono::steady_clock::now();
    {
        std::vector<std::thread> workers;
        for (int t = 0; t < threads; ++t) {
            workers.emplace_back([&, t] {
                const std::vector<uint8_t> block = make_block(static_cast<size_t>(t));
                for (size_t offset = 0; offset < total; offset += kBlock) {
                    int64_t written = 0;
                    std::string thread_error;
                    const auto op_start = std::chrono::steady_clock::now();
                    const bool ok = client.write_file(opens[static_cast<size_t>(t)],
                                                      static_cast<int64_t>(offset), block, written,
                                                      thread_error);
                    write_latency.add(
                        t, static_cast<uint64_t>(
                               std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now() - op_start)
                                   .count()));
                    if (!ok || written != static_cast<int64_t>(kBlock)) {
                        failures.fetch_add(1);
                        return;
                    }
                }
                std::string flush_error;
                if (!client.flush(opens[static_cast<size_t>(t)], flush_error)) {
                    failures.fetch_add(1);
                }
            });
        }
        for (auto& worker : workers) worker.join();
    }
    const double write_seconds = seconds_since(write_start);

    int64_t written_bytes = 0;
    for (int t = 0; t < threads; ++t) {
        std::string close_error;
        if (!client.close_file(files[static_cast<size_t>(t)],
                               opens[static_cast<size_t>(t)].file_handle, close_error,
                               std::max(0, static_cast<int>(opens[static_cast<size_t>(t)]
                                                                 .pattern.target_ids.size()) -
                                               1))) {
            failures.fetch_add(1);
        }
        written_bytes += static_cast<int64_t>(total);
    }
    if (failures.load() != 0) {
        std::fprintf(stderr, "write failed\n");
        return 1;
    }
    report("proto write+flush", written_bytes, write_seconds, threads);
    write_latency.print("proto write");

    const auto read_start = std::chrono::steady_clock::now();
    LatencySamples read_latency(threads);
    std::atomic<int64_t> read_bytes{0};
    {
        std::vector<std::thread> workers;
        for (int t = 0; t < threads; ++t) {
            workers.emplace_back([&, t] {
                std::string thread_error;
                OpenFileResp open;
                if (!client.open_file(files[static_cast<size_t>(t)], open, thread_error)) {
                    failures.fetch_add(1);
                    return;
                }
                for (size_t offset = 0; offset < total; offset += kBlock) {
                    std::vector<uint8_t> data;
                    const auto op_start = std::chrono::steady_clock::now();
                    const bool ok = client.read_file(open, static_cast<int64_t>(offset),
                                                     kBlock, data, thread_error);
                    read_latency.add(
                        t, static_cast<uint64_t>(
                               std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now() - op_start)
                                   .count()));
                    if (!ok || data.size() != kBlock) {
                        failures.fetch_add(1);
                        break;
                    }
                    read_bytes.fetch_add(static_cast<int64_t>(data.size()));
                }
                client.close_file(files[static_cast<size_t>(t)], open.file_handle, thread_error);
            });
        }
        for (auto& worker : workers) worker.join();
    }
    const double read_seconds = seconds_since(read_start);
    if (failures.load() != 0) {
        std::fprintf(stderr, "read failed\n");
        return 1;
    }
    for (int t = 0; t < threads; ++t) {
        std::string cleanup_error;
        const std::string name = "bench-" + std::to_string(GetCurrentProcessId()) + "-" +
                                 std::to_string(t) + ".bin";
        client.unlink(base, name, cleanup_error);
    }
    report("proto read", read_bytes.load(), read_seconds, threads);
    read_latency.print("proto read");
    return 0;
}

int run_mmap(const wchar_t* drive, size_t size_mb, int threads) {
    const size_t total = size_mb * (1u << 20);
    std::atomic<int> failures{0};
    const auto write_start = std::chrono::steady_clock::now();
    {
        std::vector<std::thread> workers;
        for (int t = 0; t < threads; ++t) {
            workers.emplace_back([&, t] {
                const std::wstring path = std::wstring(drive) + L"\\win-mut\\mmapbench-" +
                                          std::to_wstring(GetCurrentProcessId()) + L"-" +
                                          std::to_wstring(t) + L".tmp";
                HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                          CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (file == INVALID_HANDLE_VALUE) {
                    failures.fetch_add(1);
                    return;
                }
                HANDLE mapping =
                    CreateFileMappingW(file, nullptr, PAGE_READWRITE, 0, static_cast<DWORD>(total),
                                       nullptr);
                if (!mapping) {
                    failures.fetch_add(1);
                    CloseHandle(file);
                    return;
                }
                auto* view = static_cast<uint8_t*>(MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0,
                                                                 0, total));
                if (!view) {
                    failures.fetch_add(1);
                    CloseHandle(mapping);
                    CloseHandle(file);
                    return;
                }
                for (size_t i = 0; i < total; ++i) {
                    view[i] = static_cast<uint8_t>((i + t * 17) & 0xff);
                }
                FlushViewOfFile(view, total);
                UnmapViewOfFile(view);
                FlushFileBuffers(file);
                CloseHandle(mapping);
                CloseHandle(file);
            });
        }
        for (auto& worker : workers) worker.join();
    }
    const double write_seconds = seconds_since(write_start);
    if (failures.load() != 0) {
        std::fprintf(stderr, "mmap write failed\n");
        return 1;
    }
    report("mmap write+flush", static_cast<int64_t>(total) * threads, write_seconds, threads);

    const auto read_start = std::chrono::steady_clock::now();
    {
        std::vector<std::thread> workers;
        for (int t = 0; t < threads; ++t) {
            workers.emplace_back([&, t] {
                const std::wstring path = std::wstring(drive) + L"\\win-mut\\mmapbench-" +
                                          std::to_wstring(GetCurrentProcessId()) + L"-" +
                                          std::to_wstring(t) + L".tmp";
                HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (file == INVALID_HANDLE_VALUE) {
                    failures.fetch_add(1);
                    return;
                }
                HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
                const void* view =
                    mapping ? MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, total) : nullptr;
                if (!view) {
                    failures.fetch_add(1);
                    if (mapping) CloseHandle(mapping);
                    CloseHandle(file);
                    return;
                }
                uint64_t checksum = 0;
                const auto* bytes = static_cast<const uint8_t*>(view);
                for (size_t i = 0; i < total; i += 4096) checksum += bytes[i];
                if (checksum == 0xFFFFFFFFull) std::printf("x");
                UnmapViewOfFile(view);
                CloseHandle(mapping);
                CloseHandle(file);
                DeleteFileW(path.c_str());
            });
        }
        for (auto& worker : workers) worker.join();
    }
    const double read_seconds = seconds_since(read_start);
    if (failures.load() != 0) {
        std::fprintf(stderr, "mmap read failed\n");
        return 1;
    }
    report("mmap read", static_cast<int64_t>(total) * threads, read_seconds, threads);
    return 0;
}

int run_stat(const wchar_t* drive, size_t iterations) {
    const std::wstring path = std::wstring(drive) + L"\\win-test\\hello.txt";
    const auto start = std::chrono::steady_clock::now();
    LatencySamples latency(1);
    int failures = 0;
    for (size_t i = 0; i < iterations; ++i) {
        WIN32_FILE_ATTRIBUTE_DATA data;
        const auto op_start = std::chrono::steady_clock::now();
        const bool ok = GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data);
        latency.add(0, static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                 std::chrono::steady_clock::now() - op_start)
                                                 .count()));
        if (!ok) ++failures;
    }
    const double seconds = seconds_since(start);
    if (failures != 0) {
        std::fprintf(stderr, "stat failed %d times\n", failures);
        return 1;
    }
    std::printf("drive stat: %zu ops in %.2f s = %.0f ops/s\n", iterations, seconds,
                seconds > 0 ? static_cast<double>(iterations) / seconds : 0.0);
    latency.print("drive stat");
    return 0;
}

int run_rand(const char* host, size_t size_mb, size_t ops) {
    Client client;
    std::string error;
    if (!client.connect(host, 8008, 5000, error)) {
        std::fprintf(stderr, "connect: %s\n", error.c_str());
        return 1;
    }
    EntryInfo base;
    if (!client.lookup(client.root(), "win-mut", base, error) &&
        !client.mkdir(client.root(), "win-mut", 0755, base, error)) {
        std::fprintf(stderr, "win-mut: %s\n", error.c_str());
        return 1;
    }
    const std::string name = "rand-" + std::to_string(GetCurrentProcessId()) + ".bin";
    EntryInfo file;
    if (!client.create_file(base, name, 0644, file, error)) {
        std::fprintf(stderr, "create: %s\n", error.c_str());
        return 1;
    }
    OpenFileResp open;
    if (!client.open_file(file, open, error, beegfs::protocol::kAccessReadWrite)) {
        std::fprintf(stderr, "open: %s\n", error.c_str());
        return 1;
    }
    const size_t total = size_mb * (1u << 20);
    const std::vector<uint8_t> block = make_block(0);
    for (size_t offset = 0; offset < total; offset += kBlock) {
        int64_t written = 0;
        if (!client.write_file(open, static_cast<int64_t>(offset), block, written, error) ||
            written != static_cast<int64_t>(kBlock)) {
            std::fprintf(stderr, "fill write: %s\n", error.c_str());
            return 1;
        }
    }
    if (!client.flush(open, error)) {
        std::fprintf(stderr, "flush: %s\n", error.c_str());
        return 1;
    }
    client.close_file(file, open.file_handle, error, 0);

    OpenFileResp reader;
    if (!client.open_file(file, reader, error)) {
        std::fprintf(stderr, "reopen: %s\n", error.c_str());
        return 1;
    }
    uint64_t rng = 0x9E3779B97F4A7C15ull;
    const int64_t max_offset = static_cast<int64_t>(total) - 4096;
    std::vector<uint8_t> buffer;
    const auto start = std::chrono::steady_clock::now();
    for (size_t i = 0; i < ops; ++i) {
        rng ^= rng << 13;
        rng ^= rng >> 7;
        rng ^= rng << 17;
        const int64_t offset = static_cast<int64_t>(rng % static_cast<uint64_t>(max_offset + 1)) & ~4095ll;
        if (!client.read_file(reader, offset, 4096, buffer, error) || buffer.size() != 4096) {
            std::fprintf(stderr, "random read: %s\n", error.c_str());
            return 1;
        }
    }
    const double seconds = seconds_since(start);
    const double mib = static_cast<double>(ops) * 4096.0 / (1024.0 * 1024.0);
    std::printf("proto random read: %zu x 4 KiB in %.2f s = %.0f IOPS, %.1f MiB/s\n", ops,
                seconds, seconds > 0 ? static_cast<double>(ops) / seconds : 0.0,
                seconds > 0 ? mib / seconds : 0.0);
    client.close_file(file, reader.file_handle, error);
    client.unlink(base, name, error);
    return 0;
}

int run_list(const wchar_t* drive, size_t iterations) {
    const std::wstring pattern = std::wstring(drive) + L"\\win-mut\\*";
    const auto start = std::chrono::steady_clock::now();
    size_t entries = 0;
    for (size_t i = 0; i < iterations; ++i) {
        WIN32_FIND_DATAW data;
        HANDLE find = FindFirstFileW(pattern.c_str(), &data);
        if (find == INVALID_HANDLE_VALUE) {
            std::fprintf(stderr, "listing failed (gle=%lu)\n", GetLastError());
            return 1;
        }
        do {
            ++entries;
        } while (FindNextFileW(find, &data));
        FindClose(find);
    }
    const double seconds = seconds_since(start);
    std::printf("drive list: %zu listings, %zu entries in %.2f s = %.0f listings/s\n", iterations,
                entries, seconds,
                seconds > 0 ? static_cast<double>(iterations) / seconds : 0.0);
    return 0;
}

int run_drive(const wchar_t* drive, size_t size_mb, int threads) {
    const size_t total = size_mb * (1u << 20);
    std::atomic<int> failures{0};
    std::vector<std::vector<uint8_t>> blocks;
    for (int t = 0; t < threads; ++t) blocks.push_back(make_block(static_cast<size_t>(t)));
    LatencySamples write_latency(threads);
    LatencySamples read_latency(threads);

    const auto write_start = std::chrono::steady_clock::now();
    {
        std::vector<std::thread> workers;
        for (int t = 0; t < threads; ++t) {
            workers.emplace_back([&, t] {
                const std::wstring path = std::wstring(drive) + L"\\win-mut\\bench-" +
                                          std::to_wstring(GetCurrentProcessId()) + L"-" +
                                          std::to_wstring(t) + L".tmp";
                HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                          CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (file == INVALID_HANDLE_VALUE) {
                    failures.fetch_add(1);
                    return;
                }
                for (size_t offset = 0; offset < total; offset += kBlock) {
                    DWORD written = 0;
                    const auto op_start = std::chrono::steady_clock::now();
                    const bool ok = WriteFile(file, blocks[static_cast<size_t>(t)].data(),
                                              static_cast<DWORD>(kBlock), &written, nullptr);
                    write_latency.add(
                        t, static_cast<uint64_t>(
                               std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now() - op_start)
                                   .count()));
                    if (!ok || written != kBlock) {
                        failures.fetch_add(1);
                        break;
                    }
                }
                FlushFileBuffers(file);
                CloseHandle(file);
            });
        }
        for (auto& worker : workers) worker.join();
    }
    const double write_seconds = seconds_since(write_start);
    if (failures.load() != 0) {
        std::fprintf(stderr, "drive write failed\n");
        return 1;
    }
    report("drive write+flush", static_cast<int64_t>(total) * threads, write_seconds, threads);
    write_latency.print("drive write");

    const auto read_start = std::chrono::steady_clock::now();
    {
        std::vector<std::thread> workers;
        for (int t = 0; t < threads; ++t) {
            workers.emplace_back([&, t] {
                const std::wstring path = std::wstring(drive) + L"\\win-mut\\bench-" +
                                          std::to_wstring(GetCurrentProcessId()) + L"-" +
                                          std::to_wstring(t) + L".tmp";
                HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (file == INVALID_HANDLE_VALUE) {
                    failures.fetch_add(1);
                    return;
                }
                std::vector<uint8_t> buffer(kBlock);
                size_t remaining = total;
                while (remaining > 0) {
                    DWORD read = 0;
                    const DWORD want =
                        static_cast<DWORD>(std::min<size_t>(kBlock, remaining));
                    const auto op_start = std::chrono::steady_clock::now();
                    const bool ok = ReadFile(file, buffer.data(), want, &read, nullptr);
                    read_latency.add(
                        t, static_cast<uint64_t>(
                               std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now() - op_start)
                                   .count()));
                    if (!ok || read != want) {
                        failures.fetch_add(1);
                        break;
                    }
                    remaining -= read;
                }
                CloseHandle(file);
                DeleteFileW(path.c_str());
            });
        }
        for (auto& worker : workers) worker.join();
    }
    const double read_seconds = seconds_since(read_start);
    if (failures.load() != 0) {
        std::fprintf(stderr, "drive read failed\n");
        return 1;
    }
    report("drive read", static_cast<int64_t>(total) * threads, read_seconds, threads);
    read_latency.print("drive read");
    return 0;
}

// Full-duplex bandwidth test: `threads` writers overwrite fixed-size files while `threads`
// readers stream prefilled files, both until the deadline. Reports each direction separately.
int run_duplex(const char* host, size_t size_mb, int threads, int seconds) {
    Client client;
    std::string error;
    if (!client.connect(host, 8008, 5000, error)) {
        std::fprintf(stderr, "connect: %s\n", error.c_str());
        return 1;
    }
    EntryInfo base;
    if (!client.lookup(client.root(), "win-mut", base, error) &&
        !client.mkdir(client.root(), "win-mut", 0755, base, error)) {
        std::fprintf(stderr, "win-mut: %s\n", error.c_str());
        return 1;
    }

    constexpr size_t kStreamBlock = 4u << 20;
    const size_t total = std::max<size_t>(size_mb, 16) * (1u << 20);
    const size_t block_size = std::min(kStreamBlock, total);
    std::vector<uint8_t> block(block_size);
    for (size_t i = 0; i < block.size(); ++i) block[i] = static_cast<uint8_t>((i * 7) & 0xff);

    std::vector<EntryInfo> read_files(static_cast<size_t>(threads));
    std::vector<EntryInfo> write_files(static_cast<size_t>(threads));
    std::vector<OpenFileResp> read_opens(static_cast<size_t>(threads));
    std::vector<OpenFileResp> write_opens(static_cast<size_t>(threads));
    const std::string prefix =
        "duplex-" + std::to_string(static_cast<unsigned long>(GetCurrentProcessId())) + "-";
    auto cleanup = [&] {
        for (int t = 0; t < threads; ++t) {
            for (const char* kind : {"w", "r"}) {
                const std::string name = prefix + kind + std::to_string(t) + ".bin";
                std::string unlink_error;
                bool removed = false;
                for (int attempt = 0; attempt < 5 && !removed; ++attempt) {
                    removed = client.unlink(base, name, unlink_error);
                    // A just-closed storage session can refuse the first unlink.
                    if (!removed) std::this_thread::sleep_for(std::chrono::milliseconds(200));
                }
                if (!removed) {
                    std::fprintf(stderr, "cleanup unlink %s: %s\n", name.c_str(),
                                 unlink_error.c_str());
                }
            }
        }
    };

    std::printf("duplex: prefill %d files x %zu MiB\n", threads, size_mb);
    for (int t = 0; t < threads; ++t) {
        const std::string rname = prefix + "r" + std::to_string(t) + ".bin";
        if (!create_bench_file(client, base, rname, 0644, read_files[static_cast<size_t>(t)], error) ||
            !client.open_file(read_files[static_cast<size_t>(t)],
                              read_opens[static_cast<size_t>(t)], error,
                              beegfs::protocol::kAccessReadWrite)) {
            std::fprintf(stderr, "prefill create/open: %s\n", error.c_str());
            cleanup();
            return 1;
        }
        for (size_t offset = 0; offset < total; offset += block_size) {
            int64_t written = 0;
            if (!client.write_file(read_opens[static_cast<size_t>(t)],
                                   static_cast<int64_t>(offset), block, written, error) ||
                written != static_cast<int64_t>(block_size)) {
                std::fprintf(stderr, "prefill write: %s\n", error.c_str());
                cleanup();
                return 1;
            }
        }
        if (!client.flush(read_opens[static_cast<size_t>(t)], error)) {
            std::fprintf(stderr, "prefill flush: %s\n", error.c_str());
            cleanup();
            return 1;
        }
        client.close_file(read_files[static_cast<size_t>(t)],
                          read_opens[static_cast<size_t>(t)].file_handle, error, -1);
        if (!client.open_file(read_files[static_cast<size_t>(t)],
                              read_opens[static_cast<size_t>(t)], error,
                              beegfs::protocol::kAccessRead)) {
            std::fprintf(stderr, "reader open: %s\n", error.c_str());
            cleanup();
            return 1;
        }

        const std::string wname = prefix + "w" + std::to_string(t) + ".bin";
        if (!create_bench_file(client, base, wname, 0644, write_files[static_cast<size_t>(t)], error) ||
            !client.open_file(write_files[static_cast<size_t>(t)],
                              write_opens[static_cast<size_t>(t)], error,
                              beegfs::protocol::kAccessReadWrite)) {
            std::fprintf(stderr, "writer create/open: %s\n", error.c_str());
            cleanup();
            return 1;
        }
    }

    std::atomic<int64_t> written_bytes{0};
    std::atomic<int64_t> read_bytes{0};
    std::atomic<int> failures{0};
    const auto start = std::chrono::steady_clock::now();
    const auto deadline = start + std::chrono::seconds(seconds);
    std::vector<std::thread> workers;
    for (int t = 0; t < threads; ++t) {
        workers.emplace_back([&, t] {
            for (size_t offset = 0;; offset = (offset + block_size) % total) {
                if (std::chrono::steady_clock::now() >= deadline || failures.load() != 0) return;
                int64_t written = 0;
                std::string thread_error;
                if (!client.write_file(write_opens[static_cast<size_t>(t)],
                                       static_cast<int64_t>(offset), block, written,
                                       thread_error) ||
                    written != static_cast<int64_t>(block_size)) {
                    std::fprintf(stderr, "duplex write at %zu: %s\n", offset,
                                 thread_error.c_str());
                    failures.fetch_add(1);
                    return;
                }
                written_bytes.fetch_add(written);
            }
        });
    }
    for (int t = 0; t < threads; ++t) {
        workers.emplace_back([&, t] {
            for (size_t offset = 0;; offset = (offset + block_size) % total) {
                if (std::chrono::steady_clock::now() >= deadline || failures.load() != 0) return;
                std::vector<uint8_t> data;
                std::string thread_error;
                if (!client.read_file(read_opens[static_cast<size_t>(t)],
                                      static_cast<int64_t>(offset),
                                      static_cast<int64_t>(block_size), data, thread_error)) {
                    std::fprintf(stderr, "duplex read at %zu: %s\n", offset,
                                 thread_error.c_str());
                    failures.fetch_add(1);
                    return;
                }
                read_bytes.fetch_add(static_cast<int64_t>(data.size()));
            }
        });
    }

    auto last = start;
    int64_t last_written = 0;
    int64_t last_read = 0;
    while (std::chrono::steady_clock::now() < deadline && failures.load() == 0) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
        std::this_thread::sleep_for(std::min(std::chrono::milliseconds(30000), left));
        const auto now = std::chrono::steady_clock::now();
        const double interval = std::chrono::duration<double>(now - last).count();
        const int64_t w = written_bytes.load();
        const int64_t r = read_bytes.load();
        if (interval > 0) {
            std::printf("duplex [%llds]: write %.1f MiB/s, read %.1f MiB/s\n",
                        static_cast<long long>(
                            std::chrono::duration_cast<std::chrono::seconds>(now - start)
                                .count()),
                        (w - last_written) / (1024.0 * 1024.0) / interval,
                        (r - last_read) / (1024.0 * 1024.0) / interval);
            std::fflush(stdout);
        }
        last = now;
        last_written = w;
        last_read = r;
    }
    for (auto& worker : workers) worker.join();
    const double elapsed = std::max(0.001, seconds_since(start));

    for (int t = 0; t < threads; ++t) {
        std::string ignored;
        client.close_file(write_files[static_cast<size_t>(t)],
                          write_opens[static_cast<size_t>(t)].file_handle, ignored, -1);
        client.close_file(read_files[static_cast<size_t>(t)],
                          read_opens[static_cast<size_t>(t)].file_handle, ignored, -1);
    }
    cleanup();
    report("duplex write", written_bytes.load(), elapsed, threads);
    report("duplex read", read_bytes.load(), elapsed, threads);
    if (failures.load() != 0) {
        std::fprintf(stderr, "duplex failed (%d)\n", failures.load());
        return 1;
    }
    return 0;
}

std::wstring drive_of(const std::string& text) { return std::wstring(text.begin(), text.end()); }

// Random 4 KiB writes through the protocol client, after a sequential fill.
int run_rand_write(const char* host, size_t size_mb, size_t ops) {
    Client client;
    std::string error;
    if (!client.connect(host, 8008, 5000, error)) {
        std::fprintf(stderr, "connect: %s\n", error.c_str());
        return 1;
    }
    EntryInfo base;
    if (!client.lookup(client.root(), "win-mut", base, error) &&
        !client.mkdir(client.root(), "win-mut", 0755, base, error)) {
        std::fprintf(stderr, "win-mut: %s\n", error.c_str());
        return 1;
    }
    const std::string name = "randw-" + std::to_string(GetCurrentProcessId()) + ".bin";
    EntryInfo file;
    if (!client.create_file(base, name, 0644, file, error)) {
        std::fprintf(stderr, "create: %s\n", error.c_str());
        return 1;
    }
    OpenFileResp open;
    if (!client.open_file(file, open, error, beegfs::protocol::kAccessReadWrite)) {
        std::fprintf(stderr, "open: %s\n", error.c_str());
        return 1;
    }
    const size_t total = std::max<size_t>(size_mb, 1) * (1u << 20);
    const std::vector<uint8_t> fill = make_block(0);
    for (size_t offset = 0; offset < total; offset += kBlock) {
        int64_t written = 0;
        if (!client.write_file(open, static_cast<int64_t>(offset), fill, written, error) ||
            written != static_cast<int64_t>(kBlock)) {
            std::fprintf(stderr, "fill write: %s\n", error.c_str());
            return 1;
        }
    }
    if (!client.flush(open, error)) {
        std::fprintf(stderr, "fill flush: %s\n", error.c_str());
        return 1;
    }
    std::vector<uint8_t> block(4096, 0x5a);
    uint64_t rng = 0x9E3779B97F4A7C15ull;
    const int64_t max_offset = static_cast<int64_t>(total) - 4096;
    LatencySamples latency(1);
    const auto start = std::chrono::steady_clock::now();
    for (size_t i = 0; i < ops; ++i) {
        rng ^= rng << 13;
        rng ^= rng >> 7;
        rng ^= rng << 17;
        const int64_t offset =
            static_cast<int64_t>(rng % static_cast<uint64_t>(max_offset / 4096 + 1)) * 4096;
        const auto op_start = std::chrono::steady_clock::now();
        int64_t written = 0;
        const bool ok = client.write_file(open, offset, block, written, error);
        latency.add(0, static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                 std::chrono::steady_clock::now() - op_start)
                                                 .count()));
        if (!ok || written != static_cast<int64_t>(block.size())) {
            std::fprintf(stderr, "random write: %s\n", error.c_str());
            return 1;
        }
    }
    client.flush(open, error);
    const double seconds = seconds_since(start);
    std::printf("proto random write: %zu x 4 KiB in %.2f s = %.0f IOPS\n", ops, seconds,
                seconds > 0 ? static_cast<double>(ops) / seconds : 0.0);
    latency.print("proto random write");
    client.close_file(file, open.file_handle, error, 0);
    client.unlink(base, name, error);
    return 0;
}

// Random 4 KiB reads or writes through the mount (uncached offset pattern).
int run_drive_rand(const wchar_t* drive, size_t size_mb, size_t ops, bool write) {
    const std::wstring path = std::wstring(drive) + L"\\win-mut\\randio-" +
                              std::to_wstring(GetCurrentProcessId()) + L".tmp";
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS,
                              nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        std::fprintf(stderr, "create failed: %lu\n", GetLastError());
        return 1;
    }
    const size_t total = std::max<size_t>(size_mb, 1) * (1u << 20);
    LARGE_INTEGER size{};
    size.QuadPart = static_cast<LONGLONG>(total);
    if (!SetFilePointerEx(file, size, nullptr, FILE_BEGIN) || !SetEndOfFile(file)) {
        std::fprintf(stderr, "extend failed: %lu\n", GetLastError());
        CloseHandle(file);
        DeleteFileW(path.c_str());
        return 1;
    }
    std::vector<uint8_t> block(4096, 0x5a);
    uint64_t rng = 0x9E3779B97F4A7C15ull;
    const int64_t max_offset = static_cast<int64_t>(total) - 4096;
    LatencySamples latency(1);
    int failures = 0;
    const auto start = std::chrono::steady_clock::now();
    for (size_t i = 0; i < ops; ++i) {
        rng ^= rng << 13;
        rng ^= rng >> 7;
        rng ^= rng << 17;
        const int64_t offset =
            static_cast<int64_t>(rng % static_cast<uint64_t>(max_offset / 4096 + 1)) * 4096;
        LARGE_INTEGER position{};
        position.QuadPart = offset;
        SetFilePointerEx(file, position, nullptr, FILE_BEGIN);
        DWORD transferred = 0;
        const auto op_start = std::chrono::steady_clock::now();
        const bool ok = write ? WriteFile(file, block.data(), static_cast<DWORD>(block.size()),
                                          &transferred, nullptr)
                              : ReadFile(file, block.data(), static_cast<DWORD>(block.size()),
                                         &transferred, nullptr);
        latency.add(0, static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                 std::chrono::steady_clock::now() - op_start)
                                                 .count()));
        if (!ok || transferred != block.size()) {
            ++failures;
            break;
        }
    }
    if (write) FlushFileBuffers(file);
    const double seconds = seconds_since(start);
    CloseHandle(file);
    DeleteFileW(path.c_str());
    if (failures != 0) {
        std::fprintf(stderr, "drive random I/O failed (gle=%lu)\n", GetLastError());
        return 1;
    }
    std::printf("drive random %s: %zu x 4 KiB in %.2f s = %.0f IOPS\n", write ? "write" : "read",
                ops, seconds, seconds > 0 ? static_cast<double>(ops) / seconds : 0.0);
    latency.print(write ? "drive random write" : "drive random read");
    return 0;
}

int run_create_delete(const wchar_t* drive, size_t count, int threads) {
    LatencySamples create_latency(threads);
    LatencySamples delete_latency(threads);
    std::atomic<int> failures{0};
    auto path_for = [&](int thread, size_t index) {
        return std::wstring(drive) + L"\\win-mut\\cdbench-" +
               std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(thread) + L"-" +
               std::to_wstring(index) + L".tmp";
    };
    const auto create_start = std::chrono::steady_clock::now();
    {
        std::vector<std::thread> workers;
        for (int t = 0; t < threads; ++t) {
            workers.emplace_back([&, t] {
                for (size_t i = static_cast<size_t>(t); i < count;
                     i += static_cast<size_t>(threads)) {
                    const std::wstring path = path_for(t, i);
                    const auto op_start = std::chrono::steady_clock::now();
                    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0,
                                              nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
                    create_latency.add(
                        t, static_cast<uint64_t>(
                               std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now() - op_start)
                                   .count()));
                    if (file == INVALID_HANDLE_VALUE) {
                        failures.fetch_add(1);
                        continue;
                    }
                    CloseHandle(file);
                }
            });
        }
        for (auto& worker : workers) worker.join();
    }
    const double create_seconds = seconds_since(create_start);
    std::printf("drive create: %zu files in %.2f s = %.0f files/s (%d threads)\n", count,
                create_seconds,
                create_seconds > 0 ? static_cast<double>(count) / create_seconds : 0.0, threads);
    create_latency.print("drive create");

    const auto delete_start = std::chrono::steady_clock::now();
    {
        std::vector<std::thread> workers;
        for (int t = 0; t < threads; ++t) {
            workers.emplace_back([&, t] {
                for (size_t i = static_cast<size_t>(t); i < count;
                     i += static_cast<size_t>(threads)) {
                    const std::wstring path = path_for(t, i);
                    const auto op_start = std::chrono::steady_clock::now();
                    const bool ok = DeleteFileW(path.c_str()) != 0;
                    delete_latency.add(
                        t, static_cast<uint64_t>(
                               std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now() - op_start)
                                   .count()));
                    if (!ok) failures.fetch_add(1);
                }
            });
        }
        for (auto& worker : workers) worker.join();
    }
    const double delete_seconds = seconds_since(delete_start);
    std::printf("drive delete: %zu files in %.2f s = %.0f files/s (%d threads)\n", count,
                delete_seconds,
                delete_seconds > 0 ? static_cast<double>(count) / delete_seconds : 0.0, threads);
    delete_latency.print("drive delete");
    return failures.load() == 0 ? 0 : 1;
}

int run_rename(const wchar_t* drive, size_t count) {
    auto old_path = [&](size_t index) {
        return std::wstring(drive) + L"\\win-mut\\rnbench-" +
               std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(index) + L".tmp";
    };
    auto new_path = [&](size_t index) { return old_path(index) + L".moved"; };
    for (size_t i = 0; i < count; ++i) {
        HANDLE file = CreateFileW(old_path(i).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            std::fprintf(stderr, "create failed: %lu\n", GetLastError());
            return 1;
        }
        CloseHandle(file);
    }
    LatencySamples latency(1);
    int failures = 0;
    const auto start = std::chrono::steady_clock::now();
    for (size_t i = 0; i < count; ++i) {
        const auto op_start = std::chrono::steady_clock::now();
        const bool ok = MoveFileExW(old_path(i).c_str(), new_path(i).c_str(), 0) != 0;
        latency.add(0, static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                 std::chrono::steady_clock::now() - op_start)
                                                 .count()));
        if (!ok) ++failures;
    }
    const double seconds = seconds_since(start);
    for (size_t i = 0; i < count; ++i) {
        DeleteFileW(new_path(i).c_str());
        DeleteFileW(old_path(i).c_str());
    }
    std::printf("drive rename: %zu files in %.2f s = %.0f renames/s\n", count, seconds,
                seconds > 0 ? static_cast<double>(count) / seconds : 0.0);
    latency.print("drive rename");
    return failures == 0 ? 0 : 1;
}

// Runs this executable's `drive` mode in `procs` child processes and reports the aggregate
// I/O rate (each child writes and then reads size_mb).
int run_multiproc(const wchar_t* drive, size_t size_mb, int procs) {
    wchar_t exe[MAX_PATH] = {};
    if (!GetModuleFileNameW(nullptr, exe, MAX_PATH)) {
        std::fprintf(stderr, "GetModuleFileName failed\n");
        return 1;
    }
    std::vector<PROCESS_INFORMATION> children;
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < procs; ++i) {
        std::wstring command = std::wstring(L"\"") + exe + L"\" drive \"" + drive + L"\" " +
                               std::to_wstring(size_mb) + L" 1";
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION child{};
        if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr,
                            &startup, &child)) {
            std::fprintf(stderr, "CreateProcess failed: %lu\n", GetLastError());
            for (auto& running : children) {
                TerminateProcess(running.hProcess, 1);
                CloseHandle(running.hThread);
                CloseHandle(running.hProcess);
            }
            return 1;
        }
        children.push_back(child);
    }
    int failures = 0;
    for (auto& child : children) {
        WaitForSingleObject(child.hProcess, INFINITE);
        DWORD code = 1;
        GetExitCodeProcess(child.hProcess, &code);
        if (code != 0) ++failures;
        CloseHandle(child.hThread);
        CloseHandle(child.hProcess);
    }
    const double seconds = seconds_since(start);
    // Each child writes and reads size_mb.
    const int64_t bytes = static_cast<int64_t>(size_mb) * (1 << 20) * 2 * procs;
    if (failures != 0) {
        std::fprintf(stderr, "multiprocess children failed (%d)\n", failures);
        return 1;
    }
    report("multiprocess write+read", bytes, seconds, procs);
    return 0;
}

}  // namespace

int run_bench_main(int argc, char** argv) {
    if (argc < 3) {
        std::fprintf(stderr,
                     "usage: bench proto|drive|duplex|stat|list|mmap|rand|randread|randwrite|"
                     "create|rename|multiproc <host|drive:> [size_mb|count] [threads|ops]\n");
        return 1;
    }
    const std::string mode = argv[1];
    const std::string target = argv[2];
    const size_t size_mb = argc > 3 ? static_cast<size_t>(std::strtoull(argv[3], nullptr, 10)) : 64;
    const bool drive_target = target.size() >= 2 && target[1] == ':';
    if (mode == "rand" || mode == "randread" || mode == "randwrite") {
        const size_t ops = argc > 4 ? static_cast<size_t>(std::strtoull(argv[4], nullptr, 10))
                                    : 4000;
        const bool write = mode == "randwrite";
        if (drive_target) {
            return run_drive_rand(drive_of(target).c_str(), size_mb, ops, write);
        }
        return write ? run_rand_write(target.c_str(), size_mb, ops)
                     : run_rand(target.c_str(), size_mb, ops);
    }
    const int threads = argc > 4 ? std::atoi(argv[4]) : 1;
    if (threads < 1 || threads > 32) {
        std::fprintf(stderr, "threads must be 1..32\n");
        return 1;
    }
    if (mode == "proto") return run_proto(argv[2], size_mb, threads);
    if (mode == "duplex") {
        const int seconds = argc > 5 ? std::atoi(argv[5]) : 60;
        return run_duplex(argv[2], size_mb, threads, seconds);
    }
    std::wstring drive;
    const std::string narrow = argv[2];
    drive.assign(narrow.begin(), narrow.end());
    if (mode == "create") {
        const size_t count =
            argc > 3 ? static_cast<size_t>(std::strtoull(argv[3], nullptr, 10)) : 1000;
        return run_create_delete(drive.c_str(), count, threads);
    }
    if (mode == "rename") {
        const size_t count =
            argc > 3 ? static_cast<size_t>(std::strtoull(argv[3], nullptr, 10)) : 1000;
        return run_rename(drive.c_str(), count);
    }
    if (mode == "multiproc") return run_multiproc(drive.c_str(), size_mb, threads);
    if (mode == "drive") return run_drive(drive.c_str(), size_mb, threads);
    if (mode == "stat") return run_stat(drive.c_str(), size_mb);
    if (mode == "list") return run_list(drive.c_str(), size_mb);
    if (mode == "mmap") return run_mmap(drive.c_str(), size_mb, threads);
    std::fprintf(stderr, "unknown mode '%s'\n", mode.c_str());
    return 1;
}

int main(int argc, char** argv) {
    const auto start = std::chrono::steady_clock::now();
    const int code = run_bench_main(argc, argv);
    report_resources(seconds_since(start));
    return code;
}
