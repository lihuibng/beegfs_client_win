#include "beegfs/filesystem/error_mapping.h"
#include "beegfs/filesystem/filesystem.h"
#include "support/fake_connection.h"
#include "support/wire_builders.h"

#include <gtest/gtest.h>

#define WIN32_LEAN_AND_MEAN
#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
typedef LONG NTSTATUS;
#include <ntstatus.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

using beegfs::Error;
using beegfs::filesystem::ntstatus_from_error;
using beegfs::filesystem::split_path;

std::vector<std::string> parts_of(const std::string& path) {
    std::vector<std::string> parts;
    std::string error;
    EXPECT_TRUE(split_path(path, parts, error)) << error;
    return parts;
}

}  // namespace

TEST(PathSplit, EmptyIsRoot) { EXPECT_TRUE(parts_of("").empty()); }

TEST(PathSplit, SplitsComponents) {
    EXPECT_EQ(parts_of("a/b/c"), (std::vector<std::string>{"a", "b", "c"}));
    EXPECT_EQ(parts_of("win-test/hello.txt"),
              (std::vector<std::string>{"win-test", "hello.txt"}));
}

TEST(PathSplit, RejectsMalformedPaths) {
    for (const char* path : {"/a", "a/", "a//b", ".", "..", "a/./b", "a/../b"}) {
        std::vector<std::string> parts;
        std::string error;
        EXPECT_FALSE(split_path(path, parts, error)) << path;
    }
    const std::string with_nul("a\0b", 3);
    std::vector<std::string> parts;
    std::string error;
    EXPECT_FALSE(split_path(with_nul, parts, error));
}

TEST(ErrorMapping, KeyStatuses) {
    EXPECT_EQ(ntstatus_from_error(Error::Ok), STATUS_SUCCESS);
    EXPECT_EQ(ntstatus_from_error(Error::NotFound), STATUS_OBJECT_NAME_NOT_FOUND);
    EXPECT_EQ(ntstatus_from_error(Error::AlreadyExists), STATUS_OBJECT_NAME_COLLISION);
    EXPECT_EQ(ntstatus_from_error(Error::NotEmpty), STATUS_DIRECTORY_NOT_EMPTY);
    EXPECT_EQ(ntstatus_from_error(Error::PermissionDenied), STATUS_ACCESS_DENIED);
    EXPECT_EQ(ntstatus_from_error(Error::NoSpace), STATUS_DISK_FULL);
    EXPECT_EQ(ntstatus_from_error(Error::NotDirectory), STATUS_NOT_A_DIRECTORY);
    EXPECT_EQ(ntstatus_from_error(Error::InUse), STATUS_SHARING_VIOLATION);
    EXPECT_EQ(ntstatus_from_error(Error::Communication), STATUS_IO_DEVICE_ERROR);
    EXPECT_EQ(ntstatus_from_error(Error::Timeout), STATUS_IO_TIMEOUT);
    EXPECT_EQ(ntstatus_from_error(Error::NameTooLong), STATUS_NAME_TOO_LONG);
    EXPECT_EQ(ntstatus_from_error(Error::NotSupported), STATUS_NOT_SUPPORTED);
}

TEST(TargetIndex, ReportsHighestSlotTouched) {
    using beegfs::filesystem::Filesystem;
    EXPECT_EQ(Filesystem::max_used_target_index(0, 4, 4, 1), 0);
    EXPECT_EQ(Filesystem::max_used_target_index(0, 8, 4, 4), 1);
    // Chunks 3 and 4 of 4 targets: slot 0 is written second, but slot 3 is the maximum.
    EXPECT_EQ(Filesystem::max_used_target_index(12, 8, 4, 4), 3);
    // A full stripe set touches every slot.
    EXPECT_EQ(Filesystem::max_used_target_index(0, 16, 4, 4), 3);
    EXPECT_EQ(Filesystem::max_used_target_index(16, 12, 4, 4), 2);
    EXPECT_EQ(Filesystem::max_used_target_index(4, 0, 4, 4), -1);
}

TEST(ErrorMapping, EveryCodeIsMapped) {
    constexpr int kLast = static_cast<int>(Error::Unknown);
    for (int value = 0; value <= kLast; ++value) {
        const Error error = static_cast<Error>(value);
        if (error == Error::Ok) continue;
        EXPECT_NE(ntstatus_from_error(error), STATUS_SUCCESS) << value;
    }
}

// ---------------------------------------------------------------------------
// Path metadata cache (through a scripted Client)
// ---------------------------------------------------------------------------

