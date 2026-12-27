#pragma once
// RDPT desktop video through one authenticated server relay. Transport selection
// completes before desktop presentation. A running session keeps its relay.
// Control and tick run on the signaling thread. Reception and decoding use workers.
#include "rdpplus/rdpt/udp_link.hpp"
#include "rdpplus/rdpt/receiver.hpp"
#include "rdpplus/rdpt/rate.hpp"
#include "rdpplus/rdpt/control.hpp"
#include "rdpplus/rdpt/wire.hpp"
#include "mf_decoder.hpp"
#include "api/video/encoded_image.h"
#include <algorithm>
#include <condition_variable>
#include <cmath>
#include <deque>
#include <functional>
#include <iomanip>
#include <random>
#include <sstream>

namespace viewer_rdpt {
inline bool has_media_progress(uint64_t media_bytes, uint64_t decoded_frames,
                               int64_t video_timestamp_ms) {
  return media_bytes != 0 || decoded_frames != 0 || video_timestamp_ms != 0;
}
inline bool client_stall_due(bool idle_active, int64_t frame_age_ms) {
  return !idle_active && frame_age_ms > 15000;
}
inline bool keyframe_request_due(int64_t now_ms, int64_t last_key_ask_ms,
                                 int64_t throttle_ms) {
  return now_ms - last_key_ask_ms >= throttle_ms;
}
}  // namespace viewer_rdpt

class RdptViewer final : public webrtc::DecodedImageCallback {
 public:
  struct Relay { std::vector<rdpplus::rdpt::Candidate> entries; std::string username, password; };
  struct Hooks {
    std::function<bool(const std::string&)> send;              // control text on the RDPT channel
    std::function<void(const webrtc::VideoFrame&)> frame;      // decode thread (I420 fallback)
    viewer_mf::Decoder::RgbaCallback rgba_frame;
    viewer_mf::AllocatePixels allocate;
    std::function<void()> wake;
    std::function<void(const std::string&)> event;             // diagnostics line
  };
  enum class State { offered, probing, starting, active, stopped };
  RdptViewer(Relay relay, Hooks hooks, std::shared_ptr<viewer_mf::MetricsWindow> metrics = nullptr)
      : relay_(std::move(relay)), hooks_(std::move(hooks)),
        key_(random_key()), session_(random_session()), link_(key_, rdpplus::rdpt::to_host, rdpplus::rdpt::to_client),
        mf_decoder_(std::move(metrics)), receiver_(session_) {
    std::random_device rd;
    for (auto& b : token_) b = uint8_t(rd());
  }
  ~RdptViewer() override { shutdown(); }
  RdptViewer(const RdptViewer&) = delete;
  RdptViewer& operator=(const RdptViewer&) = delete;

