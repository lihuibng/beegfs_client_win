#include "beegfs/transport/tcp_connection.h"
#include "support/loopback_server.h"
#include "support/wire_builders.h"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace beegfs::protocol;
using namespace beegfs::test;
using beegfs::transport::TcpConnection;

bool recv_exact(SOCKET socket, uint8_t* data, size_t size) {
    size_t received = 0;
    while (received < size) {
        int rc = recv(socket, reinterpret_cast<char*>(data + received),
                      static_cast<int>(size - received), 0);
        if (rc <= 0) return false;
        received += static_cast<size_t>(rc);
    }
    return true;
}

bool send_all(SOCKET socket, std::span<const uint8_t> data) {
    size_t sent = 0;
    while (sent < data.size()) {
        int rc = send(socket, reinterpret_cast<const char*>(data.data() + sent),
                      static_cast<int>(data.size() - sent), 0);
        if (rc <= 0) return false;
        sent += static_cast<size_t>(rc);
    }
    return true;
}

std::vector<uint8_t> read_framed_request(SOCKET socket) {
    uint8_t length_bytes[4];
    if (!recv_exact(socket, length_bytes, sizeof length_bytes)) return {};
    Reader reader(length_bytes, sizeof length_bytes);
    uint32_t length = reader.u32();
    if (length < 4 || length > 64u * 1024u * 1024u) return {};
    std::vector<uint8_t> message(length);
    std::memcpy(message.data(), length_bytes, sizeof length_bytes);
    if (!recv_exact(socket, message.data() + 4, length - 4)) return {};
    return message;
}

void send_response(SOCKET socket, uint16_t type, const Writer& body, uint16_t feature_flags = 0,
                   uint8_t compat_flags = 0) {
    const std::vector<uint8_t> message = make_message(type, body, feature_flags, compat_flags);
    send_all(socket, span_of(message));
}

}  // namespace

TEST(Transport, ConnectStateAndSendRecv) {
    LoopbackServer server([](SOCKET client) {
        uint8_t data[4];
        if (recv_exact(client, data, sizeof data)) send_all(client, data);
    });
    ASSERT_TRUE(server.valid());

    TcpConnection connection;
    std::string error;
    ASSERT_TRUE(connection.connect("127.0.0.1", server.port(), 2000, error)) << error;
    EXPECT_TRUE(connection.connected());

    const std::vector<uint8_t> payload = {1, 2, 3, 4};
    ASSERT_TRUE(connection.send_all(span_of(payload), error)) << error;
    uint8_t received[4] = {};
    ASSERT_TRUE(connection.recv_all(received, sizeof received, error)) << error;
    EXPECT_EQ(std::vector<uint8_t>(received, received + 4), payload);

    connection.close();
    EXPECT_FALSE(connection.connected());
}

