// Checks whether a same-size data write by one client changes the entry's meta mtime.
// This decides whether a stat-polling coherence timer can detect data-only remote writes.
#include "beegfs/client/client.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace protocol = beegfs::protocol;

namespace {

bool write_bytes(beegfs::client::Client& client, const protocol::EntryInfo& file,
                 const std::string& pattern, std::string& error) {
    protocol::OpenFileResp open;
    if (!client.open_file(file, open, error, protocol::kAccessReadWrite)) return false;
    std::vector<uint8_t> data(4096, static_cast<uint8_t>(pattern[0]));
    int64_t written = 0;
    const bool ok = client.write_file(open, 0, data, written, error);
    client.close_file(file, open.file_handle, error, 0);
    return ok && written == static_cast<int64_t>(data.size());
}

bool mtime_of(beegfs::client::Client& client, const protocol::EntryInfo& file, int64_t& mtime,
              std::string& error) {
    protocol::StatData stat;
    if (!client.stat(file, stat, error)) return false;
    mtime = stat.modification_time;
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    const char* host = argc > 1 ? argv[1] : "192.0.2.20";
    beegfs::client::Client a;
    std::string error;
    if (!a.connect(host, 8008, 5000, error)) {
        std::fprintf(stderr, "connect: %s\n", error.c_str());
        return 1;
    }
    protocol::EntryInfo base;
    if (!a.lookup(a.root(), "win-mut", base, error)) {
        std::fprintf(stderr, "lookup win-mut: %s\n", error.c_str());
        return 1;
    }
    const std::string name =
        "mtime-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    protocol::EntryInfo file;
    if (!a.create_file(base, name, 0644, file, error)) {
        std::fprintf(stderr, "create: %s\n", error.c_str());
        return 1;
    }

    std::atomic<int> invalidations{0};
    std::mutex invalidation_mutex;
    std::string last_invalidated;
    if (!a.enable_invalidation([&](const std::string& entry_id) {
            invalidations.fetch_add(1);
            std::lock_guard lock(invalidation_mutex);
            last_invalidated = entry_id;
        })) {
        std::fprintf(stderr, "invalidation watcher unavailable\n");
    }

    int64_t t1 = 0, t2 = 0, t3 = 0;
    int rc = 0;
    if (!write_bytes(a, file, "a", error) || !mtime_of(a, file, t1, error)) {
        std::fprintf(stderr, "first write/stat: %s\n", error.c_str());
        rc = 1;
    } else {
        std::this_thread::sleep_for(std::chrono::milliseconds(1200));
        beegfs::client::Client b;
        if (!b.connect(host, 8008, 5000, error)) {
            std::fprintf(stderr, "connect B: %s\n", error.c_str());
            rc = 1;
        } else {
            protocol::EntryInfo file_b;
            if (!b.lookup(base, name, file_b, error) || !write_bytes(b, file_b, "b", error) ||
                !mtime_of(a, file, t2, error)) {
                std::fprintf(stderr, "second write/stat: %s\n", error.c_str());
                rc = 1;
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(1200));
                if (!mtime_of(a, file, t3, error)) {
                    std::fprintf(stderr, "final stat: %s\n", error.c_str());
                    rc = 1;
                }
            }
        }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    const int inv_count = invalidations.load();
    std::string last;
    {
        std::lock_guard lock(invalidation_mutex);
        last = last_invalidated;
    }
    a.unlink(base, name, error);
    if (rc != 0) return rc;
    std::printf("mtime after first write: %lld\n", static_cast<long long>(t1));
    std::printf("mtime after same-size remote write: %lld (%s)\n", static_cast<long long>(t2),
                t2 != t1 ? "CHANGED" : "unchanged");
    std::printf("mtime 1.2s later: %lld\n", static_cast<long long>(t3));
    std::printf("invalidation callbacks: %d (last=%s, entry=%s)\n", inv_count,
                last.empty() ? "-" : last.c_str(), file.entry_id.c_str());
    return 0;
}