namespace {

using beegfs::client::Client;
using beegfs::filesystem::Filesystem;
using beegfs::filesystem::Node;
using beegfs::protocol::EntryInfo;
namespace msg_id = beegfs::protocol::msg_id;
using beegfs::protocol::write_entry_info;
using beegfs::protocol::Writer;
using namespace beegfs::test;

constexpr uint16_t kMgmtdPort = 8008;
constexpr uint16_t kMetaPort = 8005;

void queue_discovery(FakeNetwork& network) {
    auto mgmtd = network.script(kMgmtdPort);
    std::vector<NodeSpec> meta_nodes;
    meta_nodes.push_back({"meta", {make_nic_v4(0x7F000001, "eth0")}, 1, kMetaPort, 1});
    queue_response(*mgmtd, msg_id::GetNodesResp, make_get_nodes_resp(meta_nodes, 1, 0));
    std::vector<NodeSpec> storage_nodes;
    storage_nodes.push_back({"storage", {make_nic_v4(0x7F000001, "eth0")}, 1, 8003, 2});
    queue_response(*mgmtd, msg_id::GetNodesResp, make_get_nodes_resp(storage_nodes, 1, 0));
    queue_response(*mgmtd, msg_id::GetTargetMappingsResp, make_target_mappings({{1, 1}}));
}

std::vector<uint8_t> int_response(int32_t value) {
    Writer writer;
    writer.i32(value);
    return writer.buffer();
}

void queue_lookup(FakeScript& meta, const std::string& id, uint32_t type = 2) {
    Writer body;
    body.i32(0);  // responseFlags
    body.i32(0);  // result
    EntryInfo entry;
    entry.entry_type = type;
    entry.entry_id = id;
    entry.owner_node = 1;
    write_entry_info(body, entry);
    queue_response(meta, msg_id::LookupIntentResp, body);
}

void queue_stat(FakeScript& meta, int64_t size) {
    Writer body;
    body.i32(0);
    const auto stat_bytes = beegfs::test::make_stat_data(size);
    body.bytes(std::span<const uint8_t>(stat_bytes.data(), stat_bytes.size()));
    queue_response(meta, msg_id::StatResp, body);
}

void queue_open(FakeScript& meta, uint32_t version, uint32_t chunk = 65536) {
    Writer body;
    body.i32(0);
    body.string4("H");
    body.i32(0);  // PathInfo flags
    const auto pattern = beegfs::test::make_raid0_pattern(chunk, {1});
    body.bytes(std::span<const uint8_t>(pattern.data(), pattern.size()));
    body.u32(version);
    queue_response(meta, msg_id::OpenFileResp, body);
}

struct Env {
    FakeNetwork network;
    std::shared_ptr<FakeScript> meta;
    std::unique_ptr<Client> client;
    std::unique_ptr<Filesystem> fs;
    std::string error;

    Env() {
        queue_discovery(network);
        meta = network.script(kMetaPort);
        client = std::make_unique<Client>(network.factory());
        client->connect("mgmtd", kMgmtdPort, 500, error);
        fs = std::make_unique<Filesystem>(*client);
    }
};

}  // namespace

TEST(FilesystemInvalidationHook, ReceivesEntryAndGlobalIds) {
    Env env;
    ASSERT_EQ(env.error, "");
    std::vector<std::string> seen;
    env.fs->set_invalidation_hook(
        [&](const std::string& entry_id) { seen.push_back(entry_id); });

    env.fs->invalidate_entry("1-ABC-1");
    ASSERT_EQ(seen.size(), 1u);
    EXPECT_EQ(seen[0], "1-ABC-1");

    env.fs->invalidate_entry("");  // lost sync -> global invalidation
    ASSERT_EQ(seen.size(), 2u);
    EXPECT_TRUE(seen[1].empty());

    env.fs->invalidate_all();
    ASSERT_EQ(seen.size(), 3u);
    EXPECT_TRUE(seen[2].empty());

    env.fs->set_invalidation_hook({});
    env.fs->invalidate_entry("2-X-1");
    EXPECT_EQ(seen.size(), 3u);
}

TEST(FilesystemCache, SecondResolveUsesCache) {
    Env env;
    ASSERT_EQ(env.error, "");
    queue_lookup(*env.meta, "a-id");

    Node node;
    ASSERT_TRUE(env.fs->resolve("a", node, env.error)) << env.error;
    EXPECT_EQ(node.entry.entry_id, "a-id");
    ASSERT_EQ(env.meta->requests.size(), 1u);

    ASSERT_TRUE(env.fs->resolve("a", node, env.error)) << env.error;
    EXPECT_EQ(env.meta->requests.size(), 1u);  // served from cache
}

TEST(FilesystemCache, DisabledCacheAlwaysLooksUp) {
    Env env;
    ASSERT_EQ(env.error, "");
    env.fs->set_metadata_cache_ttl_ms(0);
    queue_lookup(*env.meta, "a-id");
    queue_lookup(*env.meta, "a-id");

    Node node;
    ASSERT_TRUE(env.fs->resolve("a", node, env.error)) << env.error;
    ASSERT_TRUE(env.fs->resolve("a", node, env.error)) << env.error;
    EXPECT_EQ(env.meta->requests.size(), 2u);
}

