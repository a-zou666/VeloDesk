#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <iostream>
#include <map>
#include <span>
#include <vector>
#include "rdpplus/display.hpp"
#include "rdpplus/protocol.hpp"

namespace rp = rdpplus;

inline constexpr uint8_t kTouchUpdate = 0;
inline constexpr uint8_t kTouchDown = 1;
inline constexpr uint8_t kTouchUp = 2;
inline constexpr uint8_t kTouchCancel = 3;
inline constexpr size_t kMaxTouchContacts = 10;

struct TouchContact {
  uint16_t id = 0;
  uint8_t state = 0;
  int32_t x = 0;
  int32_t y = 0;
};

/**
 * Translates wire multi-touch payloads into Windows InjectTouchInput frames.
 * Maintains active pointer slots so every injected frame contains all active
 * contacts as required by Win32 touch injection.
 */
class TouchInjector {
 public:
  static bool parse_payload(std::span<const uint8_t> p, const rp::DisplayGeometry& g,
                            std::vector<TouchContact>& out) {
    out.clear();
    if (p.size() < 13) return false;
    const size_t count = p[0];
    if (count < 1 || count > kMaxTouchContacts || p.size() != 1 + count * 12) return false;
    out.reserve(count);
    for (size_t i = 0; i < count; ++i) {
      const size_t off = 1 + i * 12;
      TouchContact c;
      c.id = uint16_t(rp::get(p, off, 2));
      c.state = p[off + 2];
      const uint8_t reserved = p[off + 3];
      c.x = int32_t(rp::get(p, off + 4, 4));
      c.y = int32_t(rp::get(p, off + 8, 4));
      if (c.state > kTouchCancel || reserved != 0) return false;
      if (c.state == kTouchDown || c.state == kTouchUpdate) {
        if (!g.contains(c.x, c.y)) return false;
      } else {
        if (g.width <= 0 || g.height <= 0) return false;
        c.x = std::clamp(c.x, 0, g.width - 1);
        c.y = std::clamp(c.y, 0, g.height - 1);
      }
      out.push_back(c);
    }
    return true;
  }

  std::vector<POINTER_TOUCH_INFO> build_frame(const std::vector<TouchContact>& contacts,
                                              const rp::DisplayGeometry& g) {
    std::vector<POINTER_TOUCH_INFO> frame;
    std::vector<uint16_t> mentioned;
    std::vector<uint16_t> to_remove;
    mentioned.reserve(contacts.size());
    update_bounds(g);
    const int radius = contact_radius();

    auto already_mentioned = [&](uint16_t id) {
      return std::find(mentioned.begin(), mentioned.end(), id) != mentioned.end();
    };

    for (const auto& c : contacts) {
      if (already_mentioned(c.id)) continue;
      mentioned.push_back(c.id);
      const int32_t px = g.native_x(c.x);
      const int32_t py = g.native_y(c.y);

      auto it = active_.find(c.id);
      if (c.state == kTouchDown || c.state == kTouchUpdate) {
        if (it != active_.end()) {
          it->second.px = px;
          it->second.py = py;
          frame.push_back(bounded_touch(it->second.win_id, px, py,
              touch_flags(c.id, POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT), radius));
        } else if (auto win_id = alloc_id()) {
          const bool starts_sequence = active_.empty();
          active_[c.id] = Slot{*win_id, px, py};
          if (!primary_id_ && starts_sequence) primary_id_ = c.id;
          frame.push_back(bounded_touch(*win_id, px, py,
              touch_flags(c.id, POINTER_FLAG_DOWN | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT), radius));
        }
      } else {
        if (it != active_.end()) {
          POINTER_FLAGS flags = touch_flags(c.id, POINTER_FLAG_UP);
          if (c.state == kTouchCancel) flags |= POINTER_FLAG_CANCELED;
          // Win32 rejects an UP whose point differs from the last injected
          // UPDATE and then cancels every active contact. Surface-class
          // hardware lifts at the last reported point, so do the same.
          frame.push_back(bounded_touch(it->second.win_id, it->second.px, it->second.py, flags, radius));
          to_remove.push_back(c.id);
        }
      }
    }

    for (const auto& [id, slot] : active_) {
      if (!already_mentioned(id)) {
        frame.push_back(bounded_touch(slot.win_id, slot.px, slot.py,
            touch_flags(id, POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT), radius));
      }
    }

    // Keep the primary contact first, as a real digitizer reports it.
    if (primary_id_) {
      auto primary = active_.find(*primary_id_);
      auto slot = std::find_if(frame.begin(), frame.end(), [&](const POINTER_TOUCH_INFO& info) {
        return primary != active_.end() && info.pointerInfo.pointerId == primary->second.win_id;
      });
      if (slot != frame.end() && slot != frame.begin()) std::rotate(frame.begin(), slot, slot + 1);
    }

    for (uint16_t id : to_remove) {
      auto it = active_.find(id);
      if (it != active_.end()) {
        used_ids_[it->second.win_id] = false;
        active_.erase(it);
        if (primary_id_ && *primary_id_ == id) primary_id_.reset();
      }
    }
    if (active_.empty()) primary_id_.reset();
    return frame;
  }

