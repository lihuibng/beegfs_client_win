#include "beegfs/transport/tcp_connection.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <mutex>

namespace beegfs::transport {
namespace {

// NETMSG_MAX_MSG_SIZE in 3rd/beegfs/common/source/common/net/message/NetMessage.h.
constexpr size_t kMaxMessageSize = 1u * 1024u * 1024u;
constexpr size_t kIoChunk = 1u << 20;

bool ensure_winsock(std::string& error) {
    static std::once_flag once;
    static int result = 0;
    std::call_once(once, [] {
        WSADATA data;
        result = WSAStartup(MAKEWORD(2, 2), &data);
    });
    if (result != 0) {
        error = "WSAStartup failed: " + std::to_string(result);
        return false;
    }
    return true;
}

std::string winsock_error(const char* what, int code = WSAGetLastError()) {
    return std::string(what) + " failed: " + std::to_string(code);
}

bool connect_with_timeout(SOCKET socket, const sockaddr* address, int address_length,
                          uint32_t timeout_ms, std::string& error) {
    if (timeout_ms == 0) {
        if (::connect(socket, address, address_length) != 0) {
            error = winsock_error("connect");
            return false;
        }
        return true;
    }

    u_long nonblocking = 1;
    if (ioctlsocket(socket, FIONBIO, &nonblocking) != 0) {
        error = winsock_error("ioctlsocket(nonblocking)");
        return false;
    }

    int result = ::connect(socket, address, address_length);
    if (result != 0) {
        const int code = WSAGetLastError();
        if (code != WSAEWOULDBLOCK && code != WSAEINPROGRESS && code != WSAEALREADY) {
            error = winsock_error("connect", code);
            return false;
        }

        fd_set write_set;
        fd_set except_set;
        FD_ZERO(&write_set);
        FD_ZERO(&except_set);
        FD_SET(socket, &write_set);
        FD_SET(socket, &except_set);
        timeval timeout{};
        timeout.tv_sec = static_cast<long>(timeout_ms / 1000);
        timeout.tv_usec = static_cast<long>((timeout_ms % 1000) * 1000);
        const int selected = select(0, nullptr, &write_set, &except_set, &timeout);
        if (selected == 0) {
            error = "connect timeout";
            return false;
        }
        if (selected < 0) {
            error = winsock_error("select");
            return false;
        }

        int socket_error = 0;
        int length = sizeof socket_error;
        if (getsockopt(socket, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&socket_error),
                       &length) != 0) {
            error = winsock_error("getsockopt(SO_ERROR)");
            return false;
        }
        if (socket_error != 0) {
            error = winsock_error("connect", socket_error);
            return false;
        }
    }

    nonblocking = 0;
    if (ioctlsocket(socket, FIONBIO, &nonblocking) != 0) {
        error = winsock_error("ioctlsocket(blocking)");
        return false;
    }
    return true;
}

// Cancels a pending operation, closes the socket to force it to complete, and waits
// until the provider has returned the completion. The OVERLAPPED and the caller's
// buffer are stack/caller owned, so returning before this point risks a write into
// freed memory. Closing is what guarantees the completion actually arrives.
void abandon_operation(HANDLE iocp, SOCKET socket, OVERLAPPED& overlapped, bool& closed) {
    CancelIoEx(reinterpret_cast<HANDLE>(socket), &overlapped);
    closesocket(socket);
    closed = true;
    // shortcut: a provider that never reports the cancellation will stall this thread;
    // freeing the OVERLAPPED while the provider may still own it is not an option.
    for (;;) {
        DWORD bytes = 0;
        ULONG_PTR key = 0;
        OVERLAPPED* completed = nullptr;
        const BOOL ok = GetQueuedCompletionStatus(iocp, &bytes, &key, &completed, INFINITE);
        if (completed == &overlapped) return;
        if (!ok && !completed) return;  // completion port is unusable; nothing to drain
    }
}

// Waits for the completion of an overlapped operation; cancels and drains on timeout.
// `closed` reports that the timeout path closed the socket, so the caller must not
// use (or close) it again.
bool wait_completion(HANDLE iocp, SOCKET socket, OVERLAPPED& overlapped, uint32_t timeout_ms,
                     DWORD& transferred, const char* what, std::string& error, bool& closed) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        const auto now = std::chrono::steady_clock::now();
        const long long remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        if (remaining <= 0) {
            abandon_operation(iocp, socket, overlapped, closed);
            error = std::string(what) + " timeout";
            return false;
        }

