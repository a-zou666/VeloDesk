#pragma once
#include <algorithm>
#include <cstdint>

namespace rdpplus {
// Frame-rate and rate ceiling by network path.
//
// A relayed session crosses the user's server twice (host -> TURN -> viewer), so the server's
// uplink and its queue sit in the middle of every frame. At 120 FPS each burst of loss or delay on
// that hop costs twice as many frames, congestion control keeps ramping toward a ceiling the server
// cannot carry, the relay queue fills and RTT jumps to seconds. Capping relayed media at 60 FPS and
// 10 Mbps keeps the queue short: text stays sharp (more bits per frame) and recovery is faster.
// Direct paths keep the negotiated tier; the bitrate-based readable-FPS cap still applies there.
struct PathCap {
  int fps;
  uint32_t bps;  // 0: no extra cap beyond the negotiated tier.
};
inline constexpr int relay_fps_cap = 60;
inline constexpr uint32_t relay_bps_cap = 10000000;
inline constexpr int unlimited_fps = 240;
inline PathCap path_cap(bool relayed) {
  return relayed ? PathCap{relay_fps_cap, relay_bps_cap} : PathCap{unlimited_fps, 0};
}
// The encoder target after the path cap; never below the encoder's own floor.
inline uint32_t capped_bitrate(uint32_t target_bps, uint32_t cap_bps) {
  return cap_bps ? std::min(target_bps, cap_bps) : target_bps;
}
}
