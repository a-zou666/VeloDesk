#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <array>
#include <bitset>
#include <vector>

#include "rdpplus/rdpt/rs.hpp"
#include "rdpplus/rdpt/wire.hpp"

namespace rdpplus::rdpt {
// A short run can be diluted by a large delivery window. Keep the higher
// threshold for isolated loss and never activate on a stale burst alone.
inline constexpr bool sliding_fec_active(double loss, double burst) {
  return loss >= 0.008 || (loss >= 0.001 && burst >= 1.5);
}

inline uint8_t sliding_fec_coefficient(uint32_t seed, uint16_t j) {
  uint32_t h = seed + uint32_t(j) * 0x9E3779B9u;
  h ^= h >> 16;
  h *= 0x85EBCA6Bu;
  h ^= h >> 13;
  return uint8_t((h % 254u) + 1u);
}

inline uint8_t window_coefficient(bool swrs, uint32_t seed, uint16_t j) {
  return swrs ? cauchy(max_window_shards, int(seed), j) : sliding_fec_coefficient(seed, j);
}

class SlidingFecEncoder {
 public:
  explicit SlidingFecEncoder(bool swrs = false) : swrs_(swrs) {}
  void set_swrs(bool enabled) {
    if (swrs_ != enabled) { reset(); swrs_ = enabled; }
  }
  void reset() { clear_window(); parity_seq_ = 0; }
  void clear_window() { count_ = since_parity_ = 0; }

  std::vector<std::vector<uint8_t>> on_shard(const uint8_t* pkt, size_t n,
                                             uint32_t session, double loss,
                                             double burst, bool idle = false) {
    std::vector<std::vector<uint8_t>> out;
    const auto h = decode_shard(pkt, n, idle);
    if (!h || session != h->session) return out;
    if (!sliding_fec_active(loss, burst)) { clear_window(); return out; }
    if (session != session_ || h->seq != next_) clear_window();
    session_ = session;
    next_ = h->seq + 1;
    recent_[h->seq % max_window_shards].assign(pkt + common_size, pkt + n);
    count_ = std::min<size_t>(count_ + 1, max_window_shards);

    const double loss_score = std::clamp((loss - 0.008) / 0.15, 0.0, 1.0);
    const double burst_score = std::clamp((burst - 1.0) / 5.0, 0.0, 1.0);
    const double severity = std::max(loss_score, burst_score * 0.8);
    const size_t stride = size_t(std::lround(8.0 - 5.0 * severity));
    if (++since_parity_ < stride || count_ < (swrs_ ? 4u : 2u)) return out;
    since_parity_ = 0;
    WindowParityHeader ph;
    ph.session = session;
    ph.seq = parity_seq_++;
    ph.window_len = uint16_t(std::min<size_t>(count_, swrs_ ? max_window_shards : 16));
    ph.base_seq = next_ - ph.window_len;
    ph.seed = swrs_ ? ph.seq % (max_swrs_row + 1) : ph.seq ^ h->seq;
    std::vector<uint8_t> parity;
    for (uint16_t j = 0; j < ph.window_len; ++j) {
      const auto& tail = recent_[(ph.base_seq + j) % max_window_shards];
      if (parity.size() < tail.size()) parity.resize(tail.size());
      gf_mul_add(parity.data(), tail.data(), tail.size(), window_coefficient(swrs_, ph.seed, j));
    }
    ph.payload_len = uint16_t(parity.size());
    out.push_back(encode_window_parity(ph, parity.data(), swrs_));
    return out;
  }
 private:
  std::array<std::vector<uint8_t>, max_window_shards> recent_;
  size_t count_ = 0, since_parity_ = 0;
  uint32_t session_ = 0, next_ = 0, parity_seq_ = 0;
  bool swrs_;
};

class SlidingFecDecoder {
 public:
  explicit SlidingFecDecoder(bool swrs = false) : swrs_(swrs) {}
  void set_swrs(bool enabled) {
    if (swrs_ != enabled) *this = SlidingFecDecoder(enabled);
  }
  std::vector<std::vector<uint8_t>> on_shard(const uint8_t* p, size_t n, bool idle = false) {
    std::vector<std::vector<uint8_t>> out;
    const auto h = decode_shard(p, n, idle);
    if (!h || !admit(h->session, h->seq, 1) || known(h->seq)) return out;
    if (remember(h->seq, p + common_size, n - common_size)) solve(out, idle);
    return out;
  }

  std::vector<std::vector<uint8_t>> on_parity(const uint8_t* p, size_t n, bool idle = false) {
    std::vector<std::vector<uint8_t>> out;
    const auto h = decode_window_parity(p, n, swrs_);
    if (!h || !admit(h->session, h->base_seq, h->window_len)) return out;
    Equation e{*h, {}, std::vector<uint8_t>(p + parity_header_size, p + n)};
    for (uint16_t j = 0; j < h->window_len; ++j) {
      const auto seq = h->base_seq + j;
      if (!known(seq)) e.missing.set(j);
      else if (!subtract(e, j, shards_[seq % history].bytes)) return out;
    }
    if (e.missing.none()) return out;
    if (equations_.size() == max_equations) equations_.erase(equations_.begin());
    equations_.push_back(std::move(e));
    solve(out, idle);
    return out;
  }

