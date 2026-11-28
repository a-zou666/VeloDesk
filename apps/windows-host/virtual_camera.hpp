#pragma once
#include <windows.h>
#include "api/video/i420_buffer.h"
#include "api/video/video_frame.h"
#include "api/video/video_sink_interface.h"
#include "libyuv.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <mutex>
#include <string>

namespace rdpplus::host {

// Shared-memory queue compatible with OBS Studio's Virtual Camera DirectShow filter ("OBSVirtualCamVideo").
inline constexpr uint32_t kObsQueueStateInvalid = 0;
inline constexpr uint32_t kObsQueueStateStarting = 1;
inline constexpr uint32_t kObsQueueStateReady = 2;
inline constexpr uint32_t kObsQueueStateStopping = 3;
inline constexpr uint32_t kObsFrameHeaderSize = 32;

struct ObsQueueHeader {
  volatile uint32_t write_idx;
  volatile uint32_t read_idx;
  volatile uint32_t state;  // 0 = invalid, 1 = starting, 2 = ready, 3 = stopping
  uint32_t offsets[3];
  uint32_t type;            // 0 = video
  uint32_t cx;
  uint32_t cy;
  uint64_t interval;        // frame interval in 100ns units
  uint32_t reserved[8];
};

static_assert(offsetof(ObsQueueHeader, interval) == 40, "ObsQueueHeader alignment mismatch");
static_assert(sizeof(ObsQueueHeader) == 80, "ObsQueueHeader size mismatch");

inline bool is_obs_virtual_cam_installed() {
  HKEY key = nullptr;
  const LONG r = RegOpenKeyExW(
      HKEY_CLASSES_ROOT,
      L"CLSID\\{A3FCE0F5-3493-419F-958A-ABA1250EC20B}",
      0, KEY_READ, &key);
  if (r == ERROR_SUCCESS) {
    RegCloseKey(key);
    return true;
  }
  return false;
}

class ObsVirtualCamSink : public webrtc::VideoSinkInterface<webrtc::VideoFrame> {
 public:
  explicit ObsVirtualCamSink(std::wstring mapping_name = L"OBSVirtualCamVideo",
                             bool check_registry = true,
                             uint32_t fixed_w = 1280,
                             uint32_t fixed_h = 720)
      : mapping_name_(std::move(mapping_name)),
        check_registry_(check_registry),
        fixed_w_(std::max(2u, fixed_w & ~1u)),
        fixed_h_(std::max(2u, fixed_h & ~1u)) {}

  ~ObsVirtualCamSink() override { close(); }

