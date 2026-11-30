// Live probe: can an open BeeGFS session still read after the name is unlinked?
#include "beegfs/client/client.h"

#include <cstdio>
#include <ctime>
#include <span>
#include <string>
#include <vector>

using namespace beegfs;
using protocol::EntryInfo;

int main(int argc, char** argv) {
    const char* host = argc > 1 ? argv[1] : "192.0.2.10";
    client::Client client;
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
    const std::string name =
        "unlink-open-" + std::to_string(static_cast<long>(std::time(nullptr))) + ".tmp";
    EntryInfo file;
    if (!client.create_file(base, name, 0644, file, error)) {
        std::fprintf(stderr, "create: %s\n", error.c_str());
        return 1;
    }

    protocol::OpenFileResp writer_open;
    if (!client.open_file(file, writer_open, error, protocol::kAccessReadWrite)) {
        std::fprintf(stderr, "open rw: %s\n", error.c_str());
        return 1;
    }
    const std::string payload = "unlink-open-payload";
    int64_t written = 0;
    if (!client.write_file(writer_open, 0,
                           std::span<const uint8_t>(
                               reinterpret_cast<const uint8_t*>(payload.data()), payload.size()),
                           written, error) ||
        written != static_cast<int64_t>(payload.size())) {
        std::fprintf(stderr, "write: %s\n", error.c_str());
        return 1;
    }

    protocol::OpenFileResp reader_open;
    if (!client.open_file(file, reader_open, error, protocol::kAccessRead)) {
        std::fprintf(stderr, "open read: %s\n", error.c_str());
        return 1;
    }

    if (!client.unlink(base, name, error)) {
        std::fprintf(stderr, "unlink: %s\n", error.c_str());
        return 1;
    }
    std::printf("unlinked while two sessions are open\n");

    std::vector<uint8_t> data;
    const bool read_ok = client.read_file(reader_open, 0, static_cast<int64_t>(payload.size()),
                                          data, error);
    std::printf("read after unlink: %s%s%s\n", read_ok ? "OK" : "FAILED",
                read_ok ? "" : ": ", read_ok ? "" : error.c_str());
    const std::string content(data.begin(), data.end());
    std::printf("content=%s match=%d\n", content.c_str(), content == payload ? 1 : 0);

    std::string ignored;
    client.close_file(file, reader_open.file_handle, ignored, 0);
    client.close_file(file, writer_open.file_handle, ignored, 0);
    // Best-effort name removal if the unlink did not take effect.
    client.unlink(base, name, ignored);
    return read_ok && content == payload ? 0 : 1;
}
