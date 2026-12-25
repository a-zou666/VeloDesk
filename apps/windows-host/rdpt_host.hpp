#pragma once
// RDPT video path of the host (docs/自研传输层设计.md): while it runs, NVENC (or Media Foundation H.264
// fallback where NVENC is absent) encodes the desktop and its frames go over rdpplus/rdpt/udp_link.hpp
// with Reed-Solomon protection instead of WebRTC RTP. The client asks for it on the "rdpplus-rdpt-v1"
// channel. Strict viewers must explicitly request WebRTC video before it can resume.
#include "rdpplus/rdpt/udp_link.hpp"
#include "rdpplus/rdpt/rate.hpp"
#include "rdpplus/rdpt/sender.hpp"
#include "rdpplus/rdpt/control.hpp"
#include "rdpplus/path_policy.hpp"
#include "mf_encoder.hpp"
#include "api/video/video_sink_interface.h"
#include "api/video/video_source_interface.h"
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string_view>
#include <thread>
#include <utility>

namespace {
namespace rdpt_host_detail {
class LocalLogWriter {
 public:
  LocalLogWriter() : worker_([this] { run(); }) { worker_.detach(); }

  void enqueue(const std::string& message) noexcept {
    try {
      const auto now = std::chrono::system_clock::now();
      const std::time_t time = std::chrono::system_clock::to_time_t(now);
      std::tm local{};
      if (localtime_s(&local, &time) != 0) return;
      const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
      std::ostringstream day, line;
      day << std::put_time(&local, "%Y%m%d");
      line << std::put_time(&local, "%H:%M:%S") << '.' << std::setw(3) << std::setfill('0') << millis << ' ' << message << '\n';
      std::unique_lock lock(mutex_, std::try_to_lock);
      if (!lock.owns_lock() || queue_.size() >= 512) return;
      queue_.emplace_back(day.str(), line.str());
      lock.unlock();
      cv_.notify_one();
    } catch (...) {
      // Logging is best effort and must never affect the encoder.
    }
  }

 private:
  static std::filesystem::path log_directory() {
    const wchar_t* local_app_data = _wgetenv(L"LOCALAPPDATA");
    return local_app_data && *local_app_data ? std::filesystem::path(local_app_data) / L"VeloDesk" / L"logs"
                                             : std::filesystem::current_path() / L"logs";
  }

  void cleanup_old_logs(const std::filesystem::path& directory) {
    std::error_code ec;
    const std::time_t now = std::time(nullptr);
    std::tm local{};
    if (localtime_s(&local, &now) != 0) return;
    local.tm_mday -= 7;
    local.tm_isdst = -1;
    if (std::mktime(&local) == std::time_t(-1)) return;
    std::wostringstream cutoff;
    cutoff << std::put_time(&local, L"%Y%m%d");
    for (std::filesystem::directory_iterator it(directory, ec), end; !ec && it != end; it.increment(ec)) {
      const auto name = it->path().filename().wstring();
      if (name.size() != 17 || name.compare(0, 5, L"host-") != 0 || name.compare(13, 4, L".log") != 0) continue;
      if (!std::all_of(name.begin() + 5, name.begin() + 13, [](wchar_t c) { return c >= L'0' && c <= L'9'; })) continue;
      if (name.substr(5, 8) < cutoff.str()) { std::filesystem::remove(it->path(), ec); ec.clear(); }
    }
  }

  void run() noexcept {
    for (;;) {
      std::pair<std::string, std::string> item;
      {
        std::unique_lock lock(mutex_);
        cv_.wait(lock, [this] { return !queue_.empty(); });
        item = std::move(queue_.front());
        queue_.pop_front();
      }
      try {
        std::error_code ec;
        const auto directory = log_directory();
        std::filesystem::create_directories(directory, ec);
        if (ec) continue;
        if (item.first != last_cleanup_day_) { cleanup_old_logs(directory); last_cleanup_day_ = item.first; }
        const auto file = directory / (L"host-" + std::wstring(item.first.begin(), item.first.end()) + L".log");
        const auto size = std::filesystem::exists(file, ec) ? std::filesystem::file_size(file, ec) : 0;
        if (ec || size + item.second.size() > (4u << 20)) continue;
        std::ofstream out(file, std::ios::binary | std::ios::app);
        if (out) out.write(item.second.data(), std::streamsize(item.second.size()));
      } catch (...) {
        // Filesystem and stream errors are intentionally ignored.
      }
    }
  }