  void OnFrame(const webrtc::VideoFrame& frame) override {
    auto buf = frame.video_frame_buffer();
    if (!buf) return;
    auto i420 = buf->ToI420();
    if (!i420) return;

    const int src_w = i420->width() & ~1;
    const int src_h = i420->height() & ~1;
    if (src_w < 2 || src_h < 2) return;

    const auto rot = frame.rotation();
    int rot_w = src_w, rot_h = src_h;
    if (rot != webrtc::kVideoRotation_0) {
      if (rot == webrtc::kVideoRotation_90 || rot == webrtc::kVideoRotation_270) {
        rot_w = src_h;
        rot_h = src_w;
      }
      auto rotated = webrtc::I420Buffer::Create(rot_w, rot_h);
      libyuv::I420Rotate(i420->DataY(), i420->StrideY(),
                         i420->DataU(), i420->StrideU(),
                         i420->DataV(), i420->StrideV(),
                         rotated->MutableDataY(), rotated->StrideY(),
                         rotated->MutableDataU(), rotated->StrideU(),
                         rotated->MutableDataV(), rotated->StrideV(),
                         src_w, src_h, static_cast<libyuv::RotationMode>(rot));
      i420 = rotated;
    }

    // Keep a fixed landscape canvas across phone orientation and resolution changes so apps stay open.
    const int canvas_w = int(fixed_w_);
    const int canvas_h = int(fixed_h_);

    std::lock_guard lock(mutex_);
    if (!ensure_mapping(uint32_t(canvas_w), uint32_t(canvas_h))) return;

    auto* hdr = reinterpret_cast<ObsQueueHeader*>(view_);
    const uint32_t next = hdr->write_idx + 1;
    const uint32_t slot = next % 3;
    auto* slot_ptr = view_ + hdr->offsets[slot];
    uint64_t ts = frame.timestamp_us() > 0
                      ? uint64_t(frame.timestamp_us()) * 10ULL
                      : uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count() /
                                 100);
    std::memcpy(slot_ptr, &ts, sizeof(ts));
    uint8_t* dst_y = slot_ptr + kObsFrameHeaderSize;
    uint8_t* dst_uv = dst_y + size_t(canvas_w) * size_t(canvas_h);
    if (rot_w == canvas_w && rot_h == canvas_h) {
      libyuv::I420ToNV12(i420->DataY(), i420->StrideY(),
                         i420->DataU(), i420->StrideU(),
                         i420->DataV(), i420->StrideV(),
                         dst_y, canvas_w, dst_uv, canvas_w, canvas_w, canvas_h);
    } else {
      const double scale = std::min(double(canvas_w) / rot_w, double(canvas_h) / rot_h);
      const int fit_w = std::clamp(int(std::lround(rot_w * scale)) & ~1, 2, canvas_w);
      const int fit_h = std::clamp(int(std::lround(rot_h * scale)) & ~1, 2, canvas_h);
      if (fit_w < canvas_w || fit_h < canvas_h) {
        std::memset(dst_y, 16, size_t(canvas_w) * size_t(canvas_h));
        std::memset(dst_uv, 128, size_t(canvas_w) * size_t(canvas_h) / 2);
      }
      auto scaled = webrtc::I420Buffer::Create(fit_w, fit_h);
      libyuv::I420Scale(i420->DataY(), i420->StrideY(),
                        i420->DataU(), i420->StrideU(),
                        i420->DataV(), i420->StrideV(),
                        rot_w, rot_h,
                        scaled->MutableDataY(), scaled->StrideY(),
                        scaled->MutableDataU(), scaled->StrideU(),
                        scaled->MutableDataV(), scaled->StrideV(),
                        fit_w, fit_h, libyuv::kFilterBilinear);
      const int off_x = ((canvas_w - fit_w) / 2) & ~1;
      const int off_y = ((canvas_h - fit_h) / 2) & ~1;
      libyuv::I420ToNV12(scaled->DataY(), scaled->StrideY(),
                         scaled->DataU(), scaled->StrideU(),
                         scaled->DataV(), scaled->StrideV(),
                         dst_y + size_t(off_y) * size_t(canvas_w) + size_t(off_x), canvas_w,
                         dst_uv + size_t(off_y / 2) * size_t(canvas_w) + size_t(off_x), canvas_w,
                         fit_w, fit_h);
    }

    MemoryBarrier();
    InterlockedExchange(reinterpret_cast<volatile LONG*>(&hdr->write_idx), LONG(next));
    InterlockedExchange(reinterpret_cast<volatile LONG*>(&hdr->read_idx), LONG(next));
    InterlockedExchange(reinterpret_cast<volatile LONG*>(&hdr->state), LONG(kObsQueueStateReady));
    last_frame_at_ = std::chrono::steady_clock::now();
    active_ = true;
  }

  void tick(std::chrono::milliseconds timeout = std::chrono::milliseconds(1500)) {
    std::lock_guard lock(mutex_);
    if (!active_ || !view_ || std::chrono::steady_clock::now() - last_frame_at_ < timeout) return;
    write_black_frame_locked();
    active_ = false;
    close_locked();
  }

  void close() {
    std::lock_guard lock(mutex_);
    if (active_ && view_) write_black_frame_locked();
    active_ = false;
    close_locked();
  }

 private:
  static constexpr uint32_t align32(uint32_t v) { return (v + 31u) & ~31u; }

