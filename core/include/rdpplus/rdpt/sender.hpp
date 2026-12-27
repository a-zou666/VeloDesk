#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <unordered_map>
#include <vector>
#include "rdpplus/rdpt/protection_budget.hpp"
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
    if (last_delivery_ >= 0 && now_us - last_delivery_ >= 1000000) *this = LossEstimator{};
    if (!received && !lost) return;
    last_delivery_ = now_us;
    if (lost) last_loss_ = now_us;
    if (!lost && last_loss_ >= 0 && now_us - last_loss_ >= 1000000) {
      // One second of sustained clean traffic retires the burst hold.
      uint64_t clean = received;
      for (const auto& h : history_) if (h.at > now_us - 1000000) clean += h.received;
      if (clean >= 15) { loss_ = peak_ = 0; last_loss_ = -1; }
    }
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
  int64_t peak_at_ = 0, last_sample_ = 0, last_delivery_ = -1, last_loss_ = -1;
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
  void discard_pending_frames() {
    frames_.clear();
    if (budget_) budget_->clear_frames();
  }
  // Attach link.protection_budget() before streaming. Standalone simulations
  // have no pacer, so returning the packets is their transmission boundary.
  void set_protection_budget(std::shared_ptr<ProtectionBudget> budget) {
    budget_ = std::move(budget);
  }
  void set_idle(bool idle) {
    if (idle_ == idle) return;
    idle_ = idle;
    est_ = LossEstimator{};
    parity_credit_ = disposable_credit_ = 0;
    drain_until_ = 0;
    repair_refill_us_ = -1;
    if (idle) budget().reset_window();
  }
  void record_external_wire(int64_t now_us, size_t wire_bytes) {
    if (wire_bytes && !budget_) standalone_.charge(now_us, {0, 0, wire_bytes, 0, 0});
  }
  uint32_t encoder_budget_bps(int64_t now_us, uint32_t pacing_bps) const {
    return budget().encoder_budget_bps(now_us, pacing_bps, fec_rate(now_us, false));
  }

  // Parity share of each block (parity shards / data shards).
  double fec_rate(int64_t now_us, bool key) const {
    if (idle_ || !cfg_.fec) return 0;
    if (cfg_.fixed_rate >= 0) return cfg_.fixed_rate;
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

  std::vector<std::vector<uint8_t>> on_frame(int64_t now_us, uint32_t frame_id,
      std::vector<uint8_t> data, bool key, bool recovery = false, bool droppable = false,
      bool gdr = false, bool final_static = false) {
    std::vector<std::vector<uint8_t>> out;
    if (!session_ || data.size() > UINT32_MAX || (droppable && (key || recovery || final_static))) return out;
    auto lay = layout(uint32_t(data.size()));
    if (!lay) return out;
    State s;
    s.capture_us = now_us; s.key = key; s.recovery = recovery;
    s.droppable = droppable; s.gdr = gdr; s.final_static = final_static;
    s.layout = *lay; s.size = uint32_t(data.size());
    data.resize(lay->shards() * lay->shard_len, 0);  // zero padding for the last shard
    s.data = std::move(data);
    double r = fec_rate(now_us, key || recovery);
    const double l = est_.loss(now_us);
    if (droppable) r *= 0.5;
    const double capped_loss = std::min(est_.loss(now_us), 0.45);
    if (!r) parity_credit_ = disposable_credit_ = 0;
    const bool draining = now_us < drain_until_;
    const size_t shard_wire = lay->shard_len + wire_header;
    size_t parity_left = r > 0 ? budget().parity_shards(now_us, s.size, lay->shards(), shard_wire,
                                                       pacing_bps_, queued_bytes_) : 0;
    for (auto k : lay->ks) {
      int m = r > 0 ? int(std::ceil(k * r)) : 0;
      if (droppable && k <= 4 && l < 0.05) m = 0;
      else if (cfg_.fixed_rate < 0 && r > 0 && !key && !recovery &&
               (draining || (k * r < 1.0 && l < 0.05))) {
        // Independent credit prevents T1 updates spending a reference frame's protection.
        auto& credit = droppable ? disposable_credit_ : parity_credit_;
        credit += k * r;
        m = int(credit);
        credit -= m;
      }
      if (cfg_.fec && r > 0 && !droppable && !key && !recovery && k <= 6 && cfg_.fixed_rate < 0 &&
          l >= 0.015 && est_.burst() >= 1.5 && now_us >= drain_until_) {
        m = std::max(m, std::min({int(k), 3, int(std::ceil(est_.burst()))}));
      }
      m = int(std::min<size_t>(parity_left, std::min(m, max_shards - k)));
      parity_left -= m;
      s.next_parity.push_back(uint8_t(m));
      s.last_repair.push_back(INT64_MIN / 2);
      s.unconfirmed.emplace_back();
      const int initial = s.next_parity.back();
      const int budget = int(std::ceil(k / (1.0 - capped_loss)));
      s.repair_start.push_back(uint8_t(initial));
      s.repair_limit.push_back(uint8_t(std::min(max_shards - k - initial, std::max(4, budget))));
    }
    // Compare ages by subtraction so the last u32 frame IDs cannot erase
    // their own block state, and old repairs expire across a frame-ID wrap.
    std::erase_if(frames_, [frame_id](const auto& entry) { return frame_id - entry.first > frame_repair_window; });
    auto& st = frames_[frame_id] = std::move(s);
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
    if (budget_) {
      budget_->track_frame(frame_id, st.layout.ks.size(), out.size() * shard_wire);
    } else {
      const auto media = st.layout.shards() * st.layout.shard_len;
      standalone_.charge(now_us, {st.size, out.size() * st.layout.shard_len - media, 0, 0,
                                  out.size() * wire_header + media - st.size});
    }
    return out;
  }

  std::vector<std::vector<uint8_t>> on_feedback(int64_t now_us, const Feedback& fb) {
    std::vector<std::vector<uint8_t>> out;
    if (fb.session && fb.session != session_) return out;
    if (!idle_) est_.observe(now_us, fb.received, fb.lost, fb.runs);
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
      rfi_ack_frame_ = fb.has_decoded ? fb.decoded_frame : fb.ack_frame;
    }
    if (fb.has_ack) rfi_enabled_ = true;
    if (!cfg_.repair) return out;
    const bool skip_pframe_repairs = pacing_bps_ && queued_bytes_ > double(pacing_bps_) / 80;
    const int64_t rtt_us = int64_t(rtt_ms_ * 1000);
    const int64_t horizon_us = effective_repair_horizon_us();
    // The independent refresh deadline follows progress. Use the actual
    // block tail plus bounded receiver delay for its repair cutoff.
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
      // A receiver missing every T1 shard cannot distinguish it from a lost
      // reference. One fresh parity shard conveys the flag without replaying
      // the frame. Allow reordering first, and spend a real repair token.
      const bool marker = st.droppable && nack.block == whole_frame;
      if (st.droppable && st.marker_sent) continue;
      if (marker && now_us - st.capture_us < std::clamp<int64_t>(rtt_us / 4, 5000, 40000)) continue;
      if (!marker && st.droppable && (l > 0.10 || now_us > st.capture_us + 25000)) continue;
      if (!marker && (skip_pframe_repairs || l > 0.50) && !st.key && !st.recovery) continue;
      const size_t first = nack.block == whole_frame ? 0 : nack.block;
      const size_t last = marker ? 1 : nack.block == whole_frame ? st.layout.ks.size() : first + 1;
      if (first >= st.layout.ks.size()) continue;
      for (size_t b = first; b < last && b < st.layout.ks.size(); ++b) {
        // A feedback sampled while the tail was queued can arrive *after*
        // the last original leaves. Wait a round trip from the actual send,
        // including when several originals shared a successful bundle.
        // A missing budget tail means the original is still in flight, or the
        // accounting was reset by a queue flush. Use the frame's enqueue time
        // as a conservative tail so recovery still gets a repair opportunity.
        const int64_t measured_tail = budget_ ? budget_->originals_finished_at(nack.frame, b) : -1;
        if (budget_ && measured_tail < 0) {
          if (!(st.key || st.recovery)) continue;
          if (now_us - st.capture_us < rtt_us + queue_delay_us) continue;
        }
        const int64_t tail_us = measured_tail >= 0 ? measured_tail : st.capture_us;
        if (measured_tail >= 0 && now_us - tail_us < rtt_us) continue;
        const auto deadline = horizon_us + (st.key || st.recovery ? tail_us + queue_delay_us : st.capture_us);
        if (now_us > deadline) continue;
        if (now_us - st.last_repair[b] < rtt_us * 9 / 10) continue;  // the previous repair is still in flight
        const int k = st.layout.ks[b];
        const int missing = nack.block == whole_frame ? k : k - nack.have;
        if (missing <= 0) continue;
        // A scheduler pause on either end can exceed the smoothed RTT. On
        // an otherwise clean paced link, require a second report showing
        // no progress across a reorder interval. Settled loss and explicit
        // T1 markers do not pay this additional delay.
        if (budget_ && !marker && !fb.lost && l < 0.005) {
          auto& pending = st.unconfirmed[b];
          if (pending.have != nack.have) pending = {now_us, nack.have};
          if (now_us - pending.since_us < std::clamp<int64_t>(rtt_us / 4, 10000, 40000)) continue;
        }
        int extra = 0;
        if (cfg_.fixed_rate < 0 && cfg_.fec) {
          const double capped_l = std::min(l, 0.45);
          extra = int(std::ceil(missing * capped_l / (1.0 - capped_l))) + (capped_l > 0.03 ? 1 : 0);
        }
        const int sent = int(st.next_parity[b]) - st.repair_start[b];
        const int room = std::min(max_shards - k - st.next_parity[b], int(st.repair_limit[b]) - sent);
        if (now_us < drain_until_) extra = 0;
        int n = std::min({missing + extra, room, std::max(4, k / 2)});
        if (marker) n = std::min(n, 1);
        if (st.key || st.recovery) n = std::min(n, std::max(0, 20 - recovery_repair_count[nack.frame]));
        const size_t cost = st.layout.shard_len + wire_header;
        if (pacing_bps_) n = std::min(n, int(repair_tokens_ / cost));
        if (!n) continue;
        if (pacing_bps_) repair_tokens_ -= cost * n;
        if (!budget_) standalone_.charge(now_us, {0, 0, 0, size_t(n) * st.layout.shard_len, size_t(n) * wire_header});
        for (int i = 0; i < n; ++i) { out.push_back(shard(nack.frame, st, b, k + st.next_parity[b]++)); ++repair_shards_; }
        if (st.key || st.recovery) recovery_repair_count[nack.frame] += n;
        if (marker) st.marker_sent = true;
        st.unconfirmed[b] = {};
        st.last_repair[b] = now_us;
      }
    }
    return out;
  }

 private:
  static constexpr size_t wire_header = shard_wire_overhead;
  std::shared_ptr<ProtectionBudget> budget_;
  ProtectionBudget standalone_;
  ProtectionBudget& budget() { return budget_ ? *budget_ : standalone_; }
  const ProtectionBudget& budget() const { return budget_ ? *budget_ : standalone_; }
  bool idle_ = false;
  uint32_t pacing_bps_ = 0;
  size_t queued_bytes_ = 0;
  int64_t repair_refill_us_ = -1, drain_until_ = 0;
  double repair_tokens_ = 0, parity_credit_ = 0, disposable_credit_ = 0;
  struct PendingNack { int64_t since_us = 0; int have = -1; };
  struct State {
    int64_t capture_us = 0;
    bool key = false, recovery = false, droppable = false, gdr = false, final_static = false;
    bool marker_sent = false;
    uint32_t size = 0;
    Layout layout;
    std::vector<uint8_t> data, next_parity, repair_start, repair_limit;
    std::vector<int64_t> last_repair;
    std::vector<PendingNack> unconfirmed;
  };
  std::vector<uint8_t> shard(uint32_t frame_id, const State& st, size_t block, int index) {
    ShardHeader h;
    h.session = session_; h.seq = seq_++; h.frame = frame_id; h.size = st.size; h.capture_ms = uint32_t(st.capture_us / 1000);
    h.block = uint8_t(block); h.blocks = uint8_t(st.layout.ks.size()); h.k = st.layout.ks[block]; h.index = uint8_t(index);
    h.flags = uint8_t((st.key ? 1 : 0) | (st.recovery ? 2 : 0) |
                      (st.droppable ? shard_flag_droppable : 0) | (st.gdr ? shard_flag_gdr : 0) |
                      (st.final_static ? shard_flag_final_static : 0)); h.len = st.layout.shard_len;
    const size_t first = st.layout.first_shard(block);
    std::vector<uint8_t> out;
    if (index < h.k) out = encode_shard(h, st.data.data() + (first + size_t(index)) * h.len, st.final_static);
    else {
      std::vector<const uint8_t*> data;
      for (int i = 0; i < h.k; ++i) data.push_back(st.data.data() + (first + size_t(i)) * h.len);
      std::vector<uint8_t> parity(h.len);
      encode_parity(data, h.len, index, parity.data());
      out = encode_shard(h, parity.data(), st.final_static);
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