  std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<std::pair<std::string, std::string>> queue_;
  std::string last_cleanup_day_;
  std::thread worker_;
};

inline void write_local_log(const std::string& message) noexcept {
  // Process lifetime: a blocked disk must not make encoder shutdown wait for this worker.
  static LocalLogWriter* writer = []() noexcept {
    try { return new LocalLogWriter(); }
    catch (...) { return static_cast<LocalLogWriter*>(nullptr); }
  }();
  if (writer) writer->enqueue(message);
}

struct ResolutionFloor {
  int width = 1280;
  int height = 800;
};

struct AdaptedResolution {
  int first;
  int second;
  int floor_width;
  int floor_height;
  bool at_floor;
};

inline std::pair<int, int> fit_even_resolution(int width, int height, int max_width, int max_height) {
  if (width < 2 || height < 2) return {width, height};
  const double scale = std::min({1.0, max_width > 0 ? double(max_width) / width : 1.0,
                                 max_height > 0 ? double(max_height) / height : 1.0});
  return {std::max(2, int(width * scale) & ~1), std::max(2, int(height * scale) & ~1)};
}

inline std::pair<int, int> resolution_floor_for_source(int width, int height, ResolutionFloor configured_floor = {}) {
  if (width < 2 || height < 2) return {width, height};
  const int floor_bound_width = width < height ? configured_floor.height : configured_floor.width;
  const int floor_bound_height = width < height ? configured_floor.width : configured_floor.height;
  const double scale = std::min({1.0, double(floor_bound_width) / width, double(floor_bound_height) / height});
  auto even_ceil = [](double value) { return std::max(2, int(std::ceil(value / 2.0)) * 2); };
  const int source_even_width = std::max(2, width & ~1);
  const int source_even_height = std::max(2, height & ~1);
  return {std::min(source_even_width, even_ceil(double(width) * scale)),
          std::min(source_even_height, even_ceil(double(height) * scale))};
}

inline std::pair<int, int> quantize_emergency_resolution(int width, int height, int source_width, int source_height) {
  if (width < 2 || height < 2 || source_width < 2 || source_height < 2) return {width, height};
  const auto source = fit_even_resolution(source_width, source_height, source_width, source_height);
  const double source_long = std::max(source.first, source.second);
  const double desired_long = std::min(source_long, double(std::max(width, height)));
  constexpr int tiers[] = {1280, 960, 800, 640};
  double snapped_long = source_long;
  bool tier_found = false;
  for (const int tier : tiers) {
    if (tier <= desired_long) { snapped_long = std::min(source_long, double(tier)); tier_found = true; break; }
  }
  if (!tier_found) snapped_long = std::min(source_long, desired_long);
  const auto floor = resolution_floor_for_source(source.first, source.second, ResolutionFloor{640, 400});
  const double scale = std::min(1.0, snapped_long / source_long);
  const int out_width = std::clamp(int(double(source.first) * scale) & ~1, floor.first, source.first);
  const int out_height = std::clamp(int(double(source.second) * scale) & ~1, floor.second, source.second);
  return {out_width, out_height};
}

template <typename SizeAtLevel>
inline int maximum_scale_level_at_resolution_floor(int source_width, int source_height, ResolutionFloor configured_floor,
                                                    int max_width, int max_height, int level_count,
                                                    SizeAtLevel size_at_level) {
  const auto source = fit_even_resolution(source_width, source_height, max_width, max_height);
  const auto floor = resolution_floor_for_source(source.first, source.second, configured_floor);
  int maximum_level = 0;
  for (int level = 1; level < level_count; ++level) {
    const auto candidate = size_at_level(level);
    const auto fitted = fit_even_resolution(candidate.first, candidate.second, max_width, max_height);
    if (fitted.first < floor.first || fitted.second < floor.second) break;
    maximum_level = level;
  }
  return maximum_level;
}

inline std::optional<ResolutionFloor> parse_resolution_floor(std::string_view value) {
  const size_t separator = value.find_first_of("xX");
  if (separator == std::string_view::npos || separator == 0 || separator + 1 >= value.size() ||
      value.find_first_of("xX", separator + 1) != std::string_view::npos) return std::nullopt;
  int width = 0, height = 0;
  const auto width_parse = std::from_chars(value.data(), value.data() + separator, width);
  const auto height_parse = std::from_chars(value.data() + separator + 1, value.data() + value.size(), height);
  if (width_parse.ec != std::errc{} || width_parse.ptr != value.data() + separator ||
      height_parse.ec != std::errc{} || height_parse.ptr != value.data() + value.size() ||
      width < 2 || height < 2 || width > 16384 || height > 16384) return std::nullopt;
  // Encoders require even dimensions. Round odd configured minimums upward so
  // normalization never silently weakens the requested floor.
  if (width & 1) ++width;
  if (height & 1) ++height;
  return ResolutionFloor{width, height};
}

inline AdaptedResolution adapt_resolution(int width, int height, uint32_t bitrate_bps, int fps, double clarity_bpp,
                                          ResolutionFloor configured_floor = {}) {
  if (width < 2 || height < 2 || fps < 1 || clarity_bpp <= 0.0)
    return {width, height, width, height, false};
  // 4:2:0 encoder inputs must be even. Keep this invariant on the healthy path
  // too, and base the budget on the dimensions the encoder can actually use.
  width = std::max(2, width & ~1);
  height = std::max(2, height & ~1);
  const double pixel_budget = double(bitrate_bps) / (clarity_bpp * fps);
  const double pixels = double(width) * height;

  // Fit the source inside a configurable bounding box while preserving its
  // aspect ratio. This gives 1280x720 for 16:9, 1280x800 for 16:10, and avoids
  // upscaling sources that are already below the configured floor.
  const auto [floor_width, floor_height] = resolution_floor_for_source(width, height, configured_floor);
  if (pixel_budget >= pixels) return {width, height, floor_width, floor_height, false};
  const double floor_pixels = double(floor_width) * floor_height;
  if (pixel_budget <= floor_pixels) return {floor_width, floor_height, floor_width, floor_height, true};

  const double scale = std::sqrt(pixel_budget / pixels);
  int scaled_width = std::max(floor_width, std::max(2, int(double(width) * scale) & ~1));
  int scaled_height = std::max(floor_height, std::max(2, int(double(height) * scale) & ~1));
  scaled_width = std::min(width, scaled_width);
  scaled_height = std::min(height, scaled_height);
  const bool at_floor = scaled_width == floor_width && scaled_height == floor_height;
  return {scaled_width, scaled_height, floor_width, floor_height, at_floor};
}

inline double clarity_bpp_for_queue(double clarity_bpp, uint16_t queue_ms) {
  const double queue_factor = 1.0 + std::clamp((double(queue_ms) - 40.0) / 120.0, 0.0, 3.0);
  return clarity_bpp * queue_factor;
}

inline bool should_refine_static(int qp, size_t frame_bytes, uint32_t target_bps, int fps) {
  const size_t budget = size_t(std::max<uint64_t>(12000ULL, uint64_t(target_bps) /
      (8ULL * uint64_t(std::max(1, fps))) * 5ULL / 2ULL));
  return qp >= 28 || frame_bytes > budget;
}
inline int64_t resolution_hold_us(bool severe, bool reducing, uint16_t queue_ms) {
  return severe ? 500000 : reducing ? 1200000 : (queue_ms < 25 ? 1500000 : 2500000);
}

// Drop at capture time, before a skipped frame can become a codec reference.
// A fixed byte floor is misleading at low rates (16 KB costs 512 ms at 250 kbps).
class FrameAdmission {
 public:
  enum class Decision { encode, wait, resync };
  static int64_t delay_us(size_t bytes, uint32_t bps) {
    return int64_t(bytes) * 8000000 / std::max(1u, bps);
  }
  Decision check(int64_t now, int64_t delay, int fps) {
    expire(now);
    observe_queue(now, observed_queue_bytes_);
    const int64_t previous_delay = last_delay_;
    const bool delay_decreased = previous_delay >= 0 && delay < previous_delay;
    if (delay_decreased) last_delay_progress_us_ = now;
    last_delay_ = delay;
    const auto limit = std::clamp(1000000 / std::max(1, fps), 68000, 90000);
    if (delay <= limit) {
      blocked_since_ = -1;
      return Decision::encode;
    }
    if (blocked_since_ < 0) blocked_since_ = now;
    // Leave a progressing IDR or recovery frame alone. A rate collapse can strand
    // more than a second of stale video, beyond even the extended first-frame deadline.
    const bool key_active = keyframe_since_ >= 0 && now < keyframe_deadline_us_ && now - keyframe_since_ < 1500000;
    const bool rec_active = recovery_since_ >= 0 && now < recovery_deadline_us_ && now - recovery_since_ < 1500000;
    const bool key_in_flight = key_active || rec_active;
    const int64_t active_since = (key_active && rec_active)
        ? std::max(keyframe_since_, recovery_since_)
        : (key_active ? keyframe_since_ : recovery_since_);
    const bool progressing = key_in_flight && last_progress_us_ >= active_since && now - last_progress_us_ < 250000;
    const bool delay_progressing = delay_decreased && last_delay_progress_us_ == now &&
                                   (previous_delay < 1500000 || delay <= previous_delay - 20000);
    if (now - blocked_since_ > 250000 && !delay_progressing && !progressing &&
        !key_in_flight &&
        now - last_reset_ >= 1500000 && now - blocked_since_ + delay > 1000000) {
      last_reset_ = now;
      blocked_since_ = -1;
      return Decision::resync;
    }
    return Decision::wait;
  }
  void keyframe_queued(int64_t now, size_t queued_bytes, int64_t guard_duration_us = 1500000) {
    keyframe_since_ = now;
    keyframe_deadline_us_ = now + std::clamp<int64_t>(guard_duration_us, 0, 1500000);
    recovery_since_ = -1;
    recovery_deadline_us_ = -1;
    last_progress_us_ = now;
    last_queue_bytes_ = queued_bytes;
    observed_queue_bytes_ = queued_bytes;
  }
  void recovery_queued(int64_t now, size_t queued_bytes, int64_t guard_duration_us = 1500000) {
    expire(now);
    recovery_since_ = now;
    recovery_deadline_us_ = now + std::clamp<int64_t>(guard_duration_us, 0, 1500000);
    last_progress_us_ = now;
    last_queue_bytes_ = queued_bytes;
    observed_queue_bytes_ = queued_bytes;
  }
  void record_idr_size(size_t bytes) {
    if (bytes == 0) return;
    idr_ema_bytes_ = idr_ema_bytes_ == 0.0 ? double(bytes) : idr_ema_bytes_ * 0.65 + double(bytes) * 0.35;
    last_idr_bytes_ = bytes;
  }
  void record_rfi_size(size_t bytes) {
    if (bytes == 0) return;
    rfi_ema_bytes_ = rfi_ema_bytes_ == 0.0 ? double(bytes) : rfi_ema_bytes_ * 0.65 + double(bytes) * 0.35;
    last_rfi_bytes_ = bytes;
  }
  size_t estimated_idr_bytes(int target_w = 0, int target_h = 0, int cur_w = 0, int cur_h = 0) const {
    size_t base = idr_ema_bytes_ > 0.0 ? size_t(idr_ema_bytes_) : last_idr_bytes_;
    if (base == 0 && target_w > 0 && target_h > 0) {
      base = std::max<size_t>(12000, size_t(double(target_w) * double(target_h) * 0.0225));
    }
    if (base > 0 && target_w > 0 && target_h > 0 && cur_w > 0 && cur_h > 0) {
      const double cur_px = double(cur_w) * double(cur_h);
      const double tgt_px = double(target_w) * double(target_h);
      if (tgt_px > cur_px) {
        base = size_t(double(base) * std::pow(tgt_px / std::max(1.0, cur_px), 0.8));
      }
    }
    return base;
  }
  size_t estimated_rfi_bytes() const {
    return rfi_ema_bytes_ > 0.0 ? size_t(rfi_ema_bytes_) : last_rfi_bytes_;
  }
  int64_t estimated_idr_serialization_us(uint32_t pacing_bps, int target_w = 0, int target_h = 0,
                                         int cur_w = 0, int cur_h = 0) const {
    return delay_us(estimated_idr_bytes(target_w, target_h, cur_w, cur_h), pacing_bps);
  }
  int64_t estimated_rfi_serialization_us(uint32_t pacing_bps) const {
    const size_t est = estimated_rfi_bytes();
    return est > 0 ? delay_us(est, pacing_bps) : 0;
  }
  bool allow_upscale(uint32_t pacing_bps, size_t queued_bytes, int target_w, int target_h,
                     int cur_w, int cur_h, int64_t max_idr_stall_us = 250000,
                     int64_t max_debt_us = 40000) const {
    const int64_t debt = delay_us(queued_bytes, pacing_bps);
    if (debt > max_debt_us) return false;
    return debt + estimated_idr_serialization_us(pacing_bps, target_w, target_h, cur_w, cur_h) <= max_idr_stall_us;
  }
  bool recovery_in_flight(int64_t now, int64_t max_window_us = 1500000) const {
    const bool key_active = keyframe_since_ >= 0 && now < keyframe_deadline_us_ && now - keyframe_since_ < max_window_us;
    const bool rec_active = recovery_since_ >= 0 && now < recovery_deadline_us_ && now - recovery_since_ < max_window_us;
    return (key_active || rec_active) && observed_queue_bytes_ > 0;
  }
  void queue_progress(int64_t now, size_t queued_bytes) {
    observed_queue_bytes_ = queued_bytes;
    expire(now);
    observe_queue(now, queued_bytes);
    if (queued_bytes == 0) {
      keyframe_since_ = -1;
      keyframe_deadline_us_ = -1;
      recovery_since_ = -1;
      recovery_deadline_us_ = -1;
    }
  }
 private:
  void expire(int64_t now) {
    if (keyframe_since_ >= 0 && now >= keyframe_deadline_us_) {
      keyframe_since_ = -1;
      keyframe_deadline_us_ = -1;
    }
    if (recovery_since_ >= 0 && now >= recovery_deadline_us_) {
      recovery_since_ = -1;
      recovery_deadline_us_ = -1;
    }
  }
  void observe_queue(int64_t now, size_t bytes) {
    if ((keyframe_since_ >= 0 || recovery_since_ >= 0) && bytes < last_queue_bytes_) last_progress_us_ = now;
    last_queue_bytes_ = bytes;
  }
  int64_t blocked_since_ = -1, last_reset_ = -1500000;
  int64_t last_delay_ = -1, last_delay_progress_us_ = -1;
  int64_t keyframe_since_ = -1, keyframe_deadline_us_ = -1;
  int64_t recovery_since_ = -1, recovery_deadline_us_ = -1, last_progress_us_ = -1;
  size_t last_queue_bytes_ = 0, observed_queue_bytes_ = 0;
  double idr_ema_bytes_ = 0.0, rfi_ema_bytes_ = 0.0;
  size_t last_idr_bytes_ = 0, last_rfi_bytes_ = 0;
};

// The GPU capturer retains an immutable texture for repeated frames. CPU
// capture allocates a fresh I420 buffer, so compare every visible sample, even
// chroma. Sparse hashes miss small caret, cursor and single-character changes.
class IdleDesktop {
 public:
  using Buffer = webrtc::VideoFrameBuffer;
  bool skip(const webrtc::scoped_refptr<Buffer>& buffer, int64_t now) const {
    return last_ && now - changed_ >= 300000 && now - sent_ < 500000 && same(*last_, *buffer);
  }
  bool accepted(const webrtc::scoped_refptr<Buffer>& buffer, int64_t now) {
    const bool changed = !last_ || !same(*last_, *buffer);
    if (changed) changed_ = now;
    last_ = buffer;
    sent_ = now;
    return changed;
  }
 private:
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
  webrtc::scoped_refptr<Buffer> last_;
  int64_t sent_ = 0, changed_ = 0;
};

}  // namespace rdpt_host_detail
}  // namespace

