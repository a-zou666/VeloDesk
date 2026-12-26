#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <utility>
#include "rdpplus/rdpt/protection_budget.hpp"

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
  // Idle feedback is a liveness signal. It cannot validate an in-flight
  // experiment or advance the lifetime of an established capacity estimate.
  void set_idle(bool idle) {
    if (idle == idle_) return;
    idle_ = idle;
    if (idle) suspend_measurements();
    timeout_armed_ = false;
    awaiting_wake_media_ = !idle;
  }
  bool idle() const { return idle_; }
  void set_max(uint32_t max_bps) { max_ = std::max(min_, double(max_bps)); rate_ = std::min(rate_, max_); }
  void cap_rate(uint32_t cap_bps) { rate_ = std::min(rate_, std::max(min_, double(cap_bps))); }
  void on_rtt(double rtt_ms) { if (rtt_ms > 0) { rtt_ = rtt_ms; min_rtt_ = std::min(min_rtt_, rtt_ms); } }
  // Optional shard payload (h->len) rate tracker over ~250 ms windows, aligned with receiver
  // delivered_bytes so headers and SWFEC parity overhead do not distort policer detection.
  void on_sent_payload(int64_t now_us, uint64_t payload_bytes) {
    if (idle_) return;
    if (payload_bytes) arm_on_media(now_us);
    if (!payload_window_started_ || now_us < payload_window_start_us_) {
      payload_window_started_ = true;
      payload_window_start_us_ = now_us;
      payload_window_bytes_ = payload_bytes;
      return;
    }
    payload_window_bytes_ += payload_bytes;
    const int64_t elapsed_us = now_us - payload_window_start_us_;
    if (elapsed_us >= payload_window_us_) {
      recent_sent_payload_bps_ = uint32_t(std::min<uint64_t>(
          500000000ULL, payload_window_bytes_ * 8000000ULL / uint64_t(elapsed_us)));
      payload_window_start_us_ = now_us;
      payload_window_bytes_ = 0;
    } else if (recent_sent_payload_bps_ == 0 && elapsed_us >= 50000) {
      recent_sent_payload_bps_ = uint32_t(std::min<uint64_t>(
          500000000ULL, payload_window_bytes_ * 8000000ULL / uint64_t(elapsed_us)));
    }
  }
  void observe_sent_payload_total(int64_t now_us, const SentPayload& sent) {
    // Retain the link's send clock across idle. This callback normally runs
    // only on feedback, which can disappear completely after a wake.
    send_budget_ = sent.budget;
    observe_sent_payload_total(now_us, sent.bytes);
  }
  void observe_sent_payload_total(int64_t now_us, uint64_t total_payload_bytes) {
    const bool advanced = total_payload_bytes > last_payload_total_;
    last_payload_total_ = total_payload_bytes;
    if (idle_) return;
    if (advanced && !send_budget_) arm_on_media(now_us);
    if (!payload_total_started_ || now_us < payload_total_window_us_ ||
        total_payload_bytes < payload_total_base_) {
      payload_total_started_ = true;
      payload_total_window_us_ = now_us;
      payload_total_base_ = total_payload_bytes;
      return;
    }
    const int64_t elapsed_us = now_us - payload_total_window_us_;
    const uint64_t delta = total_payload_bytes - payload_total_base_;
    if (elapsed_us >= payload_window_us_) {
      recent_sent_payload_bps_ = uint32_t(std::min<uint64_t>(
          500000000ULL, delta * 8000000ULL / uint64_t(elapsed_us)));
      payload_total_window_us_ = now_us;
      payload_total_base_ = total_payload_bytes;
    } else if (recent_sent_payload_bps_ == 0 && elapsed_us >= 50000) {
      recent_sent_payload_bps_ = uint32_t(std::min<uint64_t>(
          500000000ULL, delta * 8000000ULL / uint64_t(elapsed_us)));
    }
  }
  void reset_sent_payload() {
    timeout_armed_ = awaiting_wake_media_ = false;
    payload_window_started_ = false;
    payload_window_start_us_ = 0;
    payload_window_bytes_ = 0;
    payload_total_started_ = false;
    payload_total_window_us_ = 0;
    payload_total_base_ = 0;
    recent_sent_payload_bps_ = 0;
    reset_delivered_window();
  }
  uint32_t sent_payload_bps() const { return recent_sent_payload_bps_; }
  // Receivers send heartbeats even on a static desktop. If all feedback
  // disappears, gradually reduce the load before the path comes back.
  bool backoff_without_feedback(int64_t now_us) {
    if (awaiting_wake_media_ && send_budget_) {
      const auto first = send_budget_->first_media_us();
      if (first >= 0) arm_on_media(first);
    }
    const auto interval = int64_t(std::max(1000.0, 4 * rtt_) * 1000);
    if (idle_ || !timeout_armed_ || now_us - last_feedback_or_backoff_ < interval ||
        rate_ <= std::max(min_, 1000000.0)) return false;
    last_feedback_or_backoff_ = now_us;
    rate_ = std::max({min_, 1000000.0, rate_ * 0.5});
    last_cut_ = now_us;
    hold_until_ = now_us + 500000;
    state_ = "feedback_timeout";
    ++cuts_;
    return true;
  }
  // Rolling ~250 ms delivery rate accumulator, aligned with payload_window_us_ so
  // 10 ms inter-frame feedback slices do not trigger false policer collapses.
  uint32_t observe_delivered_window(int64_t now_us, uint32_t delivered_bytes, uint16_t window_ms) {
    if (idle_) return 0;
    if (window_ms == 0) return recent_delivered_bps_;
    if (!deliv_samples_.empty() &&
        (now_us < deliv_samples_.back().at_us || now_us - deliv_samples_.back().at_us > 1000000)) {
      reset_delivered_window();
    }
    deliv_samples_.push_back({now_us, delivered_bytes, window_ms});
    deliv_bytes_sum_ += delivered_bytes;
    deliv_ms_sum_ += window_ms;
    while (deliv_samples_.size() > 1 &&
           ((now_us - deliv_samples_.front().at_us > payload_window_us_ &&
             deliv_ms_sum_ - deliv_samples_.front().window_ms >= 100) ||
            deliv_ms_sum_ - deliv_samples_.front().window_ms >= 250)) {
      deliv_bytes_sum_ -= deliv_samples_.front().bytes;
      deliv_ms_sum_ -= deliv_samples_.front().window_ms;
      deliv_samples_.pop_front();
    }
    if (deliv_ms_sum_ >= 80 || (recent_delivered_bps_ == 0 && deliv_ms_sum_ >= 30)) {
      recent_delivered_bps_ = uint32_t(std::min<uint64_t>(
          500000000ULL, deliv_bytes_sum_ * 8000ULL / deliv_ms_sum_));
    }
    return recent_delivered_bps_;
  }
  void reset_delivered_window() {
    deliv_samples_.clear();
    deliv_bytes_sum_ = 0;
    deliv_ms_sum_ = 0;
    recent_delivered_bps_ = 0;
  }
  // queue_ms from the receiver; loss = smoothed loss (with peak); raw_loss = peak-free window loss for Probe-Down.
  void on_feedback(int64_t now_us, uint16_t queue_ms, double loss, double raw_loss = -1.0,
                   bool fresh_delivery = true, uint32_t delivered_bps = 0, uint32_t sent_bps = 0) {
    // Heartbeats repeat the last closed delay window. They prove the path is alive, but
    // cannot justify repeatedly cutting (or probing up) while the video source is idle.
    if (idle_) return;
    if (awaiting_wake_media_ && (send_budget_ ? send_budget_->first_media_us() < 0 : !fresh_delivery)) return;
    awaiting_wake_media_ = false;
    timeout_armed_ = true;
    last_feedback_or_backoff_ = now_us;
    if (!fresh_delivery) {
      if (queue_sample_started_ && now_us - last_queue_sample_ >= 500000) {
        suspend_measurements();
        timeout_armed_ = true;
      }
      return;
    }
    if (suspended_) {
      suspended_ = false;
      if (policer_cap_ > 0) policer_cap_until_ = now_us + cap_remaining_us_;
      state_ = "hold";
    }
    if (queue_sample_started_ && now_us <= last_queue_sample_) return;
    const bool using_payload_rate = (sent_bps == 0 && recent_sent_payload_bps_ > 0);
    if (using_payload_rate) sent_bps = recent_sent_payload_bps_;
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
    const double high = std::clamp(0.5 * std::min(min_rtt_, 400.0) + 35.0, 45.0, 130.0);
    last_delivered_bps_ = delivered_bps;
    const bool app_limited = sent_bps > 0 && double(sent_bps) < rate_ * 0.65;
    const bool delivery_loss_evidence = delivered_bps > 0 && delivered_bps < rate_ * 0.85 &&
        !(sent_bps > 0 && double(delivered_bps) >= double(sent_bps) * 0.80);
    const bool delivery_shortfall = delivered_bps > 0 && sent_bps > 0 &&
        double(sent_bps) >= std::max(min_ * 3.0, 900000.0) && double(delivered_bps) < double(sent_bps) * 0.72 && instant_loss >= 0.22;
    const bool zero_delivery_policer = delivered_bps == 0 && sent_bps > 0 &&
        double(sent_bps) >= std::max(min_ * 3.0, 900000.0) && instant_loss >= 0.50;
    // A thin desktop update does not exercise the pacing target. Ignore
    // proportional loss on such samples, but allow a genuine delivery cliff
    // or an elevated queue to pre-empt the hold, even below the target.
    if (app_limited && !policer_cap_pending_ && !probe_down_active_ && !policer_probe_up_ &&
        queue_ < 15 && queue_ms < 25 && !delivery_shortfall && !zero_delivery_policer &&
        (double(delivered_bps) >= sent_bps * 0.72 || sent_bps < rate_ * 0.15)) {
      fast_loss_since_ = policer_high_loss_since_ = 0;
      // Clean application-limited traffic can demonstrate queue stability,
      // but an upward probe still requires a fresh saturated send window.
      if (instant_loss >= 0.05) policer_clean_since_ = 0;
      else if (policer_cap_ > 0 && !policer_clean_since_) policer_clean_since_ = now_us;
      wait_loss_sum_ = 0;
      wait_loss_n_ = 0;
      last_update_ = now_us;
      if (policer_cap_ > 0) policer_cap_until_ = std::max(policer_cap_until_, now_us + 15000000);
      state_ = "app_limited";
      return;
    }
    const bool zero_delivery_draining = zero_delivery_policer && policer_cap_ > 0 &&
        double(sent_bps) * (1.0 - instant_loss) >= rate_ * 0.85;
    const bool severe_new_policer = delivery_shortfall &&
        double(delivered_bps) < double(sent_bps) * 0.65 && instant_loss >= 0.30;
    const bool new_ceiling_evidence = (severe_new_policer || zero_delivery_policer) &&
        (rejected_probe_loss_ == 0 || instant_loss >= rejected_probe_loss_ + 0.15);
    // Once a cap is confirmed, stale wire sending above it is still drain
    // traffic. Re-probe only when delivery also falls short of the current target.
    if (!policer_cap_pending_ && !probe_down_active_ && (policer_cap_ == 0 || delivery_loss_evidence || zero_delivery_policer) &&
        (delivery_shortfall || (!app_limited && delivery_loss_evidence) || zero_delivery_policer) && queue_ < 15 && queue_ms < 25 && instant_loss >= 0.10 &&
        (now_us >= policer_cooldown_until_ || new_ceiling_evidence) && now_us >= hold_until_ &&
        rate_ > min_ * 1.25 && !zero_delivery_draining) {
      if (!fast_loss_since_) fast_loss_since_ = now_us;
      const int64_t fast_loss_guard_us = zero_delivery_policer ? 150000 :
          severe_new_policer ? 100000 : (!app_limited && delivery_loss_evidence ? 200000 : 350000);
      if (now_us - fast_loss_since_ >= fast_loss_guard_us) {
        probe_down_pre_rate_ = rate_;
        probe_down_pre_loss_ = instant_loss;
        probe_down_pre_sent_ = sent_bps;
        probe_down_pre_delivered_ = delivered_bps;
        double probe_rate = delivered_bps == 0
            ? std::min(rate_ * 0.55, std::max(min_, double(sent_bps) * (1.0 - instant_loss) * 0.94))
            : double(last_delivered_bps_) * 0.94;
        // Bound experiments on short, misaligned delivery windows. Sustained
        // loss with a substantial send/delivery shortfall must reach the measured
        // cap even below 30% loss, or the probe can remain above the policer.
        if (instant_loss < 0.30 && sent_bps > 0 && !delivery_shortfall)
          probe_rate = std::max(probe_rate, rate_ * 0.78);
        rate_ = std::max(min_, std::min(rate_, probe_rate));
        policer_cap_ = rate_;
        policer_cap_until_ = now_us + 2000000;
        policer_cap_pending_ = true;
        probe_down_active_ = false;
        probe_loss_sum_ = 0;
        probe_loss_n_ = 0;
        probe_down_steps_ = 0;
        policer_high_loss_since_ = 0;
        wait_loss_sum_ = 0;
        wait_loss_n_ = 0;
        policer_probe_up_ = false;
        policer_clean_since_ = 0;
        policer_confirm_since_ = 0;
        policer_pending_last_cut_us_ = now_us;
        fast_loss_since_ = 0;
        state_ = "policer_cap";
        return;
      }
    } else fast_loss_since_ = 0;
    // Queue congestion takes precedence over a provisional loss-only ceiling.
    // Keep the reduced rate and let ordinary queue control drain the path.
    if (policer_cap_pending_ && ((queue_ > high * 1.15 && queue_ms > high) ||
        (queue_ >= 15 && now_us >= policer_cap_until_))) {
      policer_cap_pending_ = false;
      policer_cap_ = 0;
      policer_confirm_since_ = 0;
    }
    if (policer_cap_pending_) {
      const int64_t settle_us = int64_t(std::max(400.0, rtt_ * 3.5) * 1000.0);
      if (queue_ >= 15 || instant_loss >= 0.05) policer_confirm_since_ = 0;
      const bool loss_improved = instant_loss <= probe_down_pre_loss_ * 0.65 &&
          probe_down_pre_loss_ - instant_loss >= 0.05;
      // A fixed ceiling preserves delivery when actual sending falls. Comparing
      // delivery only with the old target rate also "confirms" independent loss.
      const bool delivery_pinned = probe_down_pre_sent_ > 0 && probe_down_pre_delivered_ > 0 &&
          sent_bps > 0 && double(sent_bps) <= probe_down_pre_sent_ * 0.85 &&
          double(delivered_bps) >= probe_down_pre_delivered_ * 0.90 &&
          double(delivered_bps) <= probe_down_pre_delivered_ * 1.10;
      // Random loss makes delivery fall in proportion to actual sending.
      // A timeout, zero delivery, or fewer sent bytes alone cannot distinguish
      // it from a draining policer. Do not require sending to match the target:
      // FEC/repair traffic and encoder bursts can still exceed that target.
      // Zero-delivery windows still expose surviving wire throughput. Use it
      // only to reject proportional random loss, never as a delivery plateau.
      const double baseline_delivery = probe_down_pre_delivered_ > 0 ? probe_down_pre_delivered_ :
          probe_down_pre_sent_ * (1.0 - probe_down_pre_loss_);
      const bool has_delivery_baseline = probe_down_pre_sent_ > 0 && baseline_delivery > 0;
      const double expected_delivery = has_delivery_baseline
          ? baseline_delivery * double(sent_bps) / probe_down_pre_sent_ : 0;
      const bool baseline_undercounted = has_delivery_baseline && probe_down_pre_delivered_ > 0 &&
          probe_down_pre_delivered_ < probe_down_pre_sent_ * (1.0 - probe_down_pre_loss_) * 0.65;
      const bool delivery_tracks_send = has_delivery_baseline && sent_bps > 0 && delivered_bps > 0 &&
          double(sent_bps) <= probe_down_pre_sent_ * 0.85 &&
          ((double(delivered_bps) >= expected_delivery * 0.85 &&
            double(delivered_bps) <= expected_delivery * 1.15) ||
           (baseline_undercounted && double(delivered_bps) >= double(sent_bps) * (1.0 - instant_loss) * 0.90));
      // Wire sending includes headers absent from delivered payload bytes. A
      // proportional reduction still rejects random loss despite that overhead.
      const bool severe_delivery_bottleneck = delivered_bps > 0 && sent_bps > 0 &&
          !(delivery_tracks_send && (sent_bps == 0 || double(sent_bps) <= rate_ * 1.25)) &&
          double(delivered_bps) < double(sent_bps) * 0.78 && instant_loss >= 0.15 &&
          ((double(delivered_bps) < double(sent_bps) * 0.55 && instant_loss >= 0.30) || loss_improved);
      // Bursts can outlive a cut, but actual sending can also fall below a
      // target that still exceeds the ceiling. Continue on a substantial
      // residual shortfall only when delivery does not track the send reduction.
      const bool draining_delivery_bottleneck = delivered_bps > 0 && instant_loss >= 0.15 &&
          (double(sent_bps) > rate_ * 1.10 || (delivery_shortfall && !delivery_tracks_send));
      const bool actively_draining_above_target = sent_bps > 0 && delivered_bps > 0 &&
          double(sent_bps) > rate_ * 1.25 &&
          double(delivered_bps) < double(sent_bps) * 0.78;
      if (now_us - policer_pending_last_cut_us_ >= settle_us && queue_ < 15 &&
          !loss_improved && !delivery_pinned && !severe_delivery_bottleneck &&
          instant_loss >= 0.105 && delivery_tracks_send &&
          (sent_bps == 0 || double(sent_bps) <= rate_ * 1.25) &&
          !draining_delivery_bottleneck) {
        // The cut did not fix loss or expose a delivery plateau. Restore once,
        // then honor the cooldown unless a materially worse ceiling appears.
        rate_ = std::min(max_, probe_down_pre_rate_);
        policer_cap_ = 0;
        policer_cap_pending_ = false;
        policer_confirm_since_ = 0;
        rejected_probe_loss_ = probe_down_pre_loss_;
        ++policer_probe_misses_;
        policer_cooldown_until_ = now_us + 120000000;
        state_ = "hold";
        return;
      }
      // The first probe may include pre-drop traffic. After a large cut,
      // use a settled payload window to correct a still-overloaded target.
      // Independent loss follows the send reduction and must not ratchet down.
      const bool mixed_window_overshoot = deliv_ms_sum_ >= 200 &&
          probe_down_pre_rate_ > rate_ * 2 && loss_improved && !delivery_tracks_send &&
          instant_loss >= 0.10 && delivered_bps > 0 && delivered_bps < rate_ * 0.90 &&
          delivered_bps < sent_bps * 0.90 && sent_bps <= rate_ * 1.25;
      const bool cut_delivery_bottleneck = delivered_bps > 0 && double(delivered_bps) < rate_ * 0.80 &&
          (severe_delivery_bottleneck || draining_delivery_bottleneck ||
           ((loss_improved || delivery_pinned) && instant_loss >= 0.15 &&
            (sent_bps == 0 || double(delivered_bps) < double(sent_bps) * 0.78)));
      if (cut_delivery_bottleneck || mixed_window_overshoot) {
        if (now_us - policer_pending_last_cut_us_ >= 500000) {
          const double next_rate = std::max(min_, cut_delivery_bottleneck ?
              std::min(rate_ * 0.75, double(delivered_bps) * 0.88) : double(delivered_bps) * 0.94);
          if (next_rate < rate_) {
            rate_ = next_rate;
            policer_cap_ = rate_;
            policer_cap_until_ = now_us + 2000000;
            policer_confirm_since_ = 0;
            policer_pending_last_cut_us_ = now_us;
            ++cuts_;
          }
        }
        if (now_us < policer_cap_until_) {
          state_ = "policer_cap";
          return;
        }
      }
      const bool unresolved_delivery_bottleneck = severe_delivery_bottleneck ||
          (probe_down_pre_sent_ > 0 && delivered_bps == 0 && (loss >= 0.105 || instant_loss >= 0.105));
      if (unresolved_delivery_bottleneck && now_us < policer_cap_until_) {
        state_ = "policer_cap";
        return;
      }
      if (unresolved_delivery_bottleneck && now_us >= policer_cap_until_ &&
          (loss >= 0.105 || instant_loss >= 0.105)) {
        // Missing delivery cannot prove random loss. Retain the reduced ceiling,
        // but end the provisional state after its bounded drain window.
        policer_cap_pending_ = false;
        policer_cap_until_ = now_us + 45000000;
        policer_clean_since_ = 0;
        policer_up_interval_us_ = 2000000;
        policer_up_clean_probes_ = 0;
        policer_probe_up_ = false;
        state_ = "policer_cap";
        return;
      }
      // A loss burst can end by itself during the probe. Keep the reduced rate
      // provisional until the improvement remains clean after the step; only then
      // latch the long policer cap. If loss returns, discard the false positive.
      if (queue_ < 15 && instant_loss < 0.05) {
        if (policer_confirm_since_ == 0) policer_confirm_since_ = now_us;
        if (now_us - policer_confirm_since_ >= 500000) {
          policer_cap_pending_ = false;
          policer_cap_until_ = now_us + 45000000;
          policer_clean_since_ = now_us;
          policer_up_interval_us_ = 2000000;
          policer_up_clean_probes_ = 0;
          policer_probe_up_ = false;
          state_ = "policer_cap";
        } else {
          state_ = "policer_cap";
          return;
        }
      } else if (instant_loss >= 0.105 || queue_ >= 15) {
        const bool capped_below_pre = instant_loss >= 0.105 && queue_ < 25 && delivered_bps > 0 &&
            delivery_pinned && double(delivered_bps) < double(sent_bps) * 0.78;
        if (loss_improved || capped_below_pre) {
          if (now_us < policer_cap_until_) {
            state_ = "policer_cap";
            return;
          }
          policer_cap_pending_ = false;
          policer_cap_until_ = now_us + 45000000;
          policer_clean_since_ = now_us;
          policer_up_interval_us_ = 2000000;
          policer_up_clean_probes_ = 0;
          policer_probe_up_ = false;
          state_ = "policer_cap";
          return;
        }
        const bool random_loss_evidence = !loss_improved && !delivery_pinned &&
            delivery_tracks_send && !draining_delivery_bottleneck &&
            (sent_bps == 0 || double(sent_bps) <= rate_ * 1.25);
        if (now_us - policer_pending_last_cut_us_ < settle_us ||
            (now_us < policer_cap_until_ && (delivered_bps == 0 || !random_loss_evidence ||
            (queue_ >= 15 && instant_loss >= 0.105) ||
            !(queue_ < 15 && (delivered_bps > 0 || now_us >= policer_cap_until_) &&
              !(delivered_bps > 0 && sent_bps > 0 &&
                double(delivered_bps) < double(sent_bps) * 0.80) &&
              !actively_draining_above_target)))) {
          state_ = "policer_cap";
          return;
        }
        if (!random_loss_evidence) {
          // Ambiguous returning windows cannot restore the pre-cut rate.
          // End the bounded experiment while retaining its reduced ceiling.
          policer_cap_pending_ = false;
          policer_cap_until_ = now_us + 45000000;
          policer_clean_since_ = 0;
          policer_up_interval_us_ = 2000000;
          policer_up_clean_probes_ = 0;
          policer_probe_up_ = false;
          state_ = "policer_cap";
          return;
        }
        rate_ = std::min(max_, probe_down_pre_rate_);
        policer_cap_ = 0;
        policer_cap_pending_ = false;
        policer_confirm_since_ = 0;
        policer_cooldown_until_ = now_us + 15000000;
        state_ = "hold";
        return;
      } else {
        const bool random_loss_evidence = !loss_improved && !delivery_pinned &&
            delivery_tracks_send && !draining_delivery_bottleneck &&
            (sent_bps == 0 || double(sent_bps) <= rate_ * 1.25);
        if (now_us - policer_pending_last_cut_us_ < settle_us || now_us < policer_cap_until_) {
          state_ = "policer_cap";
          return;
        }
        if (!random_loss_evidence) {
          // Ambiguous moderate loss cannot restore the pre-cut rate.
          // End the bounded experiment while retaining its reduced ceiling.
          policer_cap_pending_ = false;
          policer_cap_until_ = now_us + 45000000;
          policer_clean_since_ = 0;
          policer_up_interval_us_ = 2000000;
          policer_up_clean_probes_ = 0;
          policer_probe_up_ = false;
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
    if (policer_cap_ > 0 && !policer_cap_pending_) {
      // A small token bucket can absorb the first second of a probe. Loss
      // also trails delivery by the receiver's reorder window. Keep the last
      // proven ceiling until the next clean interval validates the increase.
      if (!policer_probe_up_ && policer_up_clean_probes_ && policer_cap_ > policer_up_prev_cap_ &&
          (instant_loss >= 0.08 || queue_ >= 25)) {
        policer_cap_ = policer_up_prev_cap_;
        rate_ = std::min(rate_, policer_cap_);
        policer_up_interval_us_ = 2000000;
        ++cuts_;
      }
      if (queue_ < 25 && instant_loss < 0.04) {
        if (policer_clean_since_ == 0) policer_clean_since_ = now_us;
      } else if (queue_ >= 25 || instant_loss >= 0.06) {
        policer_clean_since_ = 0;
        if (instant_loss >= 0.08 || queue_ >= 25) policer_up_clean_probes_ = 0;
      }
      if (policer_probe_up_) {
        policer_up_loss_sum_ += instant_loss;
        ++policer_up_loss_n_;
        if (using_payload_rate) policer_up_payload_rate_ = true;
        if (sent_bps > 0) {
          policer_up_saw_send_ = true;
          policer_up_max_sent_bps_ = std::max(policer_up_max_sent_bps_, sent_bps);
        }
        if (delivered_bps > 0) {
          policer_up_max_deliv_bps_ = std::max(policer_up_max_deliv_bps_, delivered_bps);
        }
        // Loss-only feedback must also abort a lossy up-probe; missing send
        // counters cannot establish that delivery kept pace with the higher rate.
        // Any material loss during the up-probe invalidates the experiment. A
        // near-rate delivery sample can still hide a token-bucket loss burst.
        const bool delivery_failed = instant_loss >= 0.10 ||
            (sent_bps == 0 && instant_loss >= 0.05);
        if (now_us >= policer_up_until_ || delivery_failed) {
          const double avg_loss = policer_up_loss_n_ > 0 ? policer_up_loss_sum_ / policer_up_loss_n_ : instant_loss;
          const bool clean_probe = !delivery_failed && queue_ < 15 && avg_loss < 0.05 &&
              !(delivered_bps > 0 && sent_bps > 0 && double(delivered_bps) < double(sent_bps) * 0.82);
          // Aligned shard-payload throughput is ~1100/1206 (~0.91) of wire pacing rate;
          // scale wire-rate thresholds when sent_bps comes from payload counters so a
          // clean +20% wire probe passes while an idle/app-limited link still fails.
          const double rate_scale = policer_up_payload_rate_ ? 0.90 : 1.0;
          const bool tested_above_prev_cap = !policer_up_saw_send_ ||
              (double(policer_up_max_sent_bps_) >= std::min(max_ * 0.92, policer_up_prev_cap_ * 1.10) * rate_scale &&
               (policer_up_max_deliv_bps_ == 0 ||
                double(policer_up_max_deliv_bps_) >= std::min(max_ * 0.88, policer_up_prev_cap_ * 1.03) * rate_scale));
          policer_probe_up_ = false;
          policer_up_loss_sum_ = 0; policer_up_loss_n_ = 0;
          policer_up_max_sent_bps_ = 0; policer_up_max_deliv_bps_ = 0;
          policer_up_saw_send_ = false;
          policer_up_payload_rate_ = false;
          if (clean_probe && tested_above_prev_cap) {
            ++policer_up_clean_probes_;
            policer_clean_since_ = now_us;
            // Allow two complete payload windows and a round trip before
            // starting the next step, even when the first probe was clean.
            policer_up_interval_us_ = std::min<int64_t>(1000000,
                2 * payload_window_us_ + int64_t(rtt_ * 1000));
            if (policer_up_clean_probes_ >= 2 || policer_cap_ >= max_ * 0.90) {
              policer_cap_ = 0;
              policer_up_clean_probes_ = 0;
              policer_clean_since_ = 0;
            }
          } else if (clean_probe && !tested_above_prev_cap) {
            // App-limited / idle traffic never exercised the higher ceiling; hold the proven cap.
            policer_cap_ = policer_up_prev_cap_;
            rate_ = std::min(rate_, policer_up_prev_cap_);
            policer_clean_since_ = 0;
          } else {
            const bool collapsed_below_prev = instant_loss >= 0.25 && delivered_bps > 0 &&
                double(delivered_bps) < policer_up_prev_cap_ * 0.78;
            if (collapsed_below_prev) {
              policer_cap_ = std::max(min_, std::min(policer_up_prev_cap_, double(delivered_bps) * 0.92));
              ++cuts_;
            } else {
              policer_cap_ = policer_up_prev_cap_;
            }
            rate_ = std::min(rate_, policer_cap_);
            policer_cap_until_ = now_us + 45000000;
            policer_up_interval_us_ = std::min<int64_t>(6000000, policer_up_interval_us_ * 2);
            policer_up_clean_probes_ = 0;
            policer_clean_since_ = 0;
          }
        } else {
          state_ = "policer_probe_up";
        }
      }
      const bool app_limited = sent_bps > 0 && double(sent_bps) < policer_cap_ * 0.70;
      if (!policer_probe_up_ && !app_limited && policer_cap_ > 0 && policer_clean_since_ > 0 &&
          now_us - policer_clean_since_ >= policer_up_interval_us_) {
        policer_up_prev_cap_ = policer_cap_;
        // On narrow paths, first test just above the 10% evidence threshold.
        // Only use the larger additive step after the increase has settled.
        const double probe_step = policer_cap_ < 1'000'000.0 && policer_up_clean_probes_ == 0
            ? policer_cap_ * 1.125
            : std::max(policer_cap_ * 1.20, policer_cap_ + 250'000.0);
        policer_cap_ = std::min(max_, probe_step);
        rate_ = std::max(rate_, std::min(max_, policer_cap_));
        policer_probe_up_ = true;
        policer_up_until_ = now_us + 1000000;
        policer_up_loss_sum_ = instant_loss; policer_up_loss_n_ = 1;
        policer_up_saw_send_ = sent_bps > 0;
        policer_up_payload_rate_ = using_payload_rate;
        policer_up_max_sent_bps_ = sent_bps;
        policer_up_max_deliv_bps_ = delivered_bps;
        state_ = "policer_probe_up";
      }
    }
    if (now_us - last_update_ < 100000) return;
    const double control_dt_us = last_update_ == INT64_MIN / 2 ? 100000.0 : std::min(500000.0, double(now_us - last_update_));
    const bool previously_queued = previous_control_queue_ms_ > high && now_us - last_update_ <= 500000;
    const bool queue_falling = previously_queued && queue_ms < previous_control_queue_ms_;
    previous_control_queue_ms_ = queue_ms;
    last_update_ = now_us;
    if (policer_cap_ > 0 && !policer_probe_up_ && now_us >= policer_cap_until_) {
      if (sent_bps > 0 && double(sent_bps) < policer_cap_ * 0.70) {
        policer_cap_until_ = now_us + 15000000;
      } else {
        policer_cap_ = 0;
        policer_cap_pending_ = false;
        policer_confirm_since_ = 0;
        policer_clean_since_ = 0;
        policer_up_clean_probes_ = 0;
      }
    }
    const double effective_max = policer_cap_ > 0 ? std::min(max_, policer_cap_) : max_;
    if (policer_probe_up_) state_ = "policer_probe_up";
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
    // A rising queue can inflate RTT faster than the periodic cuts can react.
    // Use a full delivery window to drain below the measured bottleneck, even
    // during the hold after a nominal cut. Ignore isolated delay spikes and
    // application-limited samples where delivery still tracks actual sending.
    // Require elevated delay on consecutive control ticks. The EWMA can
    // trail a growing queue by hundreds of ms or jump on a single outlier.
    const bool drain = previously_queued && queue_ms > 2 * high && deliv_ms_sum_ >= 200 &&
        delivered_bps > 0 && delivered_bps < sent_bps * 0.65 &&
        delivered_bps < rate_ * 0.65 && rate_ > min_;
    // A deep FIFO can report high delay for several RTTs after the sender
    // slows. While delivery exceeds the target, its backlog is draining.
    // The payload rate excludes transport overhead. Near the wire target,
    // confirm progress with both falling delay and the actual payload sent.
    const bool draining = deliv_ms_sum_ >= 200 &&
        (delivered_bps > rate_ * 1.10 ||
         (queue_falling && sent_bps > 0 && delivered_bps >= sent_bps));
    // Keep a dead band above the hold threshold. A recovered path with alternating
    // delay samples can hover just over high_ for one sample without sustained queuing.
    const bool periodic_cut = !draining && queue_ > high * 1.15 && queue_ms > high &&
        now_us - last_cut_ > int64_t(std::max(250.0, rtt_ * 1.5) * 1000) &&
        now_us >= hold_until_;
    if (drain || periodic_cut) {
      probe_down_active_ = false;
      policer_high_loss_since_ = 0;
      wait_loss_sum_ = 0; wait_loss_n_ = 0;
      // Drain what is queued: drop below the rate that built the queue.
      const double nominal_cut = queue_ > 2 * high ? 0.72 : 0.82;
      const double cut_interval_us = !recent_cut ? 300000.0 : std::min(500000.0, double(now_us - last_cut_));
      rate_ = std::max(min_, drain ? delivered_bps * 0.80 :
          rate_ * std::pow(nominal_cut, cut_interval_us / 300000.0));
      last_cut_ = now_us; hold_until_ = now_us + 500000;
      if (!policer_probe_up_) state_ = "queue";
      ++cuts_;
      return;
    }
    // The smoothed queue trails a fast drain. Don't compound a cut with stale heavy-loss
    // samples while bytes are draining, or probe up on the leading edge of a fresh burst.
    if (queue_ >= 0.55 * high || queue_ms > high) {
      if (!policer_probe_up_) state_ = "hold";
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
      // For a rate experiment with matched payload samples, compare both
      // delivery fractions. A token bucket pins delivered throughput as the
      // offered load falls. Radio loss leaves the delivered fraction stable.
      if (probe_down_pre_sent_ > 0 && probe_down_pre_delivered_ > 0 && sent_bps > 0 &&
          sent_bps <= probe_down_pre_sent_ * 0.85 && delivered_bps > 0 &&
          delivered_bps < probe_down_pre_delivered_ * 0.90 &&
          std::abs(after_loss - probe_down_pre_loss_) < 0.04 &&
          std::abs(double(delivered_bps) / sent_bps - probe_down_pre_delivered_ / probe_down_pre_sent_) < 0.05) {
        rate_ = std::min(effective_max, probe_down_pre_rate_);
        probe_down_steps_ = 0;
        ++policer_probe_misses_;
        rejected_probe_loss_ = probe_down_pre_loss_;
        policer_cooldown_until_ = now_us + 120000000;
        state_ = "hold";
        return;
      }
      if (delivered_bps > 0 && sent_bps > 0 && double(delivered_bps) < double(sent_bps) * 0.75 && instant_loss >= 0.25 &&
          (instant_loss <= probe_down_pre_loss_ * 0.75 || double(delivered_bps) < double(sent_bps) * 0.55)) {
        rate_ = std::max(min_, std::min(rate_ * 0.75, double(delivered_bps) * 0.88));
        policer_cap_ = rate_; policer_cap_until_ = now_us + 2000000;
        policer_cap_pending_ = true; policer_pending_last_cut_us_ = now_us;
        probe_down_steps_ = 0;
        if (!policer_probe_up_) state_ = "policer_cap";
        ++cuts_;
        return;
      }
      if (after_loss <= probe_down_pre_loss_ * 0.55 && probe_down_pre_loss_ - after_loss >= 0.04) {
        // Loss collapsed cleanly when pacing dropped: confirm UDP policer ceiling.
        policer_cap_ = std::max(min_, rate_ * 1.05);
        // Keep this cap provisional: a burst that naturally ends during the
        // probe must not earn a 45-second policer lockout.
        policer_cap_until_ = now_us + 2000000;
        policer_cap_pending_ = true;
        policer_confirm_since_ = 0;
        policer_pending_last_cut_us_ = now_us;
        policer_probe_misses_ = 0;
        last_cut_ = now_us;
        hold_until_ = now_us + 1000000;
        if (!policer_probe_up_) state_ = "policer_cap";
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
        if (!policer_probe_up_) state_ = "policer_probe";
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
        if (!policer_probe_up_) state_ = "policer_probe";
      } else if (after_loss >= 0.25 && probe_down_pre_loss_ >= 0.65 &&
                 probe_down_steps_ == 0 && rate_ > min_) {
        // A first large cut can remain above a low policer. Permit one deeper test
        // even when the first result did not improve.
        rate_ = std::max(min_, rate_ * 0.45);
        ++probe_down_steps_;
        probe_down_active_ = true;
        probe_down_until_ = now_us + 900000;
        probe_loss_sum_ = 0; probe_loss_n_ = 0;
        if (!policer_probe_up_) state_ = "policer_probe";
      } else if (after_loss >= 0.25 && probe_down_pre_loss_ >= 0.65) {
        // A much deeper cut with unchanged severe loss is random loss, not a
        // bitrate ceiling. Restore the original rate and cool down future probes.
        rate_ = std::min(effective_max, probe_down_pre_rate_);
        probe_down_steps_ = 0;
        ++policer_probe_misses_;
        rejected_probe_loss_ = probe_down_pre_loss_;
        policer_cooldown_until_ = now_us + 120000000;
        if (!policer_probe_up_) state_ = "hold";
      } else {
        // Random wireless loss ignores bitrate cuts; back off future probes and let FEC handle it.
        rate_ = std::min(effective_max, probe_down_pre_rate_);
        probe_down_steps_ = 0;
        ++policer_probe_misses_;
        rejected_probe_loss_ = probe_down_pre_loss_;
        const int64_t cooldown_us = policer_probe_misses_ == 1
                                  ? (probe_down_pre_loss_ > 0.30 ? 120000000LL : 15000000LL)
                                  : policer_probe_misses_ == 2 ? 45000000LL
                                  : policer_probe_misses_ == 3 ? 120000000LL
                                                               : 300000000LL;
        policer_cooldown_until_ = now_us + cooldown_us;
        if (!policer_probe_up_) state_ = "hold";
      }
      return;
    }
    // Loss without queue growth is ambiguous. It can be a UDP policer, which merits a
    // controlled probe-down, or random radio loss, which bitrate cuts cannot fix and FEC
    // should handle. Require continuous evidence before probing, including for severe loss.
    if (queue_ < 12 && instant_loss >= 0.105 && rate_ > min_ * 1.25 && !zero_delivery_draining &&
        now_us >= hold_until_ && now_us >= policer_cooldown_until_) {
      if (policer_high_loss_since_ == 0) {
        policer_high_loss_since_ = now_us;
        wait_loss_sum_ = 0; wait_loss_n_ = 0;
      }
      wait_loss_sum_ += instant_loss;
      ++wait_loss_n_;
      const bool extreme = instant_loss >= 0.65;
      if (now_us - policer_high_loss_since_ >= (extreme ? 500000 : 1500000) &&
          !(fast_loss_since_ > 0 && severe_new_policer)) {
        probe_down_active_ = true;
        probe_down_pre_rate_ = rate_;
        probe_down_pre_loss_ = wait_loss_n_ > 0 ? (wait_loss_sum_ / double(wait_loss_n_)) : instant_loss;
        probe_down_pre_sent_ = sent_bps;
        probe_down_pre_delivered_ = delivered_bps;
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
        if (!policer_probe_up_) state_ = "policer_probe";
        return;
      }
      if (!policer_probe_up_) state_ = "policer_wait";
      return;
    } else if (instant_loss < 0.105) {
      policer_high_loss_since_ = 0;
      wait_loss_sum_ = 0; wait_loss_n_ = 0;
      if (instant_loss < 0.05) policer_probe_misses_ = 0;
    }
    const bool random_loss_cooldown = rejected_probe_loss_ > 0 && now_us < policer_cooldown_until_ &&
        instant_loss <= rejected_probe_loss_ + 0.05;
    const bool suppress_probe_up = !random_loss_cooldown && (instant_loss >= 0.105 ||
        (delivered_bps > 0 && sent_bps > 0 &&
         double(delivered_bps) < double(sent_bps) * 0.80 && instant_loss >= 0.05));
    if (queue_ < 12 && queue_ms < 15 && now_us >= hold_until_ && instant_loss < 0.04 &&
        !suppress_probe_up &&
        good_rate_ > 0 && rate_ < good_rate_ * 0.82) {
      // Recover quickly after a short video burst. Bound each probe to one RTT of growth
      // on slower paths so a previous high bitrate cannot refill the queue before feedback.
      const double recovery_step = std::min(control_dt_us, 200000.0) / std::max(100000.0, rtt_ * 1000);
      rate_ = std::min({effective_max, good_rate_ * 0.82, rate_ * std::pow(1.085, recovery_step)});
      if (!policer_probe_up_) state_ = policer_cap_ > 0 ? "policer_cap" : "recover";
      return;
    }
    // A failed policer experiment on persistent severe loss means bitrate did not
    // improve delivery. Do not spend its cooldown ramping the sender straight back
    // above the same loss regime. Moderate random loss keeps its gentle recovery probe.
    const bool loss_recovery_allowed = instant_loss < 0.105 ||
        (instant_loss <= 0.30 && now_us < policer_cooldown_until_);
    if (queue_ < 0.55 * high && now_us >= hold_until_ && loss_recovery_allowed && !suppress_probe_up) {
      rate_ = std::min(effective_max, rate_ * std::pow(recent_cut ? 1.008 : 1.018, control_dt_us / 100000.0));
      if (!policer_probe_up_) state_ = rate_ >= effective_max ? (policer_cap_ > 0 ? "policer_cap" : "max") : "probe";
    } else if ((queue_ >= 0.55 * high && queue_ <= high) || now_us >= hold_until_) {
      if (!policer_probe_up_) state_ = "hold";
    }
    if (policer_cap_ > 0 && !policer_probe_up_ && rate_ >= effective_max * 0.98) state_ = "policer_cap";
  }
  uint32_t rate() const { return uint32_t(rate_); }
  uint32_t policer_cap() const { return uint32_t(policer_cap_); }
  bool policer_probe_active() const { return probe_down_active_ || policer_cap_pending_; }
  bool policer_probe_up() const { return policer_probe_up_; }
  double queue_ms() const { return queue_; }
  const char* state() const { return state_; }
  uint32_t cuts() const { return cuts_; }
 private:
  void arm_on_media(int64_t now_us) {
    if (timeout_armed_) return;
    awaiting_wake_media_ = false;
    timeout_armed_ = true;
    last_feedback_or_backoff_ = now_us;
  }
  void suspend_measurements() {
    if (suspended_) {
      // A previous wake may have sent payload but received no fresh samples.
      reset_sent_payload();
      state_ = "idle";
      return;
    }
    suspended_ = true;
    if (policer_probe_up_) {
      policer_cap_ = policer_up_prev_cap_;
      rate_ = std::min(rate_, policer_cap_);
    }
    if (probe_down_active_) rate_ = std::min(max_, probe_down_pre_rate_);
    if (policer_cap_pending_) policer_cap_ = 0; // keep the reduced pacing rate, discard the unverified ceiling
    cap_remaining_us_ = std::max<int64_t>(0, policer_cap_until_ - last_queue_sample_);
    probe_down_active_ = policer_cap_pending_ = policer_probe_up_ = false;
    policer_clean_since_ = policer_confirm_since_ = policer_high_loss_since_ = fast_loss_since_ = 0;
    policer_cooldown_until_ = hold_until_ = congested_since_ = 0;
    policer_probe_misses_ = probe_down_steps_ = policer_up_clean_probes_ = 0;
    wait_loss_sum_ = probe_loss_sum_ = rejected_probe_loss_ = 0;
    wait_loss_n_ = probe_loss_n_ = 0;
    queue_sample_started_ = false;
    queue_ = previous_control_queue_ms_ = 0;
    last_update_ = INT64_MIN / 2;
    last_delivered_bps_ = 0;
    reset_sent_payload();
    state_ = "idle";
  }
  bool idle_ = false, suspended_ = false;
  int64_t cap_remaining_us_ = 0;
  double rate_, min_, max_, good_rate_ = 0;
  static constexpr double queue_tau_us_ = 280000.0;
  double rtt_ = 60, min_rtt_ = 1e9, queue_ = 0;
  double policer_cap_ = 0, probe_down_pre_rate_ = 0, probe_down_pre_loss_ = 0;
  double probe_down_pre_sent_ = 0, probe_down_pre_delivered_ = 0, rejected_probe_loss_ = 0;
  double wait_loss_sum_ = 0, probe_loss_sum_ = 0;
  int wait_loss_n_ = 0, probe_loss_n_ = 0, policer_probe_misses_ = 0, probe_down_steps_ = 0;
  int64_t last_update_ = INT64_MIN / 2, last_cut_ = INT64_MIN / 2, hold_until_ = 0;
  int64_t last_queue_sample_ = 0;
  std::shared_ptr<const ProtectionBudget> send_budget_;
  uint64_t last_payload_total_ = 0;
  bool timeout_armed_ = false, awaiting_wake_media_ = false;
  int64_t last_feedback_or_backoff_ = 0;
  uint16_t previous_control_queue_ms_ = 0;
  int64_t policer_cap_until_ = 0, policer_high_loss_since_ = 0, policer_cooldown_until_ = 0, probe_down_until_ = 0;
  int64_t policer_clean_since_ = 0, policer_up_until_ = 0, policer_up_interval_us_ = 2000000;
  double policer_up_prev_cap_ = 0, policer_up_loss_sum_ = 0;
  uint32_t policer_up_max_sent_bps_ = 0, policer_up_max_deliv_bps_ = 0;
  bool policer_up_saw_send_ = false;
  bool policer_up_payload_rate_ = false;
  int policer_up_loss_n_ = 0, policer_up_clean_probes_ = 0;
  int64_t policer_pending_last_cut_us_ = 0;
  int64_t fast_loss_since_ = 0;
  int64_t policer_confirm_since_ = 0;
  uint32_t last_delivered_bps_ = 0;
  int64_t congested_since_ = 0;
  bool probe_down_active_ = false;
  bool policer_cap_pending_ = false;
  bool policer_probe_up_ = false;
  bool queue_sample_started_ = false;
  static constexpr int64_t payload_window_us_ = 250000;
  bool payload_window_started_ = false;
  int64_t payload_window_start_us_ = 0;
  uint64_t payload_window_bytes_ = 0;
  bool payload_total_started_ = false;
  int64_t payload_total_window_us_ = 0;
  uint64_t payload_total_base_ = 0;
  uint32_t recent_sent_payload_bps_ = 0;
  struct DeliveredSample {
    int64_t at_us = 0;
    uint32_t bytes = 0;
    uint32_t window_ms = 0;
  };
  std::deque<DeliveredSample> deliv_samples_;
  uint64_t deliv_bytes_sum_ = 0;
  uint64_t deliv_ms_sum_ = 0;
  uint32_t recent_delivered_bps_ = 0;
  const char* state_ = "start";
  uint32_t cuts_ = 0;
};
}  // namespace rdpplus::rdpt
