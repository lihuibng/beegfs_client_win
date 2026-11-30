#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace beegfs::common {

// One line of identity.conf: a Windows account (SID, user name, DOMAIN\user or "*")
// mapped to a BeeGFS UID/GID and read-only or read-write access.
struct IdentityRule {
    uint32_t uid = 0;
    uint32_t gid = 0;
    bool read_only = false;
};

// Parses and matches the per-user identity map. The file format is:
//   # comment
//   Administrator = 0:0:rw
//   1001 = 1001:1001:rw
//   S-1-5-21-... = 1002:1002:ro
//   * = 65534:65534:ro
// `*` is the fallback used when no other line matches.
class IdentityMap {
  public:
    // Returns false on I/O or syntax error; the map is left empty on error.
    bool load(const std::string& path, std::string& error);
    bool load_text(std::string_view text, std::string& error);

    // `sid` is the string form of the token user SID; `name` may be "DOMAIN\user" or
    // just "user". Either can be empty. Matching is case-insensitive. A SID match wins
    // over a name match; the fallback is used when neither matches.
    std::optional<IdentityRule> lookup(std::string_view sid, std::string_view name) const;
    bool empty() const { return entries_.empty() && !fallback_.has_value(); }

  private:
    std::unordered_map<std::string, IdentityRule> entries_;  // key: lower-case account
    std::optional<IdentityRule> fallback_;
};

}  // namespace beegfs::common