  std::vector<POINTER_TOUCH_INFO> build_cancel_all() {
    std::vector<POINTER_TOUCH_INFO> frame;
    frame.reserve(active_.size());
    for (const auto& [id, slot] : active_) {
      frame.push_back(bounded_touch(slot.win_id, slot.px, slot.py,
          POINTER_FLAG_UP | POINTER_FLAG_CANCELED, contact_radius()));
    }
    clear_slots();
    return frame;
  }

  std::vector<POINTER_TOUCH_INFO> build_cancel_except(const std::vector<uint16_t>& exclude) {
    for (uint16_t id : exclude) {
      auto it = active_.find(id);
      if (it != active_.end()) {
        used_ids_[it->second.win_id] = false;
        active_.erase(it);
      }
    }
    return build_cancel_all();
  }

  std::vector<POINTER_TOUCH_INFO> build_keepalive() const {
    std::vector<POINTER_TOUCH_INFO> frame;
    frame.reserve(active_.size());
    for (const auto& [id, slot] : active_) {
      frame.push_back(bounded_touch(slot.win_id, slot.px, slot.py,
          POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT, contact_radius()));
    }
    return frame;
  }

  /** Injects one surface-style contact frame; a rejected frame is fully forgotten. */
  bool inject(const std::vector<TouchContact>& contacts, const rp::DisplayGeometry& g,
              bool system_host, const std::function<bool()>& follow_desktop, int64_t now_ms = 0) {
    auto frame = build_frame(contacts, g);
    if (frame.empty()) return true;
    if (!initialized_) {
      // Touch injection can be unavailable (e.g. a session without a touch
      // digitizer); retry rarely instead of on every contact frame.
      if (now_ms && now_ms < retry_init_ms_) { clear_slots(); return false; }
      initialized_ = InitializeTouchInjection(UINT32(kMaxTouchContacts), TOUCH_FEEDBACK_NONE) != FALSE;
      if (!initialized_) {
        retry_init_ms_ = now_ms + 5000;
        log_failure("TOUCH_INIT_FAILED", 0, now_ms);
        clear_slots();
        return false;
      }
    }
    if (InjectTouchInput(UINT32(frame.size()), frame.data())) {
      last_inject_ms_ = now_ms;
      return true;
    }
    if (system_host && follow_desktop && follow_desktop()) {
      initialized_ = InitializeTouchInjection(UINT32(kMaxTouchContacts), TOUCH_FEEDBACK_NONE) != FALSE;
      if (initialized_ && InjectTouchInput(UINT32(frame.size()), frame.data())) {
        last_inject_ms_ = now_ms;
        return true;
      }
    }
    // Win32 cancels every active contact when a frame is rejected. Drop all
    // local slots so the next contact frame starts a valid fresh sequence
    // instead of updating pointers Windows has already forgotten.
    log_failure("TOUCH_INJECT_FAILED", GetLastError(), now_ms);
    clear_slots();
    return false;
  }

  void tick(int64_t now_ms, bool system_host, const std::function<bool()>& follow_desktop) {
    if (active_.empty() || !initialized_ || now_ms - last_inject_ms_ < 30) return;
    auto frame = build_keepalive();
    if (frame.empty()) return;
    if (InjectTouchInput(UINT32(frame.size()), frame.data())) {
      last_inject_ms_ = now_ms;
      return;
    }
    if (system_host && follow_desktop && follow_desktop()) {
      initialized_ = InitializeTouchInjection(UINT32(kMaxTouchContacts), TOUCH_FEEDBACK_NONE) != FALSE;
      if (initialized_ && InjectTouchInput(UINT32(frame.size()), frame.data())) {
        last_inject_ms_ = now_ms;
        return;
      }
    }
    log_failure("TOUCH_KEEPALIVE_FAILED", GetLastError(), now_ms);
    clear_slots();
  }

  void cancel_all(bool system_host, const std::function<bool()>& follow_desktop) {
    if (active_.empty()) return;
    auto frame = build_cancel_all();
    if (frame.empty() || !initialized_) return;
    if (!InjectTouchInput(UINT32(frame.size()), frame.data()) && system_host && follow_desktop && follow_desktop()) {
      InitializeTouchInjection(UINT32(kMaxTouchContacts), TOUCH_FEEDBACK_NONE);
      InjectTouchInput(UINT32(frame.size()), frame.data());
    }
  }

