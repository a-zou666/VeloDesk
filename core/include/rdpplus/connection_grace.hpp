#pragma once
#include <cstdint>
#include <optional>

namespace rdpplus {
// Used on the signaling thread. Notifications do not reset an existing deadline.
class ConnectionGrace {
 public:
  bool begin(int64_t now) { if(start_)return false;start_=now;return true; }
  // 3 s on fixed links; a cellular client gets 15 s, since a crowded cell stalls for seconds and
  // then recovers, and tearing the session down there only starts a slower full reconnect.
  static constexpr int64_t fixed_ms=3000,cellular_ms=15000;
  bool expired(int64_t now,int64_t limit_ms=fixed_ms) const { return start_ && now-*start_>=limit_ms; }
  bool clear() { bool pending=start_.has_value();start_.reset();return pending; }
 private:
  std::optional<int64_t> start_;
};
}
