#include "beegfs/transport/udp.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <mutex>

namespace beegfs::transport {
namespace {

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

}  // namespace

bool send_udp(const std::string& host, uint16_t port, std::span<const uint8_t> data,
              std::string& error) {
    if (!ensure_winsock(error)) return false;
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* result = nullptr;
    const std::string port_text = std::to_string(port);
    if (getaddrinfo(host.c_str(), port_text.c_str(), &hints, &result) != 0 || !result) {
        error = "getaddrinfo(" + host + ":" + port_text + ") failed";
        return false;
    }
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) {
        error = "socket(UDP) failed: " + std::to_string(WSAGetLastError());
        freeaddrinfo(result);
        return false;
    }
    const int sent = sendto(s, reinterpret_cast<const char*>(data.data()),
                            static_cast<int>(data.size()), 0, result->ai_addr,
                            static_cast<int>(result->ai_addrlen));
    const int code = WSAGetLastError();
    closesocket(s);
    freeaddrinfo(result);
    if (sent != static_cast<int>(data.size())) {
        error = "sendto failed: " + std::to_string(code);
        return false;
    }
    return true;
}

bool send_udp_recv(const std::string& host, uint16_t port, std::span<const uint8_t> data,
                   std::vector<uint8_t>& reply, uint32_t timeout_ms, std::string& error) {
    if (!ensure_winsock(error)) return false;
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* result = nullptr;
    const std::string port_text = std::to_string(port);
    if (getaddrinfo(host.c_str(), port_text.c_str(), &hints, &result) != 0 || !result) {
        error = "getaddrinfo(" + host + ":" + port_text + ") failed";
        return false;
    }
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) {
        error = "socket(UDP) failed: " + std::to_string(WSAGetLastError());
        freeaddrinfo(result);
        return false;
    }
    const int sent = sendto(s, reinterpret_cast<const char*>(data.data()),
                            static_cast<int>(data.size()), 0, result->ai_addr,
                            static_cast<int>(result->ai_addrlen));
    freeaddrinfo(result);
    if (sent != static_cast<int>(data.size())) {
        error = "sendto failed: " + std::to_string(WSAGetLastError());
        closesocket(s);
        return false;
    }

    fd_set read_set;
    FD_ZERO(&read_set);
    FD_SET(s, &read_set);
    timeval timeout{};
    timeout.tv_sec = static_cast<long>(timeout_ms / 1000);
    timeout.tv_usec = static_cast<long>((timeout_ms % 1000) * 1000);
    const int selected = select(0, &read_set, nullptr, nullptr, &timeout);
    if (selected <= 0) {
        error = selected == 0 ? "heartbeat reply timeout" : "select failed";
        closesocket(s);
        return false;
    }
    reply.resize(64 * 1024);
    const int received = recv(s, reinterpret_cast<char*>(reply.data()),
                              static_cast<int>(reply.size()), 0);
    const int recv_error = WSAGetLastError();  // must be read before closesocket
    closesocket(s);
    if (received <= 0) {
        error = "recv failed: " + std::to_string(recv_error);
        return false;
    }
    reply.resize(static_cast<size_t>(received));
    return true;
}

}  // namespace beegfs::transport
