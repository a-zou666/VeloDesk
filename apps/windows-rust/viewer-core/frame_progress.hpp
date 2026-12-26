#pragma once
#include <array>
#include <chrono>
#include <cstdint>
#include <optional>

namespace viewer_rdpt {
// The decoder assigns sequence numbers before picking the queued or direct
// path. Hold the publication lock through both this check and the callback.
class FrameWatermark {
 public:
  void begin(uint64_t generation) { generation_ = generation; sequence_ = 0; }
  void stop() { generation_ = 0; }
  bool active(uint64_t generation) const { return generation_ && generation == generation_; }
  bool accept(uint64_t generation, uint64_t sequence) {
    if (!active(generation) || sequence <= sequence_) return false;
    sequence_ = sequence;
    return true;
  }
 private:
  uint64_t generation_ = 0, sequence_ = 0;
};

// All calls on a session are serialized by rx_mutex_. SHARD carries the final
// flag but no epoch. It can corroborate an SCTP request, never initiate one.
class IdleFence {
 public:
  bool request(uint32_t epoch, uint32_t frame, int64_t now_us) {
    if (epoch_ && epoch <= *epoch_) return false; // renewals are idempotent, LIVE wins ties
    if ((highest_ && frame < *highest_) || (last_final_ && frame < *last_final_)) return false;
    epoch_ = epoch;
    // Input without pixel changes may end in a new epoch at the same frame.
    last_final_ = target_ = frame;
    requested_us_ = now_us;
    active_ = false;
    return true;
  }
  bool live(uint32_t epoch) {
    if (epoch_ && (epoch < *epoch_ || (epoch == *epoch_ && !target_))) return false;
    epoch_ = epoch;
    cancel();
    return true;
  }
  void observe(uint32_t frame) {
    if (!highest_ || frame > *highest_) highest_ = frame;
    if (target_ && frame > *target_) cancel(); // UDP motion before SCTP LIVE
  }
  bool decoded(uint32_t frame, bool final_static) {
    if (decoded_ && frame <= *decoded_) return false;
    observe(frame);
    decoded_ = frame;
    // A late refinement must not replace an already superseded picture.
    return !final_static || (frame == *highest_ &&
        (!last_final_ || frame > *last_final_ || target_ == frame));
  }
  void update(int64_t verified_us, int64_t now_us, bool recovering) {
    if (recovering || now_us - verified_us > 3000000) { active_ = false; return; }
    active_ = target_ && decoded_ == target_ && verified_us >= requested_us_;
  }
  void cancel() { target_.reset(); active_ = false; }
  bool active() const { return active_; }
  bool settled_picture() const { return active_ || (target_ && decoded_ == target_); }
  uint32_t epoch() const { return epoch_.value_or(0); }
  std::optional<uint32_t> acknowledgement() const { return active_ ? epoch_ : std::nullopt; }
  std::optional<uint32_t> decoded_frame() const { return decoded_; }
 private:
  std::optional<uint32_t> epoch_, target_, last_final_, highest_, decoded_;
  int64_t requested_us_ = 0;
  bool active_ = false;
};

// Decoder-thread only. The MFT can consume several inputs before producing
// output and may drop inputs internally. Only an exact PTS identifies output.
class SampleRing {
 public:
  struct Sample {
    int64_t pts;
    uint32_t rtp;
    std::optional<uint32_t> frame_id;
    bool final_static;
    std::chrono::steady_clock::time_point started;
  };
  void push(Sample sample) {
    slots_[head_] = sample;
    head_ = (head_ + 1) % slots_.size();
  }
  std::optional<Sample> take(int64_t pts) {
    for (auto& slot : slots_) {
      if (!slot || slot->pts != pts) continue;
      auto result = *slot;
      slot.reset();
      // RDPT input timestamps are strictly increasing. Retire any internally
      // dropped samples without shifting subsequent frame IDs by one.
      if (result.frame_id) {
        for (auto& old : slots_) if (old && old->pts < pts) old.reset();
      }
      return result;
    }
    return std::nullopt;
  }
  void clear() { slots_.fill(std::nullopt); head_ = 0; }
 private:
  std::array<std::optional<Sample>, 64> slots_{};
  size_t head_ = 0;
};
}