TEST(Transport, LargePayload) {
    constexpr size_t kSize = 64 * 1024;
    LoopbackServer server([](SOCKET client) {
        std::vector<uint8_t> data(kSize);
        if (recv_exact(client, data.data(), data.size())) send_all(client, span_of(data));
    });
    ASSERT_TRUE(server.valid());

    TcpConnection connection;
    std::string error;
    ASSERT_TRUE(connection.connect("127.0.0.1", server.port(), 2000, error)) << error;

    std::vector<uint8_t> payload(kSize);
    for (size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<uint8_t>(i);
    ASSERT_TRUE(connection.send_all(span_of(payload), error)) << error;

    std::vector<uint8_t> received(kSize);
    ASSERT_TRUE(connection.recv_all(received.data(), received.size(), error)) << error;
    EXPECT_EQ(received, payload);
}

TEST(Transport, NotConnected) {
    TcpConnection connection;
    std::string error;
    EXPECT_FALSE(connection.connected());
    EXPECT_FALSE(connection.send_all(std::span<const uint8_t>(), error));
    uint8_t byte = 0;
    EXPECT_FALSE(connection.recv_all(&byte, 1, error));
}

TEST(Transport, PeerClosesMidFrame) {
    LoopbackServer server([](SOCKET) {
        // Accept then close without sending anything.
    });
    ASSERT_TRUE(server.valid());

    TcpConnection connection;
    std::string error;
    ASSERT_TRUE(connection.connect("127.0.0.1", server.port(), 2000, error)) << error;
    uint8_t data[4];
    EXPECT_FALSE(connection.recv_all(data, sizeof data, error));
    EXPECT_NE(error.find("closed"), std::string::npos) << error;
}

TEST(Transport, RecvTimeout) {
    LoopbackServer server([](SOCKET) {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
    });
    ASSERT_TRUE(server.valid());

    TcpConnection connection;
    std::string error;
    ASSERT_TRUE(connection.connect("127.0.0.1", server.port(), 100, error)) << error;
    const auto start = std::chrono::steady_clock::now();
    uint8_t data[4];
    EXPECT_FALSE(connection.recv_all(data, sizeof data, error));
    const auto elapsed = std::chrono::steady_clock::now() - start;
    EXPECT_LT(elapsed, std::chrono::seconds(2));
}

TEST(Transport, TransactValid) {
    LoopbackServer server([](SOCKET client) {
        read_framed_request(client);
        Writer body;
        body.u32(7);
        send_response(client, msg_id::GetNodesResp, body);
    });
    ASSERT_TRUE(server.valid());

    TcpConnection connection;
    std::string error;
    ASSERT_TRUE(connection.connect("127.0.0.1", server.port(), 2000, error)) << error;

    Writer body;
    body.u32(1);
    const std::vector<uint8_t> request = make_message(msg_id::GetNodes, body);
    Header header;
    std::vector<uint8_t> response;
    ASSERT_TRUE(connection.transact(span_of(request), header, response, error)) << error;
    EXPECT_EQ(header.type, msg_id::GetNodesResp);
    ASSERT_EQ(response.size(), 4u);
    Reader reader(span_of(response));
    EXPECT_EQ(reader.u32(), 7u);
}

TEST(Transport, TransactEmptyBody) {
    LoopbackServer server([](SOCKET client) {
        read_framed_request(client);
        send_response(client, msg_id::GetNodesResp, Writer{});
    });
    ASSERT_TRUE(server.valid());

    TcpConnection connection;
    std::string error;
    ASSERT_TRUE(connection.connect("127.0.0.1", server.port(), 2000, error)) << error;
    Header header;
    std::vector<uint8_t> response;
    const std::vector<uint8_t> request = make_message(msg_id::GetNodes, Writer{});
    ASSERT_TRUE(connection.transact(span_of(request), header, response, error)) << error;
    EXPECT_TRUE(response.empty());
}

TEST(Transport, TransactBadPrefix) {
    LoopbackServer server([](SOCKET client) {
        read_framed_request(client);
        std::vector<uint8_t> message = make_message(msg_id::GetNodesResp, Writer{});
        message[8] ^= 0x01;
        send_all(client, span_of(message));
    });
    ASSERT_TRUE(server.valid());

    TcpConnection connection;
    std::string error;
    ASSERT_TRUE(connection.connect("127.0.0.1", server.port(), 2000, error)) << error;
    Header header;
    std::vector<uint8_t> response;
    const std::vector<uint8_t> request = make_message(msg_id::GetNodes, Writer{});
    EXPECT_FALSE(connection.transact(span_of(request), header, response, error));
}

TEST(Transport, TransactLengthTooSmall) {
    LoopbackServer server([](SOCKET client) {
        read_framed_request(client);
        std::vector<uint8_t> message = make_message(msg_id::GetNodesResp, Writer{});
        message[0] = 39;
        message[1] = 0;
        message[2] = 0;
        message[3] = 0;
        send_all(client, span_of(message));
    });
    ASSERT_TRUE(server.valid());

    TcpConnection connection;
    std::string error;
    ASSERT_TRUE(connection.connect("127.0.0.1", server.port(), 2000, error)) << error;
    Header header;
    std::vector<uint8_t> response;
    const std::vector<uint8_t> request = make_message(msg_id::GetNodes, Writer{});
    EXPECT_FALSE(connection.transact(span_of(request), header, response, error));
}

TEST(Transport, TransactTruncatedBody) {
    LoopbackServer server([](SOCKET client) {
        read_framed_request(client);
        std::vector<uint8_t> message = make_message(msg_id::GetNodesResp, Writer{});
        message[0] = 50;  // claims 10 body bytes
        message[1] = 0;
        message[2] = 0;
        message[3] = 0;
        send_all(client, span_of(message));
    });
    ASSERT_TRUE(server.valid());

    TcpConnection connection;
    std::string error;
    ASSERT_TRUE(connection.connect("127.0.0.1", server.port(), 2000, error)) << error;
    Header header;
    std::vector<uint8_t> response;
    const std::vector<uint8_t> request = make_message(msg_id::GetNodes, Writer{});
    EXPECT_FALSE(connection.transact(span_of(request), header, response, error));
}

TEST(Transport, TransactOversizeRejectedBeforeAllocation) {
    LoopbackServer server([](SOCKET client) {
        read_framed_request(client);
        std::vector<uint8_t> message = make_message(msg_id::GetNodesResp, Writer{});
        const uint32_t oversized = 64u * 1024u * 1024u + 1u;
        message[0] = static_cast<uint8_t>(oversized);
        message[1] = static_cast<uint8_t>(oversized >> 8);
        message[2] = static_cast<uint8_t>(oversized >> 16);
        message[3] = static_cast<uint8_t>(oversized >> 24);
        send_all(client, span_of(message));
    });
    ASSERT_TRUE(server.valid());

    TcpConnection connection;
    std::string error;
    ASSERT_TRUE(connection.connect("127.0.0.1", server.port(), 2000, error)) << error;
    Header header;
    std::vector<uint8_t> response;
    const std::vector<uint8_t> request = make_message(msg_id::GetNodes, Writer{});
    EXPECT_FALSE(connection.transact(span_of(request), header, response, error));
}

TEST(Transport, ConnectRefused) {
    WSADATA wsa = {};
    ASSERT_EQ(WSAStartup(MAKEWORD(2, 2), &wsa), 0);
    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    ASSERT_NE(listener, INVALID_SOCKET);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    ASSERT_EQ(bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof address), 0);
    int length = sizeof address;
    ASSERT_EQ(getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length), 0);
    const uint16_t port = ntohs(address.sin_port);
    // Do not listen: connecting to a bound, non-listening port is refused.
    TcpConnection connection;
    std::string error;
    EXPECT_FALSE(connection.connect("127.0.0.1", port, 500, error));
    closesocket(listener);
}

