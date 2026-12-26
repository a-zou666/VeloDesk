#pragma once
#include "api/video/video_frame_buffer.h"
#include <cstdint>
#include <cstring>
#include <optional>

namespace rdpt_host_detail {

enum class FramePurpose { changed_content, refinement, legacy_keepalive, recovery };

// Passed through the encoder. An async MFT can return an older picture while
// accepting a new one, even when both share the same capture timestamp.
struct FrameSubmission {
  FramePurpose purpose = FramePurpose::changed_content;
  uint64_t generation = 0;
  uint32_t target_bps = 0;
  int fps = 0;
  bool rfi = false;
};

// The GPU capturer retains an immutable texture for repeated frames. CPU
// capture allocates a fresh I420 buffer, so compare every visible sample, even
// chroma. Sparse hashes miss small caret, cursor and single-character changes.
class IdleDesktop {
 public:
  using Buffer = webrtc::VideoFrameBuffer;
  bool skip(const webrtc::scoped_refptr<Buffer>& buffer, int64_t now) const {
    return last_ && now - changed_ >= 120000 && now - sent_ < 500000 && same(*last_, *buffer);
  }
  bool accepted(const webrtc::scoped_refptr<Buffer>& buffer, int64_t now) {
    const bool changed = !last_ || !same(*last_, *buffer);
    if (changed) changed_ = now;
    last_ = buffer;
    sent_ = now;
    return changed;
  }
  static bool plane(const uint8_t* a, int sa, const uint8_t* b, int sb, int w, int h) {
    if (sa == w && sb == w) return std::memcmp(a, b, size_t(w) * h) == 0;
    for (int y = 0; y < h; ++y) if (std::memcmp(a + y * sa, b + y * sb, w)) return false;
    return true;
  }
  static bool same(const Buffer& a, const Buffer& b) {
    if (&a == &b) return true;
    if (a.type() != Buffer::Type::kI420 || b.type() != Buffer::Type::kI420 ||
        a.width() != b.width() || a.height() != b.height()) return false;
    const auto* x = a.GetI420(); const auto* y = b.GetI420();
    const int w = a.width(), h = a.height(), cw = (w + 1) / 2, ch = (h + 1) / 2;
    return plane(x->DataY(), x->StrideY(), y->DataY(), y->StrideY(), w, h) &&
           plane(x->DataU(), x->StrideU(), y->DataU(), y->StrideU(), cw, ch) &&
           plane(x->DataV(), x->StrideV(), y->DataV(), y->StrideV(), cw, ch);
  }
 private:
  webrtc::scoped_refptr<Buffer> last_;
  int64_t sent_ = 0, changed_ = 0;
};

// All transitions run on the encode thread. New pixels are retained until
// admitted, including a last present arriving in a pacing or congestion gap.
class DesktopActivity {
 public:
  enum class State { active, settling, refine_once, idle };
  static constexpr int64_t settle_us = 120000, deadline_us = 500000;
  static constexpr int64_t keepalive_us = 500000, renew_us = 1000000;
  // Input wakes the receiver so it can re-confirm the last desktop reference,
  // but repeated events on unchanged pixels share one bounded grace window.
  static constexpr int64_t input_wake_grace_us = 500000;

  bool wake(int64_t now, bool pixels) {
    const bool was_idle = state_ == State::idle;
    if (pixels) {
      quiet_since_ = now;
      ++generation_;
      changed_at_ = now;
      dirty_ = true;
      refine_ = false;
      input_reconfirm_ = false;
      state_ = State::active;
      return was_idle;
    } else if (was_idle && now >= input_wake_until_) {
      // Do not move quiet_since_ for input alone. This permits the normal idle
      // transition and legacy keepalive cadence to continue under touch/key
      // repeats while still allowing one bounded re-confirmation after a wake.
      input_reconfirm_ = true;
      input_wake_until_ = now + input_wake_grace_us;
      state_ = State::active;
      return true;
    }
    return false;
  }

  bool can_refine(int64_t now) const { return refine_ && now - changed_at_ < deadline_us; }
  bool dirty() const { return dirty_; }
  uint64_t generation() const { return generation_; }
  bool idle() const { return state_ == State::idle; }
  bool current(const FrameSubmission& frame) const { return frame.generation == generation_; }

  void submitted(const FrameSubmission& frame, int64_t now) {
    if (!current(frame)) return;
    dirty_ = false;
    input_reconfirm_ = false;
    sent_at_ = now;
    if (frame.purpose != FramePurpose::changed_content) refine_ = false;
    if (frame.purpose == FramePurpose::refinement) state_ = State::refine_once;
    else if (!idle()) state_ = State::settling;
  }

  void output(const FrameSubmission& frame, uint32_t fid, bool needs_refinement) {
    if (!current(frame)) return;
    final_frame_ = fid;
    if (frame.purpose == FramePurpose::changed_content)
      refine_ = needs_refinement;
  }

  // Call only after the latest encoder output is accounted for. Congestion
  // can postpone the one optional pass, never extend its deadline.
  std::optional<FramePurpose> next(int64_t now, bool negotiated, bool low_debt) {
    if (dirty_) return FramePurpose::changed_content;
    if (input_reconfirm_) {
      input_reconfirm_ = false;
      return FramePurpose::legacy_keepalive;
    }
    if (state_ == State::active) state_ = State::settling;
    if (!idle() && now - quiet_since_ >= settle_us) {
      if (can_refine(now)) {
        if (low_debt) return FramePurpose::refinement;
        return std::nullopt;
      }
      refine_ = false;
      state_ = State::idle;
    }
    if (!negotiated && now - sent_at_ >= keepalive_us) return FramePurpose::legacy_keepalive;
    return std::nullopt;
  }

  uint32_t final_frame() const { return final_frame_; }
  int64_t next_timer(int64_t now, bool negotiated) const {
    if (dirty_) return now;
    if (idle()) return negotiated ? now + renew_us : sent_at_ + keepalive_us;
    if (quiet_since_ + settle_us > now) return quiet_since_ + settle_us;
    return now + 5000; // only while waiting for queue debt to drain
  }

 private:
  State state_ = State::active;
  uint64_t generation_ = 0;
  uint32_t final_frame_ = 0;
  int64_t changed_at_ = 0, quiet_since_ = 0, sent_at_ = 0;
  int64_t input_wake_until_ = 0;
  bool dirty_ = false, refine_ = false, input_reconfirm_ = false;
};

}  // namespace rdpt_host_detail
