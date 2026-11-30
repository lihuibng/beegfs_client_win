// Overwrites the first bytes of an existing file (existing chunk, no new allocation).
#include "beegfs/client/client.h"
#include "beegfs/filesystem/filesystem.h"

#include <cstdio>
#include <span>
#include <string>
#include <vector>

using namespace beegfs;

int main(int argc, char** argv) {
    const char* host = argc > 1 ? argv[1] : "192.0.2.10";
    const std::string path = argc > 2 ? argv[2] : "win-test/hello.txt";
    client::Client client;
    std::string error;
    if (!client.connect(host, 8008, 5000, error)) {
        std::fprintf(stderr, "connect: %s\n", error.c_str());
        return 1;
    }
    filesystem::Filesystem fs(client);
    filesystem::OpenHandle handle;
    if (!fs.open(path, protocol::kAccessReadWrite, handle, error)) {
        std::fprintf(stderr, "open: %s\n", error.c_str());
        return 1;
    }
    std::vector<uint8_t> original;
    if (!fs.read(handle, 0, 6, original, error)) {
        std::fprintf(stderr, "read: %s\n", error.c_str());
        return 1;
    }
    const std::vector<uint8_t> same = original;
    size_t written = 0;
    const bool ok = fs.write(handle, 0, same, written, error);
    std::printf("overwrite existing chunk: %s written=%zu%s%s\n", ok ? "OK" : "FAILED", written,
                ok ? "" : " error=", error.c_str());
    fs.close(handle, error);
    return ok ? 0 : 1;
}
