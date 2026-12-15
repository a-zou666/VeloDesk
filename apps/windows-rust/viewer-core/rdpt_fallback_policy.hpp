#pragma once
#include <string_view>
namespace viewer_rdpt {
// A startup can retry twice. A previously displayed stream or a definitive
// response hands video back through the host-resume handshake immediately.
constexpr int startup_retry_delay_ms(bool ever_active, int failures, bool definitive) {
  if (ever_active || definitive || failures >= 3) return 0;
  return failures == 1 ? 500 : 1500;
}

constexpr bool accepts_video_frame(int source, int rdpt_source, int active_webrtc_source,
                                   bool fallback_active, bool fallback_ready) {
  return (source == rdpt_source && !fallback_active) ||
      (fallback_active && fallback_ready && source == active_webrtc_source);
}
enum class Handover { wait, prepare, cancel, commit };
constexpr Handover handover(bool active, bool suspect, bool pending, bool staged, bool replacement) {
  if (!pending) return active && suspect ? Handover::prepare : Handover::wait;
  if (!staged) return Handover::wait;
  if (active && !suspect) return Handover::cancel;
  return replacement ? Handover::commit : Handover::wait;
}
constexpr bool is_fallback_ready(std::string_view message) {
  return message == "rdpt-fallback-ready" || message == "rdpt-fallback-ready staged";
}
constexpr bool is_staged_fallback_ready(std::string_view message) {
  return message == "rdpt-fallback-ready staged";
}
}
