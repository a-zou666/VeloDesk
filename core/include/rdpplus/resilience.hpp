#pragma once
#include <algorithm>
#include <cstdint>
#include <deque>
#include <limits>
#include <optional>
#include <utility>

namespace rdpplus {
// Sender-side loss avoidance for the host, run once a second from the media path's stats.
//
// GCC alone handles a crowded 4G cell poorly: the radio queue is deep, the delay signal reacts
// late, the queue fills, RTT climbs to seconds and pointer input queues behind video. Commercial
// tools publish nothing about this, so the design follows published systems instead:
//
// 1. Queue delay, not bandwidth, drives the rate cap (Pudica, NSDI'24: keep queuing delay near
//    zero; Copa: target a small standing queue). Queue delay = current RTT - minimum RTT over 15 s.
//    Two seconds above 60 ms: cap = 0.7 x the current rate, at most once per 2 s. Below 20 ms with
//    loss < 2% for 3 s: raise the cap 15%; it is removed once it stops binding.
// 2. Loss is tested, not assumed (Tencent LADR, NSDI'26: congestion and UDP-unfriendly networks
//    cause most loss in production, and cutting the rate removes much of it). Loss >= 5% with a
//    short queue starts a 3 s probe at 0.7 x rate. If loss falls below 60% of its level, it was
//    congestion and the cap stays; otherwise it is random radio loss, the rate is restored (FEC and
//    NACK handle it) and no new probe runs for 30 s.
// 3. Frames the receiver could not repair (PLI rate) lower the frame rate: >= 0.8/s -> 30 FPS,
//    >= 2/s -> 20 FPS; each step is released after 10 s below 0.2/s. FEC protects per frame, so
//    fewer, larger frames get better protection at the same rate, and every unrepaired frame costs
//    a key frame (Hairpin, NSDI'24 and Tambur, NSDI'23 measure stalls, not packet loss).
// 4. Key frames are spaced by at least 1.5 x RTT (0.4-1.5 s): an IDR sent before the previous one
//    can arrive only adds load to the path that just lost packets.
struct ResilienceDecision {
  int fps = 240;               // 240: no cap from this controller
  uint32_t bps = 0;            // 0: no cap
  int64_t keyframe_gap_us = 400000;
  const char* state = "normal";
};

class ResilienceController {
 public:
  static constexpr int64_t rtt_window_ms = 15000, pli_window_ms = 5000;
  static constexpr double queue_high_ms = 60, queue_low_ms = 20;
  static constexpr double probe_loss = 0.05, clear_loss = 0.02, confirm_ratio = 0.6, cut_factor = 0.7, raise_factor = 1.15;
  static constexpr uint32_t floor_bps = 1000000;
  static constexpr double release_bps = 25e6;
  static constexpr int64_t cut_spacing_ms = 2000, probe_ms = 3000, raise_after_ms = 3000, random_hold_ms = 30000, fps_hold_ms = 10000;
  static constexpr double pli_low = 0.2, pli_mid = 0.8, pli_high = 2.0;

  // rtt_s: selected pair round trip (s); loss: fraction lost reported by the receiver (0..1);
  // target_bps: the rate congestion control allocates to video; pli_total: cumulative PLIs received.
  ResilienceDecision update(int64_t now, std::optional<double> rtt_s, std::optional<double> loss,
                            std::optional<double> target_bps, std::optional<uint32_t> pli_total) {
    double queue_ms = 0;
    if (rtt_s && *rtt_s > 0) {
      const double ms = *rtt_s * 1000;
      while (!rtts_.empty() && rtts_.back().second >= ms) rtts_.pop_back();  // monotonic: front is the minimum
      rtts_.push_back({now, ms});
      while (rtts_.front().first < now - rtt_window_ms) rtts_.pop_front();
      queue_ms = ms - rtts_.front().second;
      rtt_ms_ = ms;
    }
    high_ = queue_ms >= queue_high_ms ? high_ + 1 : 0;
    const double lost = loss.value_or(0), target = target_bps.value_or(0);

    // Rate cap.
    const double base = cap_ ? (target > 0 ? std::min<double>(cap_, target) : double(cap_)) : target;
    auto cut = [&](const char* why) {
      if (base <= 0) return false;
      cap_ = uint32_t(std::max<double>(floor_bps, cut_factor * base));
      last_change_ = now;
      state_ = why;
      return true;
    };
    if (probing_) {
      if (now - probe_start_ >= probe_ms) {
        probing_ = false;
        last_change_ = now;
        if (lost < probe_loss_before_ * confirm_ratio) state_ = "congestion_loss";
        else { cap_ = probe_prev_cap_; random_until_ = now + random_hold_ms; state_ = cap_ ? "capped" : "random_loss"; }
      }
    } else if (high_ >= 2 && now - last_change_ >= cut_spacing_ms) {
      cut("queue");
    } else if (lost >= probe_loss && high_ == 0 && now >= random_until_ && now - last_change_ >= cut_spacing_ms) {
      const uint32_t previous = cap_;
      if (cut("loss_probe")) { probing_ = true; probe_start_ = now; probe_loss_before_ = lost; probe_prev_cap_ = previous; }
    } else if (cap_ && queue_ms < queue_low_ms && lost < clear_loss && now - last_change_ >= raise_after_ms) {
      const double next = cap_ * raise_factor;
      cap_ = next >= release_bps || (target > 0 && next >= 1.5 * target) ? 0 : uint32_t(next);
      last_change_ = now;
      state_ = cap_ ? "recovering" : "normal";
    }

    // Frames the receiver could not repair.
    if (pli_total) {
      if (last_pli_ && *pli_total >= *last_pli_) plis_.push_back({now, *pli_total - *last_pli_});
      last_pli_ = *pli_total;
    }
    while (!plis_.empty() && plis_.front().first <= now - pli_window_ms) plis_.pop_front();
    double pli_rate = 0;
    for (const auto& p : plis_) pli_rate += p.second;
    pli_rate /= pli_window_ms / 1000.0;
    if (pli_rate >= pli_mid) {
      fps_level_ = std::max(fps_level_, pli_rate >= pli_high ? 2 : 1);
      fps_since_ = now;
    } else if (pli_rate < pli_low && fps_level_ > 0 && now - fps_since_ >= fps_hold_ms) {
      --fps_level_;
      fps_since_ = now;
    }

    ResilienceDecision d;
    d.bps = cap_;
    d.fps = fps_level_ == 2 ? 20 : fps_level_ == 1 ? 30 : 240;
    if (cap_ && cap_ < 3000000) d.fps = std::min(d.fps, 30);  // keep each frame's share of a low rate
    if (rtt_ms_ > 0) d.keyframe_gap_us = std::clamp<int64_t>(int64_t(1.5 * rtt_ms_ * 1000), 400000, 1500000);
    d.state = state_;
    return d;
  }
  double queue_delay_ms() const { return rtts_.empty() ? 0 : rtt_ms_ - rtts_.front().second; }

 private:
  std::deque<std::pair<int64_t, double>> rtts_;
  std::deque<std::pair<int64_t, uint32_t>> plis_;
  std::optional<uint32_t> last_pli_;
  double rtt_ms_ = 0, probe_loss_before_ = 0;
  uint32_t cap_ = 0, probe_prev_cap_ = 0;
  int high_ = 0, fps_level_ = 0;
  bool probing_ = false;
  int64_t last_change_ = std::numeric_limits<int64_t>::min() / 2, probe_start_ = 0;
  int64_t random_until_ = std::numeric_limits<int64_t>::min() / 2, fps_since_ = 0;
  const char* state_ = "normal";
};
}
