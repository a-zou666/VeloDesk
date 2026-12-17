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
#include <span>
#include <unordered_map>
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
                                              const rp::DisplayGeometry& g,
                                              std::vector<uint16_t>* newly_added = nullptr) {
    std::vector<POINTER_TOUCH_INFO> frame;
    std::vector<uint16_t> mentioned;
    std::vector<uint16_t> to_remove;
    mentioned.reserve(contacts.size());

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
          frame.push_back(make_touch(it->second.win_id, px, py,
              touch_flags(c.id, POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT)));
        } else if (auto win_id = alloc_id()) {
          const bool starts_sequence = active_.empty();
          active_[c.id] = Slot{*win_id, px, py};
          if (!primary_id_ && starts_sequence) primary_id_ = c.id;
          if (newly_added) newly_added->push_back(c.id);
          frame.push_back(make_touch(*win_id, px, py,
              touch_flags(c.id, POINTER_FLAG_DOWN | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT)));
        }
      } else {
        if (it != active_.end()) {
          POINTER_FLAGS flags = touch_flags(c.id, POINTER_FLAG_UP);
          if (c.state == kTouchCancel) flags |= POINTER_FLAG_CANCELED;
          frame.push_back(make_touch(it->second.win_id, px, py, flags));
          to_remove.push_back(c.id);
        }
      }
    }

    for (const auto& [id, slot] : active_) {
      if (!already_mentioned(id)) {
        frame.push_back(make_touch(slot.win_id, slot.px, slot.py,
            touch_flags(id, POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT)));
      }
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
      frame.push_back(make_touch(slot.win_id, slot.px, slot.py,
          POINTER_FLAG_UP | POINTER_FLAG_CANCELED));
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
      frame.push_back(make_touch(slot.win_id, slot.px, slot.py,
          POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT));
    }
    return frame;
  }

  bool inject(const std::vector<TouchContact>& contacts, const rp::DisplayGeometry& g,
              bool system_host, const std::function<bool()>& follow_desktop, int64_t now_ms = 0) {
    std::vector<uint16_t> newly_added;
    auto frame = build_frame(contacts, g, &newly_added);
    if (frame.empty()) return true;
    if (!initialized_) {
      initialized_ = InitializeTouchInjection(UINT32(kMaxTouchContacts), TOUCH_FEEDBACK_NONE) != FALSE;
    }
    if (initialized_ && InjectTouchInput(UINT32(frame.size()), frame.data())) {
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
    const DWORD err = GetLastError();
    std::cerr << "TOUCH_INJECT_FAILED win32=" << err << '\n';
    auto cancel = build_cancel_except(newly_added);
    if (!cancel.empty() && initialized_) {
      InjectTouchInput(UINT32(cancel.size()), cancel.data());
    }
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
    const DWORD err = GetLastError();
    std::cerr << "TOUCH_KEEPALIVE_FAILED win32=" << err << '\n';
    auto cancel = build_cancel_all();
    if (!cancel.empty()) InjectTouchInput(UINT32(cancel.size()), cancel.data());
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

  POINTER_FLAGS touch_flags(uint16_t id, POINTER_FLAGS flags) const {
    if (primary_id_ && *primary_id_ == id) flags |= POINTER_FLAG_PRIMARY;
    return flags;
  }

  static POINTER_TOUCH_INFO make_touch(uint32_t win_id, int32_t px, int32_t py, POINTER_FLAGS flags) {
    POINTER_TOUCH_INFO info{};
    info.pointerInfo.pointerType = PT_TOUCH;
    info.pointerInfo.pointerId = win_id;
    info.pointerInfo.pointerFlags = flags;
    info.pointerInfo.ptPixelLocation.x = px;
    info.pointerInfo.ptPixelLocation.y = py;
    info.touchFlags = TOUCH_FLAG_NONE;
    info.touchMask = TOUCH_MASK_CONTACTAREA | TOUCH_MASK_ORIENTATION | TOUCH_MASK_PRESSURE;
    info.rcContact = RECT{px - 10, py - 10, px + 10, py + 10};
    info.orientation = 90;
    info.pressure = 32000;
    return info;
  }

  std::unordered_map<uint16_t, Slot> active_;
  std::array<bool, kMaxTouchContacts> used_ids_{};
  std::optional<uint16_t> primary_id_;
  bool initialized_ = false;
  int64_t last_inject_ms_ = 0;
};
