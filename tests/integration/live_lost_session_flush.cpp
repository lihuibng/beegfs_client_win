// Verifies that flush fails (instead of reporting success) when storage has dropped the
// client session after acknowledged, unflushed writes.
//
// The test removes its own client node from mgmtd, then waits longer than storage's client
// list sync interval (10 minutes) so storage deletes the session, and flushes once. Expected:
// client.flush() fails with StorageServerCrashed. A second client then recreates data to prove
// the file system is healthy.
//
// usage: live_lost_session_flush [host] [wait-seconds]
// Disposable data only: creates and removes win-mut/lost-session-<pid>.bin
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "beegfs/client/client.h"
#include "beegfs/protocol/messages.h"
#include "beegfs/transport/tcp_connection.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

using namespace beegfs;
using namespace beegfs::protocol;

namespace {

bool parse_remove(transport::TcpConnection& connection, uint32_t id, int32_t& result,
                  std::string& error) {
    Writer body;
    write_remove_node(body, id, "");
    Header header;
    std::vector<uint8_t> response;
    if (!connection.transact(make_message(msg_id::RemoveNode, body), header, response, error)) {
        return false;
    }
    if (header.type != msg_id::RemoveNodeResp) {
        error = "unexpected RemoveNode response type";
        return false;
    }
    Reader reader(response);
    return parse_result_resp(reader, result);
}

}  // namespace

int main(int argc, char** argv) {
    const std::string host = argc > 1 ? argv[1] : "192.0.2.20";
    const int wait_seconds = argc > 2 ? std::atoi(argv[2]) : 660;
    _putenv_s("BEEGFS_HEARTBEAT_MS", "600000");  // avoid re-registration during the wait

    client::Client client;
    std::string error;
    if (!client.connect(host, 8008, 5000, error)) {
        std::fprintf(stderr, "connect failed: %s\n", error.c_str());
        return 1;
    }
    if (!client.registered()) {
        std::fprintf(stderr, "client did not register\n");
        return 1;
    }

    EntryInfo dir;
    if (!client.lookup(client.root(), "win-mut", dir, error)) {
        EntryInfo created;
        if (!client.mkdir(client.root(), "win-mut", 0755, created, error)) {
            std::fprintf(stderr, "mkdir win-mut failed: %s\n", error.c_str());
            return 1;
        }
        dir = created;
    }

    const std::string name =
        "lost-session-" + std::to_string(static_cast<unsigned long>(GetCurrentProcessId())) + ".bin";
    EntryInfo file;
    if (!client.lookup(dir, name, file, error)) {
        if (!client.create_file(dir, name, 0644, file, error)) {
            std::fprintf(stderr, "create failed: %s\n", error.c_str());
            return 1;
        }
    }

    OpenFileResp open;
    if (!client.open_file(file, open, error, kAccessReadWrite)) {
        std::fprintf(stderr, "open failed: %s\n", error.c_str());
        return 1;
    }

    std::vector<uint8_t> data(64 * 1024, 0x5A);
    int64_t written = 0;
    if (!client.write_file(open, 0, data, written, error) || written != 65536) {
        std::fprintf(stderr, "write failed: %s (%lld)\n", error.c_str(),
                     static_cast<long long>(written));
        return 1;
    }
    const uint32_t client_id = client.client_num_id();
    std::printf("wrote 64KiB through client %u (not flushed)\n", client_id);

    transport::TcpConnection mgmtd;
    if (!mgmtd.connect(host, 8008, 5000, error)) {
        std::fprintf(stderr, "mgmtd connect failed: %s\n", error.c_str());
        return 1;
    }
    int32_t remove_result = 1;
    if (!parse_remove(mgmtd, client_id, remove_result, error) || remove_result != 0) {
        std::fprintf(stderr, "RemoveNode(%u) failed: %s result=%d\n", client_id, error.c_str(),
                     remove_result);
        return 2;  // inconclusive: server refused to remove an active client
    }
    std::printf("removed client node %u; waiting %d s for storage client sync\n", client_id,
                wait_seconds);
    for (int elapsed = 0; elapsed < wait_seconds; elapsed += 60) {
        std::this_thread::sleep_for(std::chrono::seconds(60));
        std::printf("waited %d s\n", elapsed + 60);
        std::fflush(stdout);
    }

    const bool ok = client.flush(open, error);
    // Capture before the recovery client reuses this thread's error slot.
    const Error flush_error = client.last_error();
    if (ok) {
        std::printf("flush_result=OK (session survived the wait; test inconclusive)\n");
    } else {
        std::printf("flush_result=FAILED error=%s code=%d\n", error.c_str(),
                    static_cast<int>(flush_error));
    }

    // Recovery through a fresh client (the old node no longer exists in mgmtd).
    client::Client recovery;
    std::string recovery_error;
    bool recovered = false;
    if (recovery.connect(host, 8008, 5000, recovery_error)) {
        EntryInfo rdir;
        EntryInfo rfile;
        if (recovery.lookup(recovery.root(), "win-mut", rdir, recovery_error) &&
            recovery.lookup(rdir, name, rfile, recovery_error)) {
            OpenFileResp ropen;
            if (recovery.open_file(rfile, ropen, recovery_error, kAccessReadWrite)) {
                std::vector<uint8_t> small(4096, 0x33);
                int64_t rwritten = 0;
                recovered = recovery.write_file(ropen, 0, small, rwritten, recovery_error) &&
                            rwritten == 4096 && recovery.flush(ropen, recovery_error);
                recovery.close_file(rfile, ropen.file_handle, recovery_error);
            }
        }
        if (recovery.lookup(recovery.root(), "win-mut", rdir, recovery_error) &&
            recovery.lookup(rdir, name, rfile, recovery_error)) {
            recovery.unlink(rdir, name, recovery_error);
        }
    }
    std::printf("recovery_write=%s\n", recovered ? "OK" : "FAILED");

    const bool guard_ok = !ok && flush_error == Error::StorageServerCrashed;
    std::printf("lost-session flush guard: %s\n",
                guard_ok ? "OK" : (ok ? "INCONCLUSIVE" : "FAILED"));
    return guard_ok ? 0 : (ok ? 3 : 1);
}
