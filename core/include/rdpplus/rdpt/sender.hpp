#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <map>
#include <vector>
#include "rdpplus/rdpt/rs.hpp"
#include "rdpplus/rdpt/wire.hpp"

namespace rdpplus::rdpt {
// Loss seen by the receiver, from FEEDBACK counts. A 300 ms window feeds a fast-attack /
// slow-decay EWMA and a peak that halves every 2.5 s, so protection ramps quickly and stays
// steady between bursts of a crowded cell.
class LossEstimator {
 public:
  void observe(int64_t now_us, uint32_t received, uint32_t lost, uint32_t runs) {
    history_.push_back({now_us, received, lost, runs});
    while (!history_.empty() && history_.front().at <= now_us - 1000000) history_.pop_front();
    uint64_t r = 0, l = 0;
    for (const auto& h : history_) if (h.at > now_us - 300000) { r += h.received; l += h.lost; }
    if (r + l >= 15) {
      const double sample = double(l) / double(r + l);
      const double ewma_alpha = sample > loss_ ? 0.35 : 0.10;
      loss_ += ewma_alpha * (sample - loss_);
      if (sample >= peak(now_us)) { peak_ = sample; peak_at_ = now_us; }
    }
  }
  double peak(int64_t now_us) const { return peak_ > 0 ? peak_ * std::exp2(-double(now_us - peak_at_) / 2.5e6) : 0; }
  double loss(int64_t now_us) const { return std::max(loss_, peak(now_us)); }
  // Instantaneous 300 ms window loss without slow peak hold, used by Probe-Down policer checks.
  double raw_loss(int64_t now_us) const {
    uint64_t r = 0, l = 0;
    for (const auto& h : history_) if (h.at > now_us - 300000) { r += h.received; l += h.lost; }
    return r + l >= 5 ? double(l) / double(r + l) : 0.0;
  }
  // Mean length of a loss run over the last second; 1 for scattered loss.
  double burst() const {
    uint64_t l = 0, r = 0;
    for (const auto& h : history_) { l += h.lost; r += h.runs; }
    return r ? double(l) / double(r) : 1.0;
  }
 private:
  struct Sample { int64_t at; uint32_t received, lost, runs; };
  std::deque<Sample> history_;
  double loss_ = 0, peak_ = 0;
  int64_t peak_at_ = 0;
};

struct SenderConfig {
  bool fec = true;            // proactive parity with every frame
  bool repair = true;         // answer NACKs with fresh parity
  double fixed_rate = -1;     // >= 0: constant parity share instead of the adaptive one (comparison runs)
  double alpha = 1.6, base = 0.02;
  double deadline_ms = 100;   // a frame later than this is a visible stutter
  int64_t repair_horizon_us = 250000;  // the receiver gives a frame up this long after it started
};

// RDPT sender. Each encoded frame is cut into equal shards, grouped into blocks of at most 64,
// and every block carries proactive Cauchy RS parity sized from the measured loss, burst length
// and round trip. Lost shards are never resent: a NACK is answered with NEW parity shards, any of
// which repairs any loss, plus a margin for the loss of the repair itself (Hairpin, NSDI'24).
class Sender {
 public:
  explicit Sender(uint32_t session, SenderConfig config = {}) : session_(session), cfg_(config) {}
  void set_rtt_ms(double rtt) { if (rtt > 0) rtt_ms_ = rtt; }
  void set_rfi_enabled(bool enabled) { rfi_enabled_ = enabled; }
  double rtt_ms() const { return rtt_ms_; }
  int64_t effective_repair_horizon_us() const {
    if (rfi_enabled_) return std::clamp<int64_t>(int64_t(rtt_ms_ * 1800.0), 80000, 180000);
    return cfg_.repair_horizon_us;
  }
  // True once after the receiver lost its reference chain and asked for a key frame.
  bool take_key_request() { const bool r = key_request_; key_request_ = false; return r; }
  // True once when the receiver asks for Reference Frame Invalidation relative to `ack_frame`.
  bool take_rfi_request(uint32_t& ack_frame) {
    if (!rfi_request_) return false;
    rfi_request_ = false;
    ack_frame = rfi_ack_frame_;
    return true;
  }
  const LossEstimator& estimator() const { return est_; }
  uint64_t sent_bytes() const { return sent_bytes_; }
  uint64_t repair_shards() const { return repair_shards_; }

  // Parity share of each block (parity shards / data shards).
  double fec_rate(int64_t now_us, bool key) const {
    if (cfg_.fixed_rate >= 0) return cfg_.fixed_rate;
    if (!cfg_.fec) return 0;
    const double l = est_.loss(now_us);
    if (l < 0.005) return 0;
    const double dl = cfg_.deadline_ms;
    // When a repair cannot make the deadline, the proactive parity has to cover the loss alone.
    const double df = rtt_ms_ <= dl * 0.4 ? 1.0 : rtt_ms_ >= dl * 0.9 ? 1.8 : 1.0 + 0.8 * (rtt_ms_ - dl * 0.4) / (dl * 0.5);
    const double b = est_.burst();
    const double bf = b >= 1.8 ? 1.0 + 0.20 * std::min(b - 1.0, 2.0) : 1.0;
    const double r = std::min(cfg_.alpha * l * df * bf + cfg_.base, 0.45);
    return key ? std::min(r * 1.4, 0.58) : r;
  }

