// Writes at an offset beyond EOF on an empty file (sparse first write).
#include "beegfs/client/client.h"

#include <cstdio>
#include <ctime>
#include <span>
#include <string>
#include <vector>

using namespace beegfs;

int main(int argc, char** argv) {
    const char* host = argc > 1 ? argv[1] : "192.0.2.10";
    client::Client client;
    std::string error;
    if (!client.connect(host, 8008, 5000, error)) {
        std::fprintf(stderr, "connect: %s\n", error.c_str());
        return 1;
    }
    protocol::EntryInfo base;
    if (!client.lookup(client.root(), "win-mut", base, error) &&
        !client.mkdir(client.root(), "win-mut", 0755, base, error)) return 1;
    const std::string name =
        "sparse-" + std::to_string(static_cast<long>(std::time(nullptr))) + ".bin";
    protocol::EntryInfo file;
    if (!client.create_file(base, name, 0644, file, error)) {
        std::fprintf(stderr, "create: %s\n", error.c_str());
        return 1;
    }
    protocol::OpenFileResp open;
    if (!client.open_file(file, open, error, protocol::kAccessReadWrite)) {
        std::fprintf(stderr, "open: %s\n", error.c_str());
        return 1;
    }
    std::printf("chunk=%u targets=%zu\n", open.pattern.chunk_size,
                open.pattern.target_ids.size());
    const std::vector<uint8_t> data(5120, 0x5a);
    for (int64_t offset : {8192, 0, 4096, 131072}) {
        int64_t written = 0;
        const bool ok = client.write_file(open, offset, data, written, error);
        std::printf("write offset=%lld: %s written=%lld%s%s\n",
                    static_cast<long long>(offset), ok ? "OK" : "FAILED",
                    static_cast<long long>(written), ok ? "" : " error=", error.c_str());
        protocol::StatData stat;
        if (client.stat(file, stat, error)) {
            std::printf("  server size=%lld\n", static_cast<long long>(stat.file_size));
        }
    }
    std::string ignored;
    client.close_file(file, open.file_handle, ignored, 0);
    client.unlink(base, name, ignored);
    return 0;
}