// The room's TURN credentials and the relay entries the client sent (rdpplus/rdpt/relay.hpp).
struct RdptRelaySetup {
  std::vector<rdpplus::rdpt::Candidate> relays;
  std::string username, password;
};

class RdptHost : public webrtc::VideoSinkInterface<webrtc::VideoFrame>, public webrtc::EncodedImageCallback {
 public:
  RdptHost(const rdpplus::rdpt::Offer& offer, webrtc::VideoSourceInterface<webrtc::VideoFrame>* source, int fps,
           uint32_t start_bps, uint32_t max_bps, RdptRelaySetup relay,
           std::shared_ptr<CapturePlanState> capture_plan = nullptr,
           int session_width = 0, int session_height = 0)
      : offer_(offer), source_(source), fps_(std::max(1, fps)), relay_(std::move(relay)),
        capture_plan_(std::move(capture_plan)),
        session_source_width_(session_width > 1 ? (session_width & ~1) : 0),
        session_source_height_(session_height > 1 ? (session_height & ~1) : 0),
        link_(offer.key, rdpplus::rdpt::to_client, rdpplus::rdpt::to_host), sender_(offer.session),
        rate_(start_bps, std::min<uint32_t>(250000, max_bps), max_bps), max_bps_(max_bps), created_us_(rdpplus::rdpt::link_now_us()) {
    const char* pref = std::getenv("RDPPLUS_RDPT_ENCODER");
    force_mf_ = pref && (std::string(pref) == "mf" || std::string(pref) == "software");
    use_nvenc_ = !force_mf_ && NvEncoder::available();
    const char* floor_pref = std::getenv("RDPPLUS_RDPT_MIN_RESOLUTION");
    if (floor_pref && *floor_pref) {
      if (auto parsed = rdpt_host_detail::parse_resolution_floor(floor_pref)) {
        min_resolution_ = *parsed;
        has_env_min_resolution_ = true;
        std::ostringstream line;
        line << "RDPT_CONFIG min_resolution=" << min_resolution_.width << 'x' << min_resolution_.height;
        rdpt_host_detail::write_local_log(line.str());
      } else {
        rdpt_host_detail::write_local_log("ANOMALY_INVALID_MIN_RESOLUTION format=WIDTHxHEIGHT using=1280x800");
      }
    }
    sender_.set_rfi_enabled(offer_.rfi && use_nvenc_);
  }
  void set_lock_resolution(bool locked) {
    if (!has_env_min_resolution_) lock_resolution_ = locked;
  }
  ~RdptHost() override { stop(); }

  // Bind only the authenticated server relay before video starts.
  bool open() {
    if(relay_.relays.empty()||relay_.username.empty()||relay_.password.empty())return false;
    if (!link_.open([this](const uint8_t* p, size_t n) { on_packet(p, n); })) return false;
    if(!link_.set_relay(relay_.relays, offer_.relay_token, rdpplus::rdpt::relay_host, relay_.username, relay_.password)){link_.stop();return false;}
    running_ = true;
    rdpplus::rdpt::Answer ans;
    ans.rfi = offer_.rfi && use_nvenc_;
    ans.prio = offer_.prio;
    ans.t1 = offer_.t1;
    ans.deliv = offer_.deliv;
    ans.swfec = offer_.swfec;
    ans.hevc = offer_.hevc && use_nvenc_ && NvEncoder::available() && NvEncoder::hevc_available();
    negotiated_ = ans;
    link_.set_v2_options(ans.prio, ans.swfec);
    {std::lock_guard lock(mutex_);answer_=rdpplus::rdpt::encode_answer(ans);}
    std::cout<<"RDPT_RELAY_CONFIG entries="<<relay_.relays.size()<<'\n';
    encoder_thread_ = std::thread([this] { encode_loop(); });
    return true;
  }
  std::optional<std::string> take_answer() { std::lock_guard lock(mutex_); auto a = std::move(answer_); answer_.reset(); return a; }
  std::optional<std::string> take_control() { std::lock_guard lock(mutex_); auto c = std::move(control_out_); control_out_.reset(); return c; }
  bool locked() const { return link_.locked(); }
  // Diagnostics expose the relay family without revealing addresses.
  std::string peer() const { return link_.path_kind(); }
  bool relayed() const { return link_.relayed(); }
  rdpplus::rdpt::UdpLink& link() { return link_; }
  void start() {
    if (streaming_.exchange(true)) return;
    force_key_ = true;
    link_.set_pacing_bps(current_rate());
    source_->AddOrUpdateSink(this, webrtc::VideoSinkWants());
    std::cout << "RDPT_STREAM start path=" << peer() << " rtt_ms=" << int(link_.rtt_ms()) << " rate_kbps=" << current_rate() / 1000 << '\n';
  }
  bool streaming() const { return streaming_; }
  uint32_t rate_bps() { return current_rate(); }
  std::string rate_state() { std::lock_guard lock(sender_mutex_); return rate_.state(); }
  bool failed() const { return failed_; }
  bool software_fallback() const { return mf_hw_fallback_.load(); }
  // Relay startup has an 8 s deadline. Once streaming, keep the same relay during
  // short interruptions and end the session after 20 s without authenticated traffic.
  bool dead() const {
    const int64_t now = rdpplus::rdpt::link_now_us(), heard = link_.last_heard_us();
    if (!link_.locked()) return now - created_us_ > 8000000;
    return streaming_ && heard && now - heard > 20000000;
  }
  void stop() {
    if (capture_plan_) capture_plan_->clear();
    if (streaming_.exchange(false)) source_->RemoveSink(this);
    if (!running_.exchange(false)) { link_.stop(); return; }
    cv_.notify_all();
    link_.stop();
    if (encoder_thread_.joinable()) encoder_thread_.join();
  }

