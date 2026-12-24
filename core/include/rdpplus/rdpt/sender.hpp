#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <map>
#include <vector>
#include <unordered_map>
#include "rdpplus/rdpt/envelope.hpp"
#include "rdpplus/rdpt/rs.hpp"
#include "rdpplus/rdpt/wire.hpp"

namespace rdpplus::rdpt {
// Loss seen by the receiver, from FEEDBACK counts. A 300 ms window feeds a fast-attack /
// slow-decay EWMA and a peak that halves every 1 s, so protection ramps quickly and stays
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
      loss_ = decayed_loss(now_us);
      const double ewma_alpha = sample > loss_ ? 0.35 : 0.10;
      loss_ += ewma_alpha * (sample - loss_);
      last_sample_ = now_us;
      if (sample >= peak(now_us)) { peak_ = sample; peak_at_ = now_us; }
    }
  }
  double peak(int64_t now_us) const { return peak_ > 0 ? peak_ * std::exp2(-double(now_us - peak_at_) / 1.0e6) : 0; }
  double loss(int64_t now_us) const {
    // A low-rate or static picture can stop producing full windows. Do not carry the
    // last busy frame's loss indefinitely into every subsequent sparse update.
    return std::max(decayed_loss(now_us), peak(now_us));
  }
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
  double decayed_loss(int64_t now_us) const {
    const auto stale_us = now_us - last_sample_ - 300000;
    return stale_us > 0 ? loss_ * std::exp2(-double(stale_us) / 1.0e6) : loss_;
  }
  struct Sample { int64_t at; uint32_t received, lost, runs; };
  std::deque<Sample> history_;
  double loss_ = 0, peak_ = 0;
  int64_t peak_at_ = 0, last_sample_ = 0;
};

struct SenderConfig {
  bool fec = true;            // proactive parity with every frame
  bool repair = true;         // answer NACKs with fresh parity
  double fixed_rate = -1;     // >= 0: constant parity share instead of the adaptive one (comparison runs)
  double alpha = 1.45, base = 0.04;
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
    if (rfi_enabled_) return std::clamp<int64_t>(int64_t(rtt_ms_ * 2200.0) + 40000, 120000, 450000);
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

