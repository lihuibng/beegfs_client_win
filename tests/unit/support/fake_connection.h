#pragma once

#include "beegfs/transport/connection.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace beegfs::test {

// Lets a test hold one request type open while another thread acts.
struct FakeGate {
    std::mutex mutex;
    std::condition_variable cv;
    bool open = false;
    std::atomic<int> waiting{0};

    void wait() {
        std::unique_lock lock(mutex);
        ++waiting;
        cv.wait(lock, [this] { return open; });
    }
    void release() {
        {
            std::lock_guard lock(mutex);
            open = true;
        }
        cv.notify_all();
    }
};

struct FakeScript {
    bool connect_ok = true;
    std::string connect_error = "fake connect failed";
    bool fail_send = false;
    bool fail_recv = false;
    // Fail after recording the Nth send_all call (1 = header, 2 = write payload).
    int fail_send_call = 0;
    int send_calls = 0;
    int fail_transact_once = 0;  // consumed one call at a time
    std::deque<std::vector<uint8_t>> responses;
    std::vector<uint8_t> raw_input;
    size_t raw_position = 0;
    std::vector<std::vector<uint8_t>> requests;
    std::shared_ptr<FakeGate> gate;  // blocks the raw storage read until released
    bool gate_recv = false;
};

class FakeConnection final : public transport::Connection {
  public:
    explicit FakeConnection(std::shared_ptr<FakeScript> script) : script_(std::move(script)) {}

    bool connect(const std::string& host, uint16_t port, uint32_t,
                 std::string& error) override {
        connect_host = host;
        connect_port = port;
        connect_called = true;
        if (!script_->connect_ok) {
            error = script_->connect_error;
            connected_ = false;
            return false;
        }
        connected_ = true;
        return true;
    }

    void close() override { connected_ = false; }
    bool connected() const override { return connected_; }

    bool send_all(std::span<const uint8_t> data, std::string& error) override {
        if (script_->fail_send) {
            error = "fake send failure";
            return false;
        }
        script_->requests.emplace_back(data.begin(), data.end());
        ++script_->send_calls;
        if (script_->fail_send_call != 0 && script_->send_calls == script_->fail_send_call) {
            error = "fake send failure after record";
            return false;
        }
        return true;
    }

    bool recv_all(uint8_t* data, size_t size, std::string& error) override {
        if (script_->gate_recv && script_->gate) script_->gate->wait();
        if (script_->fail_recv) {
            error = "fake recv failure";
            return false;
        }
        if (script_->raw_position + size > script_->raw_input.size()) {
            error = "fake raw stream exhausted";
            return false;
        }
        std::copy(script_->raw_input.begin() + script_->raw_position,
                  script_->raw_input.begin() + script_->raw_position + size, data);
        script_->raw_position += size;
        return true;
    }

    bool transact(std::span<const uint8_t> request, protocol::Header& header,
                  std::vector<uint8_t>& body, std::string& error) override {
        script_->requests.emplace_back(request.begin(), request.end());
        if (script_->fail_transact_once > 0) {
            --script_->fail_transact_once;
            error = "fake transact failure";
            return false;
        }
        if (script_->responses.empty()) {
            error = "fake: no queued response";
            return false;
        }
        std::vector<uint8_t> message = std::move(script_->responses.front());
        script_->responses.pop_front();

        protocol::Reader reader(std::span<const uint8_t>(message.data(), message.size()));
        if (!protocol::read_header(reader, header)) {
            error = "fake: malformed response header";
            return false;
        }
        if (header.length < protocol::kHeaderLen || header.length > message.size()) {
            error = "fake: response length out of range";
            return false;
        }
        body.assign(message.begin() + protocol::kHeaderLen,
                    message.begin() + header.length);
        return true;
    }

    std::shared_ptr<FakeScript> script() const { return script_; }
    bool connect_called = false;
    std::string connect_host;
    uint16_t connect_port = 0;

  private:
    std::shared_ptr<FakeScript> script_;
    bool connected_ = false;
};

