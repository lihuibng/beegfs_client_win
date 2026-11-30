// Repeated open/write/close on one file to isolate session churn failures.
#include "beegfs/client/client.h"

#include <cstdio>
#include <ctime>
#include <span>
#include <string>
#include <vector>

using namespace beegfs;

int main(int argc, char** argv) {
    const char* host = argc > 1 ? argv[1] : "192.0.2.10";
    const int ops = argc > 2 ? std::atoi(argv[2]) : 50;
    client::Client client;
    std::string error;
    if (!client.connect(host, 8008, 5000, error)) return 1;
    protocol::EntryInfo base;
    if (!client.lookup(client.root(), "win-mut", base, error) &&
        !client.mkdir(client.root(), "win-mut", 0755, base, error)) return 1;
    const std::string name = "churn-" + std::to_string(static_cast<long>(std::time(nullptr)));
    protocol::EntryInfo file;
    if (!client.create_file(base, name, 0644, file, error)) return 1;
    std::vector<uint8_t> data(4096, 0x42);
    for (int i = 1; i <= ops; ++i) {
        protocol::OpenFileResp open;
        if (!client.open_file(file, open, error, protocol::kAccessReadWrite)) {
            std::printf("op %d: open failed: %s\n", i, error.c_str());
            return 1;
        }
        int64_t written = 0;
        if (!client.write_file(open, 0, data, written, error) || written != 4096) {
            std::printf("op %d: write failed: %s\n", i, error.c_str());
            client.close_file(file, open.file_handle, error, 0);
            return 1;
        }
        if (!client.close_file(file, open.file_handle, error, 0)) {
            std::printf("op %d: close failed: %s\n", i, error.c_str());
            return 1;
        }
    }
    std::string ignored;
    client.unlink(base, name, ignored);
    std::printf("churn OK: %d open/write/close cycles\n", ops);
    return 0;
}