  void write_black_frame_locked() {
    auto* hdr = reinterpret_cast<ObsQueueHeader*>(view_);
    const uint32_t next = hdr->write_idx + 1;
    auto* slot_ptr = view_ + hdr->offsets[next % 3];
    const uint64_t ts = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count() /
                                 100);
    std::memcpy(slot_ptr, &ts, sizeof(ts));
    uint8_t* dst_y = slot_ptr + kObsFrameHeaderSize;
    uint8_t* dst_uv = dst_y + size_t(width_) * size_t(height_);
    std::memset(dst_y, 16, size_t(width_) * size_t(height_));
    std::memset(dst_uv, 128, size_t(width_) * size_t(height_) / 2);
    MemoryBarrier();
    InterlockedExchange(reinterpret_cast<volatile LONG*>(&hdr->write_idx), LONG(next));
    InterlockedExchange(reinterpret_cast<volatile LONG*>(&hdr->read_idx), LONG(next));
  }

  bool ensure_mapping(uint32_t w, uint32_t h) {
    if (view_ && width_ == w && height_ == h) return true;
    close_locked();

    if (check_registry_ && !logged_status_) {
      logged_status_ = true;
      std::cout << "VIRTUAL_CAM status=" << (is_obs_virtual_cam_installed() ? "ready" : "missing") << '\n';
    }

    const uint32_t frame_bytes = kObsFrameHeaderSize + w * h * 3u / 2u;
    const uint32_t slot_stride = align32(frame_bytes);
    const uint32_t first_offset = align32(uint32_t(sizeof(ObsQueueHeader)));
    const uint32_t total_size = first_offset + slot_stride * 3u;

    // Grant read/map access from non-admin desktop apps when host runs elevated or as SYSTEM.
    SECURITY_DESCRIPTOR sd{};
    SECURITY_ATTRIBUTES sa{sizeof(SECURITY_ATTRIBUTES), nullptr, FALSE};
    SECURITY_ATTRIBUTES* sa_ptr = nullptr;
    if (InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION) &&
        SetSecurityDescriptorDacl(&sd, TRUE, nullptr, FALSE)) {
      sa.lpSecurityDescriptor = &sd;
      sa_ptr = &sa;
    }

    mapping_ = CreateFileMappingW(INVALID_HANDLE_VALUE, sa_ptr, PAGE_READWRITE, 0, total_size, mapping_name_.c_str());
    if (!mapping_) return false;
    const DWORD create_err = GetLastError();
    view_ = static_cast<uint8_t*>(MapViewOfFile(mapping_, FILE_MAP_ALL_ACCESS, 0, 0, total_size));
    if (!view_) {
      CloseHandle(mapping_);
      mapping_ = nullptr;
      return false;
    }
    if (create_err == ERROR_ALREADY_EXISTS) {
      const auto existing_state = reinterpret_cast<const ObsQueueHeader*>(view_)->state;
      if (existing_state == kObsQueueStateReady || existing_state == kObsQueueStateStarting) {
        UnmapViewOfFile(view_);
        view_ = nullptr;
        CloseHandle(mapping_);
        mapping_ = nullptr;
        if (!logged_busy_) {
          logged_busy_ = true;
          std::cout << "VIRTUAL_CAM status=busy_by_obs\n";
        }
        return false;
      }
    }
    logged_busy_ = false;

    std::memset(view_, 0, first_offset);
    auto* hdr = reinterpret_cast<ObsQueueHeader*>(view_);
    hdr->write_idx = 0;
    hdr->read_idx = 0;
    hdr->type = 0;
    hdr->cx = w;
    hdr->cy = h;
    hdr->interval = 333333;  // 30 fps
    for (uint32_t i = 0; i < 3; ++i) hdr->offsets[i] = first_offset + i * slot_stride;
    MemoryBarrier();
    InterlockedExchange(reinterpret_cast<volatile LONG*>(&hdr->state), LONG(kObsQueueStateStarting));

    width_ = w;
    height_ = h;
    return true;
  }

  void close_locked() {
    if (view_) {
      auto* hdr = reinterpret_cast<ObsQueueHeader*>(view_);
      InterlockedExchange(reinterpret_cast<volatile LONG*>(&hdr->state), LONG(kObsQueueStateStopping));
      UnmapViewOfFile(view_);
      view_ = nullptr;
    }
    if (mapping_) {
      CloseHandle(mapping_);
      mapping_ = nullptr;
    }
    width_ = 0;
    height_ = 0;
  }

  std::wstring mapping_name_;
  bool check_registry_;
  uint32_t fixed_w_;
  uint32_t fixed_h_;
  bool logged_status_ = false;
  bool logged_busy_ = false;
  bool active_ = false;
  std::chrono::steady_clock::time_point last_frame_at_{};
  std::mutex mutex_;
  HANDLE mapping_ = nullptr;
  uint8_t* view_ = nullptr;
  uint32_t width_ = 0;
  uint32_t height_ = 0;
};

}  // namespace rdpplus::host
