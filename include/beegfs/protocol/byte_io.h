#pragma once

// BeeMsg-compatible byte reader/writer. Little-endian, bounds-checked.
// Encodings follow 3rd/beegfs/common/source/common/toolkit/serialization/Serialization.h.

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace beegfs::protocol {

class Reader {
  public:
    Reader(const uint8_t* data, size_t size) : data_(data), size_(size) {}
    explicit Reader(std::span<const uint8_t> data) : Reader(data.data(), data.size()) {}

    bool ok() const { return ok_; }
    size_t offset() const { return offset_; }
    size_t size() const { return size_; }
    size_t remaining() const { return offset_ <= size_ ? size_ - offset_ : 0; }

    uint8_t u8();
    uint16_t u16();
    uint32_t u32();
    uint64_t u64();
    int32_t i32() { return static_cast<int32_t>(u32()); }
    int64_t i64() { return static_cast<int64_t>(u64()); }

    void skip(size_t n);
    bool read_bytes(uint8_t* dst, size_t n);

    // Plain BeeGFS string: u32 length, bytes, NUL (no padding).
    std::string cstr();
    // Bare NUL-terminated string (used inside string lists).
    std::string raw_cstr();
    // stringAlign4: u32 length, bytes, NUL, then pad the whole field to a 4-byte multiple.
    std::string string4();

  private:
    bool need(size_t n);

    const uint8_t* data_;
    size_t size_;
    size_t offset_ = 0;
    bool ok_ = true;
};

class Writer {
  public:
    void u8(uint8_t v);
    void u16(uint16_t v);
    void u32(uint32_t v);
    void u64(uint64_t v);
    void i32(int32_t v) { u32(static_cast<uint32_t>(v)); }
    void i64(int64_t v) { u64(static_cast<uint64_t>(v)); }

    void bytes(std::span<const uint8_t> data);
    void bytes(std::string_view data) {
        bytes(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(data.data()),
                                       data.size()));
    }

    void cstr(std::string_view s);
    void string4(std::string_view s);

    const std::vector<uint8_t>& buffer() const { return buffer_; }
    size_t size() const { return buffer_.size(); }

  private:
    std::vector<uint8_t> buffer_;
};

}  // namespace beegfs::protocol
