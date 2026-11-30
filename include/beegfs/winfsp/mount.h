#pragma once

namespace beegfs::winfsp {

constexpr const char* kVersion = "0.3.28";

// Console/service entry point: beegfs_mount.exe <mountpoint> <mgmtd-host> [mgmtd-port]
// Runs the WinFsp dispatcher until Ctrl-C or service stop.
int run(int argc, wchar_t** argv);

}  // namespace beegfs::winfsp
