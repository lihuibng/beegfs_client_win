#pragma once

#include <cstdint>

namespace beegfs {

// Central error model. Protocol/POSIX/Win32/NTSTATUS translations must go through here
// (mission §5.4); do not scatter FhgfsOpsErr or NTSTATUS handling through the engines.
enum class Error : int32_t {
    Ok = 0,
    Internal,
    Interrupted,
    Communication,
    Timeout,
    UnknownNode,
    NotOwner,
    AlreadyExists,
    NotFound,
    InUse,
    DynamicAttribsOutdated,
    ParentToSubdir,
    NotDirectory,
    NotEmpty,
    NoSpace,
    UnknownTarget,
    WouldBlock,
    InodeNotInlined,
    Io,
    TooBig,
    InvalidArgument,
    AddressFault,
    Again,
    StorageServerCrashed,
    PermissionDenied,
    QuotaExceeded,
    OutOfMemory,
    Range,
    NoData,
    NotSupported,
    UnknownPool,
    MetadataVersionMismatch,
    InodeLocked,
    FileAccessDenied,
    RemoteIo,
    // Client/transport-level additions.
    ConnectionFailed,
    ProtocolError,
    NameTooLong,
    Unknown,
    // Opt-in cross-client write lock is held by another client (would block).
    Locked,
};

const char* to_string(Error error);

// Maps the BeeGFS FhgfsOpsErr numeric values (StorageErrors.h) to the central model.
Error from_fhgfs_ops_err(int32_t code);

}  // namespace beegfs
