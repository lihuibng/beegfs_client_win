#include "beegfs/winfsp/config.h"

#include <gtest/gtest.h>

#include <string>

namespace {

using beegfs::winfsp::config::mountpoint_wstring;
using beegfs::winfsp::config::parse_port;
using beegfs::winfsp::config::parse_service_config;
using beegfs::winfsp::config::parse_u32;
using beegfs::winfsp::config::ServiceConfig;
using beegfs::winfsp::config::valid_create_chunk;

TEST(MountConfig, SpacedKeysCrlfAndBom) {
    const std::string text =
        "\xEF\xBB\xBFmount = X:\r\n"
        "host = 10.0.0.1\r\n"
        "# a comment without an equals sign\r\n"
        "\r\n"
        "port = 8010\r\n";
    ServiceConfig config;
    std::string error;
    ASSERT_TRUE(parse_service_config(text, config, error)) << error;
    EXPECT_EQ(config.mountpoint, "X:");
    EXPECT_EQ(config.host, "10.0.0.1");
    EXPECT_EQ(config.port, 8010u);
}

TEST(MountConfig, PortDefaultsWhenAbsentAndLaterKeyWins) {
    ServiceConfig config;
    std::string error;
    ASSERT_TRUE(parse_service_config("mount=X:\nhost=a\nhost=b\n", config, error)) << error;
    EXPECT_EQ(config.host, "b");
    EXPECT_EQ(config.port, 8008u);
}

TEST(MountConfig, UnknownKeysAreIgnored) {
    ServiceConfig config;
    std::string error;
    ASSERT_TRUE(
        parse_service_config("mount=X:\nhost=a\nnote=value\n", config, error)) << error;
    EXPECT_EQ(config.mountpoint, "X:");
}

TEST(MountConfig, MissingRequiredKeysFail) {
    ServiceConfig config;
    std::string error;
    EXPECT_FALSE(parse_service_config("host=a\n", config, error));
    EXPECT_FALSE(error.empty());
    EXPECT_FALSE(parse_service_config("mount=X:\n", config, error));
    EXPECT_FALSE(error.empty());
}

TEST(MountConfig, InvalidPortsAreRejected) {
    for (const char* value : {"", "8008junk", "0", "65536", "-1", "0x10", "1 2", "123456"}) {
        uint32_t port = 8008;
        EXPECT_FALSE(parse_port(value, port)) << value;
        ServiceConfig config;
        std::string error;
        const std::string text = std::string("mount=X:\nhost=a\nport=") + value + "\n";
        EXPECT_FALSE(parse_service_config(text, config, error)) << value;
    }
    uint32_t port = 0;
    EXPECT_TRUE(parse_port("8010", port));
    EXPECT_EQ(port, 8010u);
    // parse_service_config trims the value before calling parse_port.
    ServiceConfig trimmed;
    std::string error;
    ASSERT_TRUE(parse_service_config("mount=X:\nhost=a\nport = 8010 \n", trimmed, error))
        << error;
    EXPECT_EQ(trimmed.port, 8010u);
}

TEST(MountConfig, StrictU32AndCreateChunk) {
    for (const char* bad : {"", "abc", "-1", "+1", "0x10", " 1", "1 ", "4294967296", "12345678901"}) {
        uint32_t value = 7;
        EXPECT_FALSE(parse_u32(bad, value)) << bad;
    }
    uint32_t value = 7;
    EXPECT_TRUE(parse_u32("0", value));
    EXPECT_EQ(value, 0u);
    EXPECT_TRUE(parse_u32("4294967295", value));
    EXPECT_EQ(value, 4294967295u);

    EXPECT_TRUE(valid_create_chunk(0));
    EXPECT_FALSE(valid_create_chunk(4096));
    EXPECT_FALSE(valid_create_chunk(65535));
    EXPECT_TRUE(valid_create_chunk(65536));
    EXPECT_TRUE(valid_create_chunk(4u << 20));
}

TEST(MountConfig, MountPointMustBeValidUtf8) {
    std::wstring wide;
    EXPECT_TRUE(mountpoint_wstring("X:", wide));
    EXPECT_EQ(wide, L"X:");
    EXPECT_TRUE(mountpoint_wstring("X:\\mnt\xE4\xB8\xAD", wide));
    EXPECT_FALSE(wide.empty());
    EXPECT_FALSE(mountpoint_wstring("\xFF", wide));
    EXPECT_FALSE(mountpoint_wstring("", wide));
    EXPECT_FALSE(mountpoint_wstring("X:\xC0\xAF", wide));  // overlong encoding
}

}  // namespace
