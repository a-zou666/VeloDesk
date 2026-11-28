#pragma once
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace rdpplus::rdpt {
// Minimal STUN (RFC 5389) Binding: learns the public address a NAT gives the RDPT socket,
// from the same server WebRTC already uses. Responses are told apart from RDPT envelopes by
// the first byte (0x01 vs 0xD7) and the magic cookie.
constexpr uint32_t stun_cookie = 0x2112A442;
inline std::vector<uint8_t> stun_request(const std::array<uint8_t, 12>& txn) {
  std::vector<uint8_t> r = {0x00, 0x01, 0x00, 0x00, 0x21, 0x12, 0xA4, 0x42};
  r.insert(r.end(), txn.begin(), txn.end());
  return r;
}
inline bool is_stun(const uint8_t* p, size_t n) {
  return n >= 20 && (p[0] & 0xC0) == 0 && p[4] == 0x21 && p[5] == 0x12 && p[6] == 0xA4 && p[7] == 0x42;
}
struct MappedAddress { bool v6 = false; std::array<uint8_t, 16> ip{}; uint16_t port = 0; };
// The XOR-MAPPED-ADDRESS (or plain MAPPED-ADDRESS) of a Binding success response for txn.
inline std::optional<MappedAddress> stun_mapped(const uint8_t* p, size_t n, const std::array<uint8_t, 12>& txn) {
  if (!is_stun(p, n) || p[0] != 0x01 || p[1] != 0x01) return std::nullopt;
  for (int i = 0; i < 12; ++i) if (p[8 + i] != txn[size_t(i)]) return std::nullopt;
  const size_t len = size_t(p[2]) << 8 | p[3];
  if (20 + len > n) return std::nullopt;
  std::optional<MappedAddress> plain;
  for (size_t at = 20; at + 4 <= 20 + len;) {
    const uint16_t type = uint16_t(p[at] << 8 | p[at + 1]), alen = uint16_t(p[at + 2] << 8 | p[at + 3]);
    const uint8_t* v = p + at + 4;
    if (at + 4 + alen > 20 + len) break;
    if ((type == 0x0020 || type == 0x0001) && alen >= 8) {
      MappedAddress m;
      const bool x = type == 0x0020;
      m.v6 = v[1] == 0x02;
      m.port = uint16_t(v[2] << 8 | v[3]);
      if (x) m.port ^= 0x2112;
      const size_t ipn = m.v6 ? 16 : 4;
      if (alen >= 4 + ipn) {
        for (size_t i = 0; i < ipn; ++i) {
          uint8_t mask = 0;
          if (x) mask = i < 4 ? uint8_t(stun_cookie >> (24 - 8 * i)) : txn[i - 4];
          m.ip[i] = v[4 + i] ^ mask;
        }
        if (x) return m;
        plain = m;
      }
    }
    at += 4 + ((alen + 3u) & ~3u);
  }
  return plain;
}
// "turn:host:port?transport=udp" -> host and port. TCP-only relays have no STUN on UDP.
inline std::optional<std::pair<std::string, uint16_t>> stun_server_from_url(const std::string& url) {
  const size_t start = url.find(':');
  if (start == std::string::npos) return std::nullopt;
  const std::string scheme = url.substr(0, start);
  if (scheme != "turn" && scheme != "stun") return std::nullopt;
  if (url.find("transport=tcp") != std::string::npos) return std::nullopt;
  std::string rest = url.substr(start + 1);
  rest = rest.substr(0, rest.find('?'));
  if (auto at = rest.find('@'); at != std::string::npos) rest = rest.substr(at + 1);
  std::string host, port = "3478";
  if (!rest.empty() && rest[0] == '[') {
    const auto close = rest.find(']');
    if (close == std::string::npos) return std::nullopt;
    host = rest.substr(1, close - 1);
    if (close + 1 < rest.size() && rest[close + 1] == ':') port = rest.substr(close + 2);
  } else {
    const auto colon = rest.rfind(':');
    host = colon == std::string::npos ? rest : rest.substr(0, colon);
    if (colon != std::string::npos) port = rest.substr(colon + 1);
  }
  if (host.empty()) return std::nullopt;
  try { const int p = std::stoi(port); if (p <= 0 || p > 65535) return std::nullopt; return std::make_pair(host, uint16_t(p)); } catch (...) { return std::nullopt; }
}
}  // namespace rdpplus::rdpt
