#include "beegfs/common/identity_map.h"

#include <fstream>
#include <sstream>

namespace beegfs::common {
namespace {

std::string trim(std::string_view text) {
    size_t begin = 0;
    size_t end = text.size();
    while (begin < end && (text[begin] == ' ' || text[begin] == '\t' || text[begin] == '\r')) {
        ++begin;
    }
    while (end > begin &&
           (text[end - 1] == ' ' || text[end - 1] == '\t' || text[end - 1] == '\r')) {
        --end;
    }
    return std::string(text.substr(begin, end - begin));
}

std::string lower(std::string_view text) {
    std::string out(text);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

bool parse_u32(std::string_view text, uint32_t& out) {
    if (text.empty()) return false;
    uint64_t value = 0;
    for (char c : text) {
        if (c < '0' || c > '9') return false;
        value = value * 10 + static_cast<uint64_t>(c - '0');
        if (value > 0xFFFFFFFFull) return false;
    }
    out = static_cast<uint32_t>(value);
    return true;
}

bool parse_rule(std::string_view text, IdentityRule& rule) {
    const size_t first = text.find(':');
    const size_t second = first == std::string_view::npos ? std::string_view::npos
                                                          : text.find(':', first + 1);
    if (first == std::string_view::npos || second == std::string_view::npos) return false;
    if (!parse_u32(text.substr(0, first), rule.uid)) return false;
    if (!parse_u32(text.substr(first + 1, second - first - 1), rule.gid)) return false;
    std::string mode = lower(trim(text.substr(second + 1)));
    if (mode == "ro" || mode == "readonly" || mode == "read-only") {
        rule.read_only = true;
        return true;
    }
    if (mode == "rw" || mode == "readwrite" || mode == "read-write") {
        rule.read_only = false;
        return true;
    }
    return false;
}

}  // namespace

bool IdentityMap::load(const std::string& path, std::string& error) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        error = "cannot open identity map: " + path;
        return false;
    }
    std::ostringstream text;
    text << file.rdbuf();
    return load_text(text.str(), error);
}

bool IdentityMap::load_text(std::string_view text, std::string& error) {
    // Parse into locals: on error the map stays empty, as the header promises.
    entries_.clear();
    fallback_.reset();
    std::unordered_map<std::string, IdentityRule> entries;
    std::optional<IdentityRule> fallback;
    size_t line_number = 0;
    size_t start = 0;
    while (start <= text.size()) {
        const size_t newline = text.find('\n', start);
        const size_t end = newline == std::string_view::npos ? text.size() : newline;
        ++line_number;
        const std::string line = trim(text.substr(start, end - start));
        if (!line.empty() && line[0] != '#') {
            const size_t equals = line.find('=');
            if (equals == std::string::npos) {
                error = "identity map line " + std::to_string(line_number) + ": missing '='";
                return false;
            }
            const std::string match = trim(line.substr(0, equals));
            const std::string rule_text = trim(line.substr(equals + 1));
            IdentityRule rule;
            if (match.empty() || !parse_rule(rule_text, rule)) {
                error = "identity map line " + std::to_string(line_number) +
                        ": expected <account> = <uid>:<gid>:<rw|ro>";
                return false;
            }
            if (match == "*") {
                if (fallback) {
                    error = "identity map line " + std::to_string(line_number) +
                            ": duplicate '*' fallback";
                    return false;
                }
                fallback = rule;
            } else {
                const std::string key = lower(match);
                if (!entries.emplace(key, rule).second) {
                    error = "identity map line " + std::to_string(line_number) +
                            ": duplicate account '" + match + "'";
                    return false;
                }
            }
        }
        if (newline == std::string_view::npos) break;
        start = newline + 1;
    }
    if (entries.empty() && !fallback) {
        error = "identity map contains no rules";
        return false;
    }
    entries_ = std::move(entries);
    fallback_ = fallback;
    return true;
}

std::optional<IdentityRule> IdentityMap::lookup(std::string_view sid,
                                                std::string_view name) const {
    const std::string sid_key = lower(sid);
    if (!sid_key.empty()) {
        const auto it = entries_.find(sid_key);
        if (it != entries_.end()) return it->second;
    }
    const std::string name_key = lower(name);
    if (!name_key.empty()) {
        auto it = entries_.find(name_key);
        if (it != entries_.end()) return it->second;
        const size_t slash = name_key.find('\\');
        if (slash != std::string::npos) {
            it = entries_.find(name_key.substr(slash + 1));
            if (it != entries_.end()) return it->second;
        }
    }
    return fallback_;
}

}  // namespace beegfs::common