TEST(FilesystemCache, StatCachedUntilDisabled) {
    Env env;
    ASSERT_EQ(env.error, "");
    queue_lookup(*env.meta, "a-id");
    Node node;
    ASSERT_TRUE(env.fs->resolve("a", node, env.error)) << env.error;

    auto queue_stat = [&] {
        Writer body;
        body.i32(0);
        const auto stat_bytes = beegfs::test::make_stat_data(6);
        body.bytes(std::span<const uint8_t>(stat_bytes.data(), stat_bytes.size()));
        queue_response(*env.meta, msg_id::StatResp, body);
    };
    beegfs::protocol::StatData stat;
    queue_stat();
    ASSERT_TRUE(env.fs->stat(node, stat, env.error)) << env.error;
    const size_t after_first = env.meta->requests.size();
    EXPECT_EQ(stat.file_size, 6);
    ASSERT_TRUE(env.fs->stat(node, stat, env.error)) << env.error;
    EXPECT_EQ(env.meta->requests.size(), after_first);

    env.fs->set_metadata_cache_ttl_ms(0);
    queue_stat();
    ASSERT_TRUE(env.fs->stat(node, stat, env.error)) << env.error;
    EXPECT_EQ(env.meta->requests.size(), after_first + 1);
}

TEST(FilesystemCache, InvalidateEntryDropsStatAndPathCache) {
    Env env;
    ASSERT_EQ(env.error, "");
    env.fs->set_metadata_cache_ttl_ms(60000);
    queue_lookup(*env.meta, "a-id");
    Node node;
    ASSERT_TRUE(env.fs->resolve("a", node, env.error)) << env.error;

    auto queue_stat_with_size = [&](int64_t size) {
        Writer body;
        body.i32(0);
        const auto stat_bytes = beegfs::test::make_stat_data(size);
        body.bytes(std::span<const uint8_t>(stat_bytes.data(), stat_bytes.size()));
        queue_response(*env.meta, msg_id::StatResp, body);
    };
    beegfs::protocol::StatData stat;
    queue_stat_with_size(10);
    ASSERT_TRUE(env.fs->stat(node, stat, env.error)) << env.error;
    const size_t after_stat = env.meta->requests.size();
    ASSERT_TRUE(env.fs->stat(node, stat, env.error)) << env.error;  // served from cache
    ASSERT_EQ(env.meta->requests.size(), after_stat);

    env.fs->invalidate_entry("a-id");
    queue_stat_with_size(20);
    ASSERT_TRUE(env.fs->stat(node, stat, env.error)) << env.error;
    EXPECT_EQ(stat.file_size, 20);
    EXPECT_EQ(env.meta->requests.size(), after_stat + 1);

    queue_lookup(*env.meta, "a-id");  // path cache entry must have been dropped too
    ASSERT_TRUE(env.fs->resolve("a", node, env.error)) << env.error;
    EXPECT_EQ(env.meta->requests.size(), after_stat + 2);
}

TEST(FilesystemCache, VersionChangeInvalidates) {
    Env env;
    ASSERT_EQ(env.error, "");
    queue_lookup(*env.meta, "a-id");
    queue_stat(*env.meta, 6);
    queue_open(*env.meta, 5);

    beegfs::filesystem::OpenHandle handle;
    ASSERT_TRUE(env.fs->open("a", beegfs::protocol::kAccessRead, handle, env.error)) << env.error;
    std::vector<uint8_t> bytes;
    ASSERT_TRUE(env.fs->read(handle, 0, 0, bytes, env.error)) << env.error;

    queue_open(*env.meta, 6);
    beegfs::filesystem::OpenHandle second;
    ASSERT_TRUE(env.fs->open("a", beegfs::protocol::kAccessRead, second, env.error)) << env.error;
    ASSERT_TRUE(env.fs->read(second, 0, 0, bytes, env.error)) << env.error;
    const size_t after_open = env.meta->requests.size();

    queue_lookup(*env.meta, "a-again");
    Node node;
    ASSERT_TRUE(env.fs->resolve("a", node, env.error)) << env.error;
    EXPECT_EQ(env.meta->requests.size(), after_open + 1);
}

TEST(FilesystemSymlink, NoFollowResolvesTheLinkItself) {
    Env env;
    ASSERT_EQ(env.error, "");
    queue_lookup(*env.meta, "link-id", 3);  // SYMLINK
    Node node;
    ASSERT_TRUE(env.fs->resolve_nofollow("link", node, env.error)) << env.error;
    EXPECT_EQ(node.entry.entry_id, "link-id");
    EXPECT_EQ(node.entry.entry_type, 3u);

    // Second call is served from the same path cache as resolve().
    ASSERT_TRUE(env.fs->resolve_nofollow("link", node, env.error)) << env.error;
    EXPECT_EQ(env.meta->requests.size(), 1u);
}

