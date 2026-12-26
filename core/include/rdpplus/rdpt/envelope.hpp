#pragma once
#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <vector>

namespace rdpplus::rdpt {
// Every RDPT datagram on the wire is sealed with AES-256-GCM:
//   u8 0xD7 | u8 direction (1 host->client, 2 client->host) | u64 counter LE | ciphertext | 16-byte tag
// nonce = direction, 0, 0, 0, counter LE; additional data = the 10 clear header bytes.
// The counter never repeats for one key and direction, and the receiver rejects replays.
constexpr uint8_t envelope_magic = 0xD7;
constexpr size_t envelope_header = 10, envelope_tag = 16, envelope_overhead = envelope_header + envelope_tag;
constexpr size_t max_udp_payload = 1232;
constexpr size_t max_plaintext = max_udp_payload - envelope_overhead;
static_assert(envelope_overhead == 26 && max_plaintext == 1206);
constexpr uint8_t to_client = 1, to_host = 2;

struct EnvelopeHeader { uint8_t direction; uint64_t counter; uint8_t priority = 0; };
inline std::array<uint8_t, envelope_header> envelope_head(uint8_t direction, uint64_t counter, uint8_t priority = 0) {
  std::array<uint8_t, envelope_header> h{};
  h[0] = envelope_magic; h[1] = uint8_t(((priority & 3) << 6) | (direction & 3));
  for (int i = 0; i < 8; ++i) h[size_t(2 + i)] = uint8_t(counter >> (8 * i));
  return h;
}
inline std::array<uint8_t, 12> envelope_nonce(uint8_t direction, uint64_t counter) {
  std::array<uint8_t, 12> n{};
  n[0] = direction & 3;
  for (int i = 0; i < 8; ++i) n[size_t(4 + i)] = uint8_t(counter >> (8 * i));
  return n;
}
inline std::optional<EnvelopeHeader> decode_envelope_head(const uint8_t* p, size_t n) {
  if (!p || n < envelope_overhead || n > max_udp_payload) return std::nullopt;
  const uint8_t direction = p[1] & 3;
  if (p[0] != envelope_magic || (p[1] & 0x3c) != 0 || (direction != to_client && direction != to_host)) return std::nullopt;
  uint64_t c = 0;
  for (int i = 0; i < 8; ++i) c |= uint64_t(p[2 + i]) << (8 * i);
  return EnvelopeHeader{direction, c, uint8_t((p[1] >> 6) & 3)};
}

// Sliding 1024-packet window: a counter is accepted once, and only if it is not older than the window.
class ReplayWindow {
 public:
  static constexpr uint64_t size = 1024;
  bool check(uint64_t c) const {
    if (!any_) return true;
    if (c > top_) return true;
    if (top_ - c >= size) return false;
    return !bit(c);
  }
  void accept(uint64_t c) {
    if (!any_) { any_ = true; top_ = c; bits_.fill(0); set(c); return; }
    if (c > top_) {
      if (c - top_ >= size) bits_.fill(0);
      else for (uint64_t i = top_; i < c; ++i) clear(i + 1);
      top_ = c;
    }
    set(c);
  }
 private:
  bool bit(uint64_t c) const { return bits_[size_t((c % size) / 64)] >> (c % 64) & 1; }
  void set(uint64_t c) { bits_[size_t((c % size) / 64)] |= uint64_t(1) << (c % 64); }
  void clear(uint64_t c) { bits_[size_t((c % size) / 64)] &= ~(uint64_t(1) << (c % 64)); }
  std::array<uint64_t, size / 64> bits_{};
  uint64_t top_ = 0;
  bool any_ = false;
};
}  // namespace rdpplus::rdpt

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")
namespace rdpplus::rdpt {
// AES-256-GCM through Windows CNG. One instance per direction; callers serialize use.
class Aead {
 public:
  explicit Aead(const std::array<uint8_t, 32>& key) {
    if (BCryptOpenAlgorithmProvider(&alg_, BCRYPT_AES_ALGORITHM, nullptr, 0) != 0) { alg_ = nullptr; return; }
    if (BCryptSetProperty(alg_, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_GCM, sizeof(BCRYPT_CHAIN_MODE_GCM), 0) != 0) return;
    if (BCryptGenerateSymmetricKey(alg_, &key_, nullptr, 0, (PUCHAR)key.data(), ULONG(key.size()), 0) != 0) key_ = nullptr;
  }
  ~Aead() { if (key_) BCryptDestroyKey(key_); if (alg_) BCryptCloseAlgorithmProvider(alg_, 0); }
  Aead(const Aead&) = delete;
  Aead& operator=(const Aead&) = delete;
  bool ok() const { return key_ != nullptr; }
  std::vector<uint8_t> seal(uint8_t direction, uint64_t counter, const uint8_t* p, size_t n, uint8_t priority = 0) {
    if (!p || !n || n > max_plaintext || priority > 3 ||
        (direction != to_client && direction != to_host)) return {};
    std::vector<uint8_t> out(envelope_overhead + n);
    auto head = envelope_head(direction, counter, priority);
    std::memcpy(out.data(), head.data(), head.size());
    auto nonce = envelope_nonce(direction, counter);
    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info; BCRYPT_INIT_AUTH_MODE_INFO(info);
    info.pbNonce = nonce.data(); info.cbNonce = ULONG(nonce.size());
    info.pbAuthData = out.data(); info.cbAuthData = ULONG(envelope_header);
    info.pbTag = out.data() + envelope_header + n; info.cbTag = ULONG(envelope_tag);
    ULONG written = 0;
    if (!key_ || BCryptEncrypt(key_, (PUCHAR)p, ULONG(n), &info, nullptr, 0, out.data() + envelope_header, ULONG(n), &written, 0) != 0) return {};
    return out;
  }
  // Plaintext when the tag verifies; the caller checks direction and replay.
  std::optional<std::vector<uint8_t>> open(const uint8_t* p, size_t n) {
    auto h = decode_envelope_head(p, n);
    if (!h || !key_) return std::nullopt;
    const size_t len = n - envelope_overhead;
    std::vector<uint8_t> out(len ? len : 1);
    auto nonce = envelope_nonce(h->direction, h->counter);
    std::array<uint8_t, envelope_header> aad{};
    std::memcpy(aad.data(), p, envelope_header);
    std::array<uint8_t, envelope_tag> tag{};
    std::memcpy(tag.data(), p + envelope_header + len, envelope_tag);
    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO info; BCRYPT_INIT_AUTH_MODE_INFO(info);
    info.pbNonce = nonce.data(); info.cbNonce = ULONG(nonce.size());
    info.pbAuthData = aad.data(); info.cbAuthData = ULONG(aad.size());
    info.pbTag = tag.data(); info.cbTag = ULONG(tag.size());
    ULONG written = 0;
    if (BCryptDecrypt(key_, (PUCHAR)(p + envelope_header), ULONG(len), &info, nullptr, 0, out.data(), ULONG(len), &written, 0) != 0) return std::nullopt;
    out.resize(len);
    return out;
  }
 private:
  BCRYPT_ALG_HANDLE alg_ = nullptr;
  BCRYPT_KEY_HANDLE key_ = nullptr;
};
}  // namespace rdpplus::rdpt
#endif
