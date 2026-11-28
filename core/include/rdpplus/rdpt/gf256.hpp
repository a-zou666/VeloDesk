#pragma once
#include <array>
#include <cstddef>
#include <cstdint>

namespace rdpplus::rdpt {
// GF(2^8) with the primitive polynomial x^8+x^4+x^3+x^2+1 (0x11D), as used by most RS codecs.
struct Gf256Tables {
  std::array<uint8_t, 512> exp{};
  std::array<uint8_t, 256> log{};
};
constexpr Gf256Tables make_gf256() {
  Gf256Tables t{};
  unsigned x = 1;
  for (int i = 0; i < 255; ++i) {
    t.exp[i] = uint8_t(x);
    t.log[x] = uint8_t(i);
    x <<= 1;
    if (x & 0x100) x ^= 0x11D;
  }
  for (int i = 255; i < 512; ++i) t.exp[i] = t.exp[i - 255];
  return t;
}
inline constexpr Gf256Tables gf = make_gf256();
constexpr uint8_t gf_mul(uint8_t a, uint8_t b) { return (a && b) ? gf.exp[gf.log[a] + gf.log[b]] : uint8_t(0); }
// a must be non-zero.
constexpr uint8_t gf_inv(uint8_t a) { return gf.exp[255 - gf.log[a]]; }
// out[i] ^= c * in[i]
inline void gf_mul_add(uint8_t* out, const uint8_t* in, size_t n, uint8_t c) {
  if (!c) return;
  const unsigned lc = gf.log[c];
  for (size_t i = 0; i < n; ++i) {
    const uint8_t v = in[i];
    if (v) out[i] ^= gf.exp[lc + gf.log[v]];
  }
}
}  // namespace rdpplus::rdpt
