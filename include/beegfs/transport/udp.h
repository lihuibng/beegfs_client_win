#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace beegfs::transport {

// Fire-and-forget UDP datagram (used for mgmtd heartbeats).
bool send_udp(const std::string& host, uint16_t port, std::span<const uint8_t> data,
              std::string& error);

// Sends a datagram and waits for one reply datagram (used to verify heartbeats).
bool send_udp_recv(const std::string& host, uint16_t port, std::span<const uint8_t> data,
                   std::vector<uint8_t>& reply, uint32_t timeout_ms, std::string& error);

}  // namespace beegfs::transport
