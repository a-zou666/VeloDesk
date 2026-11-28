#pragma once
#include <cstdint>
#include <optional>
#include <cmath>
namespace rdpplus {
// A missing report is unknown, not evidence that the queue has recovered.
class BufferWatch {
 public:
  bool sample(int64_t now, double delay_ms) {
    if (!std::isfinite(delay_ms) || delay_ms < 0) return false;
    if (delay_ms <= 300) { since_.reset(); return false; }
    if (!since_) since_=now;
    return now-*since_ >= 1000;
  }
  void reset() { since_.reset(); }
 private: std::optional<int64_t> since_;
};
}
