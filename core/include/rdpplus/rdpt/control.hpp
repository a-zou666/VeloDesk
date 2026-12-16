#pragma once
#include <array>
#include <charconv>
#include <cstdio>
#include <cstdint>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace rdpplus::rdpt {
// RDPT is negotiated over the reliable "rdpplus-rdpt-v1" data channel, which already runs
// inside the authenticated DTLS session; the AES-256-GCM key for the UDP path travels there.
//   client -> host  "rdpt-offer 1\nkey <64 hex>\nsession <u32>\nrelay <token>\nrcand <ip> <port>\n..."
//   host   -> client "rdpt-answer 1\nrelay 1\n..."   or "rdpt-reject <reason>"
// PING and PONG carry the sender's clock in microseconds (u32, wraps; only differences count).
//   client -> host  "rdpt-start"   once a PONG proved the path, host starts the stream
//   client -> host  "rdpt-active"  first RDPT frame submitted to the renderer
//   either way      "rdpt-stop <reason>" ends the RDPT stream
// The relay is mandatory. Both ends bind the same relay and keep the selected relay endpoint for
// the whole RDPT session. No direct candidates or second-network advertisements are exchanged.
struct Candidate {
  std::string ip;
  uint16_t port = 0;
  bool operator==(const Candidate&) const = default;
};
struct Offer {
  std::array<uint8_t, 32> key{};
  uint32_t session = 0;
  bool rfi = false;
  bool prio = false, t1 = false, deliv = false, swfec = false, hevc = false;
  std::array<uint8_t, 16> relay_token{};
  std::vector<Candidate> relays;  // at most 2 endpoints of the configured relay
};
constexpr size_t max_relay_candidates = 2;
struct Answer { bool rfi = false; bool prio = false, t1 = false, deliv = false, swfec = false, hevc = false; };

inline std::string to_hex(const uint8_t* p, size_t n) {
  static const char* digits = "0123456789abcdef";
  std::string s;
  for (size_t i = 0; i < n; ++i) { s += digits[p[i] >> 4]; s += digits[p[i] & 15]; }
  return s;
}
inline std::optional<std::vector<uint8_t>> from_hex(const std::string& s) {
  if (s.size() % 2) return std::nullopt;
  auto nibble = [](char c) -> int { if (c >= '0' && c <= '9') return c - '0'; if (c >= 'a' && c <= 'f') return c - 'a' + 10; if (c >= 'A' && c <= 'F') return c - 'A' + 10; return -1; };
  std::vector<uint8_t> out;
  for (size_t i = 0; i < s.size(); i += 2) {
    const int a = nibble(s[i]), b = nibble(s[i + 1]);
    if (a < 0 || b < 0) return std::nullopt;
    out.push_back(uint8_t(a * 16 + b));
  }
  return out;
}
inline bool plausible_ip(const std::string& ip) {
  if (ip.empty() || ip.size() > 45) return false;
  for (char c : ip) if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F') || c == '.' || c == ':')) return false;
  return true;
}
// Logs say what kind of path RDPT took, never the address itself.
inline const char* address_class(const std::string& ip) {
  if (ip.find(':') != std::string::npos) {
    if (ip == "::1") return "loopback";
    if (ip.rfind("fe80", 0) == 0) return "link6";
    if (ip.rfind("fc", 0) == 0 || ip.rfind("fd", 0) == 0) return "ula6";
    return "ipv6";
  }
  unsigned a = 0, b = 0;
  if (std::sscanf(ip.c_str(), "%u.%u", &a, &b) != 2) return "unknown";
  if (a == 127) return "loopback";
  if (a == 10 || (a == 172 && b >= 16 && b <= 31) || (a == 192 && b == 168)) return "lan4";
  if (a == 100 && b >= 64 && b <= 127) return "cgnat4";
  return "wan4";
}
inline std::optional<Candidate> parse_candidate(const std::string& rest) {
  std::istringstream in(rest);
  Candidate c; long port = 0; std::string extra;
  if (!(in >> c.ip >> port) || (in >> extra) || port <= 0 || port > 65535 || !plausible_ip(c.ip)) return std::nullopt;
  c.port = uint16_t(port);
  return c;
}
inline std::string relay_candidate_lines(const std::vector<Candidate>& cs) {
  std::string s;
  for (size_t i = 0; i < cs.size() && i < max_relay_candidates; ++i) s += "rcand " + cs[i].ip + " " + std::to_string(cs[i].port) + "\n";
  return s;
}
inline std::string encode_offer(const Offer& o) {
  std::string s = "rdpt-offer 1\nkey " + to_hex(o.key.data(), o.key.size()) + "\nsession " + std::to_string(o.session) + "\n";
  s += "relay " + to_hex(o.relay_token.data(), o.relay_token.size()) + "\n" + relay_candidate_lines(o.relays);
  if (o.rfi) s += "rfi 1\n";
  if (o.prio) s += "prio 1\n"; if (o.t1) s += "t1 1\n"; if (o.deliv) s += "deliv 1\n"; if (o.swfec) s += "swfec 1\n"; if (o.hevc) s += "hevc 1\n";
  return s;
}
inline std::string encode_answer(bool rfi = true) {
  return "rdpt-answer 1\nrelay 1\n" + std::string(rfi ? "rfi 1\n" : "");
}
inline std::string encode_answer(const Answer& a) {
  std::string s = "rdpt-answer 1\nrelay 1\n";
  if (a.rfi) s += "rfi 1\n";
  if (a.prio) s += "prio 1\n"; if (a.t1) s += "t1 1\n"; if (a.deliv) s += "deliv 1\n"; if (a.swfec) s += "swfec 1\n"; if (a.hevc) s += "hevc 1\n";
  return s;
}

