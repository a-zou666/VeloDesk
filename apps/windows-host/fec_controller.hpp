#pragma once
#include <algorithm>
#include <iostream>
#include <memory>
#include <mutex>
#include <vector>
#include "api/fec_controller.h"
#include "rtc_base/time_utils.h"
#include "rdpplus/fec_policy.hpp"

// Host video FEC controller (rdpplus/fec_policy.hpp) in place of WebRTC's default.
// WebRTC calls it from its worker/encoder threads, hence the lock.
class HostFecController final : public webrtc::FecController {
 public:
  void SetProtectionCallback(webrtc::VCMProtectionCallback* callback) override { std::lock_guard lock(mutex_); callback_ = callback; }
  void SetProtectionMethod(bool enable_fec, bool enable_nack) override {
    std::lock_guard lock(mutex_); fec_ = enable_fec;
    std::cout << "FEC_CONTROLLER host fec=" << (enable_fec ? 1 : 0) << " nack=" << (enable_nack ? 1 : 0) << '\n';
  }
  void SetEncodingData(size_t, size_t, size_t, size_t) override {}
  uint32_t UpdateFecRates(uint32_t estimated_bitrate_bps, int, uint8_t fraction_lost, std::vector<bool> loss_mask_vector, int64_t round_trip_time_ms) override {
    std::lock_guard lock(mutex_);
    const int64_t now = webrtc::TimeMillis();
    policy_.observe(fraction_lost, loss_mask_vector, round_trip_time_ms, now);
    const auto plan = fec_ ? policy_.plan(estimated_bitrate_bps) : rdpplus::FecPlan{};
    webrtc::FecProtectionParams delta, key;
    delta.fec_rate = plan.delta_rate; key.fec_rate = plan.key_rate;
    delta.max_fec_frames = key.max_fec_frames = 1;  // protect each frame on its own: no waiting for later frames
    delta.fec_mask_type = key.fec_mask_type = plan.bursty ? webrtc::kFecMaskBursty : webrtc::kFecMaskRandom;
    uint32_t video = 0, nack = 0, fec = 0;
    if (callback_) callback_->ProtectionRequest(&delta, &key, &video, &nack, &fec);
    const double sent = double(video) + nack + fec;
    const double measured = sent > 0 ? (double(nack) + fec) / sent : 0;
    const double ratio = std::clamp(std::max(measured, plan.overhead), 0.0, rdpplus::FecPolicy::max_overhead);
    ratio_ += 0.3 * (ratio - ratio_);
    if (now - logged_ >= 5000 || std::abs(plan.delta_rate - last_rate_) >= 16 || plan.bursty != last_bursty_) {
      logged_ = now; last_rate_ = plan.delta_rate; last_bursty_ = plan.bursty;
      std::cout << "FEC delta_q8=" << plan.delta_rate << " key_q8=" << plan.key_rate << " mask=" << (plan.bursty ? "bursty" : "random")
                << " loss_pct=" << int(policy_.loss() * 1000) / 10.0 << " burst=" << int(policy_.burst() * 10) / 10.0
                << " rtt_ms=" << round_trip_time_ms << " overhead_pct=" << int(ratio_ * 100) << " sent_fec_kbps=" << fec / 1000 << " sent_nack_kbps=" << nack / 1000 << '\n';
    }
    return uint32_t(estimated_bitrate_bps * (1 - ratio_));
  }
  void UpdateWithEncodedData(size_t, webrtc::VideoFrameType) override {}
  bool UseLossVectorMask() override { return true; }

 private:
  std::mutex mutex_;
  webrtc::VCMProtectionCallback* callback_ = nullptr;
  bool fec_ = false, last_bursty_ = false;
  int last_rate_ = -1;
  int64_t logged_ = 0;
  double ratio_ = 0;
  rdpplus::FecPolicy policy_;
};

class HostFecControllerFactory final : public webrtc::FecControllerFactoryInterface {
 public:
  std::unique_ptr<webrtc::FecController> CreateFecController(const webrtc::Environment&) override { return std::make_unique<HostFecController>(); }
};
