#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#include <atomic>
#include <functional>
#include <thread>
#include <utility>

namespace beegfs::test {

// One-shot local TCP server used by transport tests. The handler owns the accepted socket;
// the helper closes it after the handler returns.
class LoopbackServer {
  public:
    using Handler = std::function<void(SOCKET)>;

    explicit LoopbackServer(Handler handler) : handler_(std::move(handler)) {
        WSADATA data;
        WSAStartup(MAKEWORD(2, 2), &data);

        listen_socket_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listen_socket_ == INVALID_SOCKET) return;

        BOOL reuse = TRUE;
        setsockopt(listen_socket_, SOL_SOCKET, SO_REUSEADDR,
                   reinterpret_cast<const char*>(&reuse), sizeof reuse);

        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0;
        if (bind(listen_socket_, reinterpret_cast<sockaddr*>(&address), sizeof address) != 0) {
            closesocket(listen_socket_);
            listen_socket_ = INVALID_SOCKET;
            return;
        }

        int length = sizeof address;
        if (getsockname(listen_socket_, reinterpret_cast<sockaddr*>(&address), &length) == 0) {
            port_ = ntohs(address.sin_port);
        }
        if (listen(listen_socket_, 1) != 0) {
            closesocket(listen_socket_);
            listen_socket_ = INVALID_SOCKET;
            return;
        }

        u_long nonblocking = 1;
        ioctlsocket(listen_socket_, FIONBIO, &nonblocking);

        thread_ = std::thread([this] {
            while (!stop_.load()) {
                fd_set read_set;
                FD_ZERO(&read_set);
                FD_SET(listen_socket_, &read_set);
                timeval timeout{};
                timeout.tv_sec = 0;
                timeout.tv_usec = 100000;
                const int selected = select(0, &read_set, nullptr, nullptr, &timeout);
                if (stop_.load()) return;
                if (selected <= 0) continue;

                SOCKET client = accept(listen_socket_, nullptr, nullptr);
                if (client == INVALID_SOCKET) continue;

                // Accepted sockets inherit nonblocking mode on Windows; handlers expect blocking.
                u_long blocking = 0;
                ioctlsocket(client, FIONBIO, &blocking);

                DWORD recv_timeout = 5000;
                setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
                           reinterpret_cast<const char*>(&recv_timeout), sizeof recv_timeout);
                handler_(client);
                closesocket(client);
                return;
            }
        });
    }

    ~LoopbackServer() {
        stop_.store(true);
        if (thread_.joinable()) thread_.join();
        if (listen_socket_ != INVALID_SOCKET) closesocket(listen_socket_);
    }

    LoopbackServer(const LoopbackServer&) = delete;
    LoopbackServer& operator=(const LoopbackServer&) = delete;

    uint16_t port() const { return port_; }
    bool valid() const { return listen_socket_ != INVALID_SOCKET; }

  private:
    Handler handler_;
    SOCKET listen_socket_ = INVALID_SOCKET;
    std::atomic<bool> stop_{false};
    std::thread thread_;
    uint16_t port_ = 0;
};

}  // namespace beegfs::test
