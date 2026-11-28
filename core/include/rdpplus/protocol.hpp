#pragma once
#include <algorithm>
#include <bitset>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace rdpplus {
// All integers are little endian. Header: magic(4), version(1), type(1),
// payload size(2), session epoch(8), sequence(8). WebRTC protects integrity.
enum class Type : uint8_t {
  welcome = 1, move = 2, button = 3, wheel = 4, key = 5,
  release_all = 6, cursor = 7, ping = 8, pong = 9, text = 10,
  // Host advertises cursor capability bit 4; only then may a client subscribe,
  // and only subscribed clients receive cursor images.
  cursor_image = 11, cursor_subscribe = 12,
  // Capability 16: only on rdpplus-pointer-v1, with an independent sequence.
  pointer = 13,
  // Capability 128: native Windows multi-touch contacts (1..10 contacts).
  touch = 14,
};
inline constexpr size_t header_size = 24;
inline constexpr size_t max_payload = 4096;
inline void put(std::vector<uint8_t>& out, uint64_t value, size_t bytes) {
  for (size_t i = 0; i < bytes; ++i) out.push_back(uint8_t(value >> (8 * i)));
}
inline uint64_t get(std::span<const uint8_t> in, size_t offset, size_t bytes) {
  uint64_t result = 0;
  for (size_t i = 0; i < bytes; ++i) result |= uint64_t(in[offset + i]) << (8 * i);
  return result;
}
inline size_t payload_size(Type type) {
  switch (type) {
    case Type::welcome: return 8; // width, height
    case Type::move: return 8; // x, y in remote display pixels
    case Type::pointer: return 16; // x,y, sender monotonic ms; independent seq
    case Type::button: return 10; // x, y, button (0..4), down (0/1)
    case Type::wheel: return 16; // x, y, horizontal/vertical wheel units
    case Type::key: return 4; // Set-1 scan code incl E0 flag, down, repeat
    case Type::release_all: return 0;
    case Type::cursor: return 20; // applied seq(8), x,y, shape, visible, capabilities(2)
    case Type::ping: case Type::pong: return 8;
    case Type::text: return max_payload + 1; // variable UTF-16LE, see valid_payload_size
    case Type::cursor_image: return max_payload + 1; // variable chunk, see cursor_image.hpp
    case Type::cursor_subscribe: return 0;
    case Type::touch: return max_payload + 1; // variable: 1 + count * 12 (count 1..10)
  }
  return max_payload + 1;
}
inline bool valid_payload_size(Type type, size_t size) {
  if(type==Type::text)return size>=2 && size<=max_payload && size%2==0;
  if(type==Type::cursor_image)return size>=18 && size<=max_payload;
  if(type==Type::touch)return size>=13 && size<=121 && (size-1)%12==0;
  return size<=max_payload && size==payload_size(type);
}
struct Message {
  Type type;
  uint64_t epoch;
  uint64_t sequence;
  std::span<const uint8_t> payload;
};
inline std::optional<Message> decode(std::span<const uint8_t> data) {
  if (data.size() < header_size || get(data, 0, 4) != 0x31504452 || data[4] != 1)
    return std::nullopt;
  auto type = static_cast<Type>(data[5]);
  size_t size = get(data, 6, 2);
  if (!valid_payload_size(type,size) || data.size() != header_size + size)
    return std::nullopt;
  return Message{type, get(data, 8, 8), get(data, 16, 8), data.subspan(header_size)};
}
inline std::vector<uint8_t> encode(Type type, uint64_t epoch, uint64_t seq,
                                   std::span<const uint8_t> payload = {}) {
  if (!valid_payload_size(type,payload.size())) return {};
  std::vector<uint8_t> out;
  put(out, 0x31504452, 4); put(out, 1, 1); put(out, uint8_t(type), 1);
  put(out, payload.size(), 2); put(out, epoch, 8); put(out, seq, 8);
  out.insert(out.end(), payload.begin(), payload.end());
  return out;
}
// Input arrives on up to two reliable ordered channels (the media connection and
// a TCP-relayed backup) carrying the same numbered messages. Each number is
// applied once, whichever channel delivers it first; a message that only one
// channel carried may arrive after later numbers, so a recent window is kept.
class InputSequence {
 public:
  enum class Arrival { fresh, duplicate, invalid };
  static constexpr uint64_t window = 1024, max_jump = 4096;
  void reset(uint64_t epoch) { epoch_ = epoch; last_ = 0; seen_.reset(); }
  Arrival arrive(const Message& message) {
    const uint64_t seq = message.sequence;
    if (!epoch_ || message.epoch != epoch_ || !seq || seq > last_ + max_jump) return Arrival::invalid;
    if (seq <= last_) {
      if (last_ - seq >= window || seen_[seq % window]) return Arrival::duplicate;
      seen_[seq % window] = true;
      return Arrival::fresh;
    }
    // Forget the numbers that leave the window; skipped ones may still arrive.
    for (uint64_t n = seq - std::min(seq - last_, window) + 1; n < seq; ++n) seen_[n % window] = false;
    seen_[seq % window] = true;
    last_ = seq;
    return Arrival::fresh;
  }
  uint64_t last() const { return last_; }
 private:
  uint64_t epoch_ = 0;
  uint64_t last_ = 0;
  std::bitset<window> seen_;
};
}
