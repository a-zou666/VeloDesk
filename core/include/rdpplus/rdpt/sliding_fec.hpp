#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <vector>

#include "rdpplus/rdpt/gf256.hpp"
#include "rdpplus/rdpt/wire.hpp"

namespace rdpplus::rdpt {
inline uint8_t sliding_fec_coefficient(uint32_t seed, uint16_t j) {
  uint32_t h = seed + uint32_t(j) * 0x9E3779B9u;
  h ^= h >> 16;
  h *= 0x85EBCA6Bu;
  h ^= h >> 13;
  return uint8_t((h % 254u) + 1u);
}

class SlidingFecEncoder {
 public:
  std::vector<std::vector<uint8_t>> on_shard(const uint8_t* pkt, size_t n,
                                             uint32_t session, double loss,
                                             double burst) {
    std::vector<std::vector<uint8_t>> out;
    const auto h = decode_shard(pkt, n);
    if (!h) return out;
    Tail t{h->seq, std::vector<uint8_t>(pkt + common_size,
                                        pkt + std::min(n, common_size + size_t(1150)))};
    recent_.push_back(std::move(t));
    while (recent_.size() > 64) recent_.pop_front();
    if (!recent_.empty() && recent_.back().bytes.size() > max_tail_) max_tail_ = recent_.back().bytes.size();

    const double l = std::max(0.0, std::min(loss, 1.0));
    const double loss_score = std::clamp((l - 0.008) / 0.15, 0.0, 1.0);
    // `burst` is the average burst length (>= 1.0), not a 0..1 ratio.
    const double burst_score = std::clamp((burst - 1.0) / 5.0, 0.0, 1.0);
    // Move from an eight shard cadence toward three as measured loss/burst rises.
    const double severity = std::max(loss_score, burst_score * 0.8);
    const size_t stride = size_t(std::lround(8.0 - 5.0 * severity));
    if (loss < 0.008 || ++since_parity_ < stride) return out;
    since_parity_ = 0;

    size_t count = std::min<size_t>(16, recent_.size());
    while (count >= 2) {
      bool complete = true;
      for (size_t j = 0; j < count; ++j) {
        const uint32_t expected = h->seq - uint32_t(count - 1 - j);
        if (std::none_of(recent_.begin(), recent_.end(), [expected](const Tail& t) { return t.seq == expected; })) {
          complete = false;
          break;
        }
      }
      if (complete) break;
      --count;
    }
    if (count < 2 || !max_tail_) return out;
    std::vector<uint8_t> parity(max_tail_, 0);
    for (size_t i = 0; i < count; ++i) {
      const uint32_t expected = h->seq - uint32_t(count - 1 - i);
      const auto found = std::find_if(recent_.begin(), recent_.end(), [expected](const Tail& t) { return t.seq == expected; });
      const auto& tail = found->bytes;
      gf_mul_add(parity.data(), tail.data(), std::min(parity.size(), tail.size()),
                 sliding_fec_coefficient(parity_seq_ ^ h->seq, uint16_t(i)));
    }
    WindowParityHeader ph;
    ph.session = session;
    ph.seq = parity_seq_++;
    ph.base_seq = h->seq - uint32_t(count - 1);
    ph.window_len = uint16_t(count);
    ph.payload_len = uint16_t(parity.size());
    ph.seed = ph.seq ^ h->seq;
    out.push_back(encode_window_parity(ph, parity.data()));
    return out;
  }

  void reset() { recent_.clear(); max_tail_ = 0; since_parity_ = 0; parity_seq_ = 0; }

 private:
  struct Tail { uint32_t seq; std::vector<uint8_t> bytes; };
  std::deque<Tail> recent_;
  size_t max_tail_ = 0, since_parity_ = 0;
  uint32_t parity_seq_ = 0;
};

class SlidingFecDecoder {
 public:
  std::vector<std::vector<uint8_t>> on_shard(const uint8_t* p, size_t n) {
    std::vector<std::vector<uint8_t>> out;
    const auto h = decode_shard(p, n);
    if (!h) return out;
    const uint64_t seq = unwrap(h->seq);
    shards_[seq] = std::vector<uint8_t>(p + common_size, p + n);
    trim();
    solve(out);
    return out;
  }

  std::vector<std::vector<uint8_t>> on_parity(const uint8_t* p, size_t n) {
    std::vector<std::vector<uint8_t>> out;
    const auto h = decode_window_parity(p, n);
    if (!h) return out;
    Equation e{*h, unwrap(h->base_seq), std::vector<uint8_t>(p + 24, p + n)};
    equations_.push_back(std::move(e));
    while (equations_.size() > 48) equations_.pop_front();
    solve(out);
    return out;
  }

 private:
  struct Equation { WindowParityHeader h; uint64_t base; std::vector<uint8_t> bytes; };

