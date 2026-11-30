// Minimal BeeMsg probe: GetNodes against a real BeeGFS 8.4 mgmtd.
// Wire definitions: 3rd/beegfs-rust/shared/src/bee_msg/node.rs and shared/src/bee_serde.rs,
// 3rd/beegfs/common/source/common/net/message/NetMessageTypes.h (IDs 1017/1018/4007).

#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "bcrypt.lib")

namespace {

constexpr uint64_t kMsgPrefix = 0x4247465300000000ull;
constexpr uint16_t kGetNodes = 1017;
constexpr uint16_t kGetNodesResp = 1018;
constexpr uint16_t kGetTargetMappings = 1025;
constexpr uint16_t kGetTargetMappingsResp = 1026;
constexpr uint16_t kListDirFromOffset = 2029;
constexpr uint16_t kListDirFromOffsetResp = 2030;
constexpr uint16_t kOpenFile = 3001;
constexpr uint16_t kOpenFileResp = 3002;
constexpr uint16_t kReadLocalFileV2 = 3019;
constexpr uint16_t kGetEntryInfo = 2045;
constexpr uint16_t kGetEntryInfoResp = 2046;
constexpr uint16_t kLookupIntent = 2059;
constexpr uint16_t kLookupIntentResp = 2060;
constexpr uint16_t kGetHighResStats = 2051;
constexpr uint16_t kGetHighResStatsResp = 2052;
constexpr uint16_t kAuthenticateChannel = 4007;
constexpr size_t kHeaderLen = 40;

void put8(std::vector<uint8_t>& b, uint8_t v) { b.push_back(v); }
void put16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(uint8_t(v)); b.push_back(uint8_t(v >> 8));
}
void put32(std::vector<uint8_t>& b, uint32_t v) {
    for (int i = 0; i < 4; ++i) b.push_back(uint8_t(v >> (8 * i)));
}
void put64(std::vector<uint8_t>& b, uint64_t v) {
    for (int i = 0; i < 8; ++i) b.push_back(uint8_t(v >> (8 * i)));
}

std::vector<uint8_t> makeHeader(uint16_t msgId, uint32_t bodyLen, uint16_t featureFlags = 0) {
    std::vector<uint8_t> h;
    h.reserve(kHeaderLen);
    put32(h, uint32_t(kHeaderLen + bodyLen));  // MsgLen includes the header
    put16(h, featureFlags);
    put8(h, 0);   // compat feature flags
    put8(h, 0);   // msg flags
    put64(h, kMsgPrefix);
    put16(h, msgId);
    put16(h, 0);  // target id
    put32(h, 0);  // user id
    put64(h, 0);  // seq
    put64(h, 0);  // seq done
    return h;
}

struct Reader {
    const uint8_t* p;
    size_t n;
    size_t off = 0;
    bool ok = true;

    bool need(size_t k) { if (off + k > n) ok = false; return ok; }
    uint8_t u8() { if (!need(1)) return 0; return p[off++]; }
    uint16_t u16() { if (!need(2)) return 0; uint16_t v = p[off] | (p[off + 1] << 8); off += 2; return v; }
    uint32_t u32() {
        if (!need(4)) return 0;
        uint32_t v = uint32_t(p[off]) | (uint32_t(p[off + 1]) << 8) |
                     (uint32_t(p[off + 2]) << 16) | (uint32_t(p[off + 3]) << 24);
        off += 4;
        return v;
    }
    uint64_t u64() { uint64_t lo = u32(); uint64_t hi = u32(); return lo | (hi << 32); }
    int64_t i64() { return int64_t(u64()); }
    void skip(size_t k) { if (need(k)) off += k; }
    std::string cstr() {
        uint32_t len = u32();
        if (!need(len) || !need(1)) return {};
        std::string s(reinterpret_cast<const char*>(p + off), len);
        off += len;
        uint8_t term = u8();
        if (term != 0) ok = false;
        return s;
    }
    std::string rawCStr() {
        std::string s;
        while (off < n && p[off] != 0) s.push_back(char(p[off++]));
        if (off >= n) { ok = false; return s; }
        ++off;
        return s;
    }
    // BeeGFS stringAlign4: u32 len, bytes, NUL, then pad the whole field to 4.
    std::string string4() {
        size_t start = off;
        uint32_t len = u32();
        if (!need(len) || !need(1)) return {};
        std::string s(reinterpret_cast<const char*>(p + off), len);
        off += len;
        if (u8() != 0) ok = false;
        size_t field = off - start;
        skip((4 - field % 4) % 4);
        return s;
    }
};

