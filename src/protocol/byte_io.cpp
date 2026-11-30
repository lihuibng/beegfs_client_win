#include "beegfs/protocol/byte_io.h"

#include <cstring>

namespace beegfs::protocol {

bool Reader::need(size_t n) {
    if (!ok_ || n > size_ - offset_) {
        ok_ = false;
        return false;
    }
    return true;
}

uint8_t Reader::u8() {
    if (!need(1)) return 0;
    return data_[offset_++];
}

uint16_t Reader::u16() {
    if (!need(2)) return 0;
    uint16_t v = static_cast<uint16_t>(data_[offset_]) |
                 (static_cast<uint16_t>(data_[offset_ + 1]) << 8);
    offset_ += 2;
    return v;
}

uint32_t Reader::u32() {
    if (!need(4)) return 0;
    uint32_t v = static_cast<uint32_t>(data_[offset_]) |
                 (static_cast<uint32_t>(data_[offset_ + 1]) << 8) |
                 (static_cast<uint32_t>(data_[offset_ + 2]) << 16) |
                 (static_cast<uint32_t>(data_[offset_ + 3]) << 24);
    offset_ += 4;
    return v;
}

uint64_t Reader::u64() {
    // Atomic: do not consume half a 64-bit field on a short buffer.
    if (!need(8)) return 0;
    uint64_t lo = u32();
    uint64_t hi = u32();
    return lo | (hi << 32);
}

void Reader::skip(size_t n) {
    if (need(n)) offset_ += n;
}

bool Reader::read_bytes(uint8_t* dst, size_t n) {
    if (!need(n)) return false;
    std::memcpy(dst, data_ + offset_, n);
    offset_ += n;
    return true;
}

std::string Reader::cstr() {
    uint32_t len = u32();
    if (!need(len) || !need(1)) return {};
    std::string s(reinterpret_cast<const char*>(data_ + offset_), len);
    offset_ += len;
    if (u8() != 0) ok_ = false;
    return s;
}

std::string Reader::raw_cstr() {
    std::string s;
    while (offset_ < size_ && data_[offset_] != 0) s.push_back(static_cast<char>(data_[offset_++]));
    if (offset_ >= size_) {
        ok_ = false;
        return s;
    }
    ++offset_;
    return s;
}

std::string Reader::string4() {
    size_t start = offset_;
    uint32_t len = u32();
    if (!need(len) || !need(1)) return {};
    std::string s(reinterpret_cast<const char*>(data_ + offset_), len);
    offset_ += len;
    if (u8() != 0) ok_ = false;
    size_t field = offset_ - start;
    skip((4 - field % 4) % 4);
    return s;
}

void Writer::u8(uint8_t v) { buffer_.push_back(v); }

void Writer::u16(uint16_t v) {
    buffer_.push_back(static_cast<uint8_t>(v));
    buffer_.push_back(static_cast<uint8_t>(v >> 8));
}

void Writer::u32(uint32_t v) {
    for (int i = 0; i < 4; ++i) buffer_.push_back(static_cast<uint8_t>(v >> (8 * i)));
}

void Writer::u64(uint64_t v) {
    for (int i = 0; i < 8; ++i) buffer_.push_back(static_cast<uint8_t>(v >> (8 * i)));
}

void Writer::bytes(std::span<const uint8_t> data) {
    buffer_.insert(buffer_.end(), data.begin(), data.end());
}

void Writer::cstr(std::string_view s) {
    u32(static_cast<uint32_t>(s.size()));
    bytes(s);
    u8(0);
}

void Writer::string4(std::string_view s) {
    size_t start = buffer_.size();
    u32(static_cast<uint32_t>(s.size()));
    bytes(s);
    u8(0);
    while ((buffer_.size() - start) % 4 != 0) u8(0);
}

}  // namespace beegfs::protocol