  std::vector<std::vector<uint8_t>> on_frame(int64_t now_us, uint32_t frame_id, std::vector<uint8_t> data, bool key, bool recovery = false) {
    std::vector<std::vector<uint8_t>> out;
    auto lay = layout(uint32_t(data.size()));
    if (!lay) return out;
    State s;
    s.capture_us = now_us; s.key = key; s.recovery = recovery; s.layout = *lay; s.size = uint32_t(data.size());
    data.resize(lay->shards() * lay->shard_len, 0);  // zero padding for the last shard
    s.data = std::move(data);
    const double r = fec_rate(now_us, key || recovery);
    for (auto k : lay->ks) {
      const int m = r > 0 ? int(std::ceil(k * r)) : 0;
      s.next_parity.push_back(uint8_t(std::min(m, max_shards - k)));
      s.last_repair.push_back(INT64_MIN / 2);
    }
    auto& st = frames_[frame_id] = std::move(s);
    while (!frames_.empty() && (frames_.begin()->first + 64 < frame_id)) frames_.erase(frames_.begin());
    // Round-robin over blocks so a burst hits several blocks lightly instead of one heavily.
    std::vector<int> cursor(st.layout.ks.size(), 0);
    bool any = true;
    while (any) {
      any = false;
      for (size_t b = 0; b < st.layout.ks.size(); ++b) {
        const int total = st.layout.ks[b] + st.next_parity[b];
        if (cursor[b] < total) { out.push_back(shard(frame_id, st, b, cursor[b]++)); any = true; }
      }
    }
    return out;
  }

  std::vector<std::vector<uint8_t>> on_feedback(int64_t now_us, const Feedback& fb) {
    std::vector<std::vector<uint8_t>> out;
    est_.observe(now_us, fb.received, fb.lost, fb.runs);
    if (fb.key_request) key_request_ = true;
    if (fb.ref_invalid && fb.has_ack) {
      rfi_request_ = true;
      rfi_ack_frame_ = fb.ack_frame;
    }
    if (fb.has_ack) rfi_enabled_ = true;
    if (!cfg_.repair) return out;
    const int64_t rtt_us = int64_t(rtt_ms_ * 1000);
    const int64_t horizon_us = effective_repair_horizon_us();
    const double l = est_.loss(now_us);
    for (const auto& nack : fb.nacks) {
      auto it = frames_.find(nack.frame);
      if (it == frames_.end()) continue;
      auto& st = it->second;
      if (now_us > st.capture_us + horizon_us) continue;  // would arrive after the receiver gave up
      if (l > 0.50 && !st.key && !st.recovery) continue;  // extreme loss: save bandwidth for key/recovery frames
      const size_t first = nack.block == whole_frame ? 0 : nack.block, last = nack.block == whole_frame ? st.layout.ks.size() : size_t(nack.block) + 1;
      if (first >= st.layout.ks.size()) continue;
      for (size_t b = first; b < last && b < st.layout.ks.size(); ++b) {
        if (now_us - st.last_repair[b] < rtt_us * 9 / 10) continue;  // the previous repair is still in flight
        const int k = st.layout.ks[b];
        const int missing = nack.block == whole_frame ? k : k - nack.have;
        if (missing <= 0) continue;
        int extra = 0;
        if (cfg_.fixed_rate < 0 && cfg_.fec) {
          const double capped_l = std::min(l, 0.45);
          extra = int(std::ceil(missing * capped_l / (1.0 - capped_l))) + (capped_l > 0.03 ? 1 : 0);
        }
        const int room = max_shards - k - st.next_parity[b];
        const int n = std::min({missing + extra, room, std::max(4, k / 2)});
        for (int i = 0; i < n; ++i) { out.push_back(shard(nack.frame, st, b, k + st.next_parity[b]++)); ++repair_shards_; }
        st.last_repair[b] = now_us;
      }
    }
    return out;
  }

 private:
  struct State {
    int64_t capture_us = 0;
    bool key = false, recovery = false;
    uint32_t size = 0;
    Layout layout;
    std::vector<uint8_t> data, next_parity;
    std::vector<int64_t> last_repair;
  };
  std::vector<uint8_t> shard(uint32_t frame_id, const State& st, size_t block, int index) {
    ShardHeader h;
    h.session = session_; h.seq = seq_++; h.frame = frame_id; h.size = st.size; h.capture_ms = uint32_t(st.capture_us / 1000);
    h.block = uint8_t(block); h.blocks = uint8_t(st.layout.ks.size()); h.k = st.layout.ks[block]; h.index = uint8_t(index);
    h.flags = uint8_t((st.key ? 1 : 0) | (st.recovery ? 2 : 0)); h.len = st.layout.shard_len;
    const size_t first = st.layout.first_shard(block);
    std::vector<uint8_t> out;
    if (index < h.k) out = encode_shard(h, st.data.data() + (first + size_t(index)) * h.len);
    else {
      std::vector<const uint8_t*> data;
      for (int i = 0; i < h.k; ++i) data.push_back(st.data.data() + (first + size_t(i)) * h.len);
      std::vector<uint8_t> parity(h.len);
      encode_parity(data, h.len, index, parity.data());
      out = encode_shard(h, parity.data());
    }
    sent_bytes_ += out.size();
    return out;
  }
  uint32_t session_, seq_ = 0;
  SenderConfig cfg_;
  LossEstimator est_;
  std::map<uint32_t, State> frames_;
  double rtt_ms_ = 60;
  bool key_request_ = false, rfi_request_ = false, rfi_enabled_ = false;
  uint32_t rfi_ack_frame_ = 0;
  uint64_t sent_bytes_ = 0, repair_shards_ = 0;
};
}  // namespace rdpplus::rdpt