bool sendAll(SOCKET s, const std::vector<uint8_t>& b) {
    size_t sent = 0;
    while (sent < b.size()) {
        int rc = send(s, reinterpret_cast<const char*>(b.data() + sent),
                      int(b.size() - sent), 0);
        if (rc <= 0) return false;
        sent += size_t(rc);
    }
    return true;
}

bool recvAll(SOCKET s, uint8_t* p, size_t n) {
    size_t got = 0;
    while (got < n) {
        int rc = recv(s, reinterpret_cast<char*>(p + got), int(n - got), 0);
        if (rc <= 0) return false;
        got += size_t(rc);
    }
    return true;
}

bool sha256Prefix8(const char* path, uint64_t& out) {
    FILE* f = std::fopen(path, "rb");
    if (!f) return false;
    std::vector<uint8_t> data;
    uint8_t buf[4096];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) data.insert(data.end(), buf, buf + n);
    std::fclose(f);

    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0)))
        return false;
    if (!BCRYPT_SUCCESS(BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0))) {
        BCryptCloseAlgorithmProvider(alg, 0);
        return false;
    }
    uint8_t digest[32];
    bool ok = BCRYPT_SUCCESS(BCryptHashData(hash, data.data(), ULONG(data.size()), 0)) &&
              BCRYPT_SUCCESS(BCryptFinishHash(hash, digest, sizeof digest, 0));
    BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(alg, 0);
    if (!ok) return false;
    out = 0;
    for (int i = 7; i >= 0; --i) out = (out << 8) | digest[i];  // little-endian u64
    return true;
}

const char* typeName(uint8_t t) {
    switch (t) {
        case 1: return "meta";
        case 2: return "storage";
        case 3: return "client";
        case 4: return "mgmtd";
        default: return "unknown";
    }
}

bool parseNode(Reader& r) {
    std::string alias = r.cstr();
    uint32_t nicTotalSize = r.u32();
    uint32_t nicCount = r.u32();
    (void)nicTotalSize;
    std::string nics;
    for (uint32_t i = 0; i < nicCount && r.ok; ++i) {
        uint8_t proto = r.u8();
        char addr[64] = "?";
        if (proto == 4) {
            uint32_t a = r.u32();
            in_addr in{};
            in.s_addr = a;
            inet_ntop(AF_INET, &in, addr, sizeof addr);
        } else if (proto == 6) {
            uint8_t a[16];
            for (int k = 0; k < 16 && r.ok; ++k) a[k] = r.u8();
            in6_addr in{};
            std::memcpy(&in, a, 16);
            inet_ntop(AF_INET6, &in, addr, sizeof addr);
        } else {
            r.ok = false;
            return false;
        }
        uint8_t name[16] = {};
        for (int k = 0; k < 15; ++k) name[k] = r.u8();
        r.u8();              // 16th name byte, ignored
        uint8_t nicType = r.u8();
        r.skip(2);           // padding
        if (!nics.empty()) nics += ", ";
        nics += std::string(reinterpret_cast<char*>(name)) + "=" + addr +
                "(type " + std::to_string(nicType) + ")";
    }
    uint32_t numId = r.u32();
    uint16_t port = r.u16();
    r.u16();                 // unused tcp port
    uint8_t nodeType = r.u8();
    if (!r.ok) return false;
    std::printf("  %-24s id=%-4u port=%-6u type=%-8s nics=[%s]\n",
                alias.c_str(), numId, port, typeName(nodeType), nics.c_str());
    return true;
}

void putString4(std::vector<uint8_t>& b, const char* s) {
    // BeeGFS pads the whole string field (len + bytes + NUL) to a 4-byte multiple
    // after writing it, not before the length field.
    size_t start = b.size();
    uint32_t len = uint32_t(std::strlen(s));
    put32(b, len);
    b.insert(b.end(), s, s + len);
    b.push_back(0);
    while ((b.size() - start) % 4 != 0) b.push_back(0);
}

