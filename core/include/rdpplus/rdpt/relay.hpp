#pragma once
#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace rdpplus::rdpt {
// RDPT relay (services/signal/rdpt_relay.go), the only RDPT media path.
// It shares the TURN server's UDP port:
// STUN/TURN datagrams start with 0x00-0x7F, RDPT envelopes with 0xD7, relay control with 0xA5.
// The relay never sees the AES key; it only forwards sealed envelopes between the two ends of
// a pair. Control datagrams are clear text (little-endian):
//   u8 0xA5 | u8 version 1 | u8 type | u8 role (1 host, 2 client) | 16-byte pair token
//   BIND    (1, end -> relay): + u64 nonce (grows per end) | u8 username length | username |
//                              20-byte HMAC-SHA1(key = TURN password, every byte before it)
//   BOUND   (2, relay -> end): + u8 other end bound (0/1)
//   REFUSED (3, relay -> end): + u8 reason (1 credentials, 2 capacity, 3 pair mismatch)
// The username/password are the TURN credentials both ends already hold for the room, so only
// the two ends of one room can join a pair. The token is random per RDPT attempt; the client
// makes it and sends it to the host inside the authenticated data channel ("relay" offer line).
// After BOUND, envelopes an end sends to the relay reach the other end from the relay's
// address. A verified endpoint remains fixed for the session.
constexpr uint8_t relay_magic = 0xA5, relay_version = 1;
enum class RelayType : uint8_t { bind = 1, bound = 2, refused = 3 };
constexpr uint8_t relay_host = 1, relay_client = 2;
constexpr size_t relay_head = 20, relay_mac = 20, max_relay_username = 128, max_relays = 2;
using RelayToken = std::array<uint8_t, 16>;

// Read the UDP relay endpoint from the room's TURN URL.
inline std::optional<std::pair<std::string, uint16_t>> relay_server_from_url(const std::string& url) {
  if (!url.starts_with("turn:")) return std::nullopt;
  std::string rest = url.substr(5);
  const auto query = rest.find('?');
  if (query != std::string::npos) {
    if (rest.substr(query + 1) != "transport=udp") return std::nullopt;
    rest.resize(query);
  }
  std::string host, port = "3478";
  if (!rest.empty() && rest.front() == '[') {
    const auto close = rest.find(']');
    if (close == std::string::npos) return std::nullopt;
    host = rest.substr(1, close - 1);
    if (close + 1 < rest.size()) {
      if (rest[close + 1] != ':') return std::nullopt;
      port = rest.substr(close + 2);
    }
  } else {
    const auto colon = rest.rfind(':');
    host = colon == std::string::npos ? rest : rest.substr(0, colon);
    if (colon != std::string::npos) port = rest.substr(colon + 1);
    if (host.find(':') != std::string::npos) return std::nullopt;
  }
  if (host.empty() || host.find('@') != std::string::npos) return std::nullopt;
  uint16_t value = 0;
  const auto result = std::from_chars(port.data(), port.data() + port.size(), value);
  if (result.ec != std::errc{} || result.ptr != port.data() + port.size() || value == 0) return std::nullopt;
  return std::pair<std::string, uint16_t>{host, value};
}

namespace sha1_detail {
inline uint32_t rol(uint32_t v, int s) { return (v << s) | (v >> (32 - s)); }
}
// Portable SHA-1 (only used for HMAC here, which stays sound with SHA-1).
inline std::array<uint8_t, 20> sha1(const uint8_t* data, size_t n) {
  uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
  std::vector<uint8_t> m(data, data + n);
  m.push_back(0x80);
  while (m.size() % 64 != 56) m.push_back(0);
  const uint64_t bits = uint64_t(n) * 8;
  for (int i = 7; i >= 0; --i) m.push_back(uint8_t(bits >> (8 * i)));
  for (size_t off = 0; off < m.size(); off += 64) {
    uint32_t w[80];
    for (int i = 0; i < 16; ++i) w[i] = uint32_t(m[off + 4 * i]) << 24 | uint32_t(m[off + 4 * i + 1]) << 16 | uint32_t(m[off + 4 * i + 2]) << 8 | m[off + 4 * i + 3];
    for (int i = 16; i < 80; ++i) w[i] = sha1_detail::rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; ++i) {
      uint32_t f, k;
      if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
      else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
      else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
      else { f = b ^ c ^ d; k = 0xCA62C1D6; }
      const uint32_t t = sha1_detail::rol(a, 5) + f + e + k + w[i];
      e = d; d = c; c = sha1_detail::rol(b, 30); b = a; a = t;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
  }
  std::array<uint8_t, 20> out{};
  for (int i = 0; i < 5; ++i) for (int j = 0; j < 4; ++j) out[size_t(4 * i + j)] = uint8_t(h[i] >> (24 - 8 * j));
  return out;
}
inline std::array<uint8_t, 20> hmac_sha1(const std::string& key, const uint8_t* data, size_t n) {
  std::array<uint8_t, 64> k{};
  if (key.size() > 64) { auto d = sha1(reinterpret_cast<const uint8_t*>(key.data()), key.size()); std::memcpy(k.data(), d.data(), d.size()); }
  else std::memcpy(k.data(), key.data(), key.size());
  std::vector<uint8_t> inner(64 + n), outer(64 + 20);
  for (size_t i = 0; i < 64; ++i) { inner[i] = k[i] ^ 0x36; outer[i] = k[i] ^ 0x5C; }
  if (n) std::memcpy(inner.data() + 64, data, n);
  auto ih = sha1(inner.data(), inner.size());
  std::memcpy(outer.data() + 64, ih.data(), ih.size());
  return sha1(outer.data(), outer.size());
}

inline bool is_relay_control(const uint8_t* p, size_t n) { return n >= relay_head + 1 && p[0] == relay_magic && p[1] == relay_version; }
inline std::vector<uint8_t> encode_relay_bind(uint8_t role, const RelayToken& token, uint64_t nonce, const std::string& username, const std::string& password) {
  if ((role != relay_host && role != relay_client) || username.empty() ||
      username.size() > max_relay_username || password.empty() || !nonce) return {};
  std::vector<uint8_t> out = {relay_magic, relay_version, uint8_t(RelayType::bind), role};
  out.insert(out.end(), token.begin(), token.end());
  for (int i = 0; i < 8; ++i) out.push_back(uint8_t(nonce >> (8 * i)));
  const size_t ulen = username.size();
  out.push_back(uint8_t(ulen));
  out.insert(out.end(), username.begin(), username.begin() + ptrdiff_t(ulen));
  const auto mac = hmac_sha1(password, out.data(), out.size());
  out.insert(out.end(), mac.begin(), mac.end());
  return out;
}
struct RelayReply { RelayType type; uint8_t role; RelayToken token; uint8_t value; };
// BOUND or REFUSED from the relay; these are hints only (the AES-authenticated ping that
// later arrives through the relay is the real proof of the path).
inline std::optional<RelayReply> decode_relay_reply(const uint8_t* p, size_t n) {
  if (!is_relay_control(p, n) || n != relay_head + 1) return std::nullopt;
  if (p[2] != uint8_t(RelayType::bound) && p[2] != uint8_t(RelayType::refused)) return std::nullopt;
  if ((p[3] != relay_host && p[3] != relay_client) ||
      (p[2] == uint8_t(RelayType::bound) && p[20] > 1)) return std::nullopt;
  RelayReply r{RelayType(p[2]), p[3], {}, p[20]};
  std::memcpy(r.token.data(), p + 4, 16);
  return r;
}
}  // namespace rdpplus::rdpt
