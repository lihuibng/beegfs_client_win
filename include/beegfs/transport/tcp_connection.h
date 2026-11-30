#pragma once

#include "beegfs/transport/connection.h"

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace beegfs::transport {

// Winsock TCP connection with BeeMsg framing. Socket I/O uses overlapped WSASend/
// WSARecv completions from a per-connection IOCP; the public API waits for each
// operation (one request in flight per connection).
class TcpConnection final : public Connection {
  public:
    TcpConnection() = default;
    ~TcpConnection() override;
    TcpConnection(const TcpConnection&) = delete;
    TcpConnection& operator=(const TcpConnection&) = delete;
    TcpConnection(TcpConnection&& other) noexcept;
    TcpConnection& operator=(TcpConnection&& other) noexcept;

    bool connect(const std::string& host, uint16_t port, uint32_t timeout_ms,
                 std::string& error) override;
    void close() override;
    bool connected() const override { return socket_ != ~uintptr_t(0); }
    // An idle socket must be neither readable (unexpected data) nor closed.
    bool alive() override;

    bool send_all(std::span<const uint8_t> data, std::string& error) override;
    bool recv_all(uint8_t* data, size_t size, std::string& error) override;

    // Sends a full BeeMsg and reads the framed response header + body.
    bool transact(std::span<const uint8_t> request, protocol::Header& header,
                  std::vector<uint8_t>& body, std::string& error) override;
    uint32_t local_ipv4() const override { return local_ipv4_; }
    bool handshake_done() const override { return handshake_done_; }
    void set_handshake_done(bool done) override { handshake_done_ = done; }

  private:
    uintptr_t socket_ = ~uintptr_t(0);  // INVALID_SOCKET
    uint32_t local_ipv4_ = 0;
    bool handshake_done_ = false;
    void* iocp_ = nullptr;              // HANDLE completion port
    uint32_t timeout_ms_ = 5000;
};

}  // namespace beegfs::transport
