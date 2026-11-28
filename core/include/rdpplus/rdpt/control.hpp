#pragma once
#include <array>
#include <cstdio>
#include <cstdint>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace rdpplus::rdpt {
// RDPT is negotiated over the reliable "rdpplus-rdpt-v1" data channel, which already runs
// inside the authenticated DTLS session; the AES-256-GCM key for the UDP path travels there.
//   client -> host  "rdpt-offer 1\nkey <64 hex>\nsession <u32>\ncand <ip> <port>\n..."
//   host   -> client "rdpt-answer 1\ncand <ip> <port>\n..."   or "rdpt-reject <reason>"
// PING and PONG carry the sender's clock in microseconds (u32, wraps; only differences count).
//   client -> host  "rdpt-start"   once a PONG proved the path, host starts the stream
//   client -> host  "rdpt-active"  first RDPT frame shown: host pauses the WebRTC video
//   either way      "rdpt-stop <reason>": WebRTC video resumes with a key frame
//   client -> host  "rdpt-strict"  before the offer: desktop video is RDPT-only, the host keeps WebRTC video
//            paused for the whole session (old hosts ignore the unknown kind, old clients never send it)
// Relay (rdpplus/rdpt/relay.hpp), optional on both sides; old peers ignore the extra lines:
//   offer  + "relay <32 hex token>" and "rcand <ip> <port>" lines (relay addresses the client knows)
//   client -> host "rdpt-second 1" + "cand <ip> <port>" lines: the client's second network
//            (cellular next to Wi-Fi) is up; the host probes these so its NAT lets them in.
//   answer + "relay 1" when the host binds to the relay too; such an answer may carry no "cand"
//            line at all (a host whose account forbids revealing its address uses the relay only).
struct Candidate {
  std::string ip;
  uint16_t port = 0;
  bool operator==(const Candidate&) const = default;
};
struct Offer {
  std::array<uint8_t, 32> key{};
  uint32_t session = 0;
  std::vector<Candidate> candidates;
  bool relay = false;
  bool rfi = false;
  std::array<uint8_t, 16> relay_token{};
  std::vector<Candidate> relays;  // at most 2 (the IPv4 and IPv6 entry of one relay)
};
constexpr size_t max_candidates = 12;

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
inline std::string candidate_lines(const std::vector<Candidate>& cs) {
  std::string s;
  for (size_t i = 0; i < cs.size() && i < max_candidates; ++i) s += "cand " + cs[i].ip + " " + std::to_string(cs[i].port) + "\n";
  return s;
}
inline std::string encode_offer(const Offer& o) {
  std::string s = "rdpt-offer 1\nkey " + to_hex(o.key.data(), o.key.size()) + "\nsession " + std::to_string(o.session) + "\n" + candidate_lines(o.candidates);
  if (o.relay && !o.relays.empty()) {
    s += "relay " + to_hex(o.relay_token.data(), o.relay_token.size()) + "\n";
    for (size_t i = 0; i < o.relays.size() && i < 2; ++i) s += "rcand " + o.relays[i].ip + " " + std::to_string(o.relays[i].port) + "\n";
  }
  if (o.rfi) s += "rfi 1\n";
  return s;
}
inline std::string encode_answer(const std::vector<Candidate>& cs, bool relay = false, bool rfi = true) {
  return "rdpt-answer 1\n" + candidate_lines(cs) + (relay ? "relay 1\n" : "") + (rfi ? "rfi 1\n" : "");
}

// Control text is "kind ...\nbody"; kind is the first word of the first line.
inline std::string control_kind(const std::string& text) {
  const auto line = text.substr(0, text.find('\n'));
  return line.substr(0, line.find(' '));
}
inline std::vector<Candidate> parse_candidates(std::istringstream& in) {
  std::vector<Candidate> out; std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.rfind("cand ", 0) == 0) if (auto c = parse_candidate(line.substr(5)); c && out.size() < max_candidates) out.push_back(*c);
  }
  return out;
}
inline std::optional<Offer> decode_offer(const std::string& text) {
  if (text.size() > 4096) return std::nullopt;
  std::istringstream in(text);
  std::string line;
  if (!std::getline(in, line) || line != "rdpt-offer 1") return std::nullopt;
  Offer o; bool key = false, session = false;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.rfind("key ", 0) == 0) { auto k = from_hex(line.substr(4)); if (!k || k->size() != 32) return std::nullopt; std::copy(k->begin(), k->end(), o.key.begin()); key = true; }
    else if (line.rfind("session ", 0) == 0) { try { const auto v = std::stoull(line.substr(8)); if (v == 0 || v > 0xFFFFFFFFull) return std::nullopt; o.session = uint32_t(v); session = true; } catch (...) { return std::nullopt; } }
    else if (line.rfind("cand ", 0) == 0) { if (auto c = parse_candidate(line.substr(5)); c && o.candidates.size() < max_candidates) o.candidates.push_back(*c); }
    else if (line.rfind("relay ", 0) == 0) { auto t = from_hex(line.substr(6)); if (t && t->size() == 16) { std::copy(t->begin(), t->end(), o.relay_token.begin()); o.relay = true; } }
    else if (line.rfind("rcand ", 0) == 0) { if (auto c = parse_candidate(line.substr(6)); c && o.relays.size() < 2) o.relays.push_back(*c); }
    else if (line == "rfi 1") { o.rfi = true; }
  }
  if (o.relays.empty()) o.relay = false;
  if (!key || !session || (o.candidates.empty() && !o.relay)) return std::nullopt;
  return o;
}
inline std::string encode_second(const std::vector<Candidate>& cs) { return "rdpt-second 1\n" + candidate_lines(cs); }
inline std::optional<std::vector<Candidate>> decode_second(const std::string& text) {
  if (text.size() > 4096) return std::nullopt;
  std::istringstream in(text);
  std::string line;
  if (!std::getline(in, line) || line != "rdpt-second 1") return std::nullopt;
  auto cs = parse_candidates(in);
  if (cs.empty()) return std::nullopt;
  return cs;
}
inline bool answer_relay(const std::string& text) { return text.find("\nrelay 1") != std::string::npos; }
inline bool answer_rfi(const std::string& text) { return text.find("\nrfi 1") != std::string::npos; }
// Candidates of an answer; empty only when the host goes through the relay alone.
inline std::optional<std::vector<Candidate>> decode_answer(const std::string& text) {
  if (text.size() > 4096) return std::nullopt;
  std::istringstream in(text);
  std::string line;
  if (!std::getline(in, line) || line != "rdpt-answer 1") return std::nullopt;
  auto cs = parse_candidates(in);
  if (cs.empty() && !answer_relay(text)) return std::nullopt;
  return cs;
}
}  // namespace rdpplus::rdpt
