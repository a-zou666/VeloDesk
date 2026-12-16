#pragma once
#include <cstdint>
namespace rdpplus {
// Missing complete frames cannot reach the depacketizer deadline callback.
// Callers use this as a decoder-output stall signal while keeping the selected
// carrier fixed for the lifetime of the session.
inline bool video_stalled(int64_t now,int64_t last_frame) {
  return last_frame>0 && now>=last_frame && now-last_frame>=750;
}
}
