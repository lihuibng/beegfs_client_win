#include "beegfs/common/identity_map.h"

#include <gtest/gtest.h>

#include <string>

using beegfs::common::IdentityMap;
using beegfs::common::IdentityRule;

TEST(IdentityMap, ParsesRulesAndFallback) {
    IdentityMap map;
    std::string error;
    ASSERT_TRUE(map.load_text(
        "# comment\n"
        "Administrator = 0:0:rw\n"
        "alice = 1001:1001:ro\n"
        "S-1-5-21-1 = 1002:1002:read-write\n"
        "* = 65534:65534:ro\n",
        error)) << error;

    const auto admin = map.lookup("", "Administrator");
    ASSERT_TRUE(admin.has_value());
    EXPECT_EQ(admin->uid, 0u);
    EXPECT_FALSE(admin->read_only);

    const auto alice = map.lookup("S-1-5-21-9", "CONTOSO\\alice");
    ASSERT_TRUE(alice.has_value());
    EXPECT_EQ(alice->uid, 1001u);
    EXPECT_TRUE(alice->read_only);

    const auto by_sid = map.lookup("s-1-5-21-1", "someone");
    ASSERT_TRUE(by_sid.has_value());
    EXPECT_EQ(by_sid->uid, 1002u);
    EXPECT_FALSE(by_sid->read_only);

    const auto fallback = map.lookup("S-1-5-21-77", "stranger");
    ASSERT_TRUE(fallback.has_value());
    EXPECT_EQ(fallback->uid, 65534u);
    EXPECT_TRUE(fallback->read_only);
}

TEST(IdentityMap, SidWinsOverName) {
    IdentityMap map;
    std::string error;
    ASSERT_TRUE(map.load_text("bob = 1:1:rw\nS-1-5-21-2 = 2:2:ro\n", error)) << error;
    const auto rule = map.lookup("S-1-5-21-2", "bob");
    ASSERT_TRUE(rule.has_value());
    EXPECT_EQ(rule->uid, 2u);
    EXPECT_TRUE(rule->read_only);
}

TEST(IdentityMap, NoMatchWithoutFallback) {
    IdentityMap map;
    std::string error;
    ASSERT_TRUE(map.load_text("alice = 1001:1001:rw\n", error)) << error;
    EXPECT_FALSE(map.lookup("S-1-5-21-9", "bob").has_value());
}

TEST(IdentityMap, RejectsMalformedRules) {
    IdentityMap map;
    std::string error;
    EXPECT_FALSE(map.load_text("alice 1001:1001:rw\n", error));
    EXPECT_FALSE(map.load_text("alice = 1001:1001\n", error));
    EXPECT_FALSE(map.load_text("alice = x:1:rw\n", error));
    EXPECT_FALSE(map.load_text("alice = 1:1:maybe\n", error));
    EXPECT_FALSE(map.load_text("alice = 1:1:rw\n* = 0:0:rw\n* = 1:1:ro\n", error));
    EXPECT_FALSE(map.load_text("# only comments\n", error));
    // A duplicate key must be rejected: silently keeping the first rule would defeat a
    // later revocation line (case-insensitive match).
    EXPECT_FALSE(map.load_text("Alice = 1001:1001:rw\nalice = 65534:65534:ro\n", error));
    // The map stays empty after a failed load.
    EXPECT_TRUE(map.empty());
    EXPECT_FALSE(map.lookup("", "alice").has_value());
}
