#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>
#include "rdpplus/rdpt/gf256.hpp"

namespace rdpplus::rdpt {
// Systematic Cauchy Reed-Solomon erasure code over GF(2^8).
// Data shards have indices 0..k-1, parity shards k..254. Parity shard k+j is
//   sum_i data[i] * 1/((k+j) xor i).
// Every square submatrix of a Cauchy matrix is invertible, so ANY k distinct shards of a block
// rebuild its data, and new parity shards can be generated later for repair (as long as
// k + parity <= 255) without the receiver knowing in advance how many will come.
constexpr int max_shards = 255;
constexpr uint8_t cauchy(int k, int parity_row, int data_index) { return gf_inv(uint8_t((k + parity_row) ^ data_index)); }

// `data`: k pointers to `len` bytes; `index` >= k. Writes the parity shard into `out`.
inline void encode_parity(const std::vector<const uint8_t*>& data, size_t len, int index, uint8_t* out) {
  const int k = int(data.size());
  std::fill(out, out + len, uint8_t(0));
  for (int i = 0; i < k; ++i) gf_mul_add(out, data[i], len, cauchy(k, index - k, i));
}

// `shards[index]` is null when that shard did not arrive (size up to max_shards). On success
// every data shard 0..k-1 is in `data` (`len` bytes each). Fails only with fewer than k shards.
inline bool recover(int k, size_t len, const std::vector<const uint8_t*>& shards, std::vector<std::vector<uint8_t>>& data) {
  if (k <= 0 || k > max_shards || !len || shards.size() > size_t(max_shards)) return false;
  data.assign(size_t(k), {});
  std::vector<int> missing;
  for (int i = 0; i < k; ++i) {
    if (i < int(shards.size()) && shards[size_t(i)]) data[size_t(i)].assign(shards[size_t(i)], shards[size_t(i)] + len);
    else missing.push_back(i);
  }
  if (missing.empty()) return true;
  std::vector<int> parity;
  for (int p = k; p < int(shards.size()) && parity.size() < missing.size(); ++p)
    if (shards[size_t(p)]) parity.push_back(p);
  if (parity.size() < missing.size()) return false;
  const size_t e = missing.size();
  // Solve A x = b: A[r][c] = cauchy(row of parity r, missing column c); b[r] = parity minus known data.
  std::vector<std::vector<uint8_t>> a(e, std::vector<uint8_t>(e));
  std::vector<std::vector<uint8_t>> b(e);
  for (size_t r = 0; r < e; ++r) {
    const int row = parity[r] - k;
    b[r].assign(shards[size_t(parity[r])], shards[size_t(parity[r])] + len);
    for (int i = 0; i < k; ++i)
      if (!data[size_t(i)].empty()) gf_mul_add(b[r].data(), data[size_t(i)].data(), len, cauchy(k, row, i));
    for (size_t c = 0; c < e; ++c) a[r][c] = cauchy(k, row, missing[c]);
  }
  for (size_t col = 0; col < e; ++col) {
    size_t pivot = col;
    while (pivot < e && !a[pivot][col]) ++pivot;
    if (pivot == e) return false;  // cannot happen for a Cauchy submatrix
    std::swap(a[pivot], a[col]);
    std::swap(b[pivot], b[col]);
    const uint8_t inv = gf_inv(a[col][col]);
    for (auto& v : a[col]) v = gf_mul(v, inv);
    for (auto& v : b[col]) v = gf_mul(v, inv);
    for (size_t r = 0; r < e; ++r) {
      if (r == col || !a[r][col]) continue;
      const uint8_t f = a[r][col];
      for (size_t c = 0; c < e; ++c) a[r][c] ^= gf_mul(f, a[col][c]);
      gf_mul_add(b[r].data(), b[col].data(), len, f);
    }
  }
  for (size_t c = 0; c < e; ++c) data[size_t(missing[c])] = std::move(b[c]);
  return true;
}
}  // namespace rdpplus::rdpt