  void OnFrame(const webrtc::VideoFrame& frame) override {
    std::lock_guard lock(frame_mutex_);
    pending_ = frame;
    cv_.notify_one();
  }
  Result OnEncodedImage(const webrtc::EncodedImage& image, const webrtc::CodecSpecificInfo*) override {
    last_qp_.store(image.qp_);
    last_encoded_bytes_.store(image.size());
    last_encode_us_.store(rdpplus::rdpt::link_now_us());
    const bool key = image._frameType == webrtc::VideoFrameType::kVideoFrameKey;
    const bool had_recovery = next_frame_recovery_.exchange(false);
    const bool recovery = !key && had_recovery;
    const uint32_t fid = frame_id_++;
    if (nvenc_) nvenc_->tag_encoded_frame(fid, key);
    const uint8_t codec_byte = negotiated_.hevc && nvenc_ && nvenc_->is_hevc() ? 1 : 0;
    const bool gdr = nvenc_ ? nvenc_->last_frame_gdr() : false;
    const bool droppable = !key && !recovery && !gdr && negotiated_.t1 && nvenc_ ? nvenc_->last_frame_droppable() : false;
    auto payload = rdpplus::rdpt::video_payload(uint16_t(image._encodedWidth), uint16_t(image._encodedHeight), key, image.data(), image.size(), codec_byte);
    {
      std::lock_guard lock(sender_mutex_);
      const auto now = rdpplus::rdpt::link_now_us();
      auto packets = sender_.on_frame(now, fid, std::move(payload), key, recovery, droppable, gdr);
      if (packets.empty()) {
        rdpt_host_detail::write_local_log("RDPT_ENCODER invalid_frame_bytes=" + std::to_string(image.size()));
        return Result(Result::ERROR_SEND_FAILED);
      }
      link_.queue(std::move(packets), false);
      if (key) {
        std::lock_guard admission_lock(admission_mutex_);
        admission_.record_idr_size(image.size());
        // Don't restart an IDR while its tail is queued or its acknowledgement is in flight.
        const auto wait = rdpt_host_detail::FrameAdmission::delay_us(link_.queued_bytes(), rate_.rate());
        const int64_t guard_us = std::clamp<int64_t>(wait + int64_t(link_.rtt_ms() * 1000) + 50000, 400000, 1500000);
        admission_.keyframe_queued(now, link_.queued_bytes(), guard_us);
        key_guard_until_us_ = now + guard_us;
        recovery_guard_until_us_ = 0;
      } else if (recovery) {
        std::lock_guard admission_lock(admission_mutex_);
        admission_.record_rfi_size(image.size());
        const auto wait = rdpt_host_detail::FrameAdmission::delay_us(link_.queued_bytes(), rate_.rate());
        const int64_t guard_us = std::clamp<int64_t>(wait + int64_t(link_.rtt_ms() * 1000) + 50000, 200000, 1200000);
        admission_.recovery_queued(now, link_.queued_bytes(), guard_us);
        recovery_guard_until_us_ = now + guard_us;
      }
    }
    frames_ += 1; keyframes_ += key ? 1 : 0;
    return Result(Result::OK);
  }