struct IssuedConnection {
    std::string host;
    uint16_t port = 0;
    std::shared_ptr<FakeScript> script;
};

class FakeNetwork {
  public:
    std::shared_ptr<FakeScript> script(uint16_t port) {
        auto script = std::make_shared<FakeScript>();
        scripts_[port].push_back(script);
        return script;
    }

    transport::ConnectionFactory factory() {
        return [this](const std::string& host, uint16_t port)
                   -> std::unique_ptr<transport::Connection> {
            std::lock_guard lock(mutex_);
            std::shared_ptr<FakeScript> script;
            auto& queue = scripts_[port];
            if (!queue.empty()) {
                script = queue.front();
                queue.pop_front();
            } else {
                script = std::make_shared<FakeScript>();
            }
            issued_.push_back({host, port, script});
            return std::make_unique<FakeConnection>(script);
        };
    }

    const std::vector<IssuedConnection>& issued() const { return issued_; }
    void clear() {
        scripts_.clear();
        issued_.clear();
    }

  private:
    std::mutex mutex_;
    std::map<uint16_t, std::deque<std::shared_ptr<FakeScript>>> scripts_;
    std::vector<IssuedConnection> issued_;
};

inline void queue_response(FakeScript& script, uint16_t type,
                           const beegfs::protocol::Writer& body, uint16_t feature_flags = 0,
                           uint8_t compat_flags = 0) {
    script.responses.push_back(
        beegfs::protocol::make_message(type, body, feature_flags, compat_flags));
}

inline void queue_response(FakeScript& script, uint16_t type,
                           const std::vector<uint8_t>& body, uint16_t feature_flags = 0,
                           uint8_t compat_flags = 0) {
    beegfs::protocol::Writer writer;
    writer.bytes(std::span<const uint8_t>(body.data(), body.size()));
    queue_response(script, type, writer, feature_flags, compat_flags);
}

inline void queue_raw(FakeScript& script, const std::vector<uint8_t>& bytes) {
    script.raw_input.insert(script.raw_input.end(), bytes.begin(), bytes.end());
}

inline void queue_raw_chunk(FakeScript& script, const std::vector<uint8_t>& bytes) {
    beegfs::protocol::Writer length;
    length.i64(static_cast<int64_t>(bytes.size()));
    queue_raw(script, length.buffer());
    queue_raw(script, bytes);
}

inline void queue_raw_eof(FakeScript& script) {
    beegfs::protocol::Writer length;
    length.i64(0);
    queue_raw(script, length.buffer());
}

inline void queue_raw_length(FakeScript& script, int64_t length) {
    beegfs::protocol::Writer writer;
    writer.i64(length);
    queue_raw(script, writer.buffer());
}

inline void queue_raw_error(FakeScript& script, int32_t code) {
    queue_raw_length(script, -static_cast<int64_t>(code));
}

// Framed storage response with a single i64 payload (write bytes / fsync result).
inline void queue_i64_response(FakeScript& script, uint16_t type, int64_t value,
                               uint16_t target_id = 0) {
    beegfs::protocol::Writer body;
    body.i64(value);
    queue_raw(script, beegfs::protocol::make_message(type, body, 0, 0, 0, 0, target_id));
}

// Framed response for the raw send/recv storage path (statfs).
inline void queue_framed_response(FakeScript& script, uint16_t type,
                                  const beegfs::protocol::Writer& body,
                                  uint16_t target_id = 0) {
    queue_raw(script,
              beegfs::protocol::make_message(type, body, 0, 0, 0, 0, target_id));
}

inline void queue_framed_response(FakeScript& script, uint16_t type,
                                  const std::vector<uint8_t>& body,
                                  uint16_t target_id = 0) {
    beegfs::protocol::Writer writer;
    writer.bytes(std::span<const uint8_t>(body.data(), body.size()));
    queue_framed_response(script, type, writer, target_id);
}

}  // namespace beegfs::test