  uint64_t unwrap(uint32_t raw) {
    if (!have_top_) { top_ = raw; have_top_ = true; return top_; }
    const int64_t diff = int64_t(int32_t(raw - uint32_t(top_)));
    if (diff < 0 && uint64_t(-diff) > top_) return uint64_t(raw);
    const uint64_t candidate = uint64_t(int64_t(top_) + diff);
    if (candidate > top_) top_ = candidate;
    return candidate;
  }

  void trim() {
    for (auto i = shards_.begin(); i != shards_.end();) {
      if (i->first + 256 < top_) i = shards_.erase(i); else ++i;
    }
    while (!equations_.empty() && equations_.front().base + 64 + 256 < top_)
      equations_.pop_front();
  }

  void solve(std::vector<std::vector<uint8_t>>& out) {
    // Iterate because each recovered packet can reduce equations that arrived earlier.
    for (unsigned pass = 0; pass < 7; ++pass) {
      std::map<uint64_t, size_t> vars;
      for (const auto& e : equations_) for (uint16_t j = 0; j < e.h.window_len; ++j) {
        const uint64_t s = e.base + j;
        if (!shards_.count(s) && s + 256 >= top_) vars.emplace(s, 0);
      }
      if (vars.empty() || vars.size() > 6) return;
      size_t vi = 0; for (auto& v : vars) v.second = vi++;
      const size_t width = vars.size();
      struct Row { std::vector<uint8_t> a, rhs; };
      std::vector<Row> rows;
      size_t payload = 0;
      for (const auto& e : equations_) payload = std::max(payload, e.bytes.size());
      for (const auto& e : equations_) {
        Row row{std::vector<uint8_t>(width, 0), std::vector<uint8_t>(payload, 0)};
        std::copy(e.bytes.begin(), e.bytes.end(), row.rhs.begin());
        bool usable = true;
        for (uint16_t j = 0; j < e.h.window_len; ++j) {
          const uint64_t s = e.base + j;
          const uint8_t c = sliding_fec_coefficient(e.h.seed, j);
          auto found = shards_.find(s);
          if (found != shards_.end()) gf_mul_add(row.rhs.data(), found->second.data(),
                 std::min(payload, found->second.size()), c);
          else if (auto v = vars.find(s); v != vars.end()) row.a[v->second] ^= c;
          else { usable = false; break; }
        }
        if (usable) rows.push_back(std::move(row));
      }
      size_t rank = 0;
      std::vector<int> pivot(width, -1);
      for (size_t col = 0; col < width && rank < rows.size(); ++col) {
        size_t r = rank;
        while (r < rows.size() && rows[r].a[col] == 0) ++r;
        if (r == rows.size()) continue;
        std::swap(rows[rank], rows[r]);
        const uint8_t inv = gf_inv(rows[rank].a[col]);
        for (size_t c = col; c < width; ++c) rows[rank].a[c] = gf_mul(rows[rank].a[c], inv);
        for (auto& b : rows[rank].rhs) b = gf_mul(b, inv);
        for (size_t rr = 0; rr < rows.size(); ++rr) if (rr != rank && rows[rr].a[col]) {
          const uint8_t f = rows[rr].a[col];
          for (size_t c = col; c < width; ++c) rows[rr].a[c] ^= gf_mul(f, rows[rank].a[c]);
          gf_mul_add(rows[rr].rhs.data(), rows[rank].rhs.data(), payload, f);
        }
        pivot[col] = int(rank++);
      }
      bool progress = false;
      for (size_t col = 0; col < width; ++col) if (pivot[col] >= 0) {
        const auto& row = rows[size_t(pivot[col])];
        bool isolated = true;
        for (size_t c = 0; c < width; ++c) if (c != col && row.a[c]) { isolated = false; break; }
        if (!isolated) continue;
        std::vector<uint8_t> tail = row.rhs;
        if (tail.size() < 20) continue;
        const uint16_t len = uint16_t(tail[18] | (uint16_t(tail[19]) << 8));
        if (!len || size_t(20) + len > tail.size()) continue;
        tail.resize(20 + len);
        const uint64_t seq = std::next(vars.begin(), col)->first;
        std::vector<uint8_t> packet;
        detail::common(packet, Type::shard, equations_.empty() ? 0 : equations_.back().h.session, uint32_t(seq));
        packet.insert(packet.end(), tail.begin(), tail.end());
        if (!decode_shard(packet.data(), packet.size())) continue;
        shards_[seq] = std::move(tail);
        out.push_back(std::move(packet));
        progress = true;
      }
      if (!progress) return;
      trim();
    }
  }

  std::map<uint64_t, std::vector<uint8_t>> shards_;
  std::deque<Equation> equations_;
  uint64_t top_ = 0;
  bool have_top_ = false;
};
}  // namespace rdpplus::rdpt
