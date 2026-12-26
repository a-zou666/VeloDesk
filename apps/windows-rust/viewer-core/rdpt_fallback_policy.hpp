#pragma once
#include <string_view>
namespace viewer_rdpt {
// A session has exactly one video source, including during startup and recovery.
constexpr bool can_request_startup_fallback(bool, bool) { return false; }
constexpr bool accepts_video_frame(int source, int rdpt_source, int = 0,
                                   bool fallback_active = false, bool = false) {
  return !fallback_active && source == rdpt_source;
}
constexpr bool is_fallback_ready(std::string_view) { return false; }
}
