#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <optional>

// Detects when the Windows cursor is owned/locked by a game (e.g., Minecraft
// LWJGL/GLFW GLFW_CURSOR_DISABLED, FPS raw-input titles) so clients can stay
// on desktop absolute positioning normally and switch to relative counts only
// while the cursor is hidden (sustained past a brief debounce) or trapped
// inside a tiny clip rectangle.
struct CursorLockDetector {
  static constexpr LONG kMaxTrapExtent = 16;
  static constexpr int64_t kHiddenDebounceMs = 150;
  static constexpr int64_t kUnlockDebounceMs = 150;
  static constexpr int64_t kMaxClipFailureHoldMs = 1000;
  bool locked = false;
  std::optional<int64_t> hidden_since_ms_;
  std::optional<int64_t> unlock_since_ms_;
  std::optional<int64_t> clip_fail_since_ms_;

  void reset() {
    locked = false;
    hidden_since_ms_.reset();
    unlock_since_ms_.reset();
    clip_fail_since_ms_.reset();
  }

  static bool is_tiny_trap_clip(const RECT& clip_rect, const RECT& virtual_rect) {
    const int64_t clip_w = int64_t(clip_rect.right) - int64_t(clip_rect.left);
    const int64_t clip_h = int64_t(clip_rect.bottom) - int64_t(clip_rect.top);
    const int64_t virt_w = int64_t(virtual_rect.right) - int64_t(virtual_rect.left);
    const int64_t virt_h = int64_t(virtual_rect.bottom) - int64_t(virtual_rect.top);
    if (clip_w <= 0 || clip_h <= 0 || virt_w <= 0 || virt_h <= 0) return false;
    if (clip_w > kMaxTrapExtent || clip_h > kMaxTrapExtent) return false;
    return clip_rect.left >= virtual_rect.left && clip_rect.top >= virtual_rect.top &&
           clip_rect.right <= virtual_rect.right && clip_rect.bottom <= virtual_rect.bottom;
  }

  bool update(bool cursor_showing, bool clip_valid, const RECT& clip_rect,
              const RECT& virtual_rect, POINT /*cursor_pos*/, int64_t now_ms) {
    // A valid tiny clip trap locks immediately (explicit game confinement).
    if (clip_valid) {
      clip_fail_since_ms_.reset();
      if (is_tiny_trap_clip(clip_rect, virtual_rect)) {
        hidden_since_ms_.reset();
        unlock_since_ms_.reset();
        locked = true;
        return locked;
      }
    }
    if (!cursor_showing) {
      clip_fail_since_ms_.reset();
      unlock_since_ms_.reset();
      if (!hidden_since_ms_) hidden_since_ms_ = now_ms;
      if (locked || now_ms - *hidden_since_ms_ >= kHiddenDebounceMs) locked = true;
      return locked;
    }
    hidden_since_ms_.reset();
    if (clip_valid) {
      if (locked) {
        if (!unlock_since_ms_) unlock_since_ms_ = now_ms;
        if (now_ms - *unlock_since_ms_ >= kUnlockDebounceMs) {
          locked = false;
          unlock_since_ms_.reset();
        }
      }
    } else if (locked) {
      unlock_since_ms_.reset();
      if (!clip_fail_since_ms_) clip_fail_since_ms_ = now_ms;
      if (now_ms - *clip_fail_since_ms_ >= kMaxClipFailureHoldMs) {
        locked = false;
        clip_fail_since_ms_.reset();
      }
    }
    return locked;
  }
};

inline std::optional<INPUT> absolute_mouse_input(int x,int y,int left,int top,int width,int height) {
  if(width<=0||height<=0||x<left||y<top||int64_t(x)>=int64_t(left)+width||int64_t(y)>=int64_t(top)+height)return {};
  INPUT in{};in.type=INPUT_MOUSE;
  // Aim at the pixel centre in Windows' 65536-unit virtual-desktop space.
  in.mi.dx=LONG(std::min<int64_t>(65535,((int64_t(x)-int64_t(left))*65536+32768)/width));
  in.mi.dy=LONG(std::min<int64_t>(65535,((int64_t(y)-int64_t(top))*65536+32768)/height));
  in.mi.dwFlags=MOUSEEVENTF_MOVE|MOUSEEVENTF_ABSOLUTE|MOUSEEVENTF_VIRTUALDESK;
  return in;
}

// Raw pointer counts, exactly like a local mouse: games that read raw input
// (Minecraft, FPS titles) see a relative delta instead of a cursor warp.
inline std::optional<INPUT> relative_mouse_input(int dx,int dy) {
  if(dx<-32767||dx>32767||dy<-32767||dy>32767)return {};
  if(!dx&&!dy)return {};
  INPUT in{};in.type=INPUT_MOUSE;
  in.mi.dx=dx;in.mi.dy=dy;
  // Keep every count: coalescing reshapes a fast flick and games that read raw
  // input then see a different delta than the client sent.
  in.mi.dwFlags=MOUSEEVENTF_MOVE|MOUSEEVENTF_MOVE_NOCOALESCE;
  return in;
}
