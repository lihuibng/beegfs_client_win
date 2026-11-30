#include "beegfs/common/error.h"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <string>

namespace {

using beegfs::Error;
using beegfs::from_fhgfs_ops_err;
using beegfs::to_string;

constexpr std::array<Error, 35> kExpected = {
    Error::Ok,
    Error::Internal,
    Error::Interrupted,
    Error::Communication,
    Error::Timeout,
    Error::UnknownNode,
    Error::NotOwner,
    Error::AlreadyExists,
    Error::NotFound,
    Error::InUse,
    Error::DynamicAttribsOutdated,
    Error::ParentToSubdir,
    Error::NotDirectory,
    Error::NotEmpty,
    Error::NoSpace,
    Error::UnknownTarget,
    Error::WouldBlock,
    Error::InodeNotInlined,
    Error::Io,
    Error::TooBig,
    Error::InvalidArgument,
    Error::AddressFault,
    Error::Again,
    Error::StorageServerCrashed,
    Error::PermissionDenied,
    Error::QuotaExceeded,
    Error::OutOfMemory,
    Error::Range,
    Error::NoData,
    Error::NotSupported,
    Error::UnknownPool,
    Error::MetadataVersionMismatch,
    Error::InodeLocked,
    Error::FileAccessDenied,
    Error::RemoteIo,
};

static_assert(static_cast<int>(Error::Ok) == 0);

}  // namespace

TEST(Error, AllFhgfsOpsErrValues) {
    for (int code = 0; code < static_cast<int>(kExpected.size()); ++code) {
        EXPECT_EQ(from_fhgfs_ops_err(code), kExpected[static_cast<size_t>(code)])
            << "code=" << code;
    }
}

TEST(Error, UnknownFhgfsOpsErrValues) {
    EXPECT_EQ(from_fhgfs_ops_err(-1), Error::Unknown);  // DUMMY_DONTUSEME
    EXPECT_EQ(from_fhgfs_ops_err(35), Error::Unknown);
    EXPECT_EQ(from_fhgfs_ops_err(1000), Error::Unknown);
    EXPECT_EQ(from_fhgfs_ops_err(INT32_MIN), Error::Unknown);
    EXPECT_EQ(from_fhgfs_ops_err(INT32_MAX), Error::Unknown);
}

TEST(Error, ToStringAllEnumerators) {
    for (int value = 0; value <= static_cast<int>(Error::Unknown); ++value) {
        const char* text = to_string(static_cast<Error>(value));
        ASSERT_NE(text, nullptr) << "value=" << value;
        EXPECT_NE(std::string(text), "") << "value=" << value;
    }
    EXPECT_STREQ(to_string(static_cast<Error>(-1)), "unknown error");
}

TEST(Error, KnownStrings) {
    EXPECT_STREQ(to_string(Error::Ok), "ok");
    EXPECT_STREQ(to_string(Error::NotFound), "not found");
    EXPECT_STREQ(to_string(Error::PermissionDenied), "permission denied");
    EXPECT_STREQ(to_string(Error::NoSpace), "no space");
    EXPECT_STREQ(to_string(Error::RemoteIo), "remote I/O error");
}
