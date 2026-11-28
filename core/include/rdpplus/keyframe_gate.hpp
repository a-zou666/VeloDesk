#pragma once
#include <cstdint>

namespace rdpplus {
// Rate limit for receiver-requested key frames.
//
// On a lossy link (China Mobile home broadband, cross-carrier relays) a burst of loss makes the
// receiver send PLI repeatedly until a key frame arrives. Each request used to force an IDR, and an
// IDR is many times the size of a P frame: back-to-back IDRs fill the path again and cause the next
// loss burst, so the picture freezes for seconds. One IDR per gap is enough; requests inside the gap
// are remembered and served as soon as it ends, so recovery is never skipped, only coalesced.
class KeyframeGate {
 public:
  static constexpr int64_t min_gap_us = 400000;
  // `requested`: WebRTC asked for a key frame for this input frame. Returns true to encode an IDR.
  // `gap_us`: minimum spacing; the host widens it to 1.5 x RTT (rdpplus/resilience.hpp).
  bool want(int64_t now_us, bool requested, bool first, int64_t gap_us = min_gap_us) {
    if (requested) pending_ = true;
    if (first || (pending_ && (last_us_ < 0 || now_us - last_us_ >= gap_us))) {
      pending_ = false;
      last_us_ = now_us;
      ++sent_;
      return true;
    }
    if (requested) ++deferred_;
    return false;
  }
  void reset() { pending_ = false; last_us_ = -1; }
  bool pending() const { return pending_; }
  uint64_t sent() const { return sent_; }
  uint64_t deferred() const { return deferred_; }
 private:
  bool pending_ = false;
  int64_t last_us_ = -1;
  uint64_t sent_ = 0, deferred_ = 0;
};
}