TEST(FilesystemLazyOpen, OpenDefersDataSessionUntilRead) {
    Env env;
    ASSERT_EQ(env.error, "");
    queue_lookup(*env.meta, "a-id");
    queue_stat(*env.meta, 6);

    beegfs::filesystem::OpenHandle handle;
    ASSERT_TRUE(env.fs->open("a", beegfs::protocol::kAccessRead, handle, env.error)) << env.error;
    EXPECT_FALSE(handle.data_opened);
    EXPECT_EQ(env.meta->requests.size(), 2u);  // lookup + stat only

    queue_open(*env.meta, 5);
    std::vector<uint8_t> bytes;
    ASSERT_TRUE(env.fs->read(handle, 0, 0, bytes, env.error)) << env.error;
    EXPECT_TRUE(handle.data_opened);
    EXPECT_EQ(env.meta->requests.size(), 3u);
}

TEST(FilesystemCache, ResolvesRelativeSymlink) {
    Env env;
    ASSERT_EQ(env.error, "");
    auto storage = env.network.script(8003);
    const std::string target = "target.txt";
    queue_raw_chunk(*storage, std::vector<uint8_t>(target.begin(), target.end()));
    queue_raw_eof(*storage);

    queue_lookup(*env.meta, "link-id", 3);  // SYMLINK
    queue_open(*env.meta, 1, 65536);
    Writer close_body;
    close_body.i32(0);
    queue_response(*env.meta, msg_id::CloseFileResp, close_body);
    queue_lookup(*env.meta, "target-id");

    Node node;
    ASSERT_TRUE(env.fs->resolve("link", node, env.error)) << env.error;
    EXPECT_EQ(node.entry.entry_id, "target-id");
}

TEST(FilesystemCache, StatFsCached) {
    Env env;
    ASSERT_EQ(env.error, "");
    auto storage = env.network.script(8003);
    Writer body;
    body.i32(0);
    body.i64(1000);
    body.i64(500);
    body.i64(10);
    body.i64(5);
    queue_framed_response(*storage, msg_id::StatStoragePathResp, body);

    int64_t total = 0;
    int64_t free_bytes = 0;
    ASSERT_TRUE(env.fs->statfs(total, free_bytes, env.error)) << env.error;
    EXPECT_EQ(total, 1000);
    EXPECT_EQ(free_bytes, 500);
    ASSERT_TRUE(env.fs->statfs(total, free_bytes, env.error)) << env.error;
    EXPECT_EQ(storage->requests.size(), 1u);
}

TEST(FilesystemCache, MutationInvalidates) {
    Env env;
    ASSERT_EQ(env.error, "");
    queue_lookup(*env.meta, "a-id");
    Node node;
    ASSERT_TRUE(env.fs->resolve("a", node, env.error)) << env.error;

    Writer body;
    body.i32(0);
    queue_response(*env.meta, msg_id::UnlinkFileResp, body);
    ASSERT_TRUE(env.fs->remove("a", false, env.error)) << env.error;
    const size_t after_remove = env.meta->requests.size();

    queue_lookup(*env.meta, "a-again");
    ASSERT_TRUE(env.fs->resolve("a", node, env.error)) << env.error;
    EXPECT_EQ(env.meta->requests.size(), after_remove + 1);
    EXPECT_EQ(node.entry.entry_id, "a-again");
}

TEST(FilesystemTruncate, BumpsFileVersionForOtherClients) {
    Env env;
    ASSERT_EQ(env.error, "");
    queue_lookup(*env.meta, "a-id");
    queue_response(*env.meta, msg_id::TruncFileResp, int_response(0));
    queue_response(*env.meta, msg_id::BumpFileVersionResp, int_response(0));

    Node node;
    ASSERT_TRUE(env.fs->resolve("a", node, env.error)) << env.error;
    beegfs::filesystem::OpenHandle handle;
    handle.node = node;
    handle.access_flags = beegfs::protocol::kAccessReadWrite;
    ASSERT_TRUE(env.fs->truncate(handle, 4096, env.error)) << env.error;
    EXPECT_EQ(handle.stat.file_size, 4096);
    ASSERT_EQ(env.meta->requests.size(), 3u);
    beegfs::protocol::Header header;
    const auto& last_message = env.meta->requests[2];
    beegfs::protocol::Reader last(
        std::span<const uint8_t>(last_message.data(), last_message.size()));
    ASSERT_TRUE(beegfs::protocol::read_header(last, header));
    EXPECT_EQ(header.type, msg_id::BumpFileVersion);
}