  bool use_relay() const { return !relay_.entries.empty() && !relay_.username.empty() && !relay_.password.empty(); }
  void begin() {
    started_ms_ = ms();
    if (!use_relay()) { stop("no_relay", false); return; }
    relay_.entries.resize(1);
    if (hooks_.wake) link_.set_transport_locked_callback(hooks_.wake);
    if (!link_.open_ex([this](const uint8_t* p, size_t n, bool recovered) { on_packet(p, n, recovered); })) { stop("socket", true); return; }
    if (!link_.set_relay(relay_.entries, token_, rdpplus::rdpt::relay_client, relay_.username, relay_.password)) { stop("no_relay", false); return; }
    running_ = true;
    decoder_ = std::thread([this] { decode_loop(); });
    rdpplus::rdpt::Offer offer;
    offer.key = key_; offer.session = session_;
    offer.rfi = offer.prio = offer.t1 = offer.deliv = offer.swfec = true;
    offer.hevc = viewer_mf::Decoder::hevc_available();
    rdpplus::rdpt::apply_feature_defaults(offer); // idle, decack, pack, swrs and fast
    // Synchronous MFT output can retain the final input without draining it.
    offer.idle = false;
    offer.relay_token = token_; offer.relays = relay_.entries;
    offered_ = offer;
    state_=State::offered;
    hooks_.event("RDPT_OFFER relays="+std::to_string(relay_.entries.size()));
    if(!hooks_.send(rdpplus::rdpt::encode_offer(offer))){stop("channel",false);return;}
    feedback_ = std::thread([this] { feedback_loop(); });
  }
  // Text from the host on the RDPT channel.
  void control(const std::string& text) {
    if (state_ == State::stopped) return;
    const auto kind = rdpplus::rdpt::control_kind(text);
    if (kind == "rdpt-answer") {
      if (state_ != State::offered) return;
      auto answer = rdpplus::rdpt::decode_answer(text);
      if (!answer || rdpplus::rdpt::capability_lines(*answer) !=
          rdpplus::rdpt::capability_lines(rdpplus::rdpt::negotiate_features(offered_, *answer)) ||
          !link_.set_negotiated(*answer, session_)) {
        stop("bad_answer", true);
        return;
      }
      {
        std::lock_guard lock(rx_mutex_);
        negotiated_ = *answer;
        receiver_.set_negotiated(*answer);
      }
      {
        std::lock_guard lock(decode_mutex_);
        codec_locked_hevc_ = answer->hevc;
        answered_ = true;
      }
      decode_cv_.notify_one();
      state_ = State::probing;
      hooks_.event(std::string("RDPT_ANSWER relay=1 rfi=")+(answer->rfi?"1":"0")+" prio="+(answer->prio?"1":"0")+" t1="+(answer->t1?"1":"0")+" deliv="+(answer->deliv?"1":"0")+" swfec="+(answer->swfec?"1":"0")+" swrs="+(answer->swrs?"1":"0")+" hevc="+(answer->hevc?"1":"0"));
      tick(); // the authenticated PONG can precede the SCTP answer
    } else if (auto idle = rdpplus::rdpt::decode_idle(text)) {
      {
        std::lock_guard lock(rx_mutex_);
        if (!negotiated_.idle || !idle_.request(idle->epoch, idle->final_frame, rdpplus::rdpt::link_now_us())) return;
        sync_idle_locked();
      }
      hooks_.event("RDPT_IDLE_REQUEST epoch=" + std::to_string(idle->epoch) + " final_frame=" + std::to_string(idle->final_frame));
    } else if (auto live = rdpplus::rdpt::decode_live(text)) {
      {
        std::lock_guard lock(rx_mutex_);
        if (!negotiated_.idle || !idle_.live(*live)) return;
        sync_idle_locked();
      }
      hooks_.event("RDPT_LIVE epoch=" + std::to_string(*live));
    } else if (kind == "rdpt-rfi") {
      const bool on = text.size() >= 2 && text.substr(text.size() - 2) == " 1";
      { std::lock_guard lock(rx_mutex_); receiver_.set_rfi_enabled(on && negotiated_.rfi); }
      hooks_.event(std::string("RDPT_RFI_MODE rfi=") + (on ? "1" : "0"));
    } else if (kind == "rdpt-reject") {
      stop("host_" + clean(text.size() > 12 ? text.substr(12) : "rejected"), false);
    } else if (kind == "rdpt-stop") {
      stop(text.find("silent") != std::string::npos ? std::string("host_silent") : "host_" + clean(text.size() > 10 ? text.substr(10) : "stop"), false);
    }
  }
  // Called by the signaling wakeup. Timers remain bounded, while packet and
  // control callbacks wake the owner immediately instead of a 100 ms poll.
  void tick() {
    if (state_ == State::stopped) return;
    const int64_t now = ms();
    switch (state_) {
      case State::offered: if (now - started_ms_ > 4500) { stop("no_answer", true); return; } break;
      case State::probing:
        if (link_.locked()) {
          path_ = link_.path_kind();
          hooks_.event("RDPT_PATH " + path_ + " rtt_ms=" + std::to_string(int(link_.rtt_ms())));
          streaming_ = true;
          starting_ms_ = now;
          state_ = State::starting;
          if (!hooks_.send("rdpt-start")) { stop("channel", false); return; }
        } else if (now - started_ms_ > 5000) { stop("no_path", true); return; }
        break;
      // Match Android's playback guard: allow 4.5 s without media, extending
      // to 6 s only when media has arrived but the first frame is still pending.
      case State::starting: {
        // PING/PONG keeps the transport alive but says nothing about media.
        const bool media_progress = viewer_rdpt::has_media_progress(
            bytes_.load(std::memory_order_relaxed), frames_.load(std::memory_order_relaxed),
            last_media_capture_ms_.load(std::memory_order_relaxed));
        if (!first_shown_ && media_progress && now - starting_ms_ > 500 &&
            viewer_rdpt::keyframe_request_due(now, last_key_ask_ms_, 750)) {
          // If the MFT silently discarded the first IDR there may be no
          // later output on a static desktop to expose the missing sample.
          last_key_ask_ms_ = now;
          key_wanted_ = true;
        }
        if (now - starting_ms_ > (media_progress ? 6000 : 4500)) { stop("no_video", true); return; }
        break;
      }
      case State::active: break;  // stalls are judged below: suspect after 2.5 s, stopped after 15 s
      case State::stopped: return;
    }
    if (decoder_failed_) { stop("decoder", true); return; }
    if (state_ == State::starting && first_shown_) {
      state_ = State::active;
      active_at_ms_ = now;
      hooks_.event("RDPT_DECODER_ACTIVE path=" + link_.path_kind() + " elapsed_ms=" + std::to_string(now - started_ms_) + " decoder=Media Foundation");
    }
    if (state_ == State::active) {
      const auto idle_state = idle_status();
      const bool idle_active = idle_state.active;
      if (idle_active) suspect_ = false;
      // A brief outage keeps the session (and the last picture): "suspect" until frames flow steadily again.
      const int64_t heard = link_.last_heard_us();
      const int64_t quiet = heard ? (rdpplus::rdpt::link_now_us() - heard) / 1000 : 0, frame_age = now - std::max(last_frame_ms_.load(), live_since_ms_.load());
      if (quiet > 15000) { stop("silent", true); return; }
      if (!idle_active && frame_age > 15000) { stop("client_stall", true); return; }
      if (!idle_active && !suspect_ && (quiet > 2500 || frame_age > 2500)) {
        suspect_ = true; suspect_since_ = now - std::max(quiet, frame_age);
        recovery_times_.clear(); last_recovery_frames_ = frames_.load();
        hooks_.event("RDPT_SUSPECT reason=" + std::string(quiet > 2500 ? "silent" : "no_frame") + " quiet_ms=" + std::to_string(quiet) + " frame_age_ms=" + std::to_string(frame_age));
      } else if (!idle_active && suspect_) {
        const uint64_t cur_frames = frames_.load();
        const uint64_t delta = std::min<uint64_t>(3, cur_frames > last_recovery_frames_ ? cur_frames - last_recovery_frames_ : 0);
        for (uint64_t i = 0; i < delta; ++i) recovery_times_.push_back(now);
        last_recovery_frames_ = cur_frames;
        while (!recovery_times_.empty() && now - recovery_times_.front() > 1500) recovery_times_.pop_front();
        if (quiet <= 1500 && frame_age <= 1500 && recovery_times_.size() >= 3) {
          suspect_ = false;
          recovery_times_.clear();
          hooks_.event("RDPT_RECOVERED after_ms=" + std::to_string(now - suspect_since_));
        }
      }
      // Packets are back but nothing decodes: the reference chain is gone, ask for a key frame.
      if (!idle_state.settled_picture && quiet < 1000 && frame_age > 1200 &&
          viewer_rdpt::keyframe_request_due(now, last_key_ask_ms_, 1250)) {
        last_key_ask_ms_ = now;
        { std::lock_guard lock(decode_mutex_); decode_queue_.clear(); waiting_key_ = true; }
        key_wanted_ = true;
      }
    }
    if (streaming_) {
      const int64_t heard = link_.last_heard_us();
      if (state_ != State::active && heard && rdpplus::rdpt::link_now_us() - heard > 2500000) { stop("silent", true); return; }
    }
  }
  void stop(const std::string& reason, bool tell) {
    if (state_ == State::stopped) return;
    const bool was_active = state_ == State::active;
    if (was_active) active_for_ms_ = ms() - active_at_ms_;
    state_ = State::stopped;
    reason_ = reason;
    if (tell && hooks_.send) hooks_.send("rdpt-stop " + reason);
    shutdown();
    hooks_.event("RDPT_STOP reason=" + reason + " active=" + (was_active ? "1" : "0") + " frames=" + std::to_string(frames_.load()) +
                 " relay=" + (!use_relay() ? "-" : link_.relay_refused() ? "refused" : link_.relay_bound() ? (link_.relay_peer_bound() ? "ready" : "bound") : "binding") +
                 " relay_entries=" + std::to_string(relay_.entries.size()) + " locked=" + (link_.locked() ? "1" : "0") + " path=" + link_.path_kind() + " packets=" + std::to_string(packets_));
  }
  State state() const { return state_; }
  bool stopped() const { return state_ == State::stopped; }
  bool active() const { return state_ == State::active; }
  bool suspect() const { return suspect_; }                       // active, but stalled or silent for 2.5 s or more
  bool committed() const { return host_active_notified_; }
  void submitted() {
    if((state_!=State::starting&&state_!=State::active)||host_active_notified_)return;
    host_active_notified_=true;
    if(!hooks_.send("rdpt-active")){stop("channel",false);return;}
    hooks_.event("RDPT_ACTIVE path="+link_.path_kind()+" presentation=submitted");
  }
  int64_t active_for_ms() const { return active_for_ms_; }       // how long the stopped session had been active
  const std::string& reason() const { return reason_; }
  bool relayed() const { return link_.relayed(); }
  struct IdleStatus { bool active; uint32_t epoch; uint64_t revision; bool settled_picture = false; };
  IdleStatus idle_status() {
    std::lock_guard lock(rx_mutex_);
    return {idle_.active(), idle_.epoch(), idle_revision_, idle_.settled_picture()};
  }
  bool idle() { return idle_status().active; }
  std::string path() const { return link_.path_kind(); }
  double rtt_ms() const { return link_.rtt_ms(); }
  uint64_t frames() const { return frames_.load(); }
  uint64_t bytes() const { return bytes_.load(); }
  uint64_t packets_received() { std::lock_guard lock(rx_mutex_); return packets_; }
  uint64_t packets_lost() { std::lock_guard lock(rx_mutex_); return lost_; }
  uint64_t dropped_frames() { std::lock_guard lock(rx_mutex_); return receiver_.dropped_frames(); }
  rdpplus::rdpt::UdpLink& link() { return link_; }  // tests: simulated loss
  // One diagnostics line, like RDPT_SAMPLE on Android.
  std::string sample() {
    std::ostringstream s;
    std::lock_guard lock(rx_mutex_);
    s << "RDPT_SAMPLE path=" << link_.path_kind() << " relay=" << (!use_relay() ? "-" : link_.relay_refused() ? "refused" : link_.relay_bound() ? (link_.relay_peer_bound() ? "ready" : "bound") : "binding")
      << " rtt_ms=" << int(link_.rtt_ms()) << " packets=" << packets_ << " lost=" << lost_ << " recovered=" << receiver_.recovered_shards()
      << " feedback_errors=" << feedback_errors_ << " dropped=" << receiver_.dropped_frames() << " t1_drops=" << receiver_.t1_dropped() << " t1_q_drops=" << t1_queue_drops_.load() << " swfec_rec=" << link_.swfec_recovered() << " codec=" << (codec_locked_hevc_ ? "hevc" : "h264") << " queue_ms=" << delay_.value() << " frames=" << frames_.load() << " decode_errors=" << decode_errors_.load();
    s << " device_resets=" << device_resets_.load()
      << " last_decode_hresult=0x" << std::hex << uint32_t(last_decode_hresult_.load());
    return s.str();
  }

