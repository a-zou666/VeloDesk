#pragma once
#include <string_view>
namespace viewer_rdpt {
constexpr bool can_request_startup_fallback(bool rdpt_committed, bool webrtc_selected) {
  return !rdpt_committed && !webrtc_selected;
}
constexpr bool accepts_video_frame(int source, int rdpt_source, int active_webrtc_source,
                                   bool fallback_active, bool fallback_ready) {
  return (source == rdpt_source && !fallback_active) ||
      (fallback_active && fallback_ready && source == active_webrtc_source);
}
constexpr bool is_fallback_ready(std::string_view message) {
  return message == "rdpt-fallback-ready";
}
}
