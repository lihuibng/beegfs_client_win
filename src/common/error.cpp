#include "beegfs/common/error.h"

namespace beegfs {

const char* to_string(Error error) {
    switch (error) {
        case Error::Ok: return "ok";
        case Error::Internal: return "internal";
        case Error::Interrupted: return "interrupted";
        case Error::Communication: return "communication";
        case Error::Timeout: return "timeout";
        case Error::UnknownNode: return "unknown node";
        case Error::NotOwner: return "not owner";
        case Error::AlreadyExists: return "already exists";
        case Error::NotFound: return "not found";
        case Error::InUse: return "in use";
        case Error::DynamicAttribsOutdated: return "dynamic attributes outdated";
        case Error::ParentToSubdir: return "parent is a subdirectory";
        case Error::NotDirectory: return "not a directory";
        case Error::NotEmpty: return "not empty";
        case Error::NoSpace: return "no space";
        case Error::UnknownTarget: return "unknown target";
        case Error::WouldBlock: return "would block";
        case Error::InodeNotInlined: return "inode not inlined";
        case Error::Io: return "I/O error";
        case Error::TooBig: return "too big";
        case Error::InvalidArgument: return "invalid argument";
        case Error::AddressFault: return "address fault";
        case Error::Again: return "try again";
        case Error::StorageServerCrashed: return "storage server crashed";
        case Error::PermissionDenied: return "permission denied";
        case Error::QuotaExceeded: return "quota exceeded";
        case Error::OutOfMemory: return "out of memory";
        case Error::Range: return "range";
        case Error::NoData: return "no data";
        case Error::NotSupported: return "not supported";
        case Error::UnknownPool: return "unknown storage pool";
        case Error::MetadataVersionMismatch: return "metadata version mismatch";
        case Error::InodeLocked: return "inode locked";
        case Error::FileAccessDenied: return "file access denied";
        case Error::RemoteIo: return "remote I/O error";
        case Error::ConnectionFailed: return "connection failed";
        case Error::ProtocolError: return "protocol error";
        case Error::NameTooLong: return "name too long";
        case Error::Unknown: return "unknown error";
        case Error::Locked: return "locked by another client";
    }
    return "unknown error";
}

Error from_fhgfs_ops_err(int32_t code) {
    // Values from 3rd/beegfs/common/source/common/storage/StorageErrors.h.
    switch (code) {
        case 0: return Error::Ok;                       // SUCCESS
        case 1: return Error::Internal;                 // INTERNAL
        case 2: return Error::Interrupted;              // INTERRUPTED
        case 3: return Error::Communication;            // COMMUNICATION
        case 4: return Error::Timeout;                  // COMMTIMEDOUT
        case 5: return Error::UnknownNode;              // UNKNOWNNODE
        case 6: return Error::NotOwner;                 // NOTOWNER
        case 7: return Error::AlreadyExists;            // EXISTS
        case 8: return Error::NotFound;                 // PATHNOTEXISTS
        case 9: return Error::InUse;                    // INUSE
        case 10: return Error::DynamicAttribsOutdated;  // DYNAMICATTRIBSOUTDATED
        case 11: return Error::ParentToSubdir;          // PARENTTOSUBDIR
        case 12: return Error::NotDirectory;            // NOTADIR
        case 13: return Error::NotEmpty;                // NOTEMPTY
        case 14: return Error::NoSpace;                 // NOSPACE
        case 15: return Error::UnknownTarget;           // UNKNOWNTARGET
        case 16: return Error::WouldBlock;              // WOULDBLOCK
        case 17: return Error::InodeNotInlined;         // INODENOTINLINED
        case 18: return Error::Io;                      // SAVEERROR
        case 19: return Error::TooBig;                  // TOOBIG
        case 20: return Error::InvalidArgument;         // INVAL
        case 21: return Error::AddressFault;            // ADDRESSFAULT
        case 22: return Error::Again;                   // AGAIN
        case 23: return Error::StorageServerCrashed;    // STORAGE_SRV_CRASHED
        case 24: return Error::PermissionDenied;        // PERM
        case 25: return Error::QuotaExceeded;           // DQUOT
        case 26: return Error::OutOfMemory;             // OUTOFMEM
        case 27: return Error::Range;                   // RANGE
        case 28: return Error::NoData;                  // NODATA
        case 29: return Error::NotSupported;            // NOTSUPP
        case 30: return Error::UnknownPool;             // UNKNOWNPOOL
        case 31: return Error::MetadataVersionMismatch; // METAVERSIONMISMATCH
        case 32: return Error::InodeLocked;             // INODELOCKED
        case 33: return Error::FileAccessDenied;        // FILEACCESS_DENIED
        case 34: return Error::RemoteIo;                // REMOTEIO
        default: return Error::Unknown;
    }
}

}  // namespace beegfs