TEST(FilesystemRecovery, ReopensSessionAfterTransientReadFailure) {
    Env env;
    ASSERT_EQ(env.error, "");
    queue_lookup(*env.meta, "a-id");
    queue_stat(*env.meta, 6);
    queue_open(*env.meta, 5, 65536);  // first data session
    queue_response(*env.meta, msg_id::CloseFileResp, int_response(0));  // recovery close
    queue_open(*env.meta, 5, 65536);  // fresh session

    auto failing = env.network.script(8003);
    queue_raw_error(*failing, 1);  // INTERNAL
    auto retry = env.network.script(8003);
    const std::vector<uint8_t> bytes{'h', 'e', 'l', 'l', 'o'};
    queue_raw_chunk(*retry, bytes);
    queue_raw_eof(*retry);

    beegfs::filesystem::OpenHandle handle;
    ASSERT_TRUE(env.fs->open("a", beegfs::protocol::kAccessRead, handle, env.error)) << env.error;
    std::vector<uint8_t> out;
    ASSERT_TRUE(env.fs->read(handle, 0, bytes.size(), out, env.error)) << env.error;
    EXPECT_EQ(out, bytes);
    EXPECT_EQ(env.fs->last_error(), Error::Ok);
    EXPECT_EQ(failing->requests.size(), 1u);
    EXPECT_EQ(retry->requests.size(), 1u);
}

TEST(FilesystemRecovery, LostWritesFailFlushUntilReopen) {
    Env env;
    ASSERT_EQ(env.error, "");
    queue_lookup(*env.meta, "a-id");
    queue_stat(*env.meta, 0);
    queue_open(*env.meta, 5, 65536);
    for (int i = 0; i < 4; ++i) {  // recovery may happen on several read attempts
        queue_response(*env.meta, msg_id::CloseFileResp, int_response(0));
        queue_open(*env.meta, 5, 65536);
    }

    auto storage = env.network.script(8003);
    queue_i64_response(*storage, msg_id::WriteLocalFileResp, 4);
    queue_raw_error(*storage, 1);  // first read fails and triggers recovery

    beegfs::filesystem::OpenHandle handle;
    ASSERT_TRUE(env.fs->open("a", beegfs::protocol::kAccessReadWrite, handle, env.error))
        << env.error;
    const std::vector<uint8_t> data = {'d', 'a', 't', 'a'};
    size_t written = 0;
    ASSERT_TRUE(env.fs->write(handle, 0, data, written, env.error)) << env.error;
    EXPECT_EQ(written, 4u);

    std::vector<uint8_t> out;
    EXPECT_FALSE(env.fs->read(handle, 0, 1, out, env.error));

    const size_t before = storage->requests.size();
    EXPECT_FALSE(env.fs->flush(handle, env.error));
    EXPECT_EQ(env.fs->last_error(), Error::StorageServerCrashed);
    // The lost session is never fsynced; fail closed without touching storage.
    EXPECT_EQ(storage->requests.size(), before);
}

TEST(FilesystemLocks, WriteSessionTakesAndReleasesExclusiveLock) {
    Env env;
    ASSERT_EQ(env.error, "");
    env.fs->set_write_locks(true);
    queue_lookup(*env.meta, "a-id");
    queue_stat(*env.meta, 6);
    queue_open(*env.meta, 5, 65536);
    queue_response(*env.meta, msg_id::FLockEntryResp, int_response(0));  // lock
    queue_response(*env.meta, msg_id::FLockEntryResp, int_response(0));  // unlock
    queue_response(*env.meta, msg_id::CloseFileResp, int_response(0));
    auto storage = env.network.script(8003);
    const std::vector<uint8_t> bytes{'h', 'e', 'l', 'l', 'o'};
    queue_raw_chunk(*storage, bytes);
    queue_raw_eof(*storage);

    beegfs::filesystem::OpenHandle handle;
    ASSERT_TRUE(env.fs->open("a", beegfs::protocol::kAccessReadWrite, handle, env.error))
        << env.error;
    std::vector<uint8_t> out;
    ASSERT_TRUE(env.fs->read(handle, 0, bytes.size(), out, env.error)) << env.error;
    EXPECT_EQ(out, bytes);
    EXPECT_TRUE(handle.lock_held);
    ASSERT_TRUE(env.fs->close(handle, env.error)) << env.error;
    EXPECT_FALSE(handle.lock_held);

    ASSERT_GE(env.meta->requests.size(), 5u);
    auto header_type = [&](size_t index) {
        beegfs::protocol::Header header;
        const auto& message = env.meta->requests[index];
        beegfs::protocol::Reader reader(
            std::span<const uint8_t>(message.data(), message.size()));
        beegfs::protocol::read_header(reader, header);
        return header.type;
    };
    EXPECT_EQ(header_type(2), msg_id::OpenFile);
    EXPECT_EQ(header_type(3), msg_id::FLockEntry);
    EXPECT_EQ(header_type(4), msg_id::FLockEntry);
    EXPECT_EQ(header_type(5), msg_id::CloseFile);
    beegfs::protocol::Reader unlock(env.meta->requests[4]);
    beegfs::protocol::Header ignored;
    beegfs::protocol::read_header(unlock, ignored);
    unlock.skip(4 + 8 + 4);  // client id, fd, pid
    EXPECT_EQ(unlock.i32(), beegfs::protocol::kEntryLockUnlock);
}