        DWORD bytes = 0;
        ULONG_PTR key = 0;
        OVERLAPPED* completed = nullptr;
        const BOOL ok = GetQueuedCompletionStatus(iocp, &bytes, &key, &completed,
                                                  static_cast<DWORD>(remaining));
        if (!ok) {
            const DWORD code = GetLastError();
            if (completed) {  // the operation itself failed
                error = winsock_error(what, static_cast<int>(code));
                return false;
            }
            if (code == WAIT_TIMEOUT) continue;  // deadline check above
            // The port failed without reporting this operation; its owner is unknown.
            abandon_operation(iocp, socket, overlapped, closed);
            error = winsock_error(what, static_cast<int>(code));
            return false;
        }
        if (completed != &overlapped) continue;  // stale cancellation completion
        transferred = bytes;
        return true;
    }
}

}  // namespace

TcpConnection::~TcpConnection() { close(); }

TcpConnection::TcpConnection(TcpConnection&& other) noexcept
    : socket_(other.socket_), iocp_(other.iocp_), timeout_ms_(other.timeout_ms_) {
    other.socket_ = ~uintptr_t(0);
    other.iocp_ = nullptr;
}

TcpConnection& TcpConnection::operator=(TcpConnection&& other) noexcept {
    if (this != &other) {
        close();
        socket_ = other.socket_;
        iocp_ = other.iocp_;
        timeout_ms_ = other.timeout_ms_;
        local_ipv4_ = other.local_ipv4_;
        handshake_done_ = other.handshake_done_;
        other.local_ipv4_ = 0;
        other.handshake_done_ = false;
        other.socket_ = ~uintptr_t(0);
        other.iocp_ = nullptr;
    }
    return *this;
}

bool TcpConnection::connect(const std::string& host, uint16_t port, uint32_t timeout_ms,
                            std::string& error) {
    close();
    if (!ensure_winsock(error)) return false;

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* result = nullptr;
    const std::string port_text = std::to_string(port);
    if (getaddrinfo(host.c_str(), port_text.c_str(), &hints, &result) != 0 || !result) {
        error = "getaddrinfo(" + host + ":" + port_text + ") failed";
        return false;
    }

    std::string last_error = "no usable address";
    for (addrinfo* candidate = result; candidate != nullptr; candidate = candidate->ai_next) {
        SOCKET s = WSASocketW(candidate->ai_family, candidate->ai_socktype, candidate->ai_protocol,
                              nullptr, 0, WSA_FLAG_OVERLAPPED);
        if (s == INVALID_SOCKET) {
            last_error = winsock_error("socket");
            continue;
        }
        if (!connect_with_timeout(s, candidate->ai_addr,
                                  static_cast<int>(candidate->ai_addrlen), timeout_ms,
                                  last_error)) {
            closesocket(s);
            continue;
        }

        HANDLE iocp = CreateIoCompletionPort(reinterpret_cast<HANDLE>(s), nullptr, 0, 1);
        if (!iocp) {
            last_error = "CreateIoCompletionPort failed: " + std::to_string(GetLastError());
            closesocket(s);
            continue;
        }
        // Pooled connections can outlive a server-side idle timeout; keepalive makes the
        // socket fail instead of hanging on a half-closed peer.
        BOOL nodelay = TRUE;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay),
                   sizeof nodelay);
        BOOL keepalive = TRUE;
        setsockopt(s, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<const char*>(&keepalive),
                   sizeof keepalive);
        tcp_keepalive timers{};
        timers.onoff = 1;
        timers.keepalivetime = 10000;
        timers.keepaliveinterval = 2000;
        DWORD returned = 0;
        WSAIoctl(s, SIO_KEEPALIVE_VALS, &timers, sizeof timers, nullptr, 0, &returned, nullptr,
                 nullptr);

        freeaddrinfo(result);
        socket_ = static_cast<uintptr_t>(s);
        iocp_ = iocp;
        timeout_ms_ = timeout_ms != 0 ? timeout_ms : 5000;
        handshake_done_ = false;
        local_ipv4_ = 0;
        sockaddr_storage local{};
        int local_len = sizeof local;
        if (getsockname(s, reinterpret_cast<sockaddr*>(&local), &local_len) == 0 &&
            local.ss_family == AF_INET) {
            local_ipv4_ = ntohl(reinterpret_cast<sockaddr_in*>(&local)->sin_addr.s_addr);
        }
        return true;
    }
    freeaddrinfo(result);
    error = last_error;
    return false;
}

