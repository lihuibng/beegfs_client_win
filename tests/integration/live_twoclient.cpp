// Two-client consistency test: after client A rewrites and closes a file, client B's
// reopen must observe the new file version, read the new bytes, and clear its caches.
#include "beegfs/client/client.h"
#include "beegfs/filesystem/filesystem.h"

#include <cstdio>
#include <ctime>
#include <span>
#include <string>
#include <vector>

using namespace beegfs;

namespace {

int fail(const char* what, const std::string& error) {
    std::fprintf(stderr, "%s failed: %s\n", what, error.c_str());
    return 1;
}

bool write_all(client::Client& client, const protocol::OpenFileResp& open,
               const std::string& text, std::string& error) {
    int64_t written = 0;
    return client.write_file(open, 0,
                             std::span<const uint8_t>(
                                 reinterpret_cast<const uint8_t*>(text.data()), text.size()),
                             written, error) &&
           written == static_cast<int64_t>(text.size());
}

}  // namespace

int main(int argc, char** argv) {
    const char* host = argc > 1 ? argv[1] : "192.0.2.10";
    client::Client a;
    client::Client b;
    std::string error;
    if (!a.connect(host, 8008, 5000, error)) return fail("connect A", error);
    if (!b.connect(host, 8008, 5000, error)) return fail("connect B", error);

    protocol::EntryInfo base;
    if (!a.lookup(a.root(), "win-mut", base, error) && !a.mkdir(a.root(), "win-mut", 0755, base, error)) {
        return fail("win-mut", error);
    }
    const std::string name =
        "twoclient-" + std::to_string(static_cast<long>(std::time(nullptr))) + ".txt";
    protocol::EntryInfo file;
    if (!a.create_file(base, name, 0644, file, error)) return fail("create", error);

    const std::string first = "version-one";
    protocol::OpenFileResp a_open;
    if (!a.open_file(file, a_open, error, protocol::kAccessReadWrite)) {
        return fail("A open", error);
    }
    if (!write_all(a, a_open, first, error)) return fail("A write", error);
    if (!a.flush(a_open, error)) return fail("A flush", error);
    if (!a.close_file(file, a_open.file_handle, error, 0)) return fail("A close", error);
    if (!a.bump_file_version(file, error)) return fail("A bump", error);
    const uint32_t first_version = a_open.file_version + 1;

    // B observes version one through the filesystem engine (populates its caches).
    filesystem::Filesystem b_fs(b);
    filesystem::Node node;
    protocol::StatData stat;
    if (!b_fs.resolve("win-mut/" + name, node, error)) return fail("B resolve", error);
    if (!b_fs.stat(node, stat, error)) return fail("B stat", error);
    filesystem::OpenHandle b_handle;
    if (!b_fs.open("win-mut/" + name, protocol::kAccessRead, b_handle, error)) {
        return fail("B open", error);
    }
    std::vector<uint8_t> data;
    if (!b_fs.read(b_handle, 0, static_cast<int64_t>(first.size()), data, error)) {
        return fail("B read", error);
    }
    if (std::string(data.begin(), data.end()) != first) return fail("B first", "content mismatch");
    std::printf("B read '%s' (version %u)\n", first.c_str(), b_handle.open.file_version);
    if (b_handle.open.file_version != first_version) {
        std::fprintf(stderr, "A and B disagree on the initial version\n");
        return 1;
    }
    b_fs.close(b_handle, error);

    // A rewrites the file; the close bumps the version.
    const std::string second = "version-two-longer";
    protocol::OpenFileResp a2;
    if (!a.open_file(file, a2, error, protocol::kAccessReadWrite)) return fail("A reopen", error);
    if (!write_all(a, a2, second, error)) return fail("A rewrite", error);
    if (!a.flush(a2, error)) return fail("A reflush", error);
    if (!a.close_file(file, a2.file_handle, error, 0)) return fail("A reclose", error);
    if (!a.bump_file_version(file, error)) return fail("A rebump", error);

    // B reopens: the changed version clears the path/stat caches and the read sees v2.
    filesystem::OpenHandle b2;
    if (!b_fs.open("win-mut/" + name, protocol::kAccessRead, b2, error)) {
        return fail("B reopen", error);
    }
    std::vector<uint8_t> readback;
    if (!b_fs.read(b2, 0, static_cast<int64_t>(second.size()), readback, error)) {
        return fail("B reread", error);
    }
    const std::string got(readback.begin(), readback.end());
    std::printf("B reread '%s' (version %u)\n", got.c_str(), b2.open.file_version);
    b_fs.close(b2, error);
    if (got != second) {
        std::fprintf(stderr, "B did not observe the rewrite (got '%s')\n", got.c_str());
        return 1;
    }
    if (b2.open.file_version == first_version) {
        std::fprintf(stderr, "version did not advance across clients\n");
        return 1;
    }

    a.unlink(base, name, error);
    std::printf("two-client consistency OK\n");
    return 0;
}
