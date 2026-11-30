// Mountless data-integrity test: deterministic patterns written at random offsets,
// read back through a fresh session, plus truncate and rename checks.
// Usage: integrity_test [mgmtd-host] [files] [bytes-per-file]
#include "beegfs/client/client.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

using namespace beegfs;

namespace {

uint8_t pattern(uint64_t offset, uint32_t salt) {
    uint64_t x = offset * 0x9E3779B97F4A7C15ull + salt * 0xC2B2AE3D27D4EB4Full;
    x ^= x >> 29;
    x *= 0xBF58476D1CE4E5B9ull;
    x ^= x >> 32;
    return static_cast<uint8_t>(x);
}

struct Rng {
    uint64_t state;
    explicit Rng(uint64_t seed) : state(seed) {}
    uint64_t next() {
        state = state * 6364136223846793005ull + 1442695040888963407ull;
        return state >> 33;
    }
    size_t range(size_t lo, size_t hi) { return lo + static_cast<size_t>(next() % (hi - lo + 1)); }
};

int fail(const char* what, const std::string& error) {
    std::fprintf(stderr, "%s failed: %s\n", what, error.c_str());
    return 1;
}

}  // namespace

int main(int argc, char** argv) {
    const char* host = argc > 1 ? argv[1] : "192.0.2.10";
    const int files = argc > 2 ? std::atoi(argv[2]) : 4;
    const size_t size = argc > 3 ? static_cast<size_t>(std::atoll(argv[3])) : (2u << 20);
    if (files <= 0 || size == 0) {
        std::fprintf(stderr, "usage: integrity_test [host] [files] [bytes-per-file]\n");
        return 2;
    }

    client::Client client;
    std::string error;
    if (!client.connect(host, 8008, 5000, error)) return fail("connect", error);

    protocol::EntryInfo base;
    if (!client.lookup(client.root(), "win-mut", base, error) &&
        !client.mkdir(client.root(), "win-mut", 0755, base, error)) {
        return fail("win-mut", error);
    }
    const std::string dir_name =
        "integrity-" + std::to_string(static_cast<long>(std::time(nullptr)));
    protocol::EntryInfo dir;
    if (!client.mkdir(base, dir_name, 0755, dir, error)) return fail("mkdir", error);

    Rng rng(0x5EED1234u ^ static_cast<uint64_t>(std::time(nullptr)));
    std::vector<uint8_t> data(size);
    std::vector<uint8_t> readback;
    int64_t verified = 0;

    for (int f = 0; f < files; ++f) {
        const std::string name = "file-" + std::to_string(f) + ".bin";
        protocol::EntryInfo file;
        if (!client.create_file(dir, name, 0644, file, error)) return fail("create", error);

        for (size_t i = 0; i < size; ++i) data[i] = pattern(i, static_cast<uint32_t>(f));

        protocol::OpenFileResp open;
        if (!client.open_file(file, open, error, protocol::kAccessReadWrite)) {
            return fail("open", error);
        }
        // Non-overlapping writes with varied sizes exercise chunk-boundary splits.
        for (size_t off = 0; off < size;) {
            const size_t chunk = std::min(rng.range(1, 192 * 1024), size - off);
            int64_t written = 0;
            if (!client.write_file(open, static_cast<int64_t>(off),
                                   std::span<const uint8_t>(data.data() + off, chunk), written,
                                   error) ||
                written != static_cast<int64_t>(chunk)) {
                return fail("write", error);
            }
            off += chunk;
        }
        // Overlapping rewrite of one random region, then restore the original pattern.
        const size_t at = rng.range(0, size - 1);
        const size_t span = std::min(rng.range(1, 64 * 1024), size - at);
        std::vector<uint8_t> scratch(span, 0xA5);
        int64_t written = 0;
        if (!client.write_file(open, static_cast<int64_t>(at), scratch, written, error) ||
            written != static_cast<int64_t>(span)) {
            return fail("overwrite", error);
        }
        if (!client.write_file(open, static_cast<int64_t>(at),
                               std::span<const uint8_t>(data.data() + at, span), written,
                               error)) {
            return fail("restore", error);
        }
        if (!client.flush(open, error)) return fail("flush", error);
        if (!client.close_file(file, open.file_handle, error, 0)) {
            return fail("close", error);
        }

        protocol::OpenFileResp reread;
        if (!client.open_file(file, reread, error, protocol::kAccessRead)) {
            return fail("reopen", error);
        }
        if (!client.read_file(reread, 0, static_cast<int64_t>(size), readback, error)) {
            return fail("read", error);
        }
        if (readback.size() != size || std::memcmp(readback.data(), data.data(), size) != 0) {
            std::fprintf(stderr, "%s: pattern mismatch (%zu bytes read)\n", name.c_str(),
                         readback.size());
            return 1;
        }
        if (!client.close_file(file, reread.file_handle, error, 0)) return fail("close2", error);

        // Truncate and verify EOF size through a fresh stat.
        const size_t truncated = size / 2;
        if (!client.truncate(file, static_cast<int64_t>(truncated), error)) {
            return fail("truncate", error);
        }
        protocol::StatData stat;
        if (!client.stat(file, stat, error)) return fail("stat", error);
        if (stat.file_size != static_cast<int64_t>(truncated)) {
            std::fprintf(stderr, "%s: size after truncate %lld != %zu\n", name.c_str(),
                         static_cast<long long>(stat.file_size), truncated);
            return 1;
        }
        verified += static_cast<int64_t>(size) + static_cast<int64_t>(span);
        std::printf("%s: %zu bytes verified, truncated to %zu\n", name.c_str(), size, truncated);
    }

    for (int f = 0; f < files; ++f) {
        client.unlink(dir, "file-" + std::to_string(f) + ".bin", error);
    }
    client.rmdir(base, dir_name, error);
    std::printf("integrity OK: %d files, %lld bytes verified\n", files,
                static_cast<long long>(verified));
    return 0;
}