TEST(FilesystemRecovery, RetriesTwiceBeforeGivingUp) {
    Env env;
    ASSERT_EQ(env.error, "");
    queue_lookup(*env.meta, "a-id");
    queue_stat(*env.meta, 6);
    queue_open(*env.meta, 5, 65536);  // attempt 1
    queue_response(*env.meta, msg_id::CloseFileResp, int_response(0));
    queue_open(*env.meta, 5, 65536);  // attempt 2
    queue_response(*env.meta, msg_id::CloseFileResp, int_response(0));
    queue_open(*env.meta, 5, 65536);  // attempt 3

    auto failing1 = env.network.script(8003);
    queue_raw_error(*failing1, 1);
    auto failing2 = env.network.script(8003);
    queue_raw_error(*failing2, 1);
    auto ok = env.network.script(8003);
    const std::vector<uint8_t> bytes{'r', 'e', 't', 'r', 'y'};
    queue_raw_chunk(*ok, bytes);
    queue_raw_eof(*ok);

    beegfs::filesystem::OpenHandle handle;
    ASSERT_TRUE(env.fs->open("a", beegfs::protocol::kAccessRead, handle, env.error)) << env.error;
    std::vector<uint8_t> out;
    ASSERT_TRUE(env.fs->read(handle, 0, bytes.size(), out, env.error)) << env.error;
    EXPECT_EQ(out, bytes);
    EXPECT_EQ(env.fs->last_error(), Error::Ok);
    EXPECT_EQ(failing1->requests.size(), 1u);
    EXPECT_EQ(failing2->requests.size(), 1u);
    EXPECT_EQ(ok->requests.size(), 1u);
}

