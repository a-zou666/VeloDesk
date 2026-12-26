#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>
#include "rdpplus/rdpt/envelope.hpp"

namespace rdpplus::rdpt {
// RDPT datagram format, little-endian. Every datagram starts with
//   u16 magic 0x5452 ("RT") | u8 version 1 | u8 type | u32 session | u32 sequence
// SHARD (1):    + u32 frame | u32 frame size | u32 capture ms | u8 block | u8 blocks | u8 k |
//                 u8 shard index | u8 flags (key/recovery/droppable/GDR/final) | u8 0 | u16 shard length | shard
// FEEDBACK (2): + u32 received | u32 lost | u32 loss runs (since the previous feedback) |
//                 u8 flags (bit0 key wanted, bit1 has_ack, bit2 ref_invalid) | u8 nack count | u16 queueing delay ms |
//                 nack count x (u32 frame | u8 block, 0xFF = whole frame | u8 shards held | u16 0)
//                 optional fields in bit order: u32 ack_frame, (u32 delivered_bytes, u16 window_ms),
//                 u32 decoded_frame, u32 idle_epoch. Delivery and decoding are independent.
// PING (3) / PONG (4): + u32 sender clock in microseconds (echoed unchanged in PONG).
// WINDOW_PARITY (5): + u32 base_seq | u16 window_len | u16 payload_len | u32 seed | parity
// BUNDLE (6): + u8 count | u8 0 | count x (u16 length | complete shard)
// A video frame is u16 width | u16 height | u8 flags (bit0 key) | u8 codec | 2 x 0
// followed by an Annex B access unit.
constexpr uint16_t magic = 0x5452;
constexpr uint8_t version = 1;
enum class Type : uint8_t { shard = 1, feedback = 2, ping = 3, pong = 4, window_parity = 5, bundle = 6 };
constexpr size_t common_size = 12, shard_header_size = 32, feedback_header_size = 28, nack_size = 8;
constexpr size_t max_nacks = 64;
// A sender keeps the current frame and this many preceding frame IDs for repair.
constexpr uint32_t frame_repair_window = 64;
constexpr uint8_t whole_frame = 0xFF;
constexpr uint8_t shard_flag_key = 1, shard_flag_recovery = 2, shard_flag_droppable = 4,
                  shard_flag_gdr = 8, shard_flag_final_static = 16;
constexpr uint8_t feedback_flag_key = 1, feedback_flag_ack = 2, feedback_flag_ref_invalid = 4,
                  feedback_flag_delivery = 8, feedback_flag_decoded = 16, feedback_flag_idle = 32;
// Keeps a datagram well under the 1280-byte IPv6 minimum MTU once encryption is added.
constexpr size_t max_shard_payload = 1100;
constexpr size_t max_data_shards_per_block = 64;
constexpr size_t video_header_size = 8;

namespace detail {
inline void put(std::vector<uint8_t>& out, uint64_t v, int n) { for (int i = 0; i < n; ++i) out.push_back(uint8_t(v >> (8 * i))); }
inline uint64_t get(const uint8_t* p, int n) { uint64_t v = 0; for (int i = 0; i < n; ++i) v |= uint64_t(p[i]) << (8 * i); return v; }
inline void common(std::vector<uint8_t>& out, Type type, uint32_t session, uint32_t seq) {
  put(out, magic, 2); put(out, version, 1); put(out, uint8_t(type), 1); put(out, session, 4); put(out, seq, 4);
}
}  // namespace detail

struct Common { Type type; uint32_t session, seq; };
inline std::optional<Common> decode_common(const uint8_t* p, size_t n) {
  if (!p || n < common_size || n > max_plaintext || detail::get(p, 2) != magic || p[2] != version) return std::nullopt;
  if (p[3] < 1 || p[3] > uint8_t(Type::bundle)) return std::nullopt;
  if (Type(p[3]) == Type::ping || Type(p[3]) == Type::pong) {
    if (n != common_size + 4) return std::nullopt;
  } else if (!detail::get(p + 4, 4)) return std::nullopt;
  return Common{Type(p[3]), uint32_t(detail::get(p + 4, 4)), uint32_t(detail::get(p + 8, 4))};
}

// A paced sender may discard queued frames and send repairs before older shards.
// LossWindow must see the order on the wire, independent of packet construction.
// This field is inside the encrypted payload, separate from the AEAD counter.
inline bool set_shard_sequence(std::vector<uint8_t>& packet, uint32_t sequence) {
  const auto header = decode_common(packet.data(), packet.size());
  if (!header || header->type != Type::shard || packet.size() < shard_header_size) return false;
  for (int i = 0; i < 4; ++i) packet[8 + i] = uint8_t(sequence >> (8 * i));
  return true;
}

// Stamp each shard when it leaves the local pacer, so receiver queue delay excludes
// time spent waiting behind other shards in the sender's queue.
inline bool set_shard_capture_ms(std::vector<uint8_t>& packet, uint32_t tx_ms) {
  const auto header = decode_common(packet.data(), packet.size());
  if (!header || header->type != Type::shard || packet.size() < shard_header_size) return false;
  for (int i = 0; i < 4; ++i) packet[20 + i] = uint8_t(tx_ms >> (8 * i));
  return true;
}

// How a frame is cut into shards and FEC blocks. Both ends derive it from the frame size alone.
struct Layout {
  uint16_t shard_len = 0;
  std::vector<uint8_t> ks;  // data shards per block
  size_t shards() const { size_t n = 0; for (auto k : ks) n += k; return n; }
  size_t first_shard(size_t block) const { size_t n = 0; for (size_t b = 0; b < block; ++b) n += ks[b]; return n; }
};
inline std::optional<Layout> layout(uint32_t size) {
  if (size == 0 || size > 255 * max_shard_payload * max_data_shards_per_block) return std::nullopt;
  const size_t n = (size + max_shard_payload - 1) / max_shard_payload;
  const size_t blocks = (n + max_data_shards_per_block - 1) / max_data_shards_per_block;
  if (blocks > 255) return std::nullopt;
  Layout l;
  l.shard_len = uint16_t((size + n - 1) / n);
  for (size_t b = 0; b < blocks; ++b) l.ks.push_back(uint8_t(n / blocks + (b < n % blocks ? 1 : 0)));
  return l;
}

struct ShardHeader {
  uint32_t session = 0, seq = 0, frame = 0, size = 0, capture_ms = 0;
  uint8_t block = 0, blocks = 0, k = 0, index = 0, flags = 0;
  uint16_t len = 0;
  bool key() const { return (flags & shard_flag_key) != 0; }
  bool recovery() const { return (flags & shard_flag_recovery) != 0; }
  bool droppable() const { return (flags & shard_flag_droppable) != 0; }
  bool gdr() const { return (flags & shard_flag_gdr) != 0; }
  bool final_static() const { return (flags & shard_flag_final_static) != 0; }
};
inline bool valid_shard_header(const ShardHeader& h, bool idle) {
  return h.session && h.size && h.size <= 255 * max_shard_payload * max_data_shards_per_block &&
      h.len && h.len <= max_shard_payload && h.k && h.k <= max_data_shards_per_block &&
      h.block < h.blocks && h.index < 255 && !(h.flags & 0xe0) &&
      (!h.final_static() || idle) && !(h.droppable() && (h.key() || h.recovery() || h.final_static()));
}
inline std::vector<uint8_t> encode_shard(const ShardHeader& h, const uint8_t* shard, bool idle = false) {
  if (!shard || !valid_shard_header(h, idle)) return {};
  std::vector<uint8_t> out;
  out.reserve(shard_header_size + h.len);
  detail::common(out, Type::shard, h.session, h.seq);
  detail::put(out, h.frame, 4); detail::put(out, h.size, 4); detail::put(out, h.capture_ms, 4);
  detail::put(out, h.block, 1); detail::put(out, h.blocks, 1); detail::put(out, h.k, 1); detail::put(out, h.index, 1);
  detail::put(out, h.flags, 1); detail::put(out, 0, 1); detail::put(out, h.len, 2);
  out.insert(out.end(), shard, shard + h.len);
  return out;
}
// Returns the header when the datagram is a well-formed shard; the payload follows the header.
inline std::optional<ShardHeader> decode_shard(const uint8_t* p, size_t n, bool idle = false) {
  auto c = decode_common(p, n);
  if (!c || c->type != Type::shard || n < shard_header_size) return std::nullopt;
  ShardHeader h;
  h.session = c->session; h.seq = c->seq;
  h.frame = uint32_t(detail::get(p + 12, 4)); h.size = uint32_t(detail::get(p + 16, 4)); h.capture_ms = uint32_t(detail::get(p + 20, 4));
  h.block = p[24]; h.blocks = p[25]; h.k = p[26]; h.index = p[27]; h.flags = p[28];
  h.len = uint16_t(detail::get(p + 30, 2));
  if (n != shard_header_size + h.len || p[29] || !valid_shard_header(h, idle)) return std::nullopt;
  return h;
}

constexpr size_t max_bundle_shards = 4, bundle_header_size = common_size + 2;
using DatagramView = std::span<const uint8_t>;

// A bundle never changes the priority of an inner packet. Keep parity for
// disposable frames separate even when it shares a relay priority with key RS.
inline bool same_bundle_class(const ShardHeader& a, const ShardHeader& b) {
  return a.session == b.session && (a.index >= a.k) == (b.index >= b.k) &&
      (a.key() || a.recovery()) == (b.key() || b.recovery()) && a.droppable() == b.droppable();
}
struct BundleView {
  uint32_t session, seq;
  size_t count;
  std::array<DatagramView, max_bundle_shards> shards{};
};
inline bool valid_bundle(const BundleView& b, bool idle) {
  if (!b.session || b.count < 2 || b.count > max_bundle_shards) return false;
  size_t bytes = bundle_header_size;
  std::array<ShardHeader, max_bundle_shards> headers{};
  for (size_t i = 0; i < b.count; ++i) {
    auto d = b.shards[i];
    auto h = decode_shard(d.data(), d.size(), idle);
    if (!h || h->session != b.session || (i && !same_bundle_class(*h, headers[0]))) return false;
    for (size_t j = 0; j < i; ++j) if (headers[j].seq == h->seq) return false;
    headers[i] = *h;
    bytes += 2 + d.size();
  }
  return bytes <= max_plaintext;
}
inline std::vector<uint8_t> encode_bundle(const BundleView& b, bool idle = false) {
  if (!valid_bundle(b, idle)) return {};
  std::vector<uint8_t> out;
  out.reserve(max_plaintext);
  detail::common(out, Type::bundle, b.session, b.seq);
  detail::put(out, b.count, 1);
  detail::put(out, 0, 1);
  for (size_t i = 0; i < b.count; ++i) {
    const auto d = b.shards[i];
    detail::put(out, d.size(), 2);
    out.insert(out.end(), d.begin(), d.end());
  }
  return out;
}
inline std::vector<uint8_t> encode_bundle(uint32_t session, uint32_t seq,
    const std::vector<std::vector<uint8_t>>& packets, bool idle = false) {
  if (packets.size() > max_bundle_shards) return {};
  BundleView b{session, seq, packets.size()};
  for (size_t i = 0; i < b.count; ++i) b.shards[i] = packets[i];
  return encode_bundle(b, idle);
}
// Views borrow the decrypted datagram. Validate the entire bundle before dispatch.
inline std::optional<BundleView> decode_bundle(const uint8_t* p, size_t n, bool idle = false) {
  const auto c = decode_common(p, n);
  if (!c || c->type != Type::bundle || n < bundle_header_size || p[13] ||
      p[12] < 2 || p[12] > max_bundle_shards) return std::nullopt;
  BundleView b{c->session, c->seq, p[12]};
  size_t pos = bundle_header_size;
  for (size_t i = 0; i < b.count; ++i) {
    if (n - pos < 2) return std::nullopt;
    const size_t len = size_t(detail::get(p + pos, 2));
    pos += 2;
    if (len > n - pos) return std::nullopt;
    b.shards[i] = DatagramView(p + pos, len);
    pos += len;
  }
  if (pos != n || !valid_bundle(b, idle)) return std::nullopt;
  return b;
}

struct Nack { uint32_t frame = 0; uint8_t block = whole_frame, have = 0; };
struct Feedback {
  uint32_t session = 0, seq = 0, received = 0, lost = 0, runs = 0;
  bool key_request = false;
  uint16_t delay_ms = 0;  // receiver-measured queueing delay (rdpt/rate.hpp)
  std::vector<Nack> nacks;
  bool ref_invalid = false;
  bool has_ack = false;
  uint32_t ack_frame = 0;
  bool has_delivery = false;
  uint32_t delivered_bytes = 0;
  uint16_t delivery_window_ms = 0;
  bool has_decoded = false;
  uint32_t decoded_frame = 0;
  bool has_idle = false;
  uint32_t idle_epoch = 0;
};
inline bool valid_feedback(const Feedback& f) {
  if (!f.session || f.nacks.size() > max_nacks || (f.has_delivery && !f.delivery_window_ms) ||
      (f.ref_invalid && (!f.has_ack || f.key_request)) ||
      (f.has_idle && (!f.has_decoded || f.ref_invalid || f.key_request))) return false;
  for (const auto& nack : f.nacks)
    if (nack.have >= max_data_shards_per_block || (nack.block == whole_frame && nack.have)) return false;
  return true;
}
inline size_t feedback_size(const Feedback& f, size_t count) {
  return feedback_header_size + count * nack_size + (f.has_ack ? 4 : 0) +
      (f.has_delivery ? 6 : 0) + (f.has_decoded ? 4 : 0) + (f.has_idle ? 4 : 0);
}
inline std::vector<uint8_t> encode_feedback(const Feedback& f) {
  std::vector<uint8_t> out;
  if (!valid_feedback(f)) return {};
  const size_t count = f.nacks.size();
  const uint8_t flags = uint8_t((f.key_request ? feedback_flag_key : 0) |
      (f.has_ack ? feedback_flag_ack : 0) | (f.ref_invalid ? feedback_flag_ref_invalid : 0) |
      (f.has_delivery ? feedback_flag_delivery : 0) | (f.has_decoded ? feedback_flag_decoded : 0) |
      (f.has_idle ? feedback_flag_idle : 0));
  out.reserve(feedback_size(f, count));
  detail::common(out, Type::feedback, f.session, f.seq);
  detail::put(out, f.received, 4); detail::put(out, f.lost, 4); detail::put(out, f.runs, 4);
  detail::put(out, flags, 1); detail::put(out, count, 1); detail::put(out, f.delay_ms, 2);
  for (size_t i = 0; i < count; ++i) { detail::put(out, f.nacks[i].frame, 4); detail::put(out, f.nacks[i].block, 1); detail::put(out, f.nacks[i].have, 1); detail::put(out, 0, 2); }
  if (f.has_ack) detail::put(out, f.ack_frame, 4);
  if (f.has_delivery) { detail::put(out, f.delivered_bytes, 4); detail::put(out, f.delivery_window_ms, 2); }
  if (f.has_decoded) detail::put(out, f.decoded_frame, 4);
  if (f.has_idle) detail::put(out, f.idle_epoch, 4);
  return out;
}
inline std::optional<Feedback> decode_feedback(const uint8_t* p, size_t n, uint32_t expected_session = 0) {
  auto c = decode_common(p, n);
  if (!c || c->type != Type::feedback || n < feedback_header_size || (expected_session && c->session != expected_session)) return std::nullopt;
  Feedback f;
  f.session = c->session; f.seq = c->seq;
  f.received = uint32_t(detail::get(p + 12, 4)); f.lost = uint32_t(detail::get(p + 16, 4)); f.runs = uint32_t(detail::get(p + 20, 4));
  const uint8_t flags = p[24];
  if (flags & 0xc0) return std::nullopt;
  f.key_request = (flags & feedback_flag_key) != 0;
  f.has_ack = (flags & feedback_flag_ack) != 0;
  f.ref_invalid = (flags & feedback_flag_ref_invalid) != 0;
  f.has_delivery = (flags & feedback_flag_delivery) != 0;
  f.has_decoded = (flags & feedback_flag_decoded) != 0;
  f.has_idle = (flags & feedback_flag_idle) != 0;
  f.delay_ms = uint16_t(detail::get(p + 26, 2));
  const size_t count = p[25];
  const size_t expected = feedback_size(f, count);
  if (count > max_nacks || n != expected) return std::nullopt;
  for (size_t i = 0; i < count; ++i) {
    const uint8_t* q = p + feedback_header_size + i * nack_size;
    if (q[6] || q[7]) return std::nullopt;
    f.nacks.push_back({uint32_t(detail::get(q, 4)), q[4], q[5]});
  }
  const auto* ext = p + feedback_header_size + count * nack_size;
  if (f.has_ack) { f.ack_frame = uint32_t(detail::get(ext, 4)); ext += 4; }
  if (f.has_delivery) {
    f.delivered_bytes = uint32_t(detail::get(ext, 4));
    f.delivery_window_ms = uint16_t(detail::get(ext + 4, 2));
    ext += 6;
  }
  if (f.has_decoded) { f.decoded_frame = uint32_t(detail::get(ext, 4)); ext += 4; }
  if (f.has_idle) f.idle_epoch = uint32_t(detail::get(ext, 4));
  if (!valid_feedback(f)) return std::nullopt;
  return f;
}
struct VideoHeader { uint16_t width = 0, height = 0; bool key = false; uint8_t codec = 0; };
inline std::vector<uint8_t> video_payload(uint16_t width, uint16_t height, bool key, const uint8_t* au, size_t n, uint8_t codec = 0) {
  std::vector<uint8_t> out;
  out.reserve(video_header_size + n);
  detail::put(out, width, 2); detail::put(out, height, 2); detail::put(out, key ? 1 : 0, 1); detail::put(out, codec, 1); detail::put(out, 0, 2);
  out.insert(out.end(), au, au + n);
  return out;
}
inline std::optional<VideoHeader> decode_video_header(const uint8_t* p, size_t n) {
  if (!p || n <= video_header_size || (p[4] & 0xfe) || p[6] || p[7]) return std::nullopt;
  VideoHeader h{uint16_t(detail::get(p, 2)), uint16_t(detail::get(p + 2, 2)), (p[4] & 1) != 0, p[5]};
  if (!h.width || !h.height) return std::nullopt;
  return h;
}
struct WindowParityHeader { uint32_t session = 0, seq = 0, base_seq = 0, seed = 0; uint16_t window_len = 0, payload_len = 0; };
constexpr size_t parity_header_size = 24;
constexpr uint16_t max_window_shards = 64;
constexpr uint32_t max_swrs_row = 190;
inline bool valid_window(const WindowParityHeader& h, bool swrs) {
  if (!h.session || !h.window_len || h.window_len > max_window_shards || !h.payload_len ||
      h.payload_len > 1150) return false;
  return !swrs || (h.window_len >= 4 && h.seed <= max_swrs_row &&
      h.payload_len > shard_header_size - common_size &&
      h.payload_len <= shard_header_size - common_size + max_shard_payload);
}
inline std::vector<uint8_t> encode_window_parity(const WindowParityHeader& h, const uint8_t* bytes, bool swrs = false) {
  if (!bytes || !valid_window(h, swrs)) return {};
  std::vector<uint8_t> out;
  out.reserve(parity_header_size + h.payload_len);
  detail::common(out, Type::window_parity, h.session, h.seq);
  detail::put(out, h.base_seq, 4); detail::put(out, h.window_len, 2);
  detail::put(out, h.payload_len, 2); detail::put(out, h.seed, 4);
  out.insert(out.end(), bytes, bytes + h.payload_len);
  return out;
}
inline std::optional<WindowParityHeader> decode_window_parity(const uint8_t* p, size_t n, bool swrs = false) {
  auto c = decode_common(p, n);
  if (!c || c->type != Type::window_parity || n < parity_header_size) return std::nullopt;
  WindowParityHeader h{c->session, c->seq, uint32_t(detail::get(p + 12, 4)), uint32_t(detail::get(p + 20, 4)),
                       uint16_t(detail::get(p + 16, 2)), uint16_t(detail::get(p + 18, 2))};
  if (!valid_window(h, swrs) || n != parity_header_size + h.payload_len) return std::nullopt;
  return h;
}
inline std::vector<uint8_t> encode_ping(Type type, uint32_t session, uint32_t seq, uint32_t time_ms) {
  std::vector<uint8_t> out;
  if (type != Type::ping && type != Type::pong) return {};
  detail::common(out, type, session, seq);
  detail::put(out, time_ms, 4);
  return out;
}
}  // namespace rdpplus::rdpt
