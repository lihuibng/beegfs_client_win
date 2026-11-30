#include "beegfs/filesystem/error_mapping.h"

#define WIN32_LEAN_AND_MEAN
#define WIN32_NO_STATUS
#include <windows.h>
#undef WIN32_NO_STATUS
typedef LONG NTSTATUS;  // winnt.h omits it under WIN32_NO_STATUS
#include <ntstatus.h>

namespace beegfs::filesystem {

int32_t ntstatus_from_error(Error error) {
    // WIN32_NO_STATUS keeps winnt.h from defining STATUS_*; ntstatus.h supplies them.
    switch (error) {
        case Error::Ok:
            return STATUS_SUCCESS;
        case Error::Interrupted:
            return STATUS_CANCELLED;
        case Error::Communication:
        case Error::ConnectionFailed:
        case Error::Again:
        case Error::WouldBlock:
        case Error::StorageServerCrashed:
        case Error::RemoteIo:
            return STATUS_IO_DEVICE_ERROR;
        case Error::Timeout:
            return STATUS_IO_TIMEOUT;
        case Error::Locked:
            return STATUS_SHARING_VIOLATION;
        case Error::UnknownNode:
        case Error::UnknownTarget:
            return STATUS_NETWORK_UNREACHABLE;
        case Error::NotOwner:
        case Error::PermissionDenied:
        case Error::FileAccessDenied:
            return STATUS_ACCESS_DENIED;
        case Error::AlreadyExists:
            return STATUS_OBJECT_NAME_COLLISION;
        case Error::NotFound:
            return STATUS_OBJECT_NAME_NOT_FOUND;
        case Error::InUse:
            return STATUS_SHARING_VIOLATION;
        case Error::ParentToSubdir:
            return STATUS_INVALID_PARAMETER;
        case Error::NotDirectory:
            return STATUS_NOT_A_DIRECTORY;
        case Error::NotEmpty:
            return STATUS_DIRECTORY_NOT_EMPTY;
        case Error::NoSpace:
            return STATUS_DISK_FULL;
        case Error::QuotaExceeded:
            return STATUS_QUOTA_EXCEEDED;
        case Error::TooBig:
            return STATUS_FILE_TOO_LARGE;
        case Error::InvalidArgument:
        case Error::AddressFault:
        case Error::Range:
            return STATUS_INVALID_PARAMETER;
        case Error::OutOfMemory:
            return STATUS_INSUFFICIENT_RESOURCES;
        case Error::NoData:
            return STATUS_END_OF_FILE;
        case Error::NotSupported:
        case Error::DynamicAttribsOutdated:
        case Error::InodeNotInlined:
        case Error::MetadataVersionMismatch:
            return STATUS_NOT_SUPPORTED;
        case Error::InodeLocked:
            return STATUS_FILE_LOCK_CONFLICT;
        case Error::UnknownPool:
            return STATUS_INVALID_PARAMETER;
        case Error::NameTooLong:
            return STATUS_NAME_TOO_LONG;
        case Error::Io:
        case Error::Internal:
        case Error::Unknown:
        case Error::ProtocolError:
            return STATUS_UNEXPECTED_IO_ERROR;
    }
    return STATUS_UNEXPECTED_IO_ERROR;
}


}  // namespace beegfs::filesystem
