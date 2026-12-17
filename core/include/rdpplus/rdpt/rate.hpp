#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <utility>

namespace rdpplus::rdpt {
// Fresh sessions need enough bitrate to establish a useful picture. Rebuilt sessions must
// retain the rate learned on the congested path instead of probing from the fresh-session rate.
inline uint32_t rdpt_start_rate_bps(uint32_t max_bps, uint32_t recovered_bps) {
  if (max_bps == 0) return 0;
  constexpr uint32_t fresh_start_bps = 3000000;
  constexpr uint32_t minimum_start_bps = 250000;
  const uint32_t minimum = std::min(minimum_start_bps, max_bps);
  const uint32_t target = recovered_bps == 0 ? std::min(fresh_start_bps, max_bps) : recovered_bps;
  return std::clamp(target, minimum, max_bps);
}

// Receiver side: queueing delay = how much later than usual shards arrive, relative to the
// sender's capture clock. The fastest shard of each 100 ms window is compared with the fastest
// of the last 15 s, matching the Android receiver, so clock offset cancels and the first shard
// of a frame counts, not its tail. The baseline must outlive short congestion bursts.
class QueueDelay {
 public:
  void arrival(int64_t now_ms, uint32_t capture_ms) {
    const int64_t d = now_ms - int64_t(capture_ms);
    if (started_ && now_ms - last_arrival_ms_ > 2500) {
      // Decay stale delay smoothly after an idle source, then establish a fresh base.
      last_ = int64_t(double(last_) * std::exp(-double(now_ms - last_arrival_ms_) / 1000.0));
      base_.clear(); started_ = false;
    }
    // Large steps indicate a sender clock jump or wrap; positive queue growth is congestion.
    if (!base_.empty() && std::llabs(d - base_.front().second) > 600000) {
      base_.clear(); last_ = 0; started_ = false;
    }
    last_arrival_ms_ = now_ms;
    if (!started_ || now_ms - window_start_ >= 100) {
      if (started_) close(now_ms);
      started_ = true; window_start_ = now_ms; window_min_ = d;
    } else window_min_ = std::min(window_min_, d);
  }
  // Current estimate in ms, 0..65535.
  uint16_t value() const { return uint16_t(std::clamp<int64_t>(last_, 0, 65535)); }
  // A receiver reset starts a fresh capture-clock baseline.
  void reset() { base_.clear(); window_start_ = 0; window_min_ = 0; last_ = 0; last_arrival_ms_ = 0; started_ = false; }
 private:
  void close(int64_t now_ms) {
    while (!base_.empty() && base_.front().first < now_ms - 15000) base_.pop_front();
    while (!base_.empty() && base_.back().second >= window_min_) base_.pop_back();
    base_.push_back({window_start_, window_min_});
    last_ = window_min_ - base_.front().second;
  }
  std::deque<std::pair<int64_t, int64_t>> base_;  // monotone minimum over 15 s
  int64_t window_start_ = 0, window_min_ = 0, last_ = 0, last_arrival_ms_ = 0;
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
  // queue_ms from the receiver; loss = smoothed loss (with peak); raw_loss = peak-free window loss for Probe-Down.
  void on_feedback(int64_t now_us, uint16_t queue_ms, double loss, double raw_loss = -1.0,
                   bool fresh_delivery = true, uint32_t delivered_bps = 0, uint32_t sent_bps = 0) {
    // Heartbeats repeat the last closed delay window. They prove the path is alive, but
    // cannot justify repeatedly cutting (or probing up) while the video source is idle.
    if (!fresh_delivery || (queue_sample_started_ && now_us <= last_queue_sample_)) return;
    // Feedback is not guaranteed to arrive at a fixed cadence. A fixed 0.3 EWMA step makes
    // sparse feedback react too slowly and dense feedback overreact. Keep the historical
    // 0.3 response at 100 ms, with the same time constant at every sampling frequency.
    if (!queue_sample_started_) {
      queue_ = queue_ms;
      queue_sample_started_ = true;
      last_queue_sample_ = now_us;
    } else if (now_us > last_queue_sample_) {
      const double dt_us = double(now_us - last_queue_sample_);
      const double alpha = 1.0 - std::exp(-dt_us / queue_tau_us_);
      queue_ += alpha * (double(queue_ms) - queue_);
      last_queue_sample_ = now_us;
    }
    const double instant_loss = raw_loss >= 0.0 ? raw_loss : loss;
    last_delivered_bps_ = delivered_bps;
    const bool app_limited = sent_bps > 0 && double(sent_bps) < rate_ * 0.65;
    if (!policer_cap_pending_ && !app_limited && delivered_bps > 0 && delivered_bps < rate_ * 0.85 &&
        queue_ < 15 && instant_loss >= 0.10 && now_us >= policer_cooldown_until_ &&
        now_us >= hold_until_ && rate_ > min_ * 1.25) {
      if (!fast_loss_since_) fast_loss_since_ = now_us;
      if (now_us - fast_loss_since_ >= 200000) {
        probe_down_pre_rate_ = rate_;
        probe_down_pre_loss_ = instant_loss;
        rate_ = std::max(min_, double(last_delivered_bps_) * 0.94);
        policer_cap_ = rate_;
        policer_cap_until_ = now_us + 2000000;
        policer_cap_pending_ = true;
        policer_confirm_since_ = 0;
        fast_loss_since_ = 0;
        state_ = "policer_cap";
        return;
      }
    } else fast_loss_since_ = 0;
    if (policer_cap_pending_) {
      // A loss burst can end by itself during the probe. Keep the reduced rate
      // provisional until the improvement remains clean after the step; only then
      // latch the long policer cap. If loss returns, discard the false positive.
      if (queue_ < 15 && instant_loss < 0.05) {
        if (policer_confirm_since_ == 0) policer_confirm_since_ = now_us;
        if (now_us - policer_confirm_since_ >= 500000) {
          policer_cap_pending_ = false;
          policer_cap_until_ = now_us + 45000000;
          state_ = "policer_cap";
        } else {
          if (now_us >= policer_cap_until_) {
            policer_cap_pending_ = false;
            policer_cap_ = 0;
            policer_confirm_since_ = 0;
            policer_cooldown_until_ = now_us + 15000000;
            rate_ = std::min(max_, probe_down_pre_rate_);
            state_ = "hold";
            return;
          }
          state_ = "policer_cap";
          return;
        }
      } else if (instant_loss >= 0.105 || queue_ >= 15) {
        rate_ = std::min(max_, probe_down_pre_rate_);
        policer_cap_ = 0;
        policer_cap_pending_ = false;
        policer_confirm_since_ = 0;
        policer_cooldown_until_ = now_us + 15000000;
        state_ = "hold";
        return;
      } else {
        if (now_us < policer_cap_until_) {
          state_ = "policer_cap";
          return;
        }
        policer_cap_pending_ = false;
        policer_cap_ = 0;
        policer_confirm_since_ = 0;
        policer_cooldown_until_ = now_us + 15000000;
        rate_ = std::min(max_, probe_down_pre_rate_);
        state_ = "hold";
        return;
      }
    }
    if (now_us - last_update_ < 100000) return;
    const double control_dt_us = last_update_ == INT64_MIN / 2 ? 100000.0 : std::min(500000.0, double(now_us - last_update_));
    last_update_ = now_us;
    if (policer_cap_ > 0 && now_us >= policer_cap_until_) {
      policer_cap_ = 0;
      policer_cap_pending_ = false;
      policer_confirm_since_ = 0;
    }
    const double effective_max = policer_cap_ > 0 ? std::min(max_, policer_cap_) : max_;
    const double high = std::clamp(0.5 * std::min(min_rtt_, 400.0) + 35.0, 45.0, 130.0);
    if (queue_ < 15 && instant_loss < 0.05) {
      if (good_rate_ <= 0) good_rate_ = rate_;
      else if (rate_ > good_rate_) good_rate_ += 0.25 * (rate_ - good_rate_);
      congested_since_ = 0;
    } else if (queue_ > high) {
      if (congested_since_ == 0) congested_since_ = now_us;
      else if (now_us - congested_since_ >= 5000000) {
        good_rate_ *= 0.92;
        congested_since_ = now_us;
      }
    }
    const bool recent_cut = now_us - last_cut_ < 8000000;
    // Keep a dead band above the hold threshold. A recovered path with alternating
    // delay samples can hover just over high_ for one sample without sustained queuing.
    if (queue_ > high * 1.15 && queue_ms > high &&
        now_us - last_cut_ > int64_t(std::max(250.0, rtt_ * 1.5) * 1000) &&
        now_us >= hold_until_) {
      probe_down_active_ = false;
      policer_high_loss_since_ = 0;
      wait_loss_sum_ = 0; wait_loss_n_ = 0;
      // Drain what is queued: drop below the rate that built the queue.
      const double nominal_cut = queue_ > 2 * high ? 0.72 : 0.82;
      const double cut_interval_us = !recent_cut ? 300000.0 : std::min(500000.0, double(now_us - last_cut_));
      rate_ = std::max(min_, rate_ * std::pow(nominal_cut, cut_interval_us / 300000.0));
      last_cut_ = now_us; hold_until_ = now_us + 500000; state_ = "queue"; ++cuts_;
      return;
    }
    // The smoothed queue trails a fast drain. Don't compound a cut with stale heavy-loss
    // samples while bytes are draining, or probe up on the leading edge of a fresh burst.
    if (queue_ >= 0.55 * high || queue_ms > high) {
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
        // Keep this cap provisional: a burst that naturally ends during the
        // probe must not earn a 45-second policer lockout.
        policer_cap_until_ = now_us + 2000000;
        policer_cap_pending_ = true;
        policer_confirm_since_ = 0;
        policer_probe_misses_ = 0;
        last_cut_ = now_us;
        hold_until_ = now_us + 1000000;
        state_ = "policer_cap";
        ++cuts_;
      } else if (after_loss >= 0.25 &&
                 probe_down_pre_loss_ - after_loss >= 0.03 &&
                 probe_down_steps_ < 3 && rate_ > min_) {
        // Severe loss that improves as bitrate falls means the sender may still be
        // above the policer ceiling. Continue the experiment in bounded steps.
        rate_ = std::max(min_, rate_ * 0.45);
        ++probe_down_steps_;
        probe_down_active_ = true;
        probe_down_until_ = now_us + 900000;
        probe_loss_sum_ = 0; probe_loss_n_ = 0;
        policer_high_loss_since_ = 0;
        state_ = "policer_probe";
      } else if (after_loss >= 0.35 && probe_down_pre_loss_ >= 0.45 &&
                 rate_ > min_ * 1.35) {
        // A very lossy sample can still be above a low token-bucket ceiling. Keep
        // descending until the rate is near the floor; only then can unchanged loss
        // distinguish a policer from bitrate-independent radio loss.
        rate_ = std::max(min_, rate_ * 0.45);
        ++probe_down_steps_;
        probe_down_active_ = true;
        probe_down_until_ = now_us + 900000;
        probe_loss_sum_ = 0; probe_loss_n_ = 0;
        state_ = "policer_probe";
      } else if (after_loss >= 0.25 && probe_down_pre_loss_ >= 0.65 &&
                 probe_down_steps_ == 0 && rate_ > min_) {
        // A first large cut can remain above a low policer. Permit one deeper test
        // even when the first result did not improve.
        rate_ = std::max(min_, rate_ * 0.45);
        ++probe_down_steps_;
        probe_down_active_ = true;
        probe_down_until_ = now_us + 900000;
        probe_loss_sum_ = 0; probe_loss_n_ = 0;
        state_ = "policer_probe";
      } else if (after_loss >= 0.25 && probe_down_pre_loss_ >= 0.65) {
        // A much deeper cut with unchanged severe loss is random loss, not a
        // bitrate ceiling. Restore the original rate and cool down future probes.
        rate_ = std::min(effective_max, probe_down_pre_rate_);
        probe_down_steps_ = 0;
        ++policer_probe_misses_;
        policer_cooldown_until_ = now_us + 120000000;
        state_ = "hold";
      } else {
        // Random wireless loss ignores bitrate cuts; back off future probes and let FEC handle it.
        rate_ = std::min(effective_max, probe_down_pre_rate_);
        probe_down_steps_ = 0;
        ++policer_probe_misses_;
        const int64_t cooldown_us = policer_probe_misses_ == 1
                                  ? (probe_down_pre_loss_ > 0.30 ? 120000000LL : 15000000LL)
                                  : policer_probe_misses_ == 2 ? 45000000LL
                                  : policer_probe_misses_ == 3 ? 120000000LL
                                                               : 300000000LL;
        policer_cooldown_until_ = now_us + cooldown_us;
        state_ = "hold";
      }
      return;
    }
    // Loss without queue growth is ambiguous. It can be a UDP policer, which merits a
    // controlled probe-down, or random radio loss, which bitrate cuts cannot fix and FEC
    // should handle. Require continuous evidence before probing, including for severe loss.
    if (queue_ < 12 && instant_loss >= 0.105 && rate_ > min_ * 1.25 &&
        now_us >= hold_until_ && now_us >= policer_cooldown_until_) {
      if (policer_high_loss_since_ == 0) {
        policer_high_loss_since_ = now_us;
        wait_loss_sum_ = 0; wait_loss_n_ = 0;
      }
      wait_loss_sum_ += instant_loss;
      ++wait_loss_n_;
      const bool extreme = instant_loss >= 0.65;
      if (now_us - policer_high_loss_since_ >= (extreme ? 500000 : 1500000)) {
        probe_down_active_ = true;
        probe_down_pre_rate_ = rate_;
        probe_down_pre_loss_ = wait_loss_n_ > 0 ? (wait_loss_sum_ / double(wait_loss_n_)) : instant_loss;
        wait_loss_sum_ = 0; wait_loss_n_ = 0;
        probe_loss_sum_ = 0; probe_loss_n_ = 0;
        // Large sustained loss needs a useful experiment. A 22% nudge can stay above a
        // real relay policer ceiling and falsely look like random loss. Cut below half for
        // this short probe, then restore the learned rate when delivery does not improve.
        probe_down_steps_ = 0;
        const double probe_factor = probe_down_pre_loss_ >= 0.65
            ? std::clamp((1.0 - probe_down_pre_loss_) * 1.15, 0.20, 0.40)
            : probe_down_pre_loss_ > 0.30 ? 0.45 : 0.78;
        rate_ = std::max(min_, rate_ * probe_factor);
        probe_down_until_ = now_us + 900000;
        state_ = "policer_probe";
        return;
      }
      state_ = "policer_wait";
      return;
    } else if (instant_loss < 0.105) {
      policer_high_loss_since_ = 0;
      wait_loss_sum_ = 0; wait_loss_n_ = 0;
      if (instant_loss < 0.05) policer_probe_misses_ = 0;
    }
    if (queue_ < 12 && queue_ms < 15 && now_us >= hold_until_ && instant_loss < 0.04 &&
        good_rate_ > 0 && rate_ < good_rate_ * 0.82) {
      // Recover quickly after a short video burst. Bound each probe to one RTT of growth
      // on slower paths so a previous high bitrate cannot refill the queue before feedback.
      const double recovery_step = std::min(control_dt_us, 200000.0) / std::max(100000.0, rtt_ * 1000);
      rate_ = std::min({effective_max, good_rate_ * 0.82, rate_ * std::pow(1.085, recovery_step)});
      state_ = "recover";
      return;
    }
    // A failed policer experiment on persistent severe loss means bitrate did not
    // improve delivery. Do not spend its cooldown ramping the sender straight back
    // above the same loss regime. Moderate random loss keeps its gentle recovery probe.
    const bool loss_recovery_allowed = instant_loss < 0.105 ||
        (instant_loss <= 0.30 && now_us < policer_cooldown_until_);
    if (queue_ < 0.55 * high && now_us >= hold_until_ && loss_recovery_allowed) {
      rate_ = std::min(effective_max, rate_ * std::pow(recent_cut ? 1.008 : 1.018, control_dt_us / 100000.0));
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
  static constexpr double queue_tau_us_ = 280000.0;
  double rtt_ = 60, min_rtt_ = 1e9, queue_ = 0;
  double policer_cap_ = 0, probe_down_pre_rate_ = 0, probe_down_pre_loss_ = 0;
  double wait_loss_sum_ = 0, probe_loss_sum_ = 0;
  int wait_loss_n_ = 0, probe_loss_n_ = 0, policer_probe_misses_ = 0, probe_down_steps_ = 0;
  int64_t last_update_ = INT64_MIN / 2, last_cut_ = INT64_MIN / 2, hold_until_ = 0;
  int64_t last_queue_sample_ = 0;
  int64_t policer_cap_until_ = 0, policer_high_loss_since_ = 0, policer_cooldown_until_ = 0, probe_down_until_ = 0;
  int64_t fast_loss_since_ = 0;
  int64_t policer_confirm_since_ = 0;
  uint32_t last_delivered_bps_ = 0;
  int64_t congested_since_ = 0;
  bool probe_down_active_ = false;
  bool policer_cap_pending_ = false;
  bool queue_sample_started_ = false;
  const char* state_ = "start";
  uint32_t cuts_ = 0;
};
}  // namespace rdpplus::rdpt