TEST(FilesystemFlushBarrier, FlushWaitsForInFlightWrite) {
    Env env;
    ASSERT_EQ(env.error, "");
    env.fs->set_metadata_cache_ttl_ms(0);
    queue_lookup(*env.meta, "a-id");
    queue_stat(*env.meta, 0);
    beegfs::filesystem::OpenHandle handle;
    ASSERT_TRUE(env.fs->open("a", beegfs::protocol::kAccessReadWrite, handle, env.error))
        << env.error;

    auto storage = env.network.script(8003);
    queue_i64_response(*storage, msg_id::WriteLocalFileResp, 8192);
    queue_i64_response(*storage, msg_id::FSyncLocalFileResp, 0);
    storage->gate = std::make_shared<FakeGate>();
    storage->gate_recv = true;

    queue_open(*env.meta, 0, 524288);  // lazy data session opened by the write
    queue_response(*env.meta, msg_id::BumpFileVersionResp, int_response(0));

    std::vector<uint8_t> data(8192, 0x5A);
    std::string write_error;
    size_t written = 0;
    std::thread writer([&] { env.fs->write(handle, 0, data, written, write_error); });
    while (storage->gate->waiting.load() == 0) std::this_thread::yield();

    std::atomic<bool> flushed{false};
    std::string flush_error;
    std::thread flusher([&] {
        env.fs->flush(handle, flush_error);
        flushed.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_FALSE(flushed.load());  // the flush barrier must wait for the write

    storage->gate->release();
    writer.join();
    flusher.join();
    EXPECT_EQ(written, data.size());
    EXPECT_TRUE(write_error.empty()) << write_error;
    EXPECT_TRUE(flushed.load());
    EXPECT_TRUE(flush_error.empty()) << flush_error;

    // FSync reached storage only after the write request and its response. The raw
    // write payload is also recorded as a request, so match framed message types.
    int write_index = -1;
    int fsync_index = -1;
    for (size_t i = 0; i < storage->requests.size(); ++i) {
        beegfs::protocol::Reader reader(storage->requests[i]);
        beegfs::protocol::Header header;
        if (!beegfs::protocol::read_header(reader, header)) continue;
        if (header.type == msg_id::WriteLocalFile) write_index = static_cast<int>(i);
        if (header.type == msg_id::FSyncLocalFile) fsync_index = static_cast<int>(i);
    }
    EXPECT_GE(write_index, 0);
    EXPECT_GT(fsync_index, write_index);
}

TEST(FilesystemFlushBarrier, FSyncErrorPropagates) {
    Env env;
    ASSERT_EQ(env.error, "");
    env.fs->set_metadata_cache_ttl_ms(0);
    queue_lookup(*env.meta, "a-id");
    queue_stat(*env.meta, 0);
    queue_open(*env.meta, 0, 65536);
    beegfs::filesystem::OpenHandle handle;
    ASSERT_TRUE(env.fs->open("a", beegfs::protocol::kAccessReadWrite, handle, env.error))
        << env.error;

    auto storage = env.network.script(8003);
    queue_i64_response(*storage, msg_id::WriteLocalFileResp, 4);
    queue_i64_response(*storage, msg_id::FSyncLocalFileResp, -1);  // FhgfsOpsErr_UNKNOWN

    std::vector<uint8_t> data(4, 0x11);
    size_t written = 0;
    ASSERT_TRUE(env.fs->write(handle, 0, data, written, env.error)) << env.error;
    EXPECT_FALSE(env.fs->flush(handle, env.error));
    EXPECT_NE(env.fs->last_error(), Error::Ok);
}

TEST(FilesystemRename, UsesLinkTypeWithoutFollowing) {
    Env env;
    ASSERT_EQ(env.error, "");
    queue_lookup(*env.meta, "d-id", 1);
    queue_lookup(*env.meta, "link-id", 3);
    // parent_of() follows resolve_parts and reuses the cached parent for both sides.
    queue_response(*env.meta, msg_id::RenameResp, int_response(0));

    ASSERT_TRUE(env.fs->rename("d/link", "d/link2", env.error)) << env.error;
    ASSERT_EQ(env.meta->requests.size(), 3u);
    beegfs::protocol::Reader reader(env.meta->requests[2]);
    beegfs::protocol::Header header;
    ASSERT_TRUE(beegfs::protocol::read_header(reader, header));
    EXPECT_EQ(header.type, msg_id::Rename);
    EXPECT_EQ(reader.u32(), 3u);  // DirEntryType SYMLINK, not the target's type
}

TEST(FilesystemConsistency, ValidationStampsTrackInvalidations) {
    Env env;
    ASSERT_EQ(env.error, "");
    env.fs->set_metadata_cache_ttl_ms(60000);
    queue_lookup(*env.meta, "a-id");
    queue_stat(*env.meta, 6);
    Node node;
    ASSERT_TRUE(env.fs->resolve("a", node, env.error)) << env.error;
    beegfs::protocol::StatData stat;
    ASSERT_TRUE(env.fs->stat(node, stat, env.error)) << env.error;

    const auto before_entry = env.fs->validation_stamp("a-id");
    const auto other_entry = env.fs->validation_stamp("b-id");
    env.fs->invalidate_entry("a-id");
    const auto after_entry = env.fs->validation_stamp("a-id");
    EXPECT_NE(before_entry.entry, after_entry.entry);
    // The global epoch moves too so an in-flight path lookup cannot resurrect this entry;
    // other entries see only the global bump.
    EXPECT_NE(before_entry.global, after_entry.global);
    const auto other_after = env.fs->validation_stamp("b-id");
    EXPECT_EQ(other_entry.entry, other_after.entry);
    EXPECT_NE(other_entry.global, other_after.global);

    // The stat cache was dropped, so the next stat must reach the server.
    queue_stat(*env.meta, 7);
    ASSERT_TRUE(env.fs->stat(node, stat, env.error)) << env.error;
    EXPECT_EQ(stat.file_size, 7);

    // Empty ID = watcher lost sync: global stamp moves and all caches are dropped.
    env.fs->invalidate_entry("");
    const auto after_all = env.fs->validation_stamp("a-id");
    EXPECT_NE(after_entry.global, after_all.global);
    queue_stat(*env.meta, 8);
    ASSERT_TRUE(env.fs->stat(node, stat, env.error)) << env.error;
    EXPECT_EQ(stat.file_size, 8);
}

TEST(FilesystemConsistency, LocalWriteBumpsEntryStamp) {
    Env env;
    ASSERT_EQ(env.error, "");
    env.fs->set_metadata_cache_ttl_ms(60000);
    queue_lookup(*env.meta, "a-id");
    queue_stat(*env.meta, 0);
    beegfs::filesystem::OpenHandle handle;
    ASSERT_TRUE(env.fs->open("a", beegfs::protocol::kAccessReadWrite, handle, env.error))
        << env.error;
    queue_open(*env.meta, 0, 524288);
    auto storage = env.network.script(8003);
    queue_i64_response(*storage, msg_id::WriteLocalFileResp, 4);

    const auto before = env.fs->validation_stamp("a-id");
    std::vector<uint8_t> data(4, 0x33);
    size_t written = 0;
    ASSERT_TRUE(env.fs->write(handle, 0, data, written, env.error)) << env.error;
    EXPECT_EQ(written, data.size());
    // Other handles on this entry (same or another mount process) must refresh.
    EXPECT_NE(env.fs->validation_stamp("a-id").entry, before.entry);
}

TEST(FilesystemCache, BypassCacheForcesRpc) {
    Env env;
    ASSERT_EQ(env.error, "");
    env.fs->set_metadata_cache_ttl_ms(60000);
    queue_lookup(*env.meta, "a-id");
    queue_stat(*env.meta, 6);
    Node node;
    ASSERT_TRUE(env.fs->resolve("a", node, env.error)) << env.error;
    beegfs::protocol::StatData stat;
    ASSERT_TRUE(env.fs->stat(node, stat, env.error)) << env.error;
    const size_t after_first = env.meta->requests.size();

    queue_stat(*env.meta, 7);
    ASSERT_TRUE(env.fs->stat(node, stat, env.error, true)) << env.error;
    EXPECT_EQ(stat.file_size, 7);
    EXPECT_EQ(env.meta->requests.size(), after_first + 1);
}

TEST(FilesystemCreate, CreateChunkUsesMkFileWithPattern) {
    Env env;
    ASSERT_EQ(env.error, "");
    env.fs->set_create_chunk_size(4u << 20);
    queue_lookup(*env.meta, "d-id", 1);
    // The create path first checks for storage buddy groups; an empty list keeps the
    // Raid0-with-pool pattern path.
    Writer buddy_groups;
    for (int i = 0; i < 3; ++i) {
        buddy_groups.u32(8);  // total
        buddy_groups.u32(0);  // count
    }
    queue_response(*env.network.script(kMgmtdPort), msg_id::GetMirrorBuddyGroupsResp,
                   buddy_groups);
    Writer response;
    response.i32(0);
    EntryInfo created;
    created.entry_id = "file-id";
    created.entry_type = 2;
    created.owner_node = 1;
    write_entry_info(response, created);
    queue_response(*env.meta, msg_id::MkFileWithPatternResp, response);

    Node node;
    ASSERT_TRUE(env.fs->create("d/f", false, 0644, node, env.error)) << env.error;
    ASSERT_EQ(node.entry.entry_id, "file-id");
    ASSERT_EQ(env.meta->requests.size(), 2u);  // parent lookup + create
    beegfs::protocol::Reader reader(env.meta->requests[1]);
    beegfs::protocol::Header header;
    ASSERT_TRUE(beegfs::protocol::read_header(reader, header));
    EXPECT_EQ(header.type, msg_id::MkFileWithPattern);
}

TEST(DirSnapshot, StoresLoadsExpiresAndInvalidates) {
    beegfs::client::Client client;
    beegfs::filesystem::Filesystem fs(client);
    fs.set_dir_cache_ttl_ms(50);

    const std::string key = "dir-1|0:0";
    beegfs::filesystem::CachedDirEntry entry;
    entry.entry.name = "a.bin";
    entry.entry.type = 2;
    entry.entry.entry_id = "file-1";
    entry.stat.file_size = 42;
    std::vector<beegfs::filesystem::CachedDirEntry> entries{entry};

    const uint64_t epoch = fs.cache_epoch();
    fs.store_dir_snapshot(key, entries, epoch);
    std::shared_ptr<const std::vector<beegfs::filesystem::CachedDirEntry>> hit;
    ASSERT_TRUE(fs.load_dir_snapshot(key, hit));
    ASSERT_TRUE(hit);
    ASSERT_EQ(hit->size(), 1u);
    EXPECT_EQ((*hit)[0].entry.name, "a.bin");
    EXPECT_EQ((*hit)[0].stat.file_size, 42);
    // A snapshot built for another identity is a different key.
    EXPECT_FALSE(fs.load_dir_snapshot("dir-1|1000:1000", hit));

    // A store from a walk whose epoch changed must not replace the live snapshot.
    fs.store_dir_snapshot(key, entries, epoch - 1);
    EXPECT_TRUE(fs.load_dir_snapshot(key, hit));

    // Any invalidation clears directory snapshots (a child change may affect a parent).
    fs.invalidate_entry("file-1");
    EXPECT_FALSE(fs.load_dir_snapshot(key, hit));

    // TTL expiry.
    fs.store_dir_snapshot(key, entries, fs.cache_epoch());
    std::this_thread::sleep_for(std::chrono::milliseconds(70));
    EXPECT_FALSE(fs.load_dir_snapshot(key, hit));

    // 0 disables the cache.
    fs.set_dir_cache_ttl_ms(0);
    fs.store_dir_snapshot(key, entries, fs.cache_epoch());
    EXPECT_FALSE(fs.load_dir_snapshot(key, hit));
}

TEST(IoGate, ExclusiveBlocksReaders) {
    beegfs::filesystem::IoGate gate;
    gate.lock();
    std::atomic<bool> reader_entered{false};
    std::thread reader([&] {
        gate.lock_shared();
        reader_entered = true;
        gate.unlock_shared();
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_FALSE(reader_entered.load());
    gate.unlock();
    reader.join();
    EXPECT_TRUE(reader_entered.load());
}

TEST(IoGate, SharedOwnershipCanBeReleasedByAnotherThread) {
    // The async write barrier is acquired on the WinFsp callback thread and released by a
    // worker. This is undefined for std::shared_mutex; IoGate must support it.
    beegfs::filesystem::IoGate gate;
    std::thread holder([&] { gate.lock_shared(); });
    holder.join();
    std::atomic<bool> writer_entered{false};
    std::thread writer([&] {
        gate.lock();
        writer_entered = true;
        gate.unlock();
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT_FALSE(writer_entered.load());
    gate.unlock_shared();  // different thread than the one that acquired it
    writer.join();
    EXPECT_TRUE(writer_entered.load());
}