void appendEntryInfo(std::vector<uint8_t>& b, uint32_t ownerNode, const char* parentId,
                     const char* entryId, const char* fileName, uint32_t entryType,
                     int32_t featureFlags = 0) {
    put32(b, entryType);
    put32(b, uint32_t(featureFlags));
    putString4(b, parentId);
    putString4(b, entryId);
    putString4(b, fileName);
    put32(b, ownerNode);
    put16(b, 0);  // padding
}

bool recvMessage(SOCKET s, uint16_t& msgId, std::vector<uint8_t>& body) {
    uint8_t hdr[kHeaderLen];
    if (!recvAll(s, hdr, sizeof hdr)) return false;
    Reader hr{hdr, sizeof hdr};
    uint32_t msgLen = hr.u32();
    hr.u16();
    hr.u8();
    hr.u8();
    uint64_t prefix = hr.u64();
    msgId = hr.u16();
    if (prefix != kMsgPrefix || msgLen < kHeaderLen || msgLen > 64u * 1024u * 1024u)
        return false;
    body.resize(msgLen - kHeaderLen);
    return body.empty() || recvAll(s, body.data(), body.size());
}

// BeeSerde list: u32 totalLen (including itself), u32 count, then elements.
bool readListHeader(Reader& r, uint32_t& count, size_t& end) {
    size_t start = r.off;
    uint32_t total = r.u32();
    if (!r.ok || total < 4 || start + total > r.n) return false;
    end = start + total;
    count = r.u32();
    return r.ok;
}

bool readI64List(Reader& r, std::vector<int64_t>& out) {
    uint32_t count = 0;
    size_t end = 0;
    if (!readListHeader(r, count, end)) return false;
    for (uint32_t i = 0; i < count && r.ok; ++i) out.push_back(r.i64());
    return r.ok && r.off == end;
}

bool readU8List(Reader& r, std::vector<uint8_t>& out) {
    uint32_t count = 0;
    size_t end = 0;
    if (!readListHeader(r, count, end)) return false;
    for (uint32_t i = 0; i < count && r.ok; ++i) out.push_back(r.u8());
    return r.ok && r.off == end;
}

bool readStringList(Reader& r, std::vector<std::string>& out) {
    uint32_t count = 0;
    size_t end = 0;
    if (!readListHeader(r, count, end)) return false;
    for (uint32_t i = 0; i < count && r.ok; ++i) out.push_back(r.rawCStr());
    return r.ok && r.off == end;
}

bool readU16List(Reader& r, std::vector<uint16_t>& out) {
    uint32_t count = 0;
    size_t end = 0;
    if (!readListHeader(r, count, end)) return false;
    for (uint32_t i = 0; i < count && r.ok; ++i) out.push_back(r.u16());
    return r.ok && r.off == end;
}

struct EntryInfoOut {
    uint32_t entryType = 0;
    int32_t featureFlags = 0;
    std::string parentId;
    std::string entryId;
    std::string name;
    uint32_t owner = 0;
};

EntryInfoOut readEntryInfo(Reader& r) {
    EntryInfoOut e;
    e.entryType = r.u32();
    e.featureFlags = int32_t(r.u32());
    e.parentId = r.string4();
    e.entryId = r.string4();
    e.name = r.string4();
    e.owner = r.u32();
    r.u16();  // padding
    return e;
}

void printEntryInfo(const EntryInfoOut& e) {
    std::printf("  entryType=%u owner=%u parentId=%s entryId=%s name=%s featureFlags=%d\n",
                e.entryType, e.owner, e.parentId.c_str(), e.entryId.c_str(), e.name.c_str(),
                e.featureFlags);
}

}  // namespace

