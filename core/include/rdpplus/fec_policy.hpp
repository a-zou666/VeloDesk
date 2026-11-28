#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <vector>

namespace rdpplus {
// How much FlexFEC to send with each video frame, decided on the host.
//
// The stock WebRTC controller adds FEC only after loss is measured and sizes it for random loss, so
// a burst on a crowded 4G cell arrives unprotected, and a lost packet then waits a NACK round trip.
// This policy follows three published results:
// - Deadline first (Hairpin, NSDI'24; Tencent LADR, NSDI'26): a frame later than ~100 ms is a stall.
//   When one retransmission fits in half the deadline, NACK repairs most loss and FEC stays light;
//   when the RTT reaches the deadline, retransmission cannot help and FEC must cover the loss.
// - Bursts recur (Tambur, NSDI'23): protection follows a 3 s decaying peak of loss, not only the
//   average, so it is in place before the next burst; and the burst length measured from transport
//   feedback selects WebRTC's bursty packet masks, which protect consecutive packets.
// - Avoid, then recover (LADR): below 0.5% loss no FEC is sent at all; overhead is capped at 40% of
//   the rate and lower on a very low rate, so FEC never starves the picture it protects.
// The receiver needs no change: it decodes FlexFEC with the stock library.
struct FecPlan {
  int delta_rate = 0;  // FEC packets per media packet, Q8 (WebRTC FecProtectionParams::fec_rate)
  int key_rate = 0;
  bool bursty = false;
  double overhead = 0;  // planned FEC share of the sent rate
};

class FecPolicy {
 public:
  static constexpr double deadline_ms = 100, min_loss = 0.005, max_overhead = 0.4;
  static constexpr int max_delta_rate = 128, max_key_rate = 180, low_rate_cap = 64;
  static constexpr uint32_t low_rate_bps = 600000;
  static constexpr int64_t peak_half_life_ms = 3000;
  static constexpr size_t history_packets = 2000, min_mask = 20;

  // fraction_lost_q8: loss since the last report x 256; mask: per-packet loss (true = lost).
  void observe(uint8_t fraction_lost_q8, const std::vector<bool>& mask, int64_t rtt_ms, int64_t now_ms) {
    double sample = fraction_lost_q8 / 256.0;
    if (mask.size() >= min_mask) sample = double(std::count(mask.begin(), mask.end(), true)) / mask.size();
    loss_ += 0.3 * (sample - loss_);
    if (sample >= decayed_peak(now_ms)) { peak_ = sample; peak_at_ = now_ms; }
    now_ = now_ms;
    if (rtt_ms > 0) rtt_ms_ = rtt_ms;
    for (bool lost : mask) history_.push_back(lost);
    while (history_.size() > history_packets) history_.pop_front();
  }
  // Mean length of a loss run over the recent packets; 1 for random or no loss.
  double burst() const {
    size_t lost = 0, runs = 0;
    bool previous = false;
    for (bool l : history_) { if (l) { ++lost; if (!previous) ++runs; } previous = l; }
    return runs ? double(lost) / runs : 1.0;
  }
  double loss() const { return std::max(loss_, decayed_peak(now_)); }
  FecPlan plan(uint32_t estimated_bps) const {
    FecPlan p;
    const double l = loss();
    if (l < min_loss) return p;
    const double rtt = double(rtt_ms_);
    const double deadline_factor = rtt <= deadline_ms / 2 ? 1.0 : rtt >= deadline_ms ? 2.0 : 1.0 + (rtt - deadline_ms / 2) / (deadline_ms / 2);
    const double b = burst();
    p.bursty = b >= 1.8;
    const double burst_factor = p.bursty ? 1.0 + 0.25 * std::min(b - 1.0, 2.0) : 1.0;
    double f = 2.0 * l * deadline_factor * burst_factor + 0.03;
    const int cap = estimated_bps && estimated_bps < low_rate_bps ? low_rate_cap : max_delta_rate;
    f = std::min({f, cap / 255.0, max_overhead / (1 - max_overhead)});
    p.delta_rate = std::clamp(int(std::lround(255 * f)), 0, cap);
    p.key_rate = std::clamp(int(std::lround(p.delta_rate * 1.5)), p.delta_rate, max_key_rate);
    p.overhead = (p.delta_rate / 255.0) / (1 + p.delta_rate / 255.0);
    return p;
  }

 private:
  double decayed_peak(int64_t now) const {
    if (peak_ <= 0 || now < peak_at_) return peak_;
    return peak_ * std::exp2(-double(now - peak_at_) / peak_half_life_ms);
  }
  double loss_ = 0, peak_ = 0;
  int64_t peak_at_ = 0, now_ = 0, rtt_ms_ = 0;
  std::deque<bool> history_;
};
}
