// Removes a disposable file or empty directory through the client API.
// Usage: live_rm <path relative to cluster root> [--dir]
#include "beegfs/client/client.h"
#include "beegfs/filesystem/filesystem.h"

#include <cstdio>
#include <string>
#include <vector>

using namespace beegfs;

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: live_rm <relative/path> [--dir]\n");
        return 2;
    }
    client::Client client;
    std::string error;
    if (!client.connect("192.0.2.10", 8008, 5000, error)) {
        std::fprintf(stderr, "connect: %s\n", error.c_str());
        return 1;
    }
    const std::string path = argv[1];
    const size_t slash = path.rfind('/');
    if (slash == std::string::npos) {
        std::fprintf(stderr, "path needs a parent directory\n");
        return 2;
    }
    filesystem::Filesystem fs(client);
    filesystem::Node parent;
    if (!fs.resolve(path.substr(0, slash), parent, error)) {
        std::fprintf(stderr, "resolve parent: %s\n", error.c_str());
        return 1;
    }
    const std::string name = path.substr(slash + 1);
    const bool dir = argc > 2 && std::string(argv[2]) == "--dir";
    const bool ok = dir ? client.rmdir(parent.entry, name, error)
                        : client.unlink(parent.entry, name, error);
    if (!ok) {
        std::fprintf(stderr, "remove: %s\n", error.c_str());
        return 1;
    }
    std::printf("removed %s\n", path.c_str());
    return 0;
}
