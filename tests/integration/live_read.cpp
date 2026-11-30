// Live M3 smoke test: discovery -> lookup -> open -> storage read through the product library.
// Requires the lab server and the win-test/hello.txt test data.

#include "beegfs/client/client.h"

#include <cstdio>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    const char* host = argc > 1 ? argv[1] : "192.0.2.10";

    beegfs::client::Client client;
    std::string error;
    if (!client.connect(host, 8008, 5000, error)) {
        std::fprintf(stderr, "connect/discovery failed: %s\n", error.c_str());
        return 1;
    }
    std::printf("discovered: meta=%zu storage=%zu targets=%zu root=%u\n",
                client.cluster().meta_nodes.size(), client.cluster().storage_nodes.size(),
                client.cluster().target_mappings.size(), client.root().owner_node);
    std::printf("client registration: %s (client id %u, heartbeat %s)\n",
                client.registered() ? "registered" : "fallback", client.client_num_id(),
                client.last_heartbeat_ok() ? "acked" : "not yet acked");

    beegfs::protocol::ListDirResp listing;
    if (!client.list_all(client.root(), 1, listing, error)) {
        std::fprintf(stderr, "list root failed: %s\n", error.c_str());
        return 1;
    }
    std::printf("root listing: %zu entries\n", listing.names.size());
    bool saw_win_test = false;
    for (const auto& name : listing.names) {
        if (name == "win-test") saw_win_test = true;
    }
    if (!saw_win_test) {
        std::fprintf(stderr, "win-test missing from root listing\n");
        return 1;
    }

    beegfs::protocol::EntryInfo dir;
    if (!client.lookup(client.root(), "win-test", dir, error)) {
        std::fprintf(stderr, "lookup win-test failed: %s\n", error.c_str());
        return 1;
    }
    std::printf("win-test: id=%s type=%u\n", dir.entry_id.c_str(), dir.entry_type);

    beegfs::protocol::EntryInfo file;
    if (!client.lookup(dir, "hello.txt", file, error)) {
        std::fprintf(stderr, "lookup hello.txt failed: %s\n", error.c_str());
        return 1;
    }
    std::printf("hello.txt: id=%s type=%u\n", file.entry_id.c_str(), file.entry_type);

    beegfs::protocol::StatData stat;
    if (!client.stat(file, stat, error)) {
        std::fprintf(stderr, "stat failed: %s\n", error.c_str());
        return 1;
    }
    std::printf("hello.txt: size=%lld bytes\n", static_cast<long long>(stat.file_size));
    // The deployed win-test/hello.txt is "hello" (no trailing newline); accept the older
    // six-byte "hello\n" form too.
    if (stat.file_size != 5 && stat.file_size != 6) {
        std::fprintf(stderr, "unexpected file size\n");
        return 1;
    }

    beegfs::protocol::OpenFileResp open;
    if (!client.open_file(file, open, error)) {
        std::fprintf(stderr, "open failed: %s\n", error.c_str());
        return 1;
    }
    std::printf("opened: handle=%s chunk=%u targets=%zu version=%u\n",
                open.file_handle.c_str(), open.pattern.chunk_size,
                open.pattern.target_ids.size(), open.file_version);
    if (open.pattern.target_ids.empty()) {
        std::fprintf(stderr, "open returned no stripe targets\n");
        return 1;
    }

    std::vector<uint8_t> data;
    if (!client.read_file(open, 0, 64, data, error)) {
        std::fprintf(stderr, "read failed: %s\n", error.c_str());
        return 1;
    }

    const std::string text(data.begin(), data.end());
    std::printf("read %zu bytes: %s", data.size(), text.c_str());
    if (text != "hello" && text != "hello\n") {
        std::fprintf(stderr, "unexpected content\n");
        return 1;
    }

    if (!client.close_file(file, open.file_handle, error)) {
        std::fprintf(stderr, "close failed: %s\n", error.c_str());
        return 1;
    }
    std::printf("live read OK (file closed)\n");
    return 0;
}
