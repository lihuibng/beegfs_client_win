// Live read/write smoke test against the lab BeeGFS server.
// Writes a deterministic 1 MiB + 123 byte file, flushes, reads it back through a
// second Client instance, truncates, renames and removes it under win-mut/rw-*.
#include "beegfs/client/client.h"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <string>
#include <vector>

namespace {

using beegfs::client::Client;
using beegfs::protocol::EntryInfo;
using beegfs::protocol::OpenFileResp;

int fail(const char* what, const std::string& error) {
    std::fprintf(stderr, "%s failed: %s\n", what, error.c_str());
    return 1;
}

std::vector<uint8_t> make_data(size_t size) {
    std::vector<uint8_t> data(size);
    for (size_t i = 0; i < size; ++i) {
        data[i] = static_cast<uint8_t>((i * 31 + 7) & 0xff);
    }
    return data;
}

bool same_prefix(const std::vector<uint8_t>& expected, const std::vector<uint8_t>& actual) {
    return actual.size() <= expected.size() &&
           std::equal(actual.begin(), actual.end(), expected.begin());
}

}  // namespace

int main(int argc, char** argv) {
    const char* host = argc > 1 ? argv[1] : "192.0.2.10";
    Client client;
    std::string error;
    if (!client.connect(host, 8008, 5000, error)) return fail("connect", error);


    EntryInfo base;
    if (!client.mkdir(client.root(), "win-mut", 0755, base, error)) {
        if (client.last_error() != beegfs::Error::AlreadyExists) {
            return fail("mkdir win-mut", error);
        }
        if (!client.lookup(client.root(), "win-mut", base, error)) {
            return fail("lookup win-mut", error);
        }
    }

    const std::string dir_name =
        "rw-" + std::to_string(static_cast<long>(std::time(nullptr))) + "-" +
        std::to_string(static_cast<long>(std::rand()));
    EntryInfo dir;
    if (!client.mkdir(base, dir_name, 0755, dir, error)) return fail("mkdir rw", error);

    EntryInfo file;
    if (!client.create_file(dir, "data.bin", 0644, file, error)) {
        return fail("create data.bin", error);
    }

    OpenFileResp open;
    if (!client.open_file(file, open, error, beegfs::protocol::kAccessReadWrite)) {
        return fail("open for write", error);
    }

    const std::vector<uint8_t> data = make_data((1u << 20) + 123);
    int64_t written = 0;
    if (!client.write_file(open, 0, data, written, error)) return fail("write", error);
    std::printf("wrote %lld bytes (chunk=%u targets=%zu)\n",
                static_cast<long long>(written), open.pattern.chunk_size,
                open.pattern.target_ids.size());
    if (written != static_cast<int64_t>(data.size())) return fail("short write", "incomplete data");

    if (!client.flush(open, error)) return fail("flush", error);
    std::printf("flushed all targets\n");

    const int32_t max_index =
        static_cast<int32_t>(((written - 1) / open.pattern.chunk_size) %
                             static_cast<int64_t>(open.pattern.target_ids.size()));
    if (!client.close_file(file, open.file_handle, error, max_index)) {
        return fail("close", error);
    }
    std::printf("closed with maxUsedNodeIndex=%d\n", max_index);

    uint32_t version_before = 0;
    uint32_t version_after = 0;
    if (client.get_file_version(file, version_before, error)) {
        if (client.bump_file_version(file, error) &&
            client.get_file_version(file, version_after, error)) {
            std::printf("file version %u -> %u\n", version_before, version_after);
        }
    }

    {
        Client verifier;
        if (verifier.connect(host, 8008, 5000, error)) {
            EntryInfo vbase;
            EntryInfo vdir;
            EntryInfo vfile;
            uint32_t seen = 0;
            if (verifier.lookup(verifier.root(), "win-mut", vbase, error) &&
                verifier.lookup(vbase, dir_name, vdir, error) &&
                verifier.lookup(vdir, "data.bin", vfile, error) &&
                verifier.get_file_version(vfile, seen, error)) {
                std::printf("second-client version=%u\n", seen);
            }
        }
    }

    beegfs::protocol::StatData stat;
    if (!client.stat(file, stat, error)) return fail("stat after write", error);
    std::printf("meta size after close=%lld (expected %lld)\n",
                static_cast<long long>(stat.file_size),
                static_cast<long long>(data.size()));

    // Independent client instance: fresh connections and handles.
    Client reader;
    if (!reader.connect(host, 8008, 5000, error)) return fail("reader connect", error);
    EntryInfo reader_base;
    EntryInfo reader_dir;
    EntryInfo reader_file;
    if (!reader.lookup(reader.root(), "win-mut", reader_base, error)) {
        return fail("reader lookup base", error);
    }
    if (!reader.lookup(reader_base, dir_name, reader_dir, error)) {
        return fail("reader lookup dir", error);
    }
    if (!reader.lookup(reader_dir, "data.bin", reader_file, error)) {
        return fail("reader lookup file", error);
    }
    OpenFileResp reader_open;
    if (!reader.open_file(reader_file, reader_open, error)) return fail("reader open", error);
    std::vector<uint8_t> read_back;
    if (!reader.read_file(reader_open, 0, static_cast<int64_t>(data.size()), read_back, error)) {
        return fail("reader read", error);
    }
    if (!reader.close_file(reader_file, reader_open.file_handle, error)) {
        return fail("reader close", error);
    }
    std::printf("independent read-back: %zu bytes, match=%d\n", read_back.size(),
                read_back == data ? 1 : 0);
    if (read_back != data) return fail("data verification", "content mismatch");

    const int64_t new_size = 4096;
    if (!client.truncate(file, new_size, error)) return fail("truncate", error);
    if (!client.stat(file, stat, error)) return fail("stat after truncate", error);
    std::printf("size after truncate=%lld\n", static_cast<long long>(stat.file_size));
    if (stat.file_size != new_size) return fail("truncate size", "unexpected file size");

    std::vector<uint8_t> truncated;
    if (!reader.read_file(reader_open, 0, static_cast<int64_t>(data.size()), truncated, error)) {
        return fail("read truncated", error);
    }
    std::printf("truncated read=%zu bytes, prefix match=%d\n", truncated.size(),
                same_prefix(data, truncated) ? 1 : 0);
    if (truncated.size() != static_cast<size_t>(new_size) || !same_prefix(data, truncated)) {
        return fail("truncated content", "unexpected data");
    }

    if (!client.rename(dir, "data.bin", dir, "renamed.bin", file.entry_type, error)) {
        return fail("rename", error);
    }
    EntryInfo renamed;
    if (!client.lookup(dir, "renamed.bin", renamed, error)) return fail("lookup renamed", error);
    std::printf("renamed id=%s (same=%d)\n", renamed.entry_id.c_str(),
                renamed.entry_id == file.entry_id ? 1 : 0);

    if (!client.unlink(dir, "renamed.bin", error)) return fail("unlink", error);
    if (!client.rmdir(base, dir_name, error)) return fail("rmdir", error);
    std::printf("live write OK (cleaned up %s)\n", dir_name.c_str());
    return 0;
}