// Control text is "kind ...\nbody"; kind is the first word of the first line.
inline std::string control_kind(const std::string& text) {
  const auto line = text.substr(0, text.find('\n'));
  return line.substr(0, line.find(' '));
}
inline std::vector<Candidate> parse_relay_candidates(std::istringstream& in) {
  std::vector<Candidate> out; std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.rfind("rcand ", 0) == 0) if (auto c = parse_candidate(line.substr(6)); c && out.size() < max_relay_candidates) out.push_back(*c);
  }
  return out;
}
inline std::optional<Offer> decode_offer(const std::string& text) {
  if (text.size() > 4096) return std::nullopt;
  std::istringstream in(text);
  std::string line;
  if (!std::getline(in, line) || line != "rdpt-offer 1") return std::nullopt;
  Offer o; bool key = false, session = false, relay = false;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.rfind("key ", 0) == 0) { auto k = from_hex(line.substr(4)); if (!k || k->size() != 32) return std::nullopt; std::copy(k->begin(), k->end(), o.key.begin()); key = true; }
    else if (line.rfind("session ", 0) == 0) {
      const auto v = line.substr(8); uint32_t value = 0;
      const auto result = std::from_chars(v.data(), v.data() + v.size(), value);
      if (result.ec != std::errc{} || result.ptr != v.data() + v.size() || value == 0) return std::nullopt;
      o.session = value; session = true;
    }
    else if (line.rfind("relay ", 0) == 0) { auto t = from_hex(line.substr(6)); if (t && t->size() == 16) { std::copy(t->begin(), t->end(), o.relay_token.begin()); relay = true; } }
    else if (line.rfind("rcand ", 0) == 0) { if (auto c = parse_candidate(line.substr(6)); c && o.relays.size() < max_relay_candidates) o.relays.push_back(*c); }
    else if (line == "rfi 1") { o.rfi = true; }
    else if (line == "prio 1") o.prio = true; else if (line == "t1 1") o.t1 = true;
    else if (line == "deliv 1") o.deliv = true; else if (line == "swfec 1") o.swfec = true; else if (line == "hevc 1") o.hevc = true;
    else if (line.rfind("cand ", 0) == 0) return std::nullopt;
  }
  if (!key || !session || !relay || o.relays.empty()) return std::nullopt;
  return o;
}
inline std::optional<Answer> decode_answer(const std::string& text) {
  if (text.size() > 4096) return std::nullopt;
  std::istringstream in(text);
  std::string line;
  if (!std::getline(in, line) || line != "rdpt-answer 1") return std::nullopt;
  Answer a; bool relay = false;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line == "relay 1") relay = true;
    else if (line == "rfi 1") a.rfi = true;
    else if (line == "prio 1") a.prio = true; else if (line == "t1 1") a.t1 = true;
    else if (line == "deliv 1") a.deliv = true; else if (line == "swfec 1") a.swfec = true; else if (line == "hevc 1") a.hevc = true;
    else if (line.rfind("cand ", 0) == 0 || line.rfind("rcand ", 0) == 0) return std::nullopt;
  }
  return relay ? std::optional<Answer>(a) : std::nullopt;
}
}  // namespace rdpplus::rdpt