 private:
  void on_packet(const uint8_t* p, size_t n) {
    auto fb = rdpplus::rdpt::decode_feedback(p, n);
    if (!fb || fb->session != offer_.session) return;
    const int64_t now = rdpplus::rdpt::link_now_us();
    double loss = 0;
    bool log_high_loss = false, log_queue_spike = false;
    {
      std::lock_guard lock(sender_mutex_);
      if (feedback_seq_ && int32_t(fb->seq - *feedback_seq_) <= 0) return;
      feedback_seq_ = fb->seq;
      const double rtt = link_.rtt_ms();
      if (rtt > 0) { sender_.set_rtt_ms(rtt); rate_.on_rtt(rtt); }
      sender_.set_send_budget(rate_.rate(), link_.queued_bytes());
      auto repairs = sender_.on_feedback(now, *fb);
      // Feedback carries the receiver's current dependency state. Once it has
      // decoded a replacement frame, outstanding repeated requests are stale.
      receiver_needs_key_ = fb->key_request;
      receiver_needs_rfi_ = fb->ref_invalid && fb->has_ack;
      if (fb->has_ack) { last_ack_frame_.store(fb->ack_frame); has_ack_.store(true); }
      const bool fresh_delivery = fb->received != 0 || fb->lost != 0;
      // Each feedback resets the receiver's byte counter. Include idle slices
      // even when the separate loss window has not settled any packets yet.
      const uint32_t delivered_bps = (fb->has_delivery && fb->delivery_window_ms > 0)
          ? rate_.observe_delivered_window(now, fb->delivered_bytes, fb->delivery_window_ms)
          : (fresh_delivery ? 0u : last_delivered_bps_.load());
      if (fresh_delivery || fb->has_delivery) last_delivered_bps_.store(delivered_bps);
      rate_.observe_sent_payload_total(now, link_.payload_sent_bytes());
      rate_.on_feedback(now, fb->delay_ms, sender_.estimator().loss(now), sender_.estimator().raw_loss(now), fresh_delivery, delivered_bps, 0);
      link_.set_swfec_loss(sender_.estimator().loss(now), sender_.estimator().burst());
      loss = sender_.estimator().loss(now);
      if (loss >= 0.15 && (!last_high_loss_log_us_ || now - last_high_loss_log_us_ >= 5000000)) {
        last_high_loss_log_us_ = now;
        log_high_loss = true;
      }
      if (fb->delay_ms >= 100 && (!last_queue_spike_log_us_ || now - last_queue_spike_log_us_ >= 5000000)) {
        last_queue_spike_log_us_ = now;
        log_queue_spike = true;
      }
      if (fresh_delivery) queue_ms_ = fb->delay_ms;
      link_.set_pacing_bps(rate_.rate());
      if (!repairs.empty()) link_.queue(std::move(repairs), true);
      // One IDR per gap however often the receiver repeats its request (rdpplus/keyframe_gate.hpp).
      if (rtt > 0) min_idr_gap_us_.store(std::clamp<int64_t>(int64_t(rtt * 1500), 400000, 1500000));
    }
    if (log_high_loss) rdpt_host_detail::write_local_log("ANOMALY_HIGH_LOSS loss=" + std::to_string(loss));
    if (log_queue_spike) rdpt_host_detail::write_local_log("ANOMALY_QUEUE_SPIKE queue_ms=" + std::to_string(fb->delay_ms));
  }
  void switch_to_software(const char* reason) {
    std::cout << "RDPT_ENCODER fallback=software reason=" << reason << '\n';
    rdpt_host_detail::write_local_log(std::string("ANOMALY_ENCODER_FALLBACK reason=") + reason);
    mf_hw_fallback_ = true;
    mf_ = nullptr;
    encoder_.reset();
    width_ = height_ = encode_errors_ = 0;
    resolution_floor_hit_ = resolution_floor_pressure_ = false;
    force_key_ = true;
  }
  void encode_loop() {
    int64_t next_log = rdpplus::rdpt::link_now_us() + 2000000;
    uint64_t last_sent = 0;
    while (running_) {
      std::optional<webrtc::VideoFrame> frame;
      const auto wait_ms = (mf_ && mf_->is_async()) ? std::chrono::milliseconds(5) : std::chrono::milliseconds(100);
      {
        std::unique_lock lock(frame_mutex_);
        cv_.wait_for(lock, wait_ms, [&] { return !running_ || pending_.has_value(); });
        frame.swap(pending_);
      }
      if (mf_ && running_ && streaming_ && !failed_ && mf_->poll() != WEBRTC_VIDEO_CODEC_OK) {
        if (mf_->is_software()) failed_ = true;
        else switch_to_software("poll_failed");
      }
      const int64_t now = rdpplus::rdpt::link_now_us();
      if (now >= next_log) { log(now, last_sent); next_log = now + 2000000; }
      bool refining = false;
      if (!frame && running_ && streaming_ && !failed_ && encoder_ &&
          refine_remaining_ > 0 && refine_frame_) {
        apply_path_cap(now);
        if (refine_until_us_ > 0 && now >= refine_until_us_) {
          refine_remaining_ = 0;
          refine_until_us_ = 0;
          refine_frame_.reset();
        }
        const auto refine_debt = rdpt_host_detail::FrameAdmission::delay_us(link_.queued_bytes(), current_rate());
        if (refine_remaining_ > 0 && refine_frame_ && now - last_encode_us_.load() >= 90000 &&
            refine_debt <= 20000 && queue_ms_.load() < 20) {
          frame = *refine_frame_;
          --refine_remaining_;
          if (refine_remaining_ <= 0) {
            refine_until_us_ = 0;
            refine_frame_.reset();
          }
          refining = true;
        }
      }
      if (!running_ || !frame || !streaming_ || failed_) continue;
      apply_path_cap(now);
      const int w = frame->width(), h = frame->height();
      const bool plan_live = plan_published_ || (capture_plan_ && capture_plan_->active());
      // Preserve the logical session resolution while CapturePlan downscales frames on the GPU.
      if (session_source_width_ == 0 || session_source_height_ == 0 ||
          (!plan_live && (w != session_source_width_ || h != session_source_height_)) ||
          w > session_source_width_ || h > session_source_height_) {
        session_source_width_ = w & ~1;
        session_source_height_ = h & ~1;
      }
      const int base_w = session_source_width_ > 1 ? session_source_width_ : w;
      const int base_h = session_source_height_ > 1 ? session_source_height_ : h;
      const uint32_t target = encoder_rate(now);
      std::string rate_state_now;
      bool rate_provisional;
      const bool rate_probing_up = [&] {
        std::lock_guard lock(sender_mutex_);
        rate_state_now = rate_.state();
        rate_provisional = rate_.policer_probe_active();
        return rate_.policer_probe_up();
      }();
      const bool low_rate_floor = !lock_resolution_ && target < 1100000u && (base_w * int64_t(base_h) > 900000);
      // Ordinary probes must settle before rebuilding the encoder. At the 10 FPS
      // bitrate floor, a large source already needs emergency scaling to drain.
      // When the user locked a fixed-resolution quality tier, never downscale below it.
      if (!lock_resolution_ && ((!rate_provisional && rate_state_now == "policer_cap") ||
          (low_rate_floor && (!rate_provisional || target < 800000u)))) {
        if (!policer_scale_since_us_) policer_scale_since_us_ = now;
      } else {
        policer_scale_since_us_ = 0;
      }
      const bool policer_scale_active = !lock_resolution_ && policer_scale_since_us_ && now - policer_scale_since_us_ >= 400000;
      if (target < 1200000 && !rate_provisional) {
        dip_min_rate_bps_ = dip_min_rate_bps_ ? std::min(dip_min_rate_bps_, target) : target;
      }
      if (target < 800000 && (!last_low_rate_log_us_ || now - last_low_rate_log_us_ >= 5000000)) {
        last_low_rate_log_us_ = now;
        rdpt_host_detail::write_local_log("ANOMALY_LOW_RATE target_bps=" + std::to_string(target));
      }
      // Clarity-first degradation: lower FPS before starving per-frame bits into mosaic.
      const double clarity_bpp = (negotiated_.hevc && nvenc_ && nvenc_->is_hevc()) ? 0.017 : 0.028;
      int max_fps = use_nvenc_ ? fps_ : std::min(fps_, mf_hw_fallback_.load() ? 30 : 60);
      if (policer_scale_active) max_fps = std::min(max_fps, 30);
      if (mf_ && mf_->is_software()) max_fps = std::min(max_fps, mf_->recommended_fps_cap());
      int enc_w = base_w, enc_h = base_h;
      if (mf_hw_fallback_.load() && (enc_w > 1280 || enc_h > 720)) {
        const double s = std::min(1280.0 / enc_w, 720.0 / enc_h);
        enc_w = std::max(2, int(enc_w * s) & ~1);
        enc_h = std::max(2, int(enc_h * s) & ~1);
      }
      // Continuous motion: prefer higher smooth FPS by allowing resolution scaling down to floor.
      const bool motion_active = now < motion_active_until_us_;
      const int min_fps = std::min(target < 800000 ? 10 : 15, max_fps);
      const int relay_cap = (fps_ > 60 && queue_ms_.load() < 20 && !policer_scale_active) ? 120 : rdpplus::relay_fps_cap;
      const int fps_cap = relayed_ ? std::min(max_fps, relay_cap) : max_fps;
      const auto active_floor = (lock_resolution_ && !mf_hw_fallback_.load())
          ? rdpt_host_detail::ResolutionFloor{enc_w, enc_h}
          : (policer_scale_active ? rdpt_host_detail::ResolutionFloor{640, 400} : min_resolution_);
      int eff_fps = fps_cap;
      if (enc_w > 0 && enc_h > 0) {
        if (motion_active) {
          const auto floor_preview = rdpt_host_detail::resolution_floor_for_source(
              enc_w, enc_h, active_floor);
          const double floor_pixels = double(floor_preview.first) * double(floor_preview.second);
          eff_fps = std::clamp(int((double(target) * 1.15) / (clarity_bpp * std::max(1.0, floor_pixels))), min_fps, fps_cap);
        } else {
          eff_fps = std::clamp(int(double(target) / (clarity_bpp * double(enc_w) * double(enc_h))), min_fps, fps_cap);
        }
      }
      const int desired_fps = eff_fps;
      // Drop 45 FPS from 60 Hz capture cadence to avoid uneven 16-16-33ms frame judder.
      constexpr int fps_tiers[] = {240, 144, 120, 90, 60, 30, 20, 15, 10};
      eff_fps = min_fps;
      for (const int tier : fps_tiers) {
        if (tier <= fps_cap && tier >= min_fps && desired_fps >= tier) {
          eff_fps = tier;
          break;
        }
      }
      if (applied_fps_ >= min_fps && applied_fps_ <= max_fps &&
          applied_fps_ <= fps_cap) {
        if ((eff_fps > applied_fps_ && desired_fps < applied_fps_ * 1.15) ||
            (eff_fps < applied_fps_ && desired_fps > applied_fps_ * 0.85)) {
          eff_fps = applied_fps_;
        }
      }
      // Once FPS reaches its floor, spend the same frame budget on fewer pixels.
      // Keeping the source resolution here makes each IDR too large for a weak path
      // to assemble before the receiver deadline and adds more frames behind it.
      const double resolution_bpp = rdpt_host_detail::clarity_bpp_for_queue(clarity_bpp, queue_ms_.load());
      auto budget_size = rdpt_host_detail::adapt_resolution(enc_w, enc_h, target, eff_fps, resolution_bpp, active_floor);
      if (policer_scale_active && !lock_resolution_) {
        const auto quantized = rdpt_host_detail::quantize_emergency_resolution(budget_size.first, budget_size.second, enc_w, enc_h);
        budget_size.first = quantized.first; budget_size.second = quantized.second;
        budget_size.at_floor = budget_size.first == budget_size.floor_width && budget_size.second == budget_size.floor_height;
      }
      floor_width_ = budget_size.floor_width;
      floor_height_ = budget_size.floor_height;
      const bool source_changed = source_width_ != enc_w || source_height_ != enc_h;
      source_width_ = enc_w; source_height_ = enc_h;
      if (!source_changed && width_ > 0 && height_ > 0 && (budget_size.first != width_ || budget_size.second != height_)) {
        const double budget_pixels = double(target) / (resolution_bpp * eff_fps);
        const double applied_pixels = double(width_) * height_;
        const double target_pixels = double(budget_size.first) * budget_size.second;
        const bool reducing = target_pixels < applied_pixels;
        if (!reducing && last_upscale_us_ > 0 && now - last_upscale_us_ >= 15000000) upscale_backoff_us_ = 0;
        const bool sustained = reducing ? budget_pixels <= applied_pixels * 0.85
                                        : !rate_provisional && !rate_probing_up && queue_ms_.load() < 25 &&
                                          (budget_pixels >= applied_pixels * 1.35 ||
                                           (budget_size.first == enc_w && budget_size.second == enc_h));
        auto& since = reducing ? resolution_pressure_since_us_ : resolution_recovery_since_us_;
        (reducing ? resolution_recovery_since_us_ : resolution_pressure_since_us_) = 0;
        if (sustained) {
          if (!since) since = now;
          const bool severe = reducing && budget_pixels < applied_pixels * 0.45 && queue_ms_.load() >= 120;
          const int64_t hold_us = policer_scale_active && reducing ? 0 :
              rdpt_host_detail::resolution_hold_us(severe, reducing, queue_ms_.load());
          // Keep pressure latched across pacing skips until the encoder has actually resized.
          const bool tiny_wobble = std::abs(double(budget_size.first) * budget_size.second - applied_pixels) < applied_pixels * 0.10 &&
                                   !(budget_size.first == enc_w && budget_size.second == enc_h);
          // Cooldown blocks another resize; it must never bypass the pressure
          // and recovery guards. Emergency downscaling still reacts immediately.
          const int64_t min_resize_gap_us = reducing ? 2000000 : std::max<int64_t>(2000000, upscale_backoff_us_);
          const bool resize_ready = !last_resize_us_ || now - last_resize_us_ >= min_resize_gap_us;
          const bool emergency_reduce = policer_scale_active && reducing;
          bool upscale_budget_ok = true;
          int64_t deferred_est_idr_ms = 0;
          if (!reducing) {
            const uint32_t pacing_bps = current_rate();
            const size_t queued_now = link_.queued_bytes();
            std::lock_guard admission_lock(admission_mutex_);
            upscale_budget_ok = admission_.allow_upscale(
                pacing_bps, queued_now,
                budget_size.first, budget_size.second, width_, height_);
            if (!upscale_budget_ok) {
              deferred_est_idr_ms = admission_.estimated_idr_serialization_us(
                  pacing_bps, budget_size.first, budget_size.second, width_, height_) / 1000;
            }
          }
          if (!upscale_budget_ok && (!last_upscale_gate_log_us_ || now - last_upscale_gate_log_us_ >= 5000000)) {
            last_upscale_gate_log_us_ = now;
            rdpt_host_detail::write_local_log("ADMISSION_UPSCALE_DEFERRED target=" +
                std::to_string(budget_size.first) + "x" + std::to_string(budget_size.second) +
                " est_idr_ms=" + std::to_string(deferred_est_idr_ms));
          }
          if ((resize_ready || emergency_reduce) && upscale_budget_ok && now - since >= hold_us && !tiny_wobble) { enc_w = budget_size.first; enc_h = budget_size.second; }
          else { enc_w = width_; enc_h = height_; }
        } else {
          since = 0; enc_w = width_; enc_h = height_;
        }
      } else {
        if (!source_changed && last_upscale_us_ > 0 && now - last_upscale_us_ >= 15000000) upscale_backoff_us_ = 0;
        enc_w = budget_size.first; enc_h = budget_size.second;
        resolution_pressure_since_us_ = resolution_recovery_since_us_ = 0;
      }
      // Publish the desired encode size and capture cadence so DesktopSource scales on the GPU
      // without CPU readbacks or fighting WebRTC's ScaleLadder.
      if (capture_plan_) {
        if (!plan_published_ || enc_w != published_plan_w_ || enc_h != published_plan_h_ || eff_fps != published_plan_fps_) {
          const bool size_changed = !plan_published_ || enc_w != published_plan_w_ || enc_h != published_plan_h_;
          published_plan_gen_ = capture_plan_->publish(enc_w, enc_h, eff_fps);
          plan_published_ = true;
          published_plan_w_ = enc_w;
          published_plan_h_ = enc_h;
          published_plan_fps_ = eff_fps;
          if (size_changed) plan_changed_us_ = now;
        }
        const bool plan_failed = published_plan_gen_ != 0 &&
                                 capture_plan_->failed_generation() == published_plan_gen_;
        // While waiting briefly for CapturePlan to deliver an upscaled GPU texture (or after a
        // GPU resize failure for this plan generation), keep the existing smaller frame size
        // rather than reading back and upscaling on the CPU.
        if ((enc_w > w || enc_h > h) &&
            (plan_failed || (encoder_ && width_ == w && height_ == h && now - plan_changed_us_ < 250000))) {
          enc_w = w;
          enc_h = h;
        }
      }
      // Admit at the requested cadence even when source and target fps aren't
      // integer multiples (e.g. 60 -> 20). Never catch up on expired captures.
      if (!refining && eff_fps == applied_fps_ && now + 1500 < next_encode_us_ && !force_key_) continue;
      const auto debt = rdpt_host_detail::FrameAdmission::delay_us(link_.queued_bytes(), current_rate());
      using Admission = rdpt_host_detail::FrameAdmission;
      Admission::Decision decision;
      {
        std::lock_guard admission_lock(admission_mutex_);
        admission_.queue_progress(now, link_.queued_bytes());
        decision = admission_.check(now, debt, eff_fps);
      }
      if (decision == Admission::Decision::wait) {
        ++backpressure_skips_;
        continue;
      }
      if (decision == Admission::Decision::resync) {
        std::lock_guard lock(sender_mutex_);
        sender_.discard_pending_frames();
        link_.clear_queue();
        ++flushes_;
        // Rebuild at the current sustainable size, never at the resolution
        // which just produced a full second of unsendable data.
        if (budget_size.first < enc_w) { enc_w = budget_size.first; enc_h = budget_size.second; }
        force_key_ = true;
        rdpt_host_detail::write_local_log("ANOMALY_CONGESTION_FLUSH debt_ms=" + std::to_string(debt / 1000));
      }
      if (!encoder_ || enc_w != width_ || enc_h != height_) {
        const bool resizing_existing_encoder = encoder_ && width_ > 0 && height_ > 0;
        nvenc_ = nullptr;
        mf_ = nullptr;
        encoder_.reset();
        refine_remaining_ = 0;
        refine_until_us_ = 0;
        refine_frame_.reset();
        webrtc::VideoCodec codec{};
        codec.codecType = webrtc::kVideoCodecH264; codec.width = uint16_t(enc_w); codec.height = uint16_t(enc_h);
        codec.maxFramerate = uint32_t(fps_cap); codec.startBitrate = target / 1000; codec.maxBitrate = 200000; codec.minBitrate = 100;
        const webrtc::VideoEncoder::Settings settings(webrtc::VideoEncoder::Capabilities(false), 1, 1200);
        if (use_nvenc_) {
          auto nv = std::make_unique<NvEncoder>(nullptr, true);
          nv->set_hevc_enabled(negotiated_.hevc);
          nv->set_gdr_enabled(true);
          nv->set_temporal_t1_enabled(negotiated_.t1);
          nv->set_publish_network_stats(false);
          if (nv->InitEncode(&codec, settings) == 0) {
            nvenc_ = nv.get();
            encoder_ = std::move(nv);
          } else {
            use_nvenc_ = false;
            { std::lock_guard lock(sender_mutex_); sender_.set_rfi_enabled(false); }
            if (offer_.rfi) { std::lock_guard lock(mutex_); control_out_ = "rdpt-rfi 0"; }
            eff_fps = std::min(eff_fps, 60);
            codec.maxFramerate = uint32_t(std::min(fps_, 60));
            std::cout << "RDPT_ENCODER nvenc_init_failed fallback=mf\n";
          }
        }
        if (!encoder_) {
          auto mf = std::make_unique<MfH264Encoder>(false, mf_hw_fallback_.load());
          mf->set_hevc_enabled(false);
          mf->set_publish_network_stats(false);
          if (mf->InitEncode(&codec, settings) != 0) {
            std::cout << "RDPT_ENCODER init_failed " << enc_w << "x" << enc_h << '\n';
            failed_ = true;
            continue;
          }
          if (mf->fell_back_to_software() && !mf_hw_fallback_.load()) {
            mf_hw_fallback_.store(true);
            if (enc_w > 1280 || enc_h > 720 || max_fps > 30) {
              mf->Release();
              width_ = 0; height_ = 0;
              continue;
            }
          }
          mf_ = mf.get();
          encoder_ = std::move(mf);
        }
        if (negotiated_.hevc && ((nvenc_ && !nvenc_->is_hevc()) || mf_)) {
          std::cout << "RDPT_ENCODER hevc_fallback_mismatch\n";
          rdpt_host_detail::write_local_log("ANOMALY_HEVC_FALLBACK_MISMATCH");
          nvenc_ = nullptr;
          mf_ = nullptr;
          encoder_.reset();
          failed_ = true;
          continue;
        }
        encoder_->RegisterEncodeCompleteCallback(this);
        if (resizing_existing_encoder) {
          const double prev_pixels = double(width_) * height_;
          const double next_pixels = double(enc_w) * enc_h;
          last_resize_us_ = now;
          if (next_pixels < prev_pixels) {
            if (last_upscale_us_ > 0 && now - last_upscale_us_ <= 8000000) {
              upscale_backoff_us_ = upscale_backoff_us_ == 0
                  ? 6000000 : std::min<int64_t>(30000000, upscale_backoff_us_ * 2);
            }
          } else if (next_pixels > prev_pixels) {
            last_upscale_us_ = now;
            if (enc_w == base_w && enc_h == base_h) dip_min_rate_bps_ = 0;
          }
        }
        width_ = enc_w; height_ = enc_h; applied_ = 0; applied_fps_ = 0; force_key_ = true;
        resolution_pressure_since_us_ = resolution_recovery_since_us_ = 0;
      }
      resolution_floor_hit_ = budget_size.at_floor && width_ == budget_size.first && height_ == budget_size.second;
      resolution_floor_pressure_ = budget_size.at_floor;
      const bool rate_changed = uint64_t(target) * 100 > uint64_t(applied_) * 108 || uint64_t(target) * 100 < uint64_t(applied_) * 92;
      if (!applied_ || eff_fps != applied_fps_ ||
          (rate_state_now == "policer_cap" || (rate_changed && (target < applied_ * 0.75 || now - last_rate_update_us_ >= 250000)))) {
        webrtc::VideoBitrateAllocation allocation; allocation.SetBitrate(0, 0, target);
        encoder_->SetRates(webrtc::VideoEncoder::RateControlParameters(allocation, double(eff_fps)));
        applied_ = target;
        applied_fps_ = eff_fps;
        last_rate_update_us_ = now;
      }
      const uint32_t recovery_rate = std::max<uint32_t>(1800000u, uint32_t(double(dip_min_rate_bps_) * 1.4));
      if (dip_min_rate_bps_ > 0 && target >= recovery_rate &&
          debt <= 20000 && queue_ms_ < 20 &&
          now - last_idr_us_ >= 2000000 &&
          now - last_clarity_refresh_us_ >= 3000000) {
        dip_min_rate_bps_ = 0;
        last_clarity_refresh_us_ = now;
        if (nvenc_ && has_ack_.load()) {
          pending_rfi_ = true;
          pending_rfi_ack_ = last_ack_frame_.load();
        } else {
          deferred_key_ = true;
        }
        rdpt_host_detail::write_local_log("ANOMALY_CLARITY_REFRESH");
      }
      const bool forced = force_key_.exchange(false);
      bool requested_key = false;
      const bool in_flight_recovery = [&] {
        std::lock_guard admission_lock(admission_mutex_);
        return admission_.recovery_in_flight(now);
      }() || now < recovery_guard_until_us_ || now < key_guard_until_us_;
      const bool key_allowed = !in_flight_recovery && now >= key_guard_until_us_ && now - last_idr_us_ >= min_idr_gap_us_.load();
      {
        std::lock_guard lock(sender_mutex_);
        if (forced || key_allowed) requested_key = sender_.take_key_request() && receiver_needs_key_;
        uint32_t ack = 0;
        if (sender_.take_rfi_request(ack) && receiver_needs_rfi_) { pending_rfi_ = true; pending_rfi_ack_ = ack; }
      }
      if (!forced && !requested_key && !in_flight_recovery && pending_rfi_) {
        const int64_t rfi_gap = std::clamp<int64_t>(int64_t(link_.rtt_ms() * 2200.0), 180000, 650000);
        if (has_ack_.load() && int32_t(last_ack_frame_.load() - pending_rfi_ack_) > 0) pending_rfi_ = false;
        const int64_t same_ack_gap = int64_t(link_.rtt_ms() * 2000.0);
        if (pending_rfi_ && now - last_rfi_us_ >= rfi_gap &&
            (pending_rfi_ack_ != last_rfi_ack_ || now - last_rfi_us_ >= same_ack_gap)) {
          pending_rfi_ = false;
          last_rfi_us_ = now;
          last_rfi_ack_ = pending_rfi_ack_;
          if (nvenc_ && nvenc_->invalidate_refs_after(pending_rfi_ack_)) {
            next_frame_recovery_ = true;
            std::cout << "RDPT_RFI ack_frame=" << pending_rfi_ack_ << '\n';
          } else {
            deferred_key_ = true;
          }
        }
      }
      const bool key = forced || requested_key || (deferred_key_ && key_allowed);
      const bool idle_hit = !key && !next_frame_recovery_ && !refining && idle_.skip(frame->video_frame_buffer(), now);
      if (idle_hit) {
        if (refine_until_us_ > 0 && now >= refine_until_us_) {
          refine_remaining_ = 0;
          refine_until_us_ = 0;
          refine_frame_.reset();
        }
        if (refine_remaining_ > 0 && now - last_encode_us_.load() >= 90000 &&
            debt <= 20000 && queue_ms_.load() < 20) {
          --refine_remaining_;
          if (refine_remaining_ <= 0) {
            refine_until_us_ = 0;
            refine_frame_.reset();
          }
          refining = true;
        } else {
          ++idle_skips_;
          continue;
        }
      }
      if (key) {
        deferred_key_ = false;
        pending_rfi_ = false;
        next_frame_recovery_ = false;
        recovery_guard_until_us_ = 0;
        last_idr_us_ = now;
      }
      if (nvenc_ && has_ack_.load()) nvenc_->observe_ack(last_ack_frame_.load());
      std::vector<webrtc::VideoFrameType> types{key ? webrtc::VideoFrameType::kVideoFrameKey : webrtc::VideoFrameType::kVideoFrameDelta};
      std::optional<webrtc::VideoFrame> scaled_frame;
      const webrtc::VideoFrame* enc_frame = &(*frame);
      if (enc_w != w || enc_h != h) {
        auto src_i420 = frame->video_frame_buffer()->ToI420();
        if (!src_i420) continue;
        auto dst_i420 = webrtc::I420Buffer::Create(enc_w, enc_h);
        libyuv::I420Scale(src_i420->DataY(), src_i420->StrideY(),
                          src_i420->DataU(), src_i420->StrideU(),
                          src_i420->DataV(), src_i420->StrideV(),
                          w, h,
                          dst_i420->MutableDataY(), dst_i420->StrideY(),
                          dst_i420->MutableDataU(), dst_i420->StrideU(),
                          dst_i420->MutableDataV(), dst_i420->StrideV(),
                          enc_w, enc_h, libyuv::kFilterBilinear);
        scaled_frame = webrtc::VideoFrame::Builder()
                           .set_video_frame_buffer(dst_i420)
                           .set_timestamp_us(frame->timestamp_us())
                           .set_rtp_timestamp(frame->rtp_timestamp())
                           .set_rotation(frame->rotation())
                           .build();
        enc_frame = &(*scaled_frame);
      }
      const int64_t interval = 1000000 / eff_fps;
      next_encode_us_ = std::max(now - interval / 2, std::min(now + 1500, next_encode_us_)) + interval;
      const auto rc = encoder_->Encode(*enc_frame, &types);
      if (rc == WEBRTC_VIDEO_CODEC_OK) {
        last_encode_us_.store(now);
        if (!refining) {
          const bool content_changed = idle_.accepted(frame->video_frame_buffer(), now);
          if (content_changed) {
            if (last_motion_frame_us_ > 0 && now - last_motion_frame_us_ <= 120000) {
              motion_active_until_us_ = now + 400000;
            }
            last_motion_frame_us_ = now;
          }
          if (rdpt_host_detail::should_refine_static(last_qp_.load(), last_encoded_bytes_.load(), target, eff_fps)) {
            refine_remaining_ = 2;
            refine_frame_ = *frame;
            refine_until_us_ = now + 1000000;
          } else {
            // Clear stale refine frame whenever a newer frame is encoded so we never flash old content.
            refine_remaining_ = 0;
            refine_until_us_ = 0;
            refine_frame_.reset();
          }
        } else if (last_qp_.load() >= 0 && last_qp_.load() < 24) {
          refine_remaining_ = 0;
          refine_until_us_ = 0;
          refine_frame_.reset();
        }
        encode_errors_ = 0;
      } else if (rc == WEBRTC_VIDEO_CODEC_NO_OUTPUT) {
        // Transient MFT input pressure. Keep the previous desktop reference.
        if (key) force_key_ = true;
      } else if (mf_ && !mf_->is_software() && (rc == WEBRTC_VIDEO_CODEC_FALLBACK_SOFTWARE || encode_errors_ >= 2)) {
        switch_to_software("encode_failed");
      } else if (rc == WEBRTC_VIDEO_CODEC_ENCODER_FAILURE || ++encode_errors_ > 30) {
        std::cout << "RDPT_ENCODER encode_failed rc=" << rc << '\n';
        failed_ = true;
      }
    }
    // Destroy the encoder on the same thread that initialized its COM / Media Foundation state.
    nvenc_ = nullptr;
    mf_ = nullptr;
    encoder_.reset();
  }
  void apply_path_cap(int64_t now) {
    const bool relayed = link_.relayed();
    if (relayed == relayed_) return;
    relayed_ = relayed;
    const uint32_t relay_limit = fps_ > 60 ? rdpplus::relay_bps_cap : 12000000u;
    const uint32_t cap = relayed ? std::min(max_bps_, relay_limit) : max_bps_;
    force_key_ = true;
    { std::lock_guard admission_lock(admission_mutex_); admission_ = {}; }
    key_guard_until_us_ = recovery_guard_until_us_ = 0;
    pending_rfi_ = deferred_key_ = false;
    next_frame_recovery_ = false;
    plan_published_ = false;
    published_plan_w_ = published_plan_h_ = published_plan_fps_ = 0;
    published_plan_gen_ = 0;
    plan_changed_us_ = 0;
    refine_remaining_ = 0;
    refine_until_us_ = 0;
    refine_frame_.reset();
    resolution_pressure_since_us_ = resolution_recovery_since_us_ = 0;
    last_resize_us_ = 0;
    dip_min_rate_bps_ = 0;
    {
      std::lock_guard lock(sender_mutex_);
      link_.clear_queue();
      has_ack_ = false;
      receiver_needs_key_ = receiver_needs_rfi_ = false;
      queue_ms_ = 0;
      rate_.reset_sent_payload();
      rate_.set_max(cap);
      link_.set_pacing_bps(rate_.rate());
    }
    std::cout << "RDPT_RELAY_SELECTED path=" << peer() << " relay_bound=" << link_.relay_bound()
              << " max_kbps=" << cap / 1000 << " at_ms=" << (now - created_us_) / 1000 << '\n';
  }
  uint32_t current_rate() { std::lock_guard lock(sender_mutex_); return rate_.rate(); }
  // What the encoder may produce once parity and headers are paid for.
  uint32_t encoder_rate(int64_t now) {
    std::lock_guard lock(sender_mutex_);
    if (rate_.backoff_without_feedback(now)) link_.set_pacing_bps(rate_.rate());
    // Account for transport-level SWFEC parity bytes emitted by UdpLink outside Sender.
    const uint64_t swfec_sent = link_.swfec_sent_bytes();
    if (swfec_sent > last_swfec_sent_bytes_) {
      sender_.record_external_wire(now, size_t(swfec_sent - last_swfec_sent_bytes_));
    }
    last_swfec_sent_bytes_ = swfec_sent;
    // Both backends have a 100 kbps floor. Frame admission handles any
    // residual overshoot when a very slow path spends most bits on repair.
    return std::max(100000u, sender_.encoder_budget_bps(now, rate_.rate()));
  }
  void log(int64_t now, uint64_t& last_sent) {
    if (!streaming_) return;
    const uint64_t sent = link_.sent_bytes();
    double loss, burst, fec; uint64_t repairs; uint32_t rate; std::string state;
    {
      std::lock_guard lock(sender_mutex_);
      loss = sender_.estimator().loss(now); burst = sender_.estimator().burst(); fec = sender_.fec_rate(now, false);
      repairs = sender_.repair_shards(); rate = rate_.rate(); state = rate_.state();
    }
    std::ostringstream line; line << std::fixed << std::setprecision(1);
    const char* enc_mode = nvenc_ ? "nvenc" : mf_ ? mf_->encoder_mode_label() : (use_nvenc_ ? "nvenc" : (mf_hw_fallback_.load() ? "mf_sw" : "mf_hw"));
    const char* codec = negotiated_.hevc && nvenc_ && nvenc_->is_hevc() ? "hevc" : "h264";
    size_t est_idr_kb = 0;
    { std::lock_guard admission_lock(admission_mutex_); est_idr_kb = admission_.estimated_idr_bytes(width_, height_, width_, height_) / 1024; }
    line << "RDPT tx_kbps=" << (sent - last_sent) * 8 / 2000 << " rate_kbps=" << rate / 1000 << " enc_kbps=" << applied_ / 1000
         << " enc_mode=" << enc_mode << " codec=" << codec << " gdr=" << (nvenc_ && nvenc_->last_frame_gdr() ? 1 : 0)
         << " t1=" << (negotiated_.t1 ? 1 : 0) << " t1_req=" << (nvenc_ ? nvenc_->t1_requested() : 0) << " t1_ok=" << (nvenc_ ? nvenc_->t1_confirmed() : 0)
         << " swfec=" << (negotiated_.swfec ? 1 : 0)
         << " deliv_kbps=" << last_delivered_bps_.load() / 1000
         << " size=" << width_ << "x" << height_ << " fps=" << frames_.exchange(0) / 2 << " fec=" << fec * 100 << "% loss=" << loss * 100 << "% burst=" << burst
         << " rtt_ms=" << link_.rtt_ms() << " queue_ms=" << queue_ms_.load() << " state=" << state << " repairs=" << repairs
         << " qp=" << last_qp_.load() << " keyframes=" << keyframes_.load() << " flushes=" << flushes_.load() << " pacer_kb=" << link_.queued_bytes() / 1024 << " est_idr_kb=" << est_idr_kb << " path=" << peer()
         << " min_res=" << min_resolution_.width << 'x' << min_resolution_.height << " floor_res=" << floor_width_ << 'x' << floor_height_
         << " floor_pressure=" << (resolution_floor_pressure_ ? "yes" : "no") << " floor_hit=" << (resolution_floor_hit_ ? "yes" : "no")
         << " relay=" << (link_.relay_refused() ? "refused" : link_.relay_bound() ? (link_.relay_peer_bound() ? "ready" : "bound") : "-")
         << " idle_skips=" << idle_skips_ << " pressure_skips=" << backpressure_skips_;
    std::cout << line.str() << '\n';
    rdpt_host_detail::write_local_log(line.str());
    last_sent = sent;
  }

