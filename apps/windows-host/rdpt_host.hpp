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
#include <functional>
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
  static int64_t debt_limit_us(int fps) {
    return std::min(40000, 2000000 / std::max(1, fps));
  }
  Decision check(int64_t now, int64_t delay, int fps) {
    expire(now);
    observe_queue(now, observed_queue_bytes_);
    const int64_t previous_delay = last_delay_;
    const bool delay_decreased = previous_delay >= 0 && delay < previous_delay;
    if (delay_decreased) last_delay_progress_us_ = now;
    last_delay_ = delay;
    if (delay <= debt_limit_us(fps)) {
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
    // A recent large refresh must count in full even while the EMA catches up.
    size_t base = std::max(size_t(idr_ema_bytes_), last_idr_bytes_);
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
                                         int cur_w = 0, int cur_h = 0, double fec_rate = 0) const {
    using namespace rdpplus::rdpt;
    const size_t bytes = estimated_idr_bytes(target_w, target_h, cur_w, cur_h);
    if (!bytes || bytes > UINT32_MAX - video_header_size) return INT64_MAX;
    const auto lay = layout(uint32_t(bytes + video_header_size));
    if (!lay) return INT64_MAX;
    // Match the sender's padded originals and per-block parity, before any
    // protection budget reductions. The pacer charges headers on every shard.
    size_t shards = lay->shards();
    for (auto k : lay->ks) shards += size_t(std::ceil(k * fec_rate));
    return delay_us(shards * (lay->shard_len + shard_wire_overhead), pacing_bps);
  }
  int64_t estimated_rfi_serialization_us(uint32_t pacing_bps) const {
    const size_t est = estimated_rfi_bytes();
    return est > 0 ? delay_us(est, pacing_bps) : 0;
  }
  static bool allow_discretionary_idr(int64_t debt_us, int64_t idr_us, int fps) {
    // Leave room below 150 ms for encode time and the next capture tick.
    return debt_us <= debt_limit_us(fps) && idr_us <= 100000 - debt_us;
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

}  // namespace rdpt_host_detail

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
           int session_width = 0, int session_height = 0,
           std::unique_ptr<NvEncoder> warm_nvenc = {}, std::function<void()> control_ready = {})
      : offer_(offer), source_(source), fps_(std::max(1, fps)), relay_(std::move(relay)),
        capture_plan_(std::move(capture_plan)),
        session_source_width_(session_width > 1 ? (session_width & ~1) : 0),
        session_source_height_(session_height > 1 ? (session_height & ~1) : 0),
        link_(offer.key, rdpplus::rdpt::to_client, rdpplus::rdpt::to_host), sender_(offer.session),
        rate_(start_bps, std::min<uint32_t>(250000, max_bps), max_bps), max_bps_(max_bps), created_us_(rdpplus::rdpt::link_now_us()) {
    const char* pref = std::getenv("RDPPLUS_RDPT_ENCODER");
    force_mf_ = pref && (std::string(pref) == "mf" || std::string(pref) == "software");
    if (!force_mf_) warm_nvenc_ = warm_nvenc ? std::move(warm_nvenc) : NvEncoder::prewarm();
    use_nvenc_ = bool(warm_nvenc_);
    control_ready_ = std::move(control_ready);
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
  }
  void set_lock_resolution(bool locked) {
    if (!has_env_min_resolution_) lock_resolution_ = locked;
  }
  ~RdptHost() override { stop(); }

  // Bind only the authenticated server relay before video starts.
  bool open() {
    if (relay_.relays.size() != 1 || offer_.relays.empty() || relay_.relays.front() != offer_.relays.front() ||
        relay_.username.empty() || relay_.password.empty()) return false;
    rdpplus::rdpt::Answer local;
    local.rfi = use_nvenc_;
    local.prio = local.t1 = local.deliv = local.swfec = true;
    local.hevc = offer_.hevc && warm_nvenc_ && warm_nvenc_->supports_hevc();
    rdpplus::rdpt::apply_feature_defaults(local);
    const auto ans = rdpplus::rdpt::negotiate_features(offer_, local);
    negotiated_ = ans;
    if (!link_.set_negotiated(ans, offer_.session)) return false;
    sender_.set_rfi_enabled(ans.rfi);
    // UdpLink charges the shared window only for actual transmissions,
    // including sliding parity, packed headers, and repairs.
    sender_.set_protection_budget(link_.protection_budget());
    link_.set_transport_locked_callback(control_ready_);
    if (!link_.open([this](const uint8_t* p, size_t n) { on_packet(p, n); })) return false;
    if (!link_.set_relay(relay_.relays, offer_.relay_token, rdpplus::rdpt::relay_host, relay_.username, relay_.password)) {
      link_.stop();
      return false;
    }
    running_ = true;
    source_->AddOrUpdateSink(this, webrtc::VideoSinkWants());
    if (capture_plan_) {
      std::lock_guard lock(frame_mutex_);
      if (!pending_) pending_ = capture_plan_->latest();
    }
    {std::lock_guard lock(mutex_);answer_=rdpplus::rdpt::encode_answer(ans);}
    std::cout<<"RDPT_RELAY_CONFIG entries="<<relay_.relays.size()<<'\n';
    encoder_thread_ = std::thread([this] { encode_loop(); });
    return true;
  }
  std::optional<std::string> take_answer() { std::lock_guard lock(mutex_); auto a = std::move(answer_); answer_.reset(); return a; }
  std::optional<std::string> take_control() {
    std::lock_guard lock(mutex_);
    if (controls_.empty()) return {};
    auto c = std::move(controls_.front());
    controls_.pop_front();
    return c;
  }
  void notify_activity() {
    { std::lock_guard lock(frame_mutex_); input_activity_ = true; }
    cv_.notify_one();
  }
  bool locked() const { return link_.locked(); }
  // Diagnostics expose the relay family without revealing addresses.
  std::string peer() const { return link_.path_kind(); }
  bool relayed() const { return link_.relayed(); }
  rdpplus::rdpt::UdpLink& link() { return link_; }
  void start() {
    if (streaming_ || !running_) return;
    link_.set_pacing_bps(current_rate());
    { std::lock_guard lock(frame_mutex_); streaming_ = true; signaled_ = true; }
    cv_.notify_one();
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
    {
      std::lock_guard lock(frame_mutex_);
      streaming_ = false;
      if (!running_.exchange(false)) return;
    }
    source_->RemoveSink(this);
    cv_.notify_all();
    link_.stop();
    if (encoder_thread_.joinable()) encoder_thread_.join();
    if (capture_plan_) capture_plan_->clear();
  }

  void OnFrame(const webrtc::VideoFrame& frame) override {
    std::lock_guard lock(frame_mutex_);
    pending_ = frame;
    cv_.notify_one();
  }
  Result OnEncodedImage(const webrtc::EncodedImage& image, const webrtc::CodecSpecificInfo*) override {
    last_qp_.store(image.qp_);
    const auto submission = mf_ ? mf_->output_submission() : submission_;
    const bool key = image._frameType == webrtc::VideoFrameType::kVideoFrameKey;
    const bool recovery = !key && submission.rfi;
    const bool final_static = negotiated_.idle && activity_.current(submission) &&
                              submission.purpose == FramePurpose::refinement;
    const uint32_t fid = frame_id_++;
    const uint8_t codec_byte = negotiated_.hevc && nvenc_ && nvenc_->is_hevc() ? 1 : 0;
    const bool gdr = nvenc_ ? nvenc_->last_frame_gdr() : false;
    const bool droppable = !final_static && !key && !recovery && !gdr && negotiated_.t1 && nvenc_ ? nvenc_->last_frame_droppable() : false;
    auto payload = rdpplus::rdpt::video_payload(uint16_t(image._encodedWidth), uint16_t(image._encodedHeight), key, image.data(), image.size(), codec_byte);
    {
      std::lock_guard lock(sender_mutex_);
      const auto now = rdpplus::rdpt::link_now_us();
      auto packets = sender_.on_frame(now, fid, std::move(payload), key, recovery, droppable, gdr, final_static);
      if (packets.empty()) {
        rdpt_host_detail::write_local_log("RDPT_ENCODER invalid_frame_bytes=" + std::to_string(image.size()));
        return Result(Result::ERROR_SEND_FAILED);
      }
      if (!link_.queue(std::move(packets), false)) {
        rdpt_host_detail::write_local_log("RDPT_ENCODER rejected media batch");
        return Result(Result::ERROR_SEND_FAILED);
      }
      // Encode() may only have accepted the input. Clear recovery state after
      // the callback has emitted a keyframe and the complete batch is queued.
      // An asynchronous encoder failure therefore leaves force_key_ asserted.
      if (key) {
        force_key_ = false;
        idr_required_ = deferred_key_ = pending_rfi_ = false;
        recovery_guard_until_us_ = 0;
        last_idr_us_ = now;
      }
      if (nvenc_) nvenc_->tag_encoded_frame(fid, key);
      sent_frame_ = fid;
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
    activity_.output(submission, fid, negotiated_.idle ||
        rdpt_host_detail::should_refine_static(image.qp_, image.size(), submission.target_bps, submission.fps));
    frames_ += 1; keyframes_ += key ? 1 : 0;
    return Result(Result::OK);
  }

 private:
  using FramePurpose = rdpt_host_detail::FramePurpose;
  void control(std::string text) {
    {
      std::lock_guard lock(mutex_);
      // Idle/live controls are epoch-scoped. Drop every older control before
      // queueing the new one so SCTP cannot deliver a stale idle after wake.
      if (text.starts_with("rdpt-idle ") || text.starts_with("rdpt-live ")) {
        controls_.erase(std::remove_if(controls_.begin(), controls_.end(), [](const std::string& item) {
          return item.starts_with("rdpt-idle ") || item.starts_with("rdpt-live ");
        }), controls_.end());
      }
      if (!controls_.empty() && controls_.back() == text) return;
      controls_.push_back(std::move(text));
    }
    if (control_ready_) control_ready_();
  }
  // Protected by sender_mutex_. Keep the normal repair budget and sliding
  // window until the receiver confirms this exact epoch and final picture.
  void set_static_idle_locked(bool idle) {
    link_.set_idle(idle);
    sender_.set_idle(idle);
    rate_.set_idle(idle);
    link_.set_pacing_bps(rate_.rate());
    if (idle) {
      queue_ms_ = 0;
      last_delivered_bps_ = 0;
    }
  }
  void leave_idle() {
    {
      std::lock_guard lock(sender_mutex_);
      awaiting_idle_ack_.reset();
      set_static_idle_locked(false);
    }
    // Input may arrive before the final reference is even transmitted.
    // Leave queued media and retransmission history to the normal pacer.
    idle_announced_ = false;
    // LIVE closes the announced epoch. Only the next IDLE opens a new one.
    control(rdpplus::rdpt::encode_live(idle_epoch_));
  }
  void on_packet(const uint8_t* p, size_t n) {
    auto fb = rdpplus::rdpt::decode_feedback(p, n, offer_.session);
    if (!fb || (fb->has_idle && !negotiated_.idle) || (fb->has_decoded && !negotiated_.decack)) return;
    const int64_t now = rdpplus::rdpt::link_now_us();
    double loss = 0;
    bool log_high_loss = false, log_queue_spike = false;
    bool admission_wake = false;
    {
      std::lock_guard lock(sender_mutex_);
      if (feedback_seq_ && int32_t(fb->seq - *feedback_seq_) <= 0) return;
      feedback_seq_ = fb->seq;
      const double rtt = link_.rtt_ms();
      if (rtt > 0) { sender_.set_rtt_ms(rtt); rate_.on_rtt(rtt); }
      const uint32_t prior_rate = rate_.rate();
      const uint32_t prior_policer_cap = rate_.policer_cap();
      const std::string prior_rate_state = rate_.state();
      const uint16_t prior_queue_ms = queue_ms_.load();
      sender_.set_send_budget(rate_.rate(), link_.queued_bytes());
      // Transport delivery alone cannot certify an encoder reference.
      const uint32_t confirmed_frame = fb->decoded_frame;
      const bool confirmed = negotiated_.decack && fb->has_decoded && sent_frame_ &&
          int32_t(*sent_frame_ - confirmed_frame) >= 0 &&
          (!has_ack_ || int32_t(confirmed_frame - last_ack_frame_.load()) >= 0);
      auto repairs = sender_.on_feedback(now, *fb);
      // Feedback carries the receiver's current dependency state. Once it has
      // decoded a replacement frame, outstanding repeated requests are stale.
      receiver_needs_rfi_ = fb->ref_invalid && confirmed && negotiated_.rfi;
      receiver_needs_key_ = fb->key_request || (fb->ref_invalid && !receiver_needs_rfi_);
      if (confirmed) { last_ack_frame_.store(confirmed_frame); has_ack_.store(true); }
      recovery_wanted_ = receiver_needs_key_ || receiver_needs_rfi_;
      if (awaiting_idle_ack_ && confirmed && fb->has_idle && !recovery_wanted_ &&
          fb->idle_epoch == awaiting_idle_ack_->epoch && confirmed_frame == awaiting_idle_ack_->final_frame) {
        awaiting_idle_ack_.reset();
        set_static_idle_locked(true);
      }
      const bool fresh_delivery = fb->received != 0 || fb->lost != 0;
      // Each feedback resets the receiver's byte counter. Include idle slices
      // even when the separate loss window has not settled any packets yet.
      const uint32_t delivered_bps = (fb->has_delivery && fb->delivery_window_ms > 0)
          ? rate_.observe_delivered_window(now, fb->delivered_bytes, fb->delivery_window_ms)
          : (fresh_delivery ? 0u : last_delivered_bps_.load());
      if (fresh_delivery || fb->has_delivery) last_delivered_bps_.store(delivered_bps);
      rate_.observe_sent_payload_total(now, link_.payload_sent_bytes());
      rate_.on_feedback(now, fb->delay_ms, sender_.estimator().loss(now), sender_.estimator().raw_loss(now), fresh_delivery, delivered_bps, 0);
      admission_wake = rate_.rate() > prior_rate || rate_.policer_cap() > prior_policer_cap ||
          (prior_policer_cap && !rate_.policer_cap()) ||
          (prior_rate_state != rate_.state() &&
           (prior_rate_state == "policer_cap" || prior_rate_state == "policer_probe_up")) ||
          (prior_queue_ms > fb->delay_ms + 5);
      // Sliding parity must react to a newly observed burst before the EWMA
      // has accumulated a full window. Keep the transport signal loss-only.
      const double swfec_loss = std::max(sender_.estimator().loss(now),
                                         sender_.estimator().raw_loss(now));
      link_.set_swfec_loss(swfec_loss, sender_.estimator().burst());
      loss = sender_.estimator().loss(now);
      if (loss >= 0.15 && (!last_high_loss_log_us_ || now - last_high_loss_log_us_ >= 5000000)) {
        last_high_loss_log_us_ = now;
        log_high_loss = true;
      }
      if (fb->delay_ms >= 100 && (!last_queue_spike_log_us_ || now - last_queue_spike_log_us_ >= 5000000)) {
        last_queue_spike_log_us_ = now;
        log_queue_spike = true;
      }
      if (fresh_delivery && !rate_.idle()) queue_ms_ = fb->delay_ms;
      link_.set_pacing_bps(rate_.rate());
      if (!repairs.empty()) link_.queue(std::move(repairs), true);
      // One IDR per gap however often the receiver repeats its request (rdpplus/keyframe_gate.hpp).
      if (rtt > 0) min_idr_gap_us_.store(std::clamp<int64_t>(int64_t(rtt * 1500), 400000, 1500000));
    }
    if (recovery_wanted_) {
      { std::lock_guard lock(frame_mutex_); signaled_ = true; }
      cv_.notify_one();
    }
    if (admission_wake) {
      { std::lock_guard lock(frame_mutex_); signaled_ = true; }
      cv_.notify_one();
    }
    if (log_high_loss) rdpt_host_detail::write_local_log("ANOMALY_HIGH_LOSS loss=" + std::to_string(loss));
    if (log_queue_spike) rdpt_host_detail::write_local_log("ANOMALY_QUEUE_SPIKE queue_ms=" + std::to_string(fb->delay_ms));
  }
  // Only the encode thread releases the MFT, NVENC registrations and warm
  // session. A retained texture may belong to a different device generation.
  bool recover_device_loss(std::optional<webrtc::VideoFrame>& frame, int64_t now,
                           bool init_device_lost = false) {
    const bool stale = frame && D3DFrame::device_removed(*frame);
    const bool lost = init_device_lost || (nvenc_ && nvenc_->device_removed()) ||
                      (warm_nvenc_ && warm_nvenc_->device_removed()) || (mf_ && mf_->device_removed());
    if (stale) frame.reset(); // wait for the next capture, never read back a dead texture
    if (!lost) return stale;

    warm_nvenc_.reset();
    nvenc_ = nullptr;
    mf_ = nullptr;
    encoder_.reset();
    width_ = height_ = encode_errors_ = applied_fps_ = 0;
    applied_ = 0;
    resolution_floor_hit_ = resolution_floor_pressure_ = false;
    force_key_ = true;
    pending_rfi_ = deferred_key_ = idr_required_ = false;
    {
      std::lock_guard lock(sender_mutex_);
      has_ack_ = false;
    }
    if (now - last_device_loss_us_ > 5000000) device_restarts_ = 0;
    last_device_loss_us_ = now;
    std::cerr << "RDPT_ENCODER device_removed restart=" << ++device_restarts_ << '\n';
    if (device_restarts_ <= 2) return true;
    // Never send H.264 inside a negotiated HEVC session.
    if (negotiated_.hevc || mf_hw_fallback_) {
      std::cerr << "RDPT_ENCODER device_recovery_exhausted\n";
      failed_ = true;
      return true;
    }
    if (use_nvenc_) {
      use_nvenc_ = false;
      { std::lock_guard lock(sender_mutex_); sender_.set_rfi_enabled(false); }
      if (negotiated_.rfi) control("rdpt-rfi 0");
    }
    mf_hw_fallback_ = true;
    std::cerr << "RDPT_ENCODER fallback=software reason=device_removed\n";
    rdpt_host_detail::write_local_log("ANOMALY_ENCODER_FALLBACK reason=device_removed");
    return true;
  }
  void encode_loop() {
    int64_t next_log = rdpplus::rdpt::link_now_us() + 2000000;
    uint64_t last_sent = 0;
    int64_t timer = next_log;
    std::optional<webrtc::VideoFrame> frame;
    while (running_) {
      std::optional<webrtc::VideoFrame> capture;
      bool activity = false;
      {
        std::unique_lock lock(frame_mutex_);
        const auto wait = std::min(timer, next_log) - rdpplus::rdpt::link_now_us();
        cv_.wait_for(lock, std::chrono::microseconds(wait), [&] {
          return !running_ || signaled_ || input_activity_ || pending_;
        });
        if (!running_) break;
        capture.swap(pending_);
        activity = std::exchange(input_activity_, false);
        signaled_ = false;
      }
      int64_t now = rdpplus::rdpt::link_now_us();
      if (now >= next_log) { log(now, last_sent); next_log = now + 2000000; }
      timer = next_log;
      if (failed_) continue;
      const bool pixels = capture && (!frame || !rdpt_host_detail::IdleDesktop::same(
          *frame->video_frame_buffer(), *capture->video_frame_buffer()));
      if (pixels) {
        frame = std::move(capture);
        if (last_motion_frame_us_ && now - last_motion_frame_us_ <= 120000)
          motion_active_until_us_ = now + 400000;
        last_motion_frame_us_ = now;
      } else if (capture) ++idle_skips_;
      if ((pixels || activity) && activity_.wake(now, pixels)) {
        // Only the frame cadence restarts. Leave rate, debt and codec refs intact.
        next_encode_us_ = 0;
        if (idle_announced_) leave_idle();
      }
      if (recover_device_loss(frame, now)) {
        if (frame) timer = now + 50000;
        continue;
      }
      if (!frame) continue;
      if (mf_ && mf_->awaiting_output()) {
        const auto rc = mf_->poll();
        if (rc != WEBRTC_VIDEO_CODEC_OK) {
          if (recover_device_loss(frame, now)) { timer = now + 50000; continue; }
          std::cerr << "RDPT_ENCODER poll_failed rc=" << rc << '\n';
          failed_ = true;
          continue;
        }
      }
      const bool streaming = streaming_.load();
      if (!streaming && encoder_) continue;
      if (streaming) apply_path_cap(now);
      const bool awaiting = mf_ && mf_->awaiting_output();
      const bool work_pending = recovery_wanted_ || pending_rfi_ || deferred_key_ || force_key_;
      const auto due = awaiting && !activity_.dirty() ? std::optional<FramePurpose>{} :
          activity_.next(now, negotiated_.idle, queue_ms_.load() <= 20 &&
              rdpt_host_detail::FrameAdmission::delay_us(link_.queued_bytes(), current_rate()) <= 20000);
      if (!due && !work_pending) {
        if (negotiated_.idle && activity_.idle() && !awaiting && (!idle_announced_ || now >= renew_at_)) {
          if (!idle_announced_) {
            if (++idle_epoch_ == 0) ++idle_epoch_;
            idle_announced_ = true;
            std::lock_guard lock(sender_mutex_);
            awaiting_idle_ack_ = rdpplus::rdpt::IdleMessage{idle_epoch_, activity_.final_frame()};
          }
          control(rdpplus::rdpt::encode_idle(idle_epoch_, activity_.final_frame()));
          renew_at_ = now + rdpt_host_detail::DesktopActivity::renew_us;
        }
        timer = awaiting ? now + 3000 : (activity_.idle() && negotiated_.idle ?
            renew_at_ : activity_.next_timer(now, negotiated_.idle));
        continue;
      }
      // A held recovery, brief backpressure or a busy MFT must retry the last
      // immutable surface even if DXGI never produces another desktop update.
      timer = now + 5000;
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
      uint32_t pacing_bps;
      double idr_fec_rate;
      const bool rate_probing_up = [&] {
        std::lock_guard lock(sender_mutex_);
        pacing_bps = rate_.rate();
        idr_fec_rate = sender_.fec_rate(now, true);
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
      using Admission = rdpt_host_detail::FrameAdmission;
      const auto queued_bytes = link_.queued_bytes();
      const auto debt = Admission::delay_us(queued_bytes, pacing_bps);
      const auto idr_cost_us = [&](int target_w, int target_h) {
        std::lock_guard admission_lock(admission_mutex_);
        return admission_.estimated_idr_serialization_us(pacing_bps, target_w, target_h,
                                                         width_, height_, idr_fec_rate);
      };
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
          const auto idr_us = reducing ? 0 : idr_cost_us(budget_size.first, budget_size.second);
          const bool upscale_budget_ok = reducing || Admission::allow_discretionary_idr(debt, idr_us, eff_fps);
          if (!upscale_budget_ok && (!last_upscale_gate_log_us_ || now - last_upscale_gate_log_us_ >= 5000000)) {
            last_upscale_gate_log_us_ = now;
            rdpt_host_detail::write_local_log("ADMISSION_UPSCALE_DEFERRED target=" +
                std::to_string(budget_size.first) + "x" + std::to_string(budget_size.second) +
                " est_idr_ms=" + std::to_string(idr_us / 1000));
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
      // Capture independently of encoder throttling. DesktopSource scales on the GPU
      // without CPU readbacks or fighting WebRTC's ScaleLadder.
      const bool recovery_active = recovery_wanted_.load() || force_key_.load() ||
          idr_required_ || deferred_key_ || pending_rfi_;
      const bool pressure_active = policer_scale_active || resolution_pressure_since_us_ != 0 ||
          resolution_floor_pressure_ || budget_size.at_floor;
      const bool pending_resize = enc_w != width_ || enc_h != height_ ||
          budget_size.first != width_ || budget_size.second != height_;
      if (!activity_.dirty() && encoder_ && !recovery_active && !pressure_active && !pending_resize) {
        enc_w = width_;
        enc_h = height_;
      }
      if (capture_plan_) {
        if (!plan_published_ || enc_w != published_plan_w_ || enc_h != published_plan_h_ || fps_ != published_plan_fps_) {
          const bool size_changed = !plan_published_ || enc_w != published_plan_w_ || enc_h != published_plan_h_;
          published_plan_gen_ = capture_plan_->publish(enc_w, enc_h, fps_);
          plan_published_ = true;
          published_plan_w_ = enc_w;
          published_plan_h_ = enc_h;
          published_plan_fps_ = fps_;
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
      Admission::Decision decision;
      {
        std::lock_guard admission_lock(admission_mutex_);
        admission_.queue_progress(now, queued_bytes);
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
        webrtc::VideoCodec codec{};
        codec.codecType = webrtc::kVideoCodecH264; codec.width = uint16_t(enc_w); codec.height = uint16_t(enc_h);
        codec.maxFramerate = uint32_t(fps_cap); codec.startBitrate = target / 1000; codec.maxBitrate = 200000; codec.minBitrate = 100;
        const webrtc::VideoEncoder::Settings settings(webrtc::VideoEncoder::Capabilities(false), 1, 1200);
        if (use_nvenc_) {
          auto nv = warm_nvenc_ ? std::move(warm_nvenc_) : std::make_unique<NvEncoder>(nullptr);
          nv->configure_rdpt(negotiated_.rfi, negotiated_.t1);
          nv->set_hevc_enabled(negotiated_.hevc);
          nv->set_gdr_enabled(true);
          if (nv->InitEncode(&codec, settings) == 0) {
            nvenc_ = nv.get();
            encoder_ = std::move(nv);
          } else {
            const bool removed = nv->device_removed() ||
                (device_restarts_ && now - last_device_loss_us_ <= 5000000 && nv->device_unavailable());
            if (removed) {
              recover_device_loss(frame, now, true);
              timer = now + 50000;
            } else {
              std::cerr << "RDPT_ENCODER nvenc_init_failed size=" << enc_w << 'x' << enc_h << '\n';
              failed_ = true;
            }
            continue;
          }
        }
        if (!encoder_) {
          auto mf = std::make_unique<MfH264Encoder>(false, mf_hw_fallback_.load());
          mf->set_hevc_enabled(false);
          mf->set_publish_network_stats(false);
          if (mf->InitEncode(&codec, settings) != 0) {
            if (mf->device_removed()) {
              recover_device_loss(frame, now, true);
              timer = now + 50000;
              continue;
            }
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
        std::cout << "RDPT_ENCODER initialized=" << (nvenc_ ? "nvenc" : mf_->encoder_mode_label())
                  << " size=" << enc_w << 'x' << enc_h << '\n';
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
      if (!streaming) { timer = next_log; continue; }
      resolution_floor_hit_ = budget_size.at_floor && width_ == budget_size.first && height_ == budget_size.second;
      resolution_floor_pressure_ = budget_size.at_floor;
      const bool rate_changed = uint64_t(target) * 100 > uint64_t(applied_) * 108 || uint64_t(target) * 100 < uint64_t(applied_) * 92;
      if (!applied_ || eff_fps != applied_fps_ ||
          (rate_state_now == "policer_cap" || (rate_changed && (target < applied_ * 0.75 || now - last_rate_update_us_ >= 250000)))) {
        webrtc::VideoBitrateAllocation allocation; allocation.SetBitrate(0, 0, target);
        encoder_->SetRates(webrtc::VideoEncoder::RateControlParameters(allocation, double(eff_fps)));
        // NvEncoder can reject a reconfigure while retaining its previous
        // configuration. Account the value that was actually retained so the
        // next control decision retries from the real encoder state.
        applied_ = nvenc_ ? nvenc_->applied_bitrate_bps() : target;
        if (!applied_) applied_ = target;
        applied_fps_ = eff_fps;
        last_rate_update_us_ = now;
      }
      const uint32_t recovery_rate = std::max<uint32_t>(1800000u, uint32_t(double(dip_min_rate_bps_) * 1.4));
      // Budget the optional refresh before invalidating any references. A
      // failed invalidation requires an IDR even if the link slows afterwards.
      if (due == FramePurpose::changed_content && dip_min_rate_bps_ > 0 && target >= recovery_rate &&
          debt <= 20000 && queue_ms_ < 20 &&
          now - last_idr_us_ >= 2000000 &&
          now - last_clarity_refresh_us_ >= 3000000 &&
          Admission::allow_discretionary_idr(debt, idr_cost_us(width_, height_), eff_fps)) {
        dip_min_rate_bps_ = 0;
        last_clarity_refresh_us_ = now;
        if (nvenc_ && negotiated_.rfi && has_ack_.load()) {
          pending_rfi_ = true;
          pending_rfi_ack_ = last_ack_frame_.load();
        } else {
          deferred_key_ = true;
        }
        rdpt_host_detail::write_local_log("ANOMALY_CLARITY_REFRESH");
      }
      const bool forced = force_key_.load();
      const bool guarded = [&] {
        std::lock_guard admission_lock(admission_mutex_);
        return admission_.recovery_in_flight(now);
      }() || now < recovery_guard_until_us_ || now < key_guard_until_us_;
      const bool key_allowed = !guarded && now - last_idr_us_ >= min_idr_gap_us_.load();
      const int64_t rfi_gap = std::clamp<int64_t>(int64_t(link_.rtt_ms() * 2200.0), 180000, 650000);
      const int64_t same_ack_gap = int64_t(link_.rtt_ms() * 2000.0);
      bool requested_key = false;
      std::optional<uint32_t> rfi_ack;
      {
        std::lock_guard lock(sender_mutex_);
        if (has_ack_ && nvenc_) nvenc_->observe_ack(last_ack_frame_.load());
        if (pending_rfi_ && (!has_ack_ || pending_rfi_ack_ != last_ack_frame_.load()))
          pending_rfi_ = false;
        requested_key = (receiver_needs_key_ && (forced || key_allowed)) ||
                        (forced && receiver_needs_rfi_);
        if (forced || requested_key || (deferred_key_ && key_allowed)) {
          receiver_needs_key_ = receiver_needs_rfi_ = false;
        } else if (!guarded && !idr_required_ && (receiver_needs_rfi_ || pending_rfi_) &&
                   now - last_rfi_us_ >= rfi_gap &&
                   (last_ack_frame_.load() != last_rfi_ack_ || now - last_rfi_us_ >= same_ack_gap)) {
          if (has_ack_) rfi_ack = last_ack_frame_.load();
          receiver_needs_rfi_ = pending_rfi_ = false;
        }
        recovery_wanted_ = receiver_needs_key_ || receiver_needs_rfi_;
      }
      bool rfi = false;
      if (rfi_ack) {
        last_rfi_us_ = now;
        last_rfi_ack_ = *rfi_ack;
        if (nvenc_ && nvenc_->invalidate_refs_after(*rfi_ack)) {
          rfi = true;
          std::cout << "RDPT_RFI ack_frame=" << *rfi_ack << '\n';
        } else {
          // A partial invalidation can leave the DPB unusable. Do not submit
          // another delta while waiting for the minimum IDR gap to expire.
          idr_required_ = deferred_key_ = true;
        }
      }
      const bool key = forced || requested_key || (deferred_key_ && key_allowed);
      if (!key && (idr_required_ || (!rfi && !due))) continue;
      // An encoder's first key for changed pixels is still content. Only a
      // recovery IDR or a successful invalidation may jump the cadence.
      // Guarded requests keep their retry timer without relabeling ordinary work.
      const bool recovering = rfi || requested_key || (key && (deferred_key_ || !due));
      if (!recovering && now + 1500 < next_encode_us_) {
        timer = awaiting ? std::min(next_encode_us_, now + 3000) : next_encode_us_;
        if (recovery_wanted_ || pending_rfi_ || deferred_key_) timer = std::min(timer, now + 5000);
        continue;
      }
      const FramePurpose purpose = recovering ? FramePurpose::recovery : *due;
      if (purpose == FramePurpose::recovery && idle_announced_) {
        leave_idle();
        activity_.wake(now, false);
      }
      if (purpose == FramePurpose::refinement &&
          (debt > 20000 || queue_ms_.load() > 20 || !activity_.can_refine(rdpplus::rdpt::link_now_us()))) continue;
      std::vector<webrtc::VideoFrameType> types{key ? webrtc::VideoFrameType::kVideoFrameKey : webrtc::VideoFrameType::kVideoFrameDelta};
      std::optional<webrtc::VideoFrame> scaled_frame;
      const webrtc::VideoFrame* enc_frame = &(*frame);
      if (enc_w != w || enc_h != h) {
        auto src_i420 = frame->video_frame_buffer()->ToI420();
        if (!src_i420) {
          if (recover_device_loss(frame, now)) continue;
          rdpt_host_detail::write_local_log("RDPT_ENCODER readback_failed");
          failed_ = true;
          continue;
        }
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
      submission_ = {purpose, activity_.generation(), target, eff_fps, rfi};
      if (mf_) mf_->set_submission(submission_);
      const auto rc = encoder_->Encode(*enc_frame, &types);
      if (rc == WEBRTC_VIDEO_CODEC_OK) {
        activity_.submitted(submission_, now);
        if (mf_ && mf_->awaiting_output()) timer = now + 3000;
        else if (pending_rfi_ || deferred_key_ || recovery_wanted_) timer = now + 5000;
        else if (purpose == FramePurpose::refinement || purpose == FramePurpose::recovery) timer = now;
        else timer = activity_.next_timer(now, negotiated_.idle);
        encode_errors_ = 0;
      } else if (recover_device_loss(frame, now)) {
        timer = now + 50000;
      } else if (rc == WEBRTC_VIDEO_CODEC_NO_OUTPUT) {
        // Transient MFT input pressure. Keep the previous desktop reference.
        if (key || rfi) {
          force_key_ = true;
          if (recovering) deferred_key_ = true;
        }
      } else if (mf_ || rc == WEBRTC_VIDEO_CODEC_ENCODER_FAILURE ||
                 rc == WEBRTC_VIDEO_CODEC_ERR_PARAMETER || ++encode_errors_ > 30) {
        std::cout << "RDPT_ENCODER encode_failed rc=" << rc << '\n';
        failed_ = true;
      } else {
        if (encode_errors_ == 1) std::cerr << "RDPT_ENCODER retry_after_error rc=" << rc << '\n';
        force_key_ = true;
        if (recovering) deferred_key_ = true;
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
    plan_published_ = false;
    published_plan_w_ = published_plan_h_ = published_plan_fps_ = 0;
    published_plan_gen_ = 0;
    plan_changed_us_ = 0;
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
         << " idle=" << idle_announced_ << " generation=" << activity_.generation()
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
  rdpt_host_detail::DesktopActivity activity_;
  rdpt_host_detail::FrameSubmission submission_;
  bool idle_announced_ = false;
  uint32_t idle_epoch_ = 0;
  int64_t renew_at_ = 0;
  std::atomic<bool> recovery_wanted_{false};
  std::optional<uint32_t> feedback_seq_, sent_frame_;
  std::optional<rdpplus::rdpt::IdleMessage> awaiting_idle_ack_;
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
  std::optional<std::string> answer_;
  std::deque<std::string> controls_;
  std::function<void()> control_ready_;
  rdpplus::rdpt::Answer negotiated_{};
  std::mutex frame_mutex_;
  std::condition_variable cv_;
  std::optional<webrtc::VideoFrame> pending_;
  bool signaled_ = false, input_activity_ = false;
  std::unique_ptr<NvEncoder> warm_nvenc_;
  std::unique_ptr<webrtc::VideoEncoder> encoder_;
  NvEncoder* nvenc_ = nullptr;
  MfH264Encoder* mf_ = nullptr;
  bool force_mf_ = false, use_nvenc_ = false;
  std::atomic<bool> mf_hw_fallback_{false};
  int width_ = 0, height_ = 0, encode_errors_ = 0, applied_fps_ = 0;
  int device_restarts_ = 0;
  int64_t last_device_loss_us_ = 0;
  int floor_width_ = 0, floor_height_ = 0;
  bool resolution_floor_hit_ = false, resolution_floor_pressure_ = false;
  uint32_t applied_ = 0, frame_id_ = 0, pending_rfi_ack_ = 0;
  uint32_t last_rfi_ack_ = UINT32_MAX;
  int64_t last_idr_us_ = 0, last_rfi_us_ = 0;
  std::atomic<int64_t> min_idr_gap_us_{400000};
  bool deferred_key_ = false, pending_rfi_ = false, idr_required_ = false;
  std::atomic<bool> has_ack_{false};
  std::atomic<uint32_t> last_ack_frame_{0};
  std::atomic<uint32_t> frames_{0}, keyframes_{0}, flushes_{0};
  std::atomic<uint16_t> queue_ms_{0};
  std::atomic<int> last_qp_{-1};
  std::atomic<uint32_t> last_delivered_bps_{0};
};