int main(int argc, char** argv) {
    const char* host = "192.0.2.10";
    const char* port = "8008";
    const char* authFile = nullptr;
    uint32_t nodeType = 1;  // meta
    const char* listId = nullptr;
    const char* entryId = "";
    const char* parentId = "";
    const char* name = "";
    const char* fileHandle = "";
    const char* origParent = "";
    uint32_t owner = 1;
    uint32_t clientId = 1000;
    uint32_t pathFlags = 0;
    uint32_t origUid = 0;
    uint32_t targetId = 1;
    uint64_t readOffset = 0;
    uint64_t readCount = 64;
    uint32_t entryType = 1;  // DIRECTORY
    bool dots = false;
    bool lookup = false;
    bool info = false;
    bool open = false;
    bool read = false;
    bool highRes = false;
    bool targets = false;
    bool portSet = false;
    uint32_t limit = 100;

    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--host") && i + 1 < argc) host = argv[++i];
        else if (!std::strcmp(argv[i], "--port") && i + 1 < argc) { port = argv[++i]; portSet = true; }
        else if (!std::strcmp(argv[i], "--auth-file") && i + 1 < argc) authFile = argv[++i];
        else if (!std::strcmp(argv[i], "--limit") && i + 1 < argc) limit = uint32_t(std::atoi(argv[++i]));
        else if (!std::strcmp(argv[i], "--list-root")) listId = "root";
        else if (!std::strcmp(argv[i], "--list-id") && i + 1 < argc) listId = argv[++i];
        else if (!std::strcmp(argv[i], "--entry-id") && i + 1 < argc) entryId = argv[++i];
        else if (!std::strcmp(argv[i], "--parent-id") && i + 1 < argc) parentId = argv[++i];
        else if (!std::strcmp(argv[i], "--name") && i + 1 < argc) name = argv[++i];
        else if (!std::strcmp(argv[i], "--file-handle") && i + 1 < argc) fileHandle = argv[++i];
        else if (!std::strcmp(argv[i], "--orig-parent") && i + 1 < argc) origParent = argv[++i];
        else if (!std::strcmp(argv[i], "--client-id") && i + 1 < argc) clientId = uint32_t(std::atoi(argv[++i]));
        else if (!std::strcmp(argv[i], "--path-flags") && i + 1 < argc) pathFlags = uint32_t(std::atoi(argv[++i]));
        else if (!std::strcmp(argv[i], "--orig-uid") && i + 1 < argc) origUid = uint32_t(std::atoi(argv[++i]));
        else if (!std::strcmp(argv[i], "--target") && i + 1 < argc) targetId = uint32_t(std::atoi(argv[++i]));
        else if (!std::strcmp(argv[i], "--offset") && i + 1 < argc) readOffset = uint64_t(std::strtoull(argv[++i], nullptr, 0));
        else if (!std::strcmp(argv[i], "--count") && i + 1 < argc) readCount = uint64_t(std::strtoull(argv[++i], nullptr, 0));
        else if (!std::strcmp(argv[i], "--owner") && i + 1 < argc) owner = uint32_t(std::atoi(argv[++i]));
        else if (!std::strcmp(argv[i], "--entry-type") && i + 1 < argc) {
            const char* t = argv[++i];
            if (!std::strcmp(t, "dir")) entryType = 1;
            else if (!std::strcmp(t, "file")) entryType = 2;
            else if (!std::strcmp(t, "symlink")) entryType = 3;
            else { std::fprintf(stderr, "bad --entry-type %s\n", t); return 2; }
        }
        else if (!std::strcmp(argv[i], "--dots")) dots = true;
        else if (!std::strcmp(argv[i], "--root-info")) { info = true; entryId = "root"; }
        else if (!std::strcmp(argv[i], "--info")) info = true;
        else if (!std::strcmp(argv[i], "--lookup")) lookup = true;
        else if (!std::strcmp(argv[i], "--open")) open = true;
        else if (!std::strcmp(argv[i], "--read")) read = true;
        else if (!std::strcmp(argv[i], "--highres")) highRes = true;
        else if (!std::strcmp(argv[i], "--targets")) targets = true;
        else if (!std::strcmp(argv[i], "--type") && i + 1 < argc) {
            const char* t = argv[++i];
            if (!std::strcmp(t, "meta")) nodeType = 1;
            else if (!std::strcmp(t, "storage")) nodeType = 2;
            else if (!std::strcmp(t, "client")) nodeType = 3;
            else if (!std::strcmp(t, "mgmt")) nodeType = 4;
            else { std::fprintf(stderr, "bad --type %s\n", t); return 2; }
        } else {
            std::fprintf(stderr,
                "usage: probe [--host H] [--port P] [--type meta|storage|client|mgmt] "
                "[--list-root] [--limit N] [--auth-file PATH]\n");
            return 2;
        }
    }
    if ((listId || info || lookup || open || highRes) && !portSet) port = "8005";  // metadata
    if (read && !portSet) port = "8003";                                          // storage

    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        std::fprintf(stderr, "WSAStartup failed: %d\n", WSAGetLastError());
        return 1;
    }

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    if (getaddrinfo(host, port, &hints, &res) != 0 || !res) {
        std::fprintf(stderr, "getaddrinfo(%s:%s) failed\n", host, port);
        WSACleanup();
        return 1;
    }

    SOCKET s = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (s == INVALID_SOCKET) {
        std::fprintf(stderr, "socket failed: %d\n", WSAGetLastError());
        freeaddrinfo(res);
        WSACleanup();
        return 1;
    }
    if (connect(s, res->ai_addr, int(res->ai_addrlen)) != 0) {
        std::fprintf(stderr, "connect(%s:%s) failed: %d\n", host, port, WSAGetLastError());
        closesocket(s);
        freeaddrinfo(res);
        WSACleanup();
        return 1;
    }
    freeaddrinfo(res);

    DWORD timeoutMs = 5000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs),
               sizeof timeoutMs);

    if (authFile) {
        uint64_t secret = 0;
        if (!sha256Prefix8(authFile, secret)) {
            std::fprintf(stderr, "cannot hash auth file %s\n", authFile);
            closesocket(s);
            WSACleanup();
            return 1;
        }
        std::vector<uint8_t> body;
        put64(body, secret);
        std::vector<uint8_t> msg = makeHeader(kAuthenticateChannel, uint32_t(body.size()));
        msg.insert(msg.end(), body.begin(), body.end());
        if (!sendAll(s, msg)) {
            std::fprintf(stderr, "sending AuthenticateChannel failed\n");
            closesocket(s);
            WSACleanup();
            return 1;
        }
        std::printf("sent AuthenticateChannel (secret %016llx)\n",
                    static_cast<unsigned long long>(secret));
    }

    std::vector<uint8_t> body;
    uint16_t expectedId;
    uint16_t reqId;
    if (listId) {
        put64(body, 0);                 // serverOffset
        put32(body, limit);             // dirListLimit (entry count in legacy mode)
        appendEntryInfo(body, owner, parentId, listId, "", 1 /* DIRECTORY */);
        put8(body, dots ? 0 : 1);       // filterDots
        reqId = kListDirFromOffset;
        expectedId = kListDirFromOffsetResp;
    } else if (lookup) {
        put32(body, 0);                 // intentFlags: plain lookup
        appendEntryInfo(body, owner, parentId, entryId, "", entryType);
        putString4(body, name);         // entryName
        reqId = kLookupIntent;
        expectedId = kLookupIntentResp;
    } else if (open) {
        put32(body, clientId);          // clientNumID / session ID
        put32(body, 1);                 // OPENFILE_ACCESS_READ
        appendEntryInfo(body, owner, parentId, entryId, name, entryType);
        reqId = kOpenFile;
        expectedId = kOpenFileResp;
    } else if (read) {
        put64(body, readOffset);
        put64(body, readCount);
        put32(body, 1);                 // OPENFILE_ACCESS_READ
        putString4(body, fileHandle);   // rawString align 4
        put32(body, clientId);
        put32(body, pathFlags);         // PathInfo.flags
        if (pathFlags & 1) {
            put32(body, origUid);
            putString4(body, origParent);
        }
        put16(body, uint16_t(targetId));
        reqId = kReadLocalFileV2;
        expectedId = 0;                 // raw length-prefixed stream, no BeeMsg header
    } else if (highRes) {
        put64(body, 0);                 // lastStatsTimeMS
        reqId = kGetHighResStats;
        expectedId = kGetHighResStatsResp;
    } else if (targets) {
        reqId = kGetTargetMappings;
        expectedId = kGetTargetMappingsResp;
    } else {
        put32(body, nodeType);
        reqId = kGetNodes;
        expectedId = kGetNodesResp;
    }
    std::vector<uint8_t> req = makeHeader(reqId, uint32_t(body.size()));
    req.insert(req.end(), body.begin(), body.end());
    if (!sendAll(s, req)) {
        std::fprintf(stderr, "sending msg %u failed: %d\n", reqId, WSAGetLastError());
        closesocket(s);
        WSACleanup();
        return 1;
    }
    std::printf("sent msg %u to %s:%s\n", reqId, host, port);

    if (read) {
        uint64_t total = 0;
        for (;;) {
            uint8_t lb[8];
            if (!recvAll(s, lb, 8)) {
                std::fprintf(stderr, "short read length prefix\n");
                closesocket(s);
                WSACleanup();
                return 1;
            }
            Reader lr{lb, 8};
            int64_t len = lr.i64();
            if (len == 0) {
                break;
            }
            if (len < 0) {
                std::fprintf(stderr, "storage error %lld\n", static_cast<long long>(len));
                closesocket(s);
                WSACleanup();
                return 1;
            }
            if (len > 64 * 1024 * 1024) {
                std::fprintf(stderr, "absurd read chunk %lld\n", static_cast<long long>(len));
                closesocket(s);
                WSACleanup();
                return 1;
            }
            std::vector<uint8_t> data;
            data.resize(static_cast<size_t>(len));
            if (!recvAll(s, data.data(), data.size())) {
                std::fprintf(stderr, "short read data\n");
                closesocket(s);
                WSACleanup();
                return 1;
            }
            total += data.size();
            std::printf("chunk %zu bytes: ", data.size());
            for (uint8_t b : data) {
                if (b >= 32 && b < 127) std::printf("%c", b);
                else std::printf("\\x%02x", b);
            }
            std::printf("\n");
        }
        std::printf("read total %llu bytes\n", static_cast<unsigned long long>(total));
        closesocket(s);
        WSACleanup();
        return 0;
    }

    uint16_t msgId = 0;
    std::vector<uint8_t> respBody;
    bool got = recvMessage(s, msgId, respBody);
    closesocket(s);
    WSACleanup();
    if (!got) {
        std::fprintf(stderr, "no valid response (timeout/close; auth may be required)\n");
        return 1;
    }
    if (msgId != expectedId) {
        std::fprintf(stderr, "unexpected response msg id %u (expected %u)\n", msgId, expectedId);
        return 1;
    }

    Reader r{respBody.data(), respBody.size()};
    if (listId) {
        int64_t newOffset = r.i64();
        std::vector<int64_t> offsets;
        bool offsetsOk = readI64List(r, offsets);
        int32_t result = int32_t(r.u32());
        std::vector<uint8_t> types;
        std::vector<std::string> ids, names;
        bool ok = offsetsOk && readU8List(r, types) && readStringList(r, ids) &&
                  readStringList(r, names);
        std::printf("ListDirFromOffsetResp: result=%d newOffset=%lld entries=%zu\n",
                    result, static_cast<long long>(newOffset), names.size());
        for (size_t i = 0; ok && i < names.size(); ++i) {
            std::printf("  [%zu] type=%u name=%s id=%s offset=%lld\n", i,
                        i < types.size() ? types[i] : 0, names[i].c_str(),
                        i < ids.size() ? ids[i].c_str() : "?",
                        i < offsets.size() ? static_cast<long long>(offsets[i]) : 0LL);
        }
        if (!ok || !r.ok) {
            std::fprintf(stderr, "response parse failed at byte offset %zu of %zu\n",
                         r.off, r.n);
            return 1;
        }
        return 0;
    }

    if (open) {
        int32_t result = int32_t(r.u32());
        std::string handle = r.string4();
        int32_t pflags = int32_t(r.u32());
        uint32_t puid = 0;
        std::string pparent;
        if (pflags & 1) {
            puid = r.u32();
            pparent = r.string4();
        }
        uint32_t patternLen = r.u32();
        uint32_t typeWithFlags = r.u32();
        uint32_t chunkSize = r.u32();
        uint16_t poolId = r.u16();
        uint32_t patternType = typeWithFlags & ~(1u << 24);
        std::vector<uint16_t> tids;
        bool ok = true;
        if (patternType == 1) {
            r.u32();  // defaultNumTargets
            ok = readU16List(r, tids);
        }
        uint32_t fileVersion = r.u32();
        std::printf("OpenFileResp: result=%d handle=%s pathFlags=%d origUid=%u origParent=%s "
                    "patternType=%u chunkSize=%u pool=%u targets=[",
                    result, handle.c_str(), pflags, puid, pparent.c_str(), patternType,
                    chunkSize, poolId);
        for (size_t i = 0; i < tids.size(); ++i) std::printf("%s%u", i ? "," : "", tids[i]);
        std::printf("] fileVersion=%u remaining=%zu\n", fileVersion, r.n - r.off);
        if (!ok || !r.ok) {
            std::fprintf(stderr, "response parse failed at byte offset %zu of %zu\n",
                         r.off, r.n);
            return 1;
        }
        return 0;
    }
    if (lookup) {
        int32_t responseFlags = int32_t(r.u32());
        int32_t lookupResult = int32_t(r.u32());
        std::printf("LookupIntentResp: flags=%d result=%d\n", responseFlags, lookupResult);
        if (lookupResult == 0) {
            EntryInfoOut e = readEntryInfo(r);
            printEntryInfo(e);
        }
        if (!r.ok) {
            std::fprintf(stderr, "response parse failed at byte offset %zu of %zu\n",
                         r.off, r.n);
            return 1;
        }
        return 0;
    }
    if (info) {
        int32_t result = int32_t(r.u32());
        uint32_t patternLen = r.u32();
        uint32_t typeWithFlags = r.u32();
        uint32_t chunkSize = r.u32();
        uint16_t poolId = r.u16();
        uint32_t patternType = typeWithFlags & ~(1u << 24);
        std::printf("GetEntryInfoResp: result=%d patternLen=%u type=%u chunkSize=%u pool=%u\n",
                    result, patternLen, patternType, chunkSize, poolId);
        if (patternType == 1) {  // Raid0
            uint32_t defaultNumTargets = r.u32();
            std::vector<uint16_t> tids;
            bool ok = readU16List(r, tids);
            std::printf("  Raid0 defaultNumTargets=%u targets=[", defaultNumTargets);
            for (size_t i = 0; i < tids.size(); ++i) std::printf("%s%u", i ? "," : "", tids[i]);
            std::printf("] remaining=%zu bytes\n", r.n - r.off);
            if (!ok || !r.ok) {
                std::fprintf(stderr, "response parse failed at byte offset %zu of %zu\n",
                             r.off, r.n);
                return 1;
            }
        } else {
            std::printf("  (pattern type %u not decoded) remaining=%zu bytes\n",
                        patternType, r.n - r.off);
        }
        return 0;
    }
    if (highRes) {
        std::printf("GetHighResStatsResp: %zu payload bytes\n", respBody.size());
        return 0;
    }
    if (targets) {
        uint32_t count = r.u32();
        std::printf("GetTargetMappingsResp: %u mapping(s)\n", count);
        for (uint32_t i = 0; i < count && r.ok; ++i) {
            uint16_t mapTargetId = r.u16();  // map<uint16_t, NumNodeID>
            uint32_t nodeId = r.u32();
            std::printf("  target=%u -> node=%u\n", mapTargetId, nodeId);
        }
        if (!r.ok) {
            std::fprintf(stderr, "response parse failed at byte offset %zu of %zu\n",
                         r.off, r.n);
            return 1;
        }
        return 0;
    }

    uint32_t count = r.u32();
    std::printf("GetNodesResp: %u node(s)\n", count);
    for (uint32_t i = 0; i < count && r.ok; ++i) {
        if (!parseNode(r)) break;
    }
    uint32_t rootId = r.u32();
    uint8_t rootMirrored = r.u8();
    std::printf("root_num_id=%u root_is_mirrored=%u\n", rootId, rootMirrored);
    if (!r.ok) {
        std::fprintf(stderr, "response parse failed at byte offset %zu of %zu\n", r.off, r.n);
        return 1;
    }
    return 0;
}