  rdpplus::rdpt::Offer offer_;
  webrtc::VideoSourceInterface<webrtc::VideoFrame>* source_;
  const int fps_;
  RdptRelaySetup relay_;
  std::shared_ptr<CapturePlanState> capture_plan_;
  int session_source_width_ = 0, session_source_height_ = 0;
  bool plan_published_ = false;
  int published_plan_w_ = 0, published_plan_h_ = 0, published_plan_fps_ = 0;
  uint64_t published_plan_gen_ = 0;
  int64_t plan_changed_us_ = 0;
  rdpplus::rdpt::UdpLink link_;
  std::mutex sender_mutex_;
  uint64_t last_swfec_sent_bytes_ = 0;
  rdpplus::rdpt::Sender sender_;
  rdpplus::rdpt::RateController rate_;
  const uint32_t max_bps_;
  rdpt_host_detail::ResolutionFloor min_resolution_;
  bool has_env_min_resolution_ = false;
  bool lock_resolution_ = false;
  const int64_t created_us_;
  bool relayed_ = false;
  int64_t next_encode_us_ = 0, key_guard_until_us_ = 0, recovery_guard_until_us_ = 0;
  rdpt_host_detail::FrameAdmission admission_;
  std::mutex admission_mutex_;
  rdpt_host_detail::IdleDesktop idle_;
  std::optional<uint32_t> feedback_seq_;
  bool receiver_needs_key_ = false, receiver_needs_rfi_ = false;
  uint64_t idle_skips_ = 0, backpressure_skips_ = 0;
  int source_width_ = 0, source_height_ = 0;
  int64_t resolution_pressure_since_us_ = 0, resolution_recovery_since_us_ = 0;
  int64_t last_resize_us_ = 0;
  int64_t last_upscale_us_ = 0;
  int64_t last_upscale_gate_log_us_ = 0;
  int64_t upscale_backoff_us_ = 0;
  int64_t policer_scale_since_us_ = 0;
  uint32_t dip_min_rate_bps_ = 0;
  int64_t last_clarity_refresh_us_ = 0;
  int64_t last_motion_frame_us_ = 0, motion_active_until_us_ = 0;
  int64_t last_low_rate_log_us_ = 0, last_high_loss_log_us_ = 0, last_queue_spike_log_us_ = 0;
  int64_t last_rate_update_us_ = 0;
  std::atomic<bool> running_{false}, streaming_{false}, failed_{false}, force_key_{true};
  std::thread encoder_thread_;
  std::mutex mutex_;
  std::optional<std::string> answer_, control_out_;
  rdpplus::rdpt::Answer negotiated_{};
  std::mutex frame_mutex_;
  std::condition_variable cv_;
  std::optional<webrtc::VideoFrame> pending_;
  std::optional<webrtc::VideoFrame> refine_frame_;
  int refine_remaining_ = 0;
  int64_t refine_until_us_ = 0;
  std::unique_ptr<webrtc::VideoEncoder> encoder_;
  NvEncoder* nvenc_ = nullptr;
  MfH264Encoder* mf_ = nullptr;
  bool force_mf_ = false, use_nvenc_ = false;
  std::atomic<bool> mf_hw_fallback_{false};
  int width_ = 0, height_ = 0, encode_errors_ = 0, applied_fps_ = 0;
  int floor_width_ = 0, floor_height_ = 0;
  bool resolution_floor_hit_ = false, resolution_floor_pressure_ = false;
  uint32_t applied_ = 0, frame_id_ = 0, pending_rfi_ack_ = 0;
  uint32_t last_rfi_ack_ = UINT32_MAX;
  int64_t last_idr_us_ = 0, last_rfi_us_ = 0;
  std::atomic<int64_t> min_idr_gap_us_{400000};
  bool deferred_key_ = false, pending_rfi_ = false;
  std::atomic<bool> next_frame_recovery_{false}, has_ack_{false};
  std::atomic<uint32_t> last_ack_frame_{0};
  std::atomic<uint32_t> frames_{0}, keyframes_{0}, flushes_{0};
  std::atomic<uint16_t> queue_ms_{0};
  std::atomic<int> last_qp_{-1};
  std::atomic<size_t> last_encoded_bytes_{0};
  std::atomic<int64_t> last_encode_us_{0};
  std::atomic<uint32_t> last_delivered_bps_{0};
};