TEST(Transport, InvalidHost) {
    TcpConnection connection;
    std::string error;
    EXPECT_FALSE(connection.connect("bad host name", 1, 200, error));
}

TEST(Transport, MoveSemantics) {
    LoopbackServer server([](SOCKET client) {
        uint8_t data[1];
        if (recv_exact(client, data, sizeof data)) send_all(client, data);
    });
    ASSERT_TRUE(server.valid());

    TcpConnection first;
    std::string error;
    ASSERT_TRUE(first.connect("127.0.0.1", server.port(), 2000, error)) << error;

    TcpConnection second(std::move(first));
    EXPECT_TRUE(second.connected());
    EXPECT_FALSE(first.connected());

    const std::vector<uint8_t> payload = {9};
    ASSERT_TRUE(second.send_all(span_of(payload), error)) << error;
    uint8_t received = 0;
    ASSERT_TRUE(second.recv_all(&received, 1, error)) << error;
    EXPECT_EQ(received, 9);
}

TEST(Transport, ReconnectClosesPrevious) {
    LoopbackServer first_server([](SOCKET client) {
        uint8_t data[1];
        recv_exact(client, data, 1);
    });
    LoopbackServer second_server([](SOCKET client) {
        uint8_t data[1];
        if (recv_exact(client, data, 1)) send_all(client, data);
    });
    ASSERT_TRUE(first_server.valid());
    ASSERT_TRUE(second_server.valid());

    TcpConnection connection;
    std::string error;
    ASSERT_TRUE(connection.connect("127.0.0.1", first_server.port(), 2000, error)) << error;
    ASSERT_TRUE(connection.connect("127.0.0.1", second_server.port(), 2000, error)) << error;

    const std::vector<uint8_t> payload = {3};
    ASSERT_TRUE(connection.send_all(span_of(payload), error)) << error;
    uint8_t received = 0;
    ASSERT_TRUE(connection.recv_all(&received, 1, error)) << error;
    EXPECT_EQ(received, 3);
}

TEST(Transport, ConnectTimeoutIsBounded) {
    TcpConnection connection;
    std::string error;
    const auto start = std::chrono::steady_clock::now();
    const bool connected = connection.connect("192.0.2.1", 9, 200, error);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    EXPECT_FALSE(connected);
    EXPECT_LT(elapsed, std::chrono::seconds(3));
}
