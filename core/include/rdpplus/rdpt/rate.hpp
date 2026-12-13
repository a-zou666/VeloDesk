#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <utility>

namespace rdpplus::rdpt {
// Receiver side: queueing delay = how much later than usual shards arrive, relative to the
// sender's capture clock. The fastest shard of each 100 ms window is compared with the fastest
// of the last 60 s, so clock offset cancels and the first shard of a frame counts, not its tail.
class QueueDelay {
 public:
  void arrival(int64_t now_ms, uint32_t capture_ms) {
    const int64_t d = now_ms - int64_t(capture_ms);
    // Clock wrap (u32 ms, ~49 days) or a sender restart: forget the base.
    if (!base_.empty() && std::llabs(d - base_.front().second) > 600000) base_.clear();
    if (!started_ || now_ms - window_start_ >= 100) {
      if (started_) close(now_ms);
      started_ = true; window_start_ = now_ms; window_min_ = d;
    } else window_min_ = std::min(window_min_, d);
  }
  // Current estimate in ms, 0..65535.
  uint16_t value() const { return uint16_t(std::clamp<int64_t>(last_, 0, 65535)); }
  // Reset baseline on path switch (e.g. direct <-> relay) so RTT changes don't look like queueing.
  void reset() { base_.clear(); window_start_ = 0; window_min_ = 0; last_ = 0; started_ = false; }
 private:
  void close(int64_t now_ms) {
    while (!base_.empty() && base_.front().first < now_ms - 8000) base_.pop_front();
    while (!base_.empty() && base_.back().second >= window_min_) base_.pop_back();
    base_.push_back({window_start_, window_min_});
    last_ = window_min_ - base_.front().second;
  }
  std::deque<std::pair<int64_t, int64_t>> base_;  // monotone minimum over 8 s
  int64_t window_start_ = 0, window_min_ = 0, last_ = 0;
  bool started_ = false;
};

// Sender side rate control. Random loss is left to FEC (the rate does not drop for it, unlike
// TCP or SCTP); the rate falls when shards queue up in the network, or when a Probe-Down check
// confirms a UDP policer (dropping packets above a token-bucket ceiling without adding queue delay).
class RateController {
 public:
  RateController(uint32_t start_bps, uint32_t min_bps, uint32_t max_bps)
      : rate_(std::clamp(double(start_bps), double(min_bps), double(std::max(min_bps, max_bps)))), min_(min_bps), max_(std::max(min_bps, max_bps)) {}
  void set_max(uint32_t max_bps) { max_ = std::max(min_, double(max_bps)); rate_ = std::min(rate_, max_); }
  void cap_rate(uint32_t cap_bps) { rate_ = std::min(rate_, std::max(min_, double(cap_bps))); }
  void on_rtt(double rtt_ms) { if (rtt_ms > 0) { rtt_ = rtt_ms; min_rtt_ = std::min(min_rtt_, rtt_ms); } }
  // Reset path-specific delay/policer state when switching network paths (direct <-> relay/cell).
  void on_path_change() {
    queue_ = 0; min_rtt_ = 1e9;
    good_rate_ = 0; congested_since_ = 0;
    policer_cap_ = 0; policer_cap_until_ = 0; policer_high_loss_since_ = 0; policer_cooldown_until_ = 0;
    policer_probe_misses_ = 0;
    probe_down_active_ = false; wait_loss_sum_ = 0; wait_loss_n_ = 0; probe_loss_sum_ = 0; probe_loss_n_ = 0;
  }
  // queue_ms from the receiver; loss = smoothed loss (with peak); raw_loss = peak-free window loss for Probe-Down.
  void on_feedback(int64_t now_us, uint16_t queue_ms, double loss, double raw_loss = -1.0) {
    queue_ += 0.3 * (double(queue_ms) - queue_);
    loss_ = loss;
    const double instant_loss = raw_loss >= 0.0 ? raw_loss : loss;
    if (now_us - last_update_ < 100000) return;
    last_update_ = now_us;
    if (policer_cap_ > 0 && now_us >= policer_cap_until_) policer_cap_ = 0;
    const double effective_max = policer_cap_ > 0 ? std::min(max_, policer_cap_) : max_;
    const double high = std::clamp(0.5 * std::min(min_rtt_, 400.0) + 25.0, 35.0, 90.0);
    const bool heavy_loss = loss_ > 0.3 && instant_loss > 0.3;
    if (queue_ < 15 && instant_loss < 0.05) {
      if (good_rate_ <= 0) good_rate_ = rate_;
      else if (rate_ > good_rate_) good_rate_ += 0.25 * (rate_ - good_rate_);
      congested_since_ = 0;
    } else if (queue_ > high || heavy_loss) {
      if (congested_since_ == 0) congested_since_ = now_us;
      else if (now_us - congested_since_ >= 5000000) {
        good_rate_ *= 0.92;
        congested_since_ = now_us;
      }
    }
    const bool recent_cut = now_us - last_cut_ < 8000000;
    if (queue_ > high && now_us - last_cut_ > int64_t(std::max(250.0, rtt_ * 1.5) * 1000)) {
      probe_down_active_ = false;
      policer_high_loss_since_ = 0;
      wait_loss_sum_ = 0; wait_loss_n_ = 0;
      // Drain what is queued: drop below the rate that built the queue.
      rate_ = std::max(min_, rate_ * (queue_ > 2 * high ? 0.72 : 0.82));
      last_cut_ = now_us; hold_until_ = now_us + 500000; state_ = "queue"; ++cuts_;
      return;
    }
    if (queue_ >= 0.55 * high && queue_ <= high) {
      state_ = "hold";
      return;
    }
    if (probe_down_active_) {
      if (now_us >= probe_down_until_ - 600000) {
        probe_loss_sum_ += instant_loss;
        ++probe_loss_n_;
      }
      if (now_us < probe_down_until_) return;
      probe_down_active_ = false;
      policer_high_loss_since_ = 0;
      const double after_loss = probe_loss_n_ > 0 ? (probe_loss_sum_ / double(probe_loss_n_)) : instant_loss;
      probe_loss_sum_ = 0; probe_loss_n_ = 0;
      if (after_loss <= probe_down_pre_loss_ * 0.55 && probe_down_pre_loss_ - after_loss >= 0.04) {
        // Loss collapsed cleanly when pacing dropped: confirm UDP policer ceiling.
        policer_cap_ = std::max(min_, rate_ * 1.05);
        policer_cap_until_ = now_us + 45000000;
        policer_probe_misses_ = 0;
        last_cut_ = now_us;
        hold_until_ = now_us + 1000000;
        state_ = "policer_cap";
        ++cuts_;
      } else {
        // Random wireless loss ignores bitrate cuts; back off future probes and let FEC handle it.
        rate_ = std::min(effective_max, probe_down_pre_rate_);
        ++policer_probe_misses_;
        const int64_t cooldown_us = policer_probe_misses_ == 1 ? 15000000LL
                                  : policer_probe_misses_ == 2 ? 45000000LL
                                  : policer_probe_misses_ == 3 ? 120000000LL
                                                               : 300000000LL;
        policer_cooldown_until_ = now_us + cooldown_us;
        state_ = "hold";
      }
      return;
    }
    const int64_t heavy_gap = (instant_loss > 0.5 && queue_ < 15) ? 350000 : 450000;
    if (heavy_loss && now_us - last_cut_ > heavy_gap) {
      policer_high_loss_since_ = 0;
      wait_loss_sum_ = 0; wait_loss_n_ = 0;
      const double cut = (instant_loss > 0.5 && queue_ < 15) ? 0.72
                       : instant_loss > 0.5 ? 0.80
                       : instant_loss > 0.4 ? 0.88 : 0.92;
      rate_ = std::max(min_, rate_ * cut);
      last_cut_ = now_us; hold_until_ = now_us + 800000; state_ = "heavy_loss"; ++cuts_;
      return;
    }
    if (queue_ < 12 && instant_loss >= 0.105 && instant_loss <= 0.30 && rate_ > min_ * 1.25 &&
        now_us >= hold_until_ && now_us >= policer_cooldown_until_) {
      if (policer_high_loss_since_ == 0) {
        policer_high_loss_since_ = now_us;
        wait_loss_sum_ = 0; wait_loss_n_ = 0;
      }
      wait_loss_sum_ += instant_loss;
      ++wait_loss_n_;
      if (now_us - policer_high_loss_since_ >= 1500000) {
        probe_down_active_ = true;
        probe_down_pre_rate_ = rate_;
        probe_down_pre_loss_ = wait_loss_n_ > 0 ? (wait_loss_sum_ / double(wait_loss_n_)) : instant_loss;
        wait_loss_sum_ = 0; wait_loss_n_ = 0;
        probe_loss_sum_ = 0; probe_loss_n_ = 0;
        rate_ = std::max(min_, rate_ * 0.78);
        probe_down_until_ = now_us + 900000;
        state_ = "policer_probe";
        return;
      }
      state_ = "policer_wait";
      return;
    } else if (instant_loss < 0.05) {
      policer_high_loss_since_ = 0;
      policer_probe_misses_ = 0;
      wait_loss_sum_ = 0; wait_loss_n_ = 0;
    }
    if (queue_ < 12 && now_us >= hold_until_ && instant_loss < 0.04 &&
        (instant_loss < 0.105 || now_us < policer_cooldown_until_) &&
        good_rate_ > 0 && rate_ < good_rate_ * 0.82) {
      rate_ = std::min(effective_max, std::min(good_rate_ * 0.82, rate_ * 1.055));
      state_ = "recover";
      return;
    }
    if (queue_ < 0.55 * high && now_us >= hold_until_ && (instant_loss < 0.105 || now_us < policer_cooldown_until_)) {
      rate_ = std::min(effective_max, rate_ * (recent_cut ? 1.008 : 1.018));
      state_ = rate_ >= effective_max ? (policer_cap_ > 0 ? "policer_cap" : "max") : "probe";
    } else if ((queue_ >= 0.55 * high && queue_ <= high) || now_us >= hold_until_) {
      state_ = "hold";
    }
  }
  uint32_t rate() const { return uint32_t(rate_); }
  uint32_t policer_cap() const { return uint32_t(policer_cap_); }
  double queue_ms() const { return queue_; }
  const char* state() const { return state_; }
  uint32_t cuts() const { return cuts_; }
 private:
  double rate_, min_, max_, good_rate_ = 0;
  double rtt_ = 60, min_rtt_ = 1e9, queue_ = 0, loss_ = 0;
  double policer_cap_ = 0, probe_down_pre_rate_ = 0, probe_down_pre_loss_ = 0;
  double wait_loss_sum_ = 0, probe_loss_sum_ = 0;
  int wait_loss_n_ = 0, probe_loss_n_ = 0, policer_probe_misses_ = 0;
  int64_t last_update_ = INT64_MIN / 2, last_cut_ = INT64_MIN / 2, hold_until_ = 0;
  int64_t policer_cap_until_ = 0, policer_high_loss_since_ = 0, policer_cooldown_until_ = 0, probe_down_until_ = 0;
  int64_t congested_since_ = 0;
  bool probe_down_active_ = false;
  const char* state_ = "start";
  uint32_t cuts_ = 0;
};
}  // namespace rdpplus::rdpt