bool TcpConnection::alive() {
    if (socket_ == ~uintptr_t(0)) return false;
    const SOCKET s = static_cast<SOCKET>(socket_);
    fd_set read_set;
    FD_ZERO(&read_set);
    FD_SET(s, &read_set);
    timeval timeout{0, 0};
    const int selected = select(0, &read_set, nullptr, nullptr, &timeout);
    if (selected < 0) return false;
    if (selected == 0) return true;  // idle and quiet
    // Readable at idle means closed or an unexpected extra response: discard it.
    char byte = 0;
    const int peeked = recv(s, &byte, 1, MSG_PEEK);
    (void)peeked;
    return false;
}

void TcpConnection::close() {
    if (socket_ != ~uintptr_t(0)) {
        SOCKET s = static_cast<SOCKET>(socket_);
        if (iocp_) CancelIoEx(reinterpret_cast<HANDLE>(s), nullptr);
        closesocket(s);
        socket_ = ~uintptr_t(0);
    }
    local_ipv4_ = 0;
    handshake_done_ = false;
    if (iocp_) {
        CloseHandle(static_cast<HANDLE>(iocp_));
        iocp_ = nullptr;
    }
}

bool TcpConnection::send_all(std::span<const uint8_t> data, std::string& error) {
    if (socket_ == ~uintptr_t(0) || !iocp_) {
        error = "not connected";
        return false;
    }
    const SOCKET s = static_cast<SOCKET>(socket_);
    const HANDLE iocp = static_cast<HANDLE>(iocp_);
    size_t sent = 0;
    while (sent < data.size()) {
        WSABUF buffer{};
        buffer.len = static_cast<ULONG>(std::min(kIoChunk, data.size() - sent));
        buffer.buf = reinterpret_cast<char*>(const_cast<uint8_t*>(data.data() + sent));

        OVERLAPPED overlapped{};
        DWORD transferred = 0;
        const int rc = WSASend(s, &buffer, 1, &transferred, 0, &overlapped, nullptr);
        if (rc == SOCKET_ERROR) {
            const int code = WSAGetLastError();
            if (code != WSA_IO_PENDING) {
                error = winsock_error("WSASend", code);
                return false;
            }
        }
        // IOCP posts a completion packet even for an immediately completed operation.
        bool socket_closed = false;
        if (!wait_completion(iocp, s, overlapped, timeout_ms_, transferred, "WSASend",
                             error, socket_closed)) {
            if (socket_closed) socket_ = ~uintptr_t(0);
            return false;
        }
        if (transferred == 0) {
            error = "send returned zero bytes";
            return false;
        }
        sent += transferred;
    }
    return true;
}

bool TcpConnection::recv_all(uint8_t* data, size_t size, std::string& error) {
    if (socket_ == ~uintptr_t(0) || !iocp_) {
        error = "not connected";
        return false;
    }
    const SOCKET s = static_cast<SOCKET>(socket_);
    const HANDLE iocp = static_cast<HANDLE>(iocp_);
    size_t received = 0;
    while (received < size) {
        WSABUF buffer{};
        buffer.len = static_cast<ULONG>(std::min(kIoChunk, size - received));
        buffer.buf = reinterpret_cast<char*>(data + received);

        OVERLAPPED overlapped{};
        DWORD transferred = 0;
        DWORD flags = 0;
        const int rc = WSARecv(s, &buffer, 1, &transferred, &flags, &overlapped, nullptr);
        if (rc == SOCKET_ERROR) {
            const int code = WSAGetLastError();
            if (code != WSA_IO_PENDING) {
                error = winsock_error("WSARecv", code);
                return false;
            }
        }
        bool socket_closed = false;
        if (!wait_completion(iocp, s, overlapped, timeout_ms_, transferred, "WSARecv",
                             error, socket_closed)) {
            if (socket_closed) socket_ = ~uintptr_t(0);
            return false;
        }
        if (transferred == 0) {
            error = "connection closed";
            return false;
        }
        received += transferred;
    }
    return true;
}

bool TcpConnection::transact(std::span<const uint8_t> request, protocol::Header& header,
                             std::vector<uint8_t>& body, std::string& error) {
    if (!send_all(request, error)) return false;

    uint8_t raw_header[protocol::kHeaderLen];
    if (!recv_all(raw_header, sizeof raw_header, error)) return false;
    protocol::Reader reader(raw_header, sizeof raw_header);
    if (!protocol::read_header(reader, header)) {
        error = "invalid BeeMsg response header";
        return false;
    }
    if (header.length > kMaxMessageSize) {
        error = "response too large: " + std::to_string(header.length);
        return false;
    }
    body.resize(header.length - protocol::kHeaderLen);
    return body.empty() || recv_all(body.data(), body.size(), error);
}

}  // namespace beegfs::transport