  int32_t Decoded(webrtc::VideoFrame& frame) override {
    frames_++;
    last_frame_ms_ = ms();
    if (hooks_.frame) hooks_.frame(frame);
    first_shown_ = true;
    return 0;
  }

 private:
  static int64_t ms() { return rdpplus::rdpt::link_now_us() / 1000; }
  static std::array<uint8_t, 32> random_key() {
    std::array<uint8_t, 32> k{};
    if (BCryptGenRandom(nullptr, k.data(), ULONG(k.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) { std::random_device rd; for (auto& b : k) b = uint8_t(rd()); }
    return k;
  }
  static uint32_t random_session() { std::random_device rd; uint32_t s = rd(); return s ? s : 1; }
  static std::string clean(const std::string& t) {
    std::string out;
    for (char c : t) { if (out.size() >= 32) break; if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_') out += c; }
    return out.empty() ? "unknown" : out;
  }
  struct QueuedFrame {
    rdpplus::rdpt::Frame frame;
    int64_t enqueued_us = 0;
    bool droppable = false;
  };
  static constexpr int64_t kSoftBackpressureUs = 70000;   // 70 ms: shed confirmed T1 frames first
  static constexpr int64_t kHardBackpressureUs = 180000;  // 180 ms: unrecoverable backlog -> IDR reset
  static constexpr size_t kMaxDecodeQueue = 24;           // memory safety cap

  void sync_idle_locked() {
    const bool active = idle_.active();
    if (link_.idle() != active) {
      if (!active) live_since_ms_ = ms();
      link_.set_idle(active);
      ++idle_revision_;
      feedback_cv_.notify_one();
    }
    receiver_.set_idle_epoch(idle_.acknowledgement());
  }

  // UdpLink::receive_payload validates the complete BUNDLE (2..4 non-nested
  // shards, <=1206 bytes) and WINDOW_PARITY (negotiated SWRS rows 0..190,
  // windows 4..64) before dispatch. Only SHARDs enter the receiver, once.
  void on_packet(const uint8_t* p, size_t n, bool recovered) {
    if (!running_ || !streaming_) return;
    std::lock_guard lock(rx_mutex_);
    const auto h = rdpplus::rdpt::decode_shard(p, n, negotiated_.idle);
    if (!h || h->session != session_) return;
    const int64_t now_us = rdpplus::rdpt::link_now_us();
    if (!recovered) {
      ++packets_;
      bytes_ += n + rdpplus::rdpt::envelope_overhead + 48;
      const int64_t arrival = now_us / 1000;
      delay_.arrival(arrival, h->capture_ms);
      receiver_.set_queue_delay_ms(delay_.value());
      if (jitter_initialized_) {
        const double transit_delta = double((arrival - last_arrival_ms_) - (h->capture_ms - last_capture_ms_));
        jitter_ms_ += (std::abs(transit_delta) - jitter_ms_) / 16.0;
      } else jitter_initialized_ = true;
      last_arrival_ms_ = arrival; last_capture_ms_ = h->capture_ms;
      receiver_.set_jitter_ms(int(jitter_ms_));
    }
    last_media_capture_ms_ = h->capture_ms;
    idle_.observe(h->frame);
    sync_idle_locked();
    // Synthetic RS shards repair media but never advance delivery or loss.
    auto done = receiver_.on_packet(now_us, p, n, !recovered);
    if (!done.empty()) queue_locked(std::move(done), now_us);
  }
  // Caller must hold rx_mutex_.
  void queue_locked(std::vector<rdpplus::rdpt::Frame> frames, int64_t now_us) {
    std::vector<QueuedFrame> batch;
    batch.reserve(frames.size());
    for (auto& f : frames) {
      const bool droppable = f.droppable && !f.key && !f.recovery;
      batch.push_back(QueuedFrame{std::move(f), now_us, droppable});
    }
    std::lock_guard lock(decode_mutex_);
    for (auto& qf : batch) {
      if (waiting_key_ && !qf.frame.key) continue;
      // A new IDR supersedes every undecoded frame before it, even at queue capacity.
      if (qf.frame.key) decode_queue_.clear();
      waiting_key_ = false;
      decode_queue_.push_back(std::move(qf));
    }
    // Soft backpressure (~70 ms): shed confirmed droppable (T1) frames that are themselves aged enough.
    while (!decode_queue_.empty() && now_us - decode_queue_.front().enqueued_us >= kSoftBackpressureUs) {
      auto drop_it = std::find_if(decode_queue_.begin(), decode_queue_.end(),
          [now_us](const QueuedFrame& q) {
            return q.droppable && !q.frame.key && !q.frame.recovery &&
                   now_us - q.enqueued_us >= kSoftBackpressureUs;
          });
      if (drop_it == decode_queue_.end()) break;
      decode_queue_.erase(drop_it);
      t1_queue_drops_.fetch_add(1, std::memory_order_relaxed);
    }
    // Hard reset only when unrecoverable backlog exceeds ~180 ms or memory safety cap (24 frames).
    if (!decode_queue_.empty() &&
        (now_us - decode_queue_.front().enqueued_us >= kHardBackpressureUs || decode_queue_.size() > kMaxDecodeQueue)) {
      decode_queue_.clear();
      waiting_key_ = true;
      key_wanted_ = true;
    }
    decode_cv_.notify_one();
  }
  void feedback_loop() {
    std::unique_lock lock(rx_mutex_);
    bool repairing = false;
    while (running_) {
      const auto now_us = rdpplus::rdpt::link_now_us();
      if (streaming_ && link_.locked()) {
        if (key_wanted_.exchange(false)) receiver_.require_key();
        receiver_.set_rtt_ms(link_.rtt_ms());
        receiver_.set_queue_delay_ms(delay_.value());
        auto freed = receiver_.poll(now_us);
        if (!freed.empty()) queue_locked(std::move(freed), now_us);
        // A frame being assembled is normal. Only switch to repair cadence
        // for a key/RFI request or outstanding NACKs.
        const bool pending = receiver_.recovery_pending();
        const bool recovering = receiver_.key_needed() || receiver_.recovery_needed() || (repairing && pending);
        idle_.update(link_.last_relay_verified_us(), now_us, pending);
        sync_idle_locked();
        if (link_.feedback_due(now_us, recovering)) {
          auto fb = receiver_.feedback(now_us);
          repairing = !fb.nacks.empty();
          fb.delay_ms = delay_.value();
          lost_ += fb.lost;
          // wire.hpp serializes ack, delivery pair, decodedFrame, idleEpoch
          // in bit order. Stay under the fence until send to serialize LIVE.
          if (!link_.send_now(rdpplus::rdpt::encode_feedback(fb)) && running_) ++feedback_errors_;
        }
      }
      const int64_t wait_us = idle_.active()
          ? std::clamp<int64_t>(link_.feedback_wait_us(rdpplus::rdpt::link_now_us(), false), 1000, 1000000)
          : 2000;
      feedback_cv_.wait_for(lock, std::chrono::microseconds(wait_us));
    }
  }
  void configure_decoder(viewer_mf::Decoder::Codec codec) {
    mf_decoder_.set_allocator(hooks_.allocate);
    mf_decoder_.set_output_filter([this](uint32_t id, bool final_static) {
      std::lock_guard lock(rx_mutex_);
      const bool show = idle_.decoded(id, final_static);
      if (negotiated_.decack) receiver_.set_decoded_frame(idle_.decoded_frame());
      sync_idle_locked();
      return show && running_;
    });
    if (hooks_.rgba_frame) {
      mf_decoder_.set_rgba_callback([this](uint32_t w, uint32_t h, int64_t timestamp_us, viewer_mf::Pixels rgba) {
        ++frames_; last_frame_ms_ = ms();
        hooks_.rgba_frame(w, h, timestamp_us, std::move(rgba));
        first_shown_ = true;
      });
    } else {
      mf_decoder_.RegisterDecodeCompleteCallback(this);
    }
    mf_decoder_.prewarm(codec);
  }
  void decode_loop() {
    using Codec = viewer_mf::Decoder::Codec;
    try {
      // Create device, manager and MFT here, overlapping relay negotiation.
      configure_decoder(Codec::h264);
      {
        std::unique_lock lock(decode_mutex_);
        decode_cv_.wait(lock, [&] { return !running_ || answered_; });
      }
      if (running_ && codec_locked_hevc_) configure_decoder(Codec::hevc);
      decode_frames();
    } catch (const std::exception& e) {
      std::cerr << "RDPT_DECODER_FAILURE " << e.what() << '\n';
      decoder_failed_ = true;
    }
    mf_decoder_.Release();  // COM teardown must run on the initializing thread
  }
  void decode_frames() {
    uint32_t timestamp = 0;
    int errors = 0, consecutive_device_losses = 0;
    while (running_) {
      rdpplus::rdpt::Frame f;
      {
        std::unique_lock lock(decode_mutex_);
        decode_cv_.wait_for(lock, std::chrono::milliseconds(50), [&] { return !running_ || !decode_queue_.empty(); });
        if (!running_ || decode_queue_.empty()) continue;
        const int64_t now_us = rdpplus::rdpt::link_now_us();
        while (decode_queue_.size() > 1 &&
               decode_queue_.front().droppable &&
               !decode_queue_.front().frame.key &&
               !decode_queue_.front().frame.recovery &&
               now_us - decode_queue_.front().enqueued_us >= kSoftBackpressureUs) {
          decode_queue_.pop_front();
          t1_queue_drops_.fetch_add(1, std::memory_order_relaxed);
        }
        f = std::move(decode_queue_.front().frame); decode_queue_.pop_front();
      }
      auto vh = rdpplus::rdpt::decode_video_header(f.data.data(), f.data.size());
      if (!vh || f.data.size() <= rdpplus::rdpt::video_header_size || vh->codec != (codec_locked_hevc_ ? 1 : 0)) continue;
      webrtc::EncodedImage image;
      image.SetEncodedData(webrtc::EncodedImageBuffer::Create(f.data.data() + rdpplus::rdpt::video_header_size, f.data.size() - rdpplus::rdpt::video_header_size));
      timestamp += 1500;  // 90 kHz at 60 fps; only uniqueness matters to the decoder
      image.SetRtpTimestamp(timestamp);
      image._encodedWidth = vh->width; image._encodedHeight = vh->height;
      image._frameType = vh->key ? webrtc::VideoFrameType::kVideoFrameKey : webrtc::VideoFrameType::kVideoFrameDelta;
      if (mf_decoder_.decode_rdpt(image, f.id, f.final_static) != 0) {
        ++decode_errors_;
        const HRESULT hr = mf_decoder_.last_hresult;
        last_decode_hresult_ = hr;
        {
          std::lock_guard lock(decode_mutex_);
          decode_queue_.clear();
          waiting_key_ = true;
          key_wanted_ = true;
        }
        feedback_cv_.notify_one();
        if (viewer_mf::device_lost(hr)) {
          // Device loss invalidates the manager, MFT and all surfaces. A
          // previous bitstream error must not consume the device retry budget.
          if (++consecutive_device_losses >= 3) { decoder_failed_ = true; break; }
          ++device_resets_;
          std::cerr << "RDPT_DEVICE_RESET " << mf_decoder_.last_error << " requesting_idr=1\n";
        } else if (++errors >= 3) { decoder_failed_ = true; break; }
        // prewarm releases and rebuilds the D3D device and transform on this
        // same COM thread. Only an IDR can repopulate the queue after reset.
        configure_decoder(mf_decoder_.codec());
      } else if (vh->key) errors = consecutive_device_losses = 0;
    }
  }
  void shutdown() {
    {
      std::scoped_lock lock(rx_mutex_, decode_mutex_);
      running_ = false;
    }
    feedback_cv_.notify_all();
    decode_cv_.notify_all();
    if (feedback_.joinable()) feedback_.join();
    link_.stop();
    if (decoder_.joinable()) decoder_.join();
  }

  Relay relay_;
  Hooks hooks_;
  const std::array<uint8_t, 32> key_;
  const uint32_t session_;
  rdpplus::rdpt::RelayToken token_{};
  rdpplus::rdpt::UdpLink link_;
  viewer_mf::Decoder mf_decoder_;
  std::atomic<bool> codec_locked_hevc_{false};
  std::atomic<bool> running_{false}, streaming_{false}, first_shown_{false}, decoder_failed_{false}, key_wanted_{false};
  State state_ = State::offered;
  std::string reason_, path_ = "-";
  int64_t started_ms_ = 0, starting_ms_ = 0, active_at_ms_ = 0, active_for_ms_ = 0, suspect_since_ = 0, last_key_ask_ms_ = 0;
  std::deque<int64_t> recovery_times_;
  uint64_t last_recovery_frames_ = 0;
  bool suspect_ = false, host_active_notified_ = false, answered_ = false;
  rdpplus::rdpt::Offer offered_{};
  rdpplus::rdpt::Answer negotiated_{};
  viewer_rdpt::IdleFence idle_;
  std::condition_variable feedback_cv_;
  uint64_t idle_revision_ = 0, feedback_errors_ = 0;
  std::atomic<int64_t> live_since_ms_{0};
  std::atomic<int64_t> last_frame_ms_{0};
  std::atomic<int64_t> last_media_capture_ms_{0};
  std::atomic<uint64_t> frames_{0}, bytes_{0};
  std::atomic<int> decode_errors_{0};
  std::atomic<unsigned> device_resets_{0};
  std::atomic<HRESULT> last_decode_hresult_{S_OK};
  std::thread feedback_, decoder_;
  std::mutex rx_mutex_;
  rdpplus::rdpt::Receiver receiver_;
  rdpplus::rdpt::QueueDelay delay_;
  bool jitter_initialized_ = false;
  int64_t last_arrival_ms_ = 0, last_capture_ms_ = 0;
  double jitter_ms_ = 0;
  uint64_t packets_ = 0, lost_ = 0;
  std::atomic<uint64_t> t1_queue_drops_{0};
  std::mutex decode_mutex_;
  std::condition_variable decode_cv_;
  std::deque<QueuedFrame> decode_queue_;
  bool waiting_key_ = false;
};