  size_t active_count() const { return active_.size(); }
  std::optional<uint16_t> primary_id() const { return primary_id_; }

 private:
  struct Slot {
    uint32_t win_id = 0;
    int32_t px = 0;
    int32_t py = 0;
  };

  std::optional<uint32_t> alloc_id() {
    for (uint32_t i = 0; i < kMaxTouchContacts; ++i) {
      if (!used_ids_[i]) {
        used_ids_[i] = true;
        return i;
      }
    }
    return std::nullopt;
  }

  void clear_slots() {
    active_.clear();
    primary_id_.reset();
    used_ids_.fill(false);
    last_inject_ms_ = 0;
  }

  /** Finger-sized contact area for the current desktop geometry. */
  static int contact_radius(const rp::DisplayGeometry& g) {
    const int short_side = std::min(g.native_width, g.native_height);
    return std::clamp(short_side / 64, 6, 48);
  }
  int contact_radius() const { return radius_; }

  void update_bounds(const rp::DisplayGeometry& g) {
    native_left_ = g.origin_x;
    native_top_ = g.origin_y;
    native_right_ = g.origin_x + std::max(0, g.native_width) - 1;
    native_bottom_ = g.origin_y + std::max(0, g.native_height) - 1;
    radius_ = contact_radius(g);
  }

  POINTER_FLAGS touch_flags(uint16_t /*id*/, POINTER_FLAGS flags) const {
    // InjectTouchInput treats POINTER_FLAG_PRIMARY as output-only and rejects
    // frames that set it with ERROR_INVALID_PARAMETER (87). Windows assigns
    // primary status automatically to the first contact in the sequence.
    return flags;
  }

  static POINTER_TOUCH_INFO make_touch(uint32_t win_id, int32_t px, int32_t py,
                                       POINTER_FLAGS flags, int radius) {
    POINTER_TOUCH_INFO info{};
    info.pointerInfo.pointerType = PT_TOUCH;
    info.pointerInfo.pointerId = win_id;
    info.pointerInfo.pointerFlags = flags;
    info.pointerInfo.ptPixelLocation.x = px;
    info.pointerInfo.ptPixelLocation.y = py;
    info.touchFlags = TOUCH_FLAG_NONE;
    const bool lifting = (flags & POINTER_FLAG_UP) != 0;
    info.touchMask = lifting ? TOUCH_MASK_CONTACTAREA
                             : (TOUCH_MASK_CONTACTAREA | TOUCH_MASK_ORIENTATION | TOUCH_MASK_PRESSURE);
    info.rcContact = RECT{px - radius, py - radius, px + radius, py + radius};
    info.orientation = lifting ? 0 : 90;
    info.pressure = lifting ? 0 : 32000;
    return info;
  }

  /** Keep the contact rect on the digitizer with a non-empty span. */
  POINTER_TOUCH_INFO bounded_touch(uint32_t win_id, int32_t px, int32_t py,
                                   POINTER_FLAGS flags, int radius) const {
    auto info = make_touch(win_id, px, py, flags, radius);
    info.rcContact.left = std::max<LONG>(info.rcContact.left, native_left_);
    info.rcContact.top = std::max<LONG>(info.rcContact.top, native_top_);
    info.rcContact.right = std::min<LONG>(info.rcContact.right, native_right_);
    info.rcContact.bottom = std::min<LONG>(info.rcContact.bottom, native_bottom_);
    if (info.rcContact.right <= info.rcContact.left) {
      if (info.rcContact.left > native_left_) info.rcContact.left = info.rcContact.right - 1;
      else if (info.rcContact.right < native_right_) info.rcContact.right = info.rcContact.left + 1;
    }
    if (info.rcContact.bottom <= info.rcContact.top) {
      if (info.rcContact.top > native_top_) info.rcContact.top = info.rcContact.bottom - 1;
      else if (info.rcContact.bottom < native_bottom_) info.rcContact.bottom = info.rcContact.top + 1;
    }
    return info;
  }

  void log_failure(const char* what, DWORD error, int64_t now_ms) {
    if (now_ms && now_ms - last_log_ms_ < 2000) return;
    last_log_ms_ = now_ms;
    std::cerr << what;
    if (error) std::cerr << " win32=" << error;
    std::cerr << '\n';
  }

  std::map<uint16_t, Slot> active_;
  std::array<bool, kMaxTouchContacts> used_ids_{};
  std::optional<uint16_t> primary_id_;
  bool initialized_ = false;
  int64_t last_inject_ms_ = 0, retry_init_ms_ = 0, last_log_ms_ = -2000;
  int32_t native_left_ = 0, native_top_ = 0, native_right_ = INT32_MAX, native_bottom_ = INT32_MAX;
  int radius_ = 10;
};
