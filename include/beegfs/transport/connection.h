#pragma once

#include "beegfs/protocol/messages.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace beegfs::transport {

// Transport seam: production uses TcpConnection; tests inject FakeConnection.
class Connection {
  public:
    virtual ~Connection() = default;

    virtual bool connect(const std::string& host, uint16_t port, uint32_t timeout_ms,
                         std::string& error) = 0;
    virtual void close() = 0;
    virtual bool connected() const = 0;
    // Cheap liveness check for a pooled idle socket (default: trust connected()).
    virtual bool alive() { return connected(); }
    virtual bool send_all(std::span<const uint8_t> data, std::string& error) = 0;
    virtual bool recv_all(uint8_t* data, size_t size, std::string& error) = 0;
    virtual bool transact(std::span<const uint8_t> request, protocol::Header& header,
                          std::vector<uint8_t>& body, std::string& error) = 0;
    // Local IPv4 address of the connection, 0 when unknown (used for node registration).
    virtual uint32_t local_ipv4() const { return 0; }
    // Whether the meta Invalidation watcher Handshake was accepted on this connection.
    virtual bool handshake_done() const { return false; }
    virtual void set_handshake_done(bool) {}
};

using ConnectionFactory =
    std::function<std::unique_ptr<Connection>(const std::string& host, uint16_t port)>;

}  // namespace beegfs::transport
