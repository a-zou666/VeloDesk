#pragma once
#include <cstdint>
namespace rdpplus {
// Missing complete frames cannot reach the depacketizer deadline callback.
// Recover over the existing path switch after 750ms without decoder output.
inline bool video_stalled(int64_t now,int64_t last_frame) {
  return last_frame>0 && now>=last_frame && now-last_frame>=750;
}
}