 private:
  static constexpr size_t history = 256, max_equations = 48;
  struct Slot { uint32_t seq = 0; std::vector<uint8_t> bytes; };
  struct Equation {
    WindowParityHeader h;
    std::bitset<max_window_shards> missing;
    std::vector<uint8_t> bytes;
  };
  // All live sequences are within one ring revolution, including at u32 wrap.
  bool admit(uint32_t session, uint32_t base, uint16_t len) {
    if (session_ && session != session_) return false;
    const uint32_t end = base + len - 1;
    if (!session_ || int32_t(end - top_) > 0) {
      session_ = session;
      top_ = end;
      std::erase_if(equations_, [&](const Equation& e) { return top_ - e.h.base_seq >= history; });
    }
    return top_ - base < history;
  }
  bool known(uint32_t seq) const {
    const auto& slot = shards_[seq % history];
    return slot.seq == seq && !slot.bytes.empty();
  }
  bool subtract(Equation& e, uint16_t j, const std::vector<uint8_t>& bytes) const {
    if (bytes.size() > e.bytes.size()) return false;
    gf_mul_add(e.bytes.data(), bytes.data(), bytes.size(), window_coefficient(swrs_, e.h.seed, j));
    e.missing.reset(j);
    return true;
  }
  bool remember(uint32_t seq, const uint8_t* data, size_t size) {
    auto& slot = shards_[seq % history];
    slot.seq = seq;
    slot.bytes.assign(data, data + size);
    // Cancel each known tail once. An unrelated new sequence cannot
    // increase the rank of a pending window, so skip elimination for it.
    bool changed = false;
    std::erase_if(equations_, [&](Equation& e) {
      const uint32_t j = seq - e.h.base_seq;
      if (j >= e.h.window_len || !e.missing[j]) return false;
      changed = true;
      return !subtract(e, uint16_t(j), slot.bytes) || e.missing.none();
    });
    return changed;
  }
  void solve(std::vector<std::vector<uint8_t>>& out, bool idle) {
    if (equations_.empty()) return;
    std::array<int, history> columns;
    columns.fill(-1);
    std::array<uint32_t, history> sequences{};
    size_t width = 0, payload = 0;
    for (const auto& e : equations_) {
      payload = std::max(payload, e.bytes.size());
      for (uint16_t j = 0; j < e.h.window_len; ++j) if (e.missing[j]) {
        const auto seq = e.h.base_seq + j;
        auto& col = columns[seq % history];
        if (col < 0) { col = int(width); sequences[width++] = seq; }
      }
    }
    // RREF also isolates solvable subwindows when an older unrelated burst
    // remains underdetermined. Never assume a missing column is zero.
    struct Row { std::array<uint8_t, history> a{}; std::vector<uint8_t> rhs; };
    std::vector<Row> rows(equations_.size());
    for (size_t i = 0; i < rows.size(); ++i) {
      const auto& e = equations_[i];
      auto& row = rows[i];
      row.rhs = e.bytes;
      row.rhs.resize(payload);
      for (uint16_t j = 0; j < e.h.window_len; ++j) if (e.missing[j]) {
        const auto col = columns[(e.h.base_seq + j) % history];
        row.a[size_t(col)] = window_coefficient(swrs_, e.h.seed, j);
      }
    }
    size_t rank = 0;
    std::array<size_t, max_equations> pivot{};
    for (size_t col = 0; col < width && rank < rows.size(); ++col) {
      size_t r = rank;
      while (r < rows.size() && !rows[r].a[col]) ++r;
      if (r == rows.size()) continue;
      std::swap(rows[rank], rows[r]);
      const uint8_t inv = gf_inv(rows[rank].a[col]);
      for (size_t c = col; c < width; ++c) rows[rank].a[c] = gf_mul(rows[rank].a[c], inv);
      for (auto& b : rows[rank].rhs) b = gf_mul(b, inv);
      for (size_t rr = 0; rr < rows.size(); ++rr) if (rr != rank && rows[rr].a[col]) {
        const uint8_t f = rows[rr].a[col];
        gf_mul_add(rows[rr].a.data() + col, rows[rank].a.data() + col, width - col, f);
        gf_mul_add(rows[rr].rhs.data(), rows[rank].rhs.data(), payload, f);
      }
      pivot[rank++] = col;
    }
    for (size_t r = 0; r < rank; ++r) {
      const auto& row = rows[r];
      const auto col = pivot[r];
      if (std::any_of(row.a.begin() + col + 1, row.a.begin() + width, [](uint8_t x) { return x != 0; })) continue;
      const auto& tail = row.rhs;
      constexpr auto prefix = shard_header_size - common_size;
      if (tail.size() <= prefix) continue;
      const size_t len = size_t(detail::get(tail.data() + prefix - 2, 2));
      if (!len || prefix + len > tail.size() ||
          std::any_of(tail.begin() + prefix + len, tail.end(), [](uint8_t x) { return x != 0; })) continue;
      const uint32_t seq = sequences[col];
      std::vector<uint8_t> packet;
      detail::common(packet, Type::shard, session_, seq);
      packet.insert(packet.end(), tail.begin(), tail.begin() + prefix + len);
      if (!decode_shard(packet.data(), packet.size(), idle)) continue;
      remember(seq, tail.data(), prefix + len);
      out.push_back(std::move(packet));
    }
  }

  std::array<Slot, history> shards_;
  std::vector<Equation> equations_;
  uint32_t top_ = 0, session_ = 0;
  bool swrs_;
};
}  // namespace rdpplus::rdpt