  // The pacer owns all data and repair traffic. Budget NACKs *before* RS encoding so
  // a busy queue never consumes a block's repair quota for shards the host discards.
  void set_send_budget(uint32_t pacing_bps, size_t queued_bytes) {
    pacing_bps_ = pacing_bps;
    queued_bytes_ = queued_bytes;
  }
  void discard_pending_frames() { frames_.clear(); }
  // Account for transport-level wire bytes sent outside Sender (e.g. UdpLink SWFEC parity)
  // so encoder_budget_bps() stays aligned with total paced wire bytes.
  void record_external_wire(int64_t now_us, size_t wire_bytes) {
    if (wire_bytes == 0) return;
    record_cost(now_us, 0, wire_bytes);
  }
  uint32_t encoder_budget_bps(int64_t now_us, uint32_t pacing_bps) const {
    // Account for actual rounding to whole shards, key-frame protection, headers and
    // reactive repairs. The nominal cost covers startup and a sudden increase in loss.
    uint64_t media = 0, wire = 0;
    for (const auto& c : costs_) if (now_us - c.at < cost_window_us) {
      media += c.media; wire += c.wire;
    }
    const double nominal = (1.0 + fec_rate(now_us, false)) * (1.0 + double(wire_header) / max_shard_payload);
    // A few tiny desktop updates can be smaller than one header. Don't let such an
    // idle window throttle the first real scene change or resumed video.
    const double measured = media >= max_shard_payload ? double(wire) / media : 0;
    const double bounded_measured = std::min(measured, nominal * 1.35);
    return std::max(uint32_t(pacing_bps * 0.50), uint32_t(pacing_bps / std::max(nominal, bounded_measured)));
  }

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
    const double bf = b >= 1.8 ? 1.0 + 0.25 * std::min(b - 1.0, 1.6) : 1.0;
    const double r = std::min(cfg_.alpha * 0.85 * l * df * bf + cfg_.base, 0.45);
    if (now_us < drain_until_) return key ? std::min(std::max(r, 0.15), 0.20) : std::min(r, 0.04);
    if (l >= 0.35) return std::min(r, 0.20);
    return key ? std::min(r * 1.4, 0.50) : r;
  }

  std::vector<std::vector<uint8_t>> on_frame(int64_t now_us, uint32_t frame_id, std::vector<uint8_t> data, bool key, bool recovery = false, bool droppable = false, bool gdr = false) {
    std::vector<std::vector<uint8_t>> out;
    auto lay = layout(uint32_t(data.size()));
    if (!lay) return out;
    State s;
    s.capture_us = now_us; s.key = key; s.recovery = recovery; s.droppable = droppable; s.gdr = gdr; s.layout = *lay; s.size = uint32_t(data.size());
    data.resize(lay->shards() * lay->shard_len, 0);  // zero padding for the last shard
    s.data = std::move(data);
    double r = fec_rate(now_us, key || recovery);
    const double l = est_.loss(now_us);
    if (droppable) r *= 0.5;
    const double capped_loss = std::min(est_.loss(now_us), 0.45);
    for (auto k : lay->ks) {
      int m = r > 0 ? int(std::ceil(k * r)) : 0;
      if (droppable && k <= 4 && l < 0.05) m = 0;
      if (now_us < drain_until_ && cfg_.fixed_rate < 0 && r > 0 && !key && !recovery) {
        // With small video frames, ceil(k * 4%) can add a full extra packet per packet.
        // Carry fractional protection forward when we need to drain the path.
        parity_credit_ += k * r;
        m = int(parity_credit_);
        parity_credit_ -= m;
      }
      if (!droppable && !key && !recovery && k <= 6 && cfg_.fixed_rate < 0 &&
          l >= 0.015 && est_.burst() >= 1.5 && now_us >= drain_until_) {
        m = std::max(m, std::min(3, int(std::ceil(est_.burst()))));
      }
      s.next_parity.push_back(uint8_t(std::min(m, max_shards - k)));
      s.last_repair.push_back(INT64_MIN / 2);
      const int initial = s.next_parity.back();
      const int budget = int(std::ceil(k / (1.0 - capped_loss)));
      s.repair_start.push_back(uint8_t(initial));
      s.repair_limit.push_back(uint8_t(std::min(max_shards - k - initial, std::max(4, budget))));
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
    record_cost(now_us, st.size, out.size() * (st.layout.shard_len + wire_header));
    return out;
  }

  std::vector<std::vector<uint8_t>> on_feedback(int64_t now_us, const Feedback& fb) {
    std::vector<std::vector<uint8_t>> out;
    est_.observe(now_us, fb.received, fb.lost, fb.runs);
    if (pacing_bps_ != 0) {
      // Delay may be repeated by an idle receiver. Only extend the hold for new delivery
      // evidence or a genuinely backed-up local pacer. Keep random low-delay loss protected.
      const double bytes_per_ms = double(pacing_bps_) / 8000;
      if ((fb.delay_ms >= 100 && (fb.received || fb.lost)) || queued_bytes_ > bytes_per_ms * 120)
        drain_until_ = now_us + std::clamp<int64_t>(int64_t(rtt_ms_ * 2000), 200000, 500000);
      const bool drain = now_us < drain_until_;
      const double burst_bytes = std::max<double>(max_shard_payload + wire_header, bytes_per_ms * (drain ? 12 : 50));
      const double fill = bytes_per_ms * (drain ? 0.08 : 0.25);
      repair_tokens_ = repair_refill_us_ < 0 ? burst_bytes : std::min(burst_bytes, repair_tokens_ +
                       fill * std::max<int64_t>(0, now_us - repair_refill_us_) / 1000.0);
      repair_refill_us_ = now_us;
    }
    if (fb.key_request) key_request_ = true;
    if (fb.ref_invalid && fb.has_ack) {
      rfi_request_ = true;
      rfi_ack_frame_ = fb.ack_frame;
    }
    if (fb.has_ack) rfi_enabled_ = true;
    if (!cfg_.repair) return out;
    const bool skip_pframe_repairs = pacing_bps_ && queued_bytes_ > double(pacing_bps_) / 80;
    const int64_t rtt_us = int64_t(rtt_ms_ * 1000);
    const int64_t horizon_us = effective_repair_horizon_us();
    // The receiver reports queueing delay in the existing FEEDBACK field. Extend this frame's
    // capture-based cutoff by that observed delay so queued key-frame shards can still be repaired
    // during the receiver's post-arrival assembly window. Bound corrupted/stale values to 1 s.
    const int64_t queue_delay_us = int64_t(std::min<uint16_t>(fb.delay_ms, 1000)) * 1000;
    const double l = est_.loss(now_us);
    // Recovery frames restore the decoder reference chain. Repair them before older
    // delta frames when the path budget can admit only a few shards per feedback.
    // Receiver feedback normally lists frames in ascending order, which otherwise
    // lets a backlog of stale P-frame NACKs consume every available repair token.
    std::vector<const Nack*> ordered_nacks;
    ordered_nacks.reserve(fb.nacks.size());
    for (const auto& nack : fb.nacks) ordered_nacks.push_back(&nack);
    const auto recovery_priority = [this](const Nack* nack) {
      const auto it = frames_.find(nack->frame);
      return it != frames_.end() && (it->second.key || it->second.recovery);
    };
    std::stable_sort(ordered_nacks.begin(), ordered_nacks.end(), [&](const Nack* a, const Nack* b) {
      return recovery_priority(a) && !recovery_priority(b);
    });
    std::unordered_map<uint32_t, int> recovery_repair_count;
    for (const Nack* nack_ptr : ordered_nacks) {
      const auto& nack = *nack_ptr;
      auto it = frames_.find(nack.frame);
      if (it == frames_.end()) continue;
      auto& st = it->second;
      if (st.droppable && (nack.block == whole_frame || skip_pframe_repairs || l > 0.10 || now_us > st.capture_us + 25000)) continue;
      if (skip_pframe_repairs && !st.key && !st.recovery) continue;
      if (now_us > st.capture_us + horizon_us + (st.key || st.recovery ? queue_delay_us : 0)) continue;  // would arrive after the receiver gave up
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
        const int sent = int(st.next_parity[b]) - st.repair_start[b];
        const int room = std::min(max_shards - k - st.next_parity[b], int(st.repair_limit[b]) - sent);
        if (now_us < drain_until_) extra = 0;
        int n = std::min({missing + extra, room, std::max(4, k / 2)});
        if (st.key || st.recovery) n = std::min(n, std::max(0, 20 - recovery_repair_count[nack.frame]));
        const size_t cost = st.layout.shard_len + wire_header;
        if (pacing_bps_) n = std::min(n, int(repair_tokens_ / cost));
        if (!n) continue;
        if (pacing_bps_) repair_tokens_ -= cost * n;
        record_cost(now_us, 0, cost * n);
        for (int i = 0; i < n; ++i) { out.push_back(shard(nack.frame, st, b, k + st.next_parity[b]++)); ++repair_shards_; }
        if (st.key || st.recovery) recovery_repair_count[nack.frame] += n;
        st.last_repair[b] = now_us;
      }
    }
    return out;
  }

 private:
  static constexpr size_t wire_header = shard_header_size + envelope_overhead + 48;
  static constexpr int64_t cost_window_us = 500000;
  struct Cost { int64_t at; uint64_t media, wire; };
  void record_cost(int64_t now_us, size_t media, size_t wire) {
    while (!costs_.empty() && now_us - costs_.front().at >= cost_window_us) costs_.pop_front();
    if (costs_.empty() || now_us - costs_.back().at >= 50000) costs_.push_back({now_us, 0, 0});
    costs_.back().media += media;
    costs_.back().wire += wire;
  }
  std::deque<Cost> costs_;
  uint32_t pacing_bps_ = 0;
  size_t queued_bytes_ = 0;
  int64_t repair_refill_us_ = -1, drain_until_ = 0;
  double repair_tokens_ = 0, parity_credit_ = 0;
  struct State {
    int64_t capture_us = 0;
    bool key = false, recovery = false, droppable = false, gdr = false;
    uint32_t size = 0;
    Layout layout;
    std::vector<uint8_t> data, next_parity, repair_start, repair_limit;
    std::vector<int64_t> last_repair;
  };
  std::vector<uint8_t> shard(uint32_t frame_id, const State& st, size_t block, int index) {
    ShardHeader h;
    h.session = session_; h.seq = seq_++; h.frame = frame_id; h.size = st.size; h.capture_ms = uint32_t(st.capture_us / 1000);
    h.block = uint8_t(block); h.blocks = uint8_t(st.layout.ks.size()); h.k = st.layout.ks[block]; h.index = uint8_t(index);
    h.flags = uint8_t((st.key ? 1 : 0) | (st.recovery ? 2 : 0) |
                      (st.droppable ? shard_flag_droppable : 0) | (st.gdr ? shard_flag_gdr : 0)); h.len = st.layout.shard_len;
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
