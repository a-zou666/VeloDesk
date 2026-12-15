#pragma once
// RDPT video for the Windows viewer: the same protocol, path selection, relay and fallback as
// Android (apps/android/.../rdpt/RdptVideo.kt), built on the C++ UdpLink and Receiver the host
// tests already use, decoding with the viewer's Media Foundation H264 decoder (mf_decoder.hpp).
//   begin() -> offer (key, session, candidates, relay) -> answer -> probing -> "rdpt-start"
//   -> first decoded frame -> "rdpt-active" (the host pauses WebRTC video).
// The owner (viewer.cpp) can stage WebRTC when suspect() turns true. Keep decoding
// through the handover so a recovered RDPT stream can cancel the switch.
// Threading: begin/control/tick/stop run on the caller's (signaling) thread only. Inside: the
// link's receive thread reassembles frames, a feedback thread reports every 10-30 ms, a decode
// thread owns the decoder and hands decoded frames to hooks.frame.
#include "rdpplus/rdpt/udp_link.hpp"
#include "rdpplus/rdpt/receiver.hpp"
#include "rdpplus/rdpt/rate.hpp"
#include "rdpplus/rdpt/control.hpp"
#include "rdpplus/rdpt/stun.hpp"
#include "mf_decoder.hpp"
#include "api/video/encoded_image.h"
#include <condition_variable>
#include <deque>
#include <functional>
#include <iomanip>
#include <random>
#include <sstream>

class RdptViewer final : public webrtc::DecodedImageCallback {
 public:
  struct Relay { std::vector<rdpplus::rdpt::Candidate> entries; std::string username, password; bool only = false; };
  struct Hooks {
    std::function<bool(const std::string&)> send;              // control text on the RDPT channel
    std::function<void(const webrtc::VideoFrame&)> frame;      // decode thread
    std::function<void(const std::string&)> event;             // diagnostics line
  };
  enum class State { gathering, offered, probing, starting, active, stopped };
  // Reasons after which a later attempt may work (a brief outage), as in RdptVideo.retryable.
  static bool retryable(const std::string& r) { return r == "silent" || r == "no_video" || r == "host_silent" || r == "decoder" || r == "client_stall"; }

  RdptViewer(std::vector<std::pair<std::string, uint16_t>> stun, Relay relay, Hooks hooks, bool loopback_only = false)
      : stun_(std::move(stun)), relay_(std::move(relay)), hooks_(std::move(hooks)), loopback_only_(loopback_only),
        key_(random_key()), session_(random_session()), link_(key_, rdpplus::rdpt::to_host, rdpplus::rdpt::to_client), receiver_(session_) {
    std::random_device rd;
    for (auto& b : token_) b = uint8_t(rd());
  }
  ~RdptViewer() override { shutdown(); }
  RdptViewer(const RdptViewer&) = delete;
  RdptViewer& operator=(const RdptViewer&) = delete;

  bool use_relay() const { return !relay_.entries.empty() && !relay_.username.empty(); }
  void begin() {
    started_ms_ = ms();
    if (relay_.only && !use_relay()) { stop("no_relay", false); return; }
    if (!link_.open([this](const uint8_t* p, size_t n) { on_packet(p, n); })) { stop("socket", true); return; }
    if (use_relay()) link_.set_relay(relay_.entries, token_, rdpplus::rdpt::relay_client, relay_.username, relay_.password);
    running_ = true;
    gatherer_ = std::thread([this] {
      std::vector<rdpplus::rdpt::Candidate> cands;
      if (!relay_.only) cands = link_.local_candidates(loopback_only_, true);
      const size_t local = cands.size();
      size_t stun = 0;
      // Gather public IPv4 while the standby relay binds. Automatic mode also offers direct IPv6.
      if (!loopback_only_ && !relay_.only) {
        for (const auto& c : link_.stun(stun_, use_relay() ? 250 : 600)) {
          if (std::find(cands.begin(), cands.end(), c) == cands.end() && cands.size() < rdpplus::rdpt::max_candidates) { cands.push_back(c); ++stun; }
        }
      }
      local_cands_ = local; stun_cands_ = stun;
      rdpplus::rdpt::Offer o;
      o.key = key_; o.session = session_; o.candidates = cands; o.rfi = true;
      if (use_relay()) { o.relay = true; o.relay_token = token_; o.relays = relay_.entries; }
      std::lock_guard lock(mutex_);
      offer_ = cands.empty() && !use_relay() ? std::string() : rdpplus::rdpt::encode_offer(o);
      offer_note_ = "RDPT_OFFER local=" + std::to_string(local) + " stun=" + std::to_string(stun) + " relays=" + std::to_string(use_relay() ? relay_.entries.size() : 0);
      offer_ready_ = true;
    });
    feedback_ = std::thread([this] { feedback_loop(); });
    decoder_ = std::thread([this] { decode_loop(); });
  }
  // Text from the host on the RDPT channel.
  void control(const std::string& text) {
    if (state_ == State::stopped) return;
    const auto kind = rdpplus::rdpt::control_kind(text);
    if (kind == "rdpt-answer") {
      auto cands = rdpplus::rdpt::decode_answer(text);
      if (!cands) { stop("bad_answer", true); return; }
      state_ = State::probing;
      remote_cands_ = cands->size();
      {
        std::lock_guard lock(rx_mutex_);
        receiver_.set_rfi_enabled(rdpplus::rdpt::answer_rfi(text));
      }
      hooks_.event("RDPT_ANSWER candidates=" + std::to_string(cands->size()) + " relay=" + (rdpplus::rdpt::answer_relay(text) ? "1" : "0") +
                   " rfi=" + (rdpplus::rdpt::answer_rfi(text) ? "1" : "0"));
      if (relay_.only && !rdpplus::rdpt::answer_relay(text)) { stop("no_relay", true); return; }
      link_.set_remote(relay_.only ? std::vector<rdpplus::rdpt::Candidate>{} : *cands, 8000, !relay_.only);
    } else if (kind == "rdpt-rfi") {
      const bool on = text.size() >= 2 && text.substr(text.size() - 2) == " 1";
      { std::lock_guard lock(rx_mutex_); receiver_.set_rfi_enabled(on); }
      hooks_.event(std::string("RDPT_RFI_MODE rfi=") + (on ? "1" : "0"));
    } else if (kind == "rdpt-reject") {
      stop("host_" + clean(text.size() > 12 ? text.substr(12) : "rejected"), false);
    } else if (kind == "rdpt-stop") {
      stop(text.find("silent") != std::string::npos ? std::string("host_silent") : "host_" + clean(text.size() > 10 ? text.substr(10) : "stop"), false);
    }
  }
  // Every ~100 ms on the caller's thread: offers, state timeouts, start/active messages.
  void tick() {
    if (state_ == State::stopped) return;
    const int64_t now = ms();
    {
      std::unique_lock lock(mutex_);
      if (offer_ready_ && state_ == State::gathering) {
        offer_ready_ = false;
        auto offer = offer_; auto note = offer_note_;
        lock.unlock();
        if (offer.empty()) { stop("no_candidates", true); return; }
        state_ = State::offered;
        hooks_.event(note);
        if (!hooks_.send(offer)) { stop("channel", false); return; }
      }
    }
    switch (state_) {
      case State::gathering: case State::offered: if (now - started_ms_ > 4500) { stop("no_answer", true); return; } break;
      case State::probing:
        if (link_.locked()) {
          path_ = link_.path_kind();
          hooks_.event("RDPT_PATH " + path_ + " rtt_ms=" + std::to_string(int(link_.rtt_ms())));
          streaming_ = true;
          state_ = State::starting;
          if (!hooks_.send("rdpt-start")) { stop("channel", false); return; }
        } else if (now - started_ms_ > 5000) { stop("no_path", true); return; }
        break;
      case State::starting: if (now - started_ms_ > 9000) { stop("no_video", true); return; } break;
      case State::active: break;  // stalls are judged below: suspect after 2.5 s, stopped after 15 s
      case State::stopped: return;
    }
    if (decoder_failed_) { stop("decoder", true); return; }
    if (state_ == State::starting && first_shown_) {
      state_ = State::active;
      active_at_ms_ = now;
      hooks_.send("rdpt-active");
      hooks_.event("RDPT_ACTIVE path=" + link_.path_kind() + " elapsed_ms=" + std::to_string(now - started_ms_) + " decoder=Media Foundation");
    }
    if (state_ == State::active) {
      // A brief outage keeps the session (and the last picture): "suspect" until frames flow steadily again.
      const int64_t heard = link_.last_heard_us();
      const int64_t quiet = heard ? (rdpplus::rdpt::link_now_us() - heard) / 1000 : 0, frame_age = now - last_frame_ms_.load();
      const int64_t stall_ms = suspect_ ? (now - suspect_since_) : frame_age;
      if (quiet > 15000) { stop("silent", true); return; }
      if (stall_ms > 15000) { stop("client_stall", true); return; }
      if (!suspect_ && (quiet > 2500 || frame_age > 2500)) {
        suspect_ = true; suspect_since_ = now - std::max(quiet, frame_age); last_key_ask_ms_ = 0;
        recovery_times_.clear(); last_recovery_frames_ = frames_.load();
        hooks_.event("RDPT_SUSPECT reason=" + std::string(quiet > 2500 ? "silent" : "no_frame") + " quiet_ms=" + std::to_string(quiet) + " frame_age_ms=" + std::to_string(frame_age));
      } else if (suspect_) {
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
      if (quiet < 1000 && frame_age > 1200 && now - last_key_ask_ms_ >= 1250) {
        last_key_ask_ms_ = now;
        { std::lock_guard lock(decode_mutex_); decode_queue_.clear(); waiting_key_ = true; }
        key_wanted_ = true;
      }
    }
    if (streaming_) {
      const int64_t heard = link_.last_heard_us();
      if (state_ != State::active && heard && rdpplus::rdpt::link_now_us() - heard > 2500000) { stop("silent", true); return; }
      const auto kind = link_.path_kind();
      if (kind != path_ && kind != "-") {
        path_ = kind;
        { std::lock_guard lock(rx_mutex_); delay_.reset(); }
        hooks_.event("RDPT_PATH_CHANGE now=" + kind + " changes=" + std::to_string(link_.path_changes()));
      }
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
    // Relay state and candidate counts tell UDP-blocked networks apart from the rest in the logs.
    hooks_.event("RDPT_STOP reason=" + reason + " active=" + (was_active ? "1" : "0") + " frames=" + std::to_string(frames_.load()) +
                 " relay=" + (!use_relay() ? "-" : link_.relay_refused() ? "refused" : link_.relay_bound() ? (link_.relay_peer_bound() ? "ready" : "bound") : "binding") +
                 " relay_entries=" + std::to_string(use_relay() ? relay_.entries.size() : 0) + " local=" + std::to_string(local_cands_.load()) + " stun=" + std::to_string(stun_cands_.load()) +
                 " remote=" + std::to_string(remote_cands_.load()) + " locked=" + (link_.locked() ? "1" : "0") + " path=" + link_.path_kind() + " packets=" + std::to_string(packets_));
  }
  State state() const { return state_; }
  bool stopped() const { return state_ == State::stopped; }
  bool active() const { return state_ == State::active; }
  bool suspect() const { return suspect_; }                       // active, but stalled or silent for 2.5 s or more
  bool ever_active() const { return active_at_ms_ > 0; }
  int64_t active_for_ms() const { return active_for_ms_; }       // how long the stopped session had been active
  const std::string& reason() const { return reason_; }
  bool relayed() const { return link_.relayed(); }
  std::string path() const { return link_.path_kind(); }
  double rtt_ms() const { return link_.rtt_ms(); }
  uint64_t frames() const { return frames_.load(); }
  uint64_t bytes() const { return bytes_.load(); }
  rdpplus::rdpt::UdpLink& link() { return link_; }  // tests: simulated loss
  // One diagnostics line, like RDPT_SAMPLE on Android.
  std::string sample() {
    std::ostringstream s;
    std::lock_guard lock(rx_mutex_);
    s << "RDPT_SAMPLE path=" << link_.path_kind() << " relay=" << (!use_relay() ? "-" : link_.relay_refused() ? "refused" : link_.relay_bound() ? (link_.relay_peer_bound() ? "ready" : "bound") : "binding")
      << " rtt_ms=" << int(link_.rtt_ms()) << " packets=" << packets_ << " lost=" << lost_ << " recovered=" << receiver_.recovered_shards()
      << " dropped=" << receiver_.dropped_frames() << " queue_ms=" << delay_.value() << " frames=" << frames_.load() << " decode_errors=" << decode_errors_.load()
      << " changes=" << link_.path_changes();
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
  void on_packet(const uint8_t* p, size_t n) {
    std::vector<rdpplus::rdpt::Frame> done;
    {
      std::lock_guard lock(rx_mutex_);
      ++packets_; bytes_ += n + rdpplus::rdpt::envelope_overhead + 48;
      if (auto h = rdpplus::rdpt::decode_shard(p, n)) delay_.arrival(rdpplus::rdpt::link_now_us() / 1000, h->capture_ms);
      done = receiver_.on_packet(rdpplus::rdpt::link_now_us(), p, n);
    }
    if (!done.empty()) queue(std::move(done));
  }
  void queue(std::vector<rdpplus::rdpt::Frame> frames) {
    std::lock_guard lock(decode_mutex_);
    for (auto& f : frames) {
      if (waiting_key_ && !f.key) continue;
      // A new IDR supersedes every undecoded frame, even at queue capacity.
      if (f.key) decode_queue_.clear();
      waiting_key_ = false;
      decode_queue_.push_back(std::move(f));
    }
    // The decoder fell behind: show the newest picture instead of a growing delay.
    if (decode_queue_.size() > 6) { decode_queue_.clear(); waiting_key_ = true; key_wanted_ = true; }
    decode_cv_.notify_one();
  }
  void feedback_loop() {
    int64_t next = 0;
    while (running_) {
      const int64_t now_us = rdpplus::rdpt::link_now_us();
      if (streaming_ && link_.locked() && now_us >= next) {
        rdpplus::rdpt::Feedback fb;
        std::vector<rdpplus::rdpt::Frame> freed;
        {
          std::lock_guard lock(rx_mutex_);
          if (key_wanted_.exchange(false)) receiver_.require_key();
          receiver_.set_rtt_ms(link_.rtt_ms());
          freed = receiver_.poll(now_us);
          fb = receiver_.feedback(now_us);
          fb.delay_ms = delay_.value();
          lost_ += fb.lost;
        }
        if (!freed.empty()) queue(std::move(freed));
        link_.send_now(rdpplus::rdpt::encode_feedback(fb));
        // Repairs are only asked for while something is missing; otherwise a light heartbeat.
        next = now_us + (fb.nacks.empty() && !fb.key_request && !fb.ref_invalid ? 30000 : 10000);
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
  }
  void decode_loop() {
    viewer_mf::Decoder decoder;
    decoder.Configure(webrtc::VideoDecoder::Settings());
    decoder.RegisterDecodeCompleteCallback(this);
    uint32_t timestamp = 0;
    int errors = 0;
    while (running_) {
      rdpplus::rdpt::Frame f;
      {
        std::unique_lock lock(decode_mutex_);
        decode_cv_.wait_for(lock, std::chrono::milliseconds(50), [&] { return !running_ || !decode_queue_.empty(); });
        if (!running_ || decode_queue_.empty()) continue;
        f = std::move(decode_queue_.front()); decode_queue_.pop_front();
      }
      auto vh = rdpplus::rdpt::decode_video_header(f.data.data(), f.data.size());
      if (!vh || f.data.size() <= rdpplus::rdpt::video_header_size) continue;
      webrtc::EncodedImage image;
      image.SetEncodedData(webrtc::EncodedImageBuffer::Create(f.data.data() + rdpplus::rdpt::video_header_size, f.data.size() - rdpplus::rdpt::video_header_size));
      timestamp += 1500;  // 90 kHz at 60 fps; only uniqueness matters to the decoder
      image.SetRtpTimestamp(timestamp);
      image._encodedWidth = vh->width; image._encodedHeight = vh->height;
      image._frameType = vh->key ? webrtc::VideoFrameType::kVideoFrameKey : webrtc::VideoFrameType::kVideoFrameDelta;
      if (decoder.Decode(image, 0) != 0) {
        ++decode_errors_;
        // Restart the reference chain from a key frame; a decoder that keeps failing ends RDPT.
        { std::lock_guard lock(decode_mutex_); decode_queue_.clear(); waiting_key_ = true; }
        key_wanted_ = true;
        if (++errors >= 3) { decoder_failed_ = true; }
        decoder.Release(); decoder.Configure(webrtc::VideoDecoder::Settings()); decoder.RegisterDecodeCompleteCallback(this);
      } else if (vh->key) errors = 0;
    }
    decoder.Release();
  }
  void shutdown() {
    running_ = false;
    decode_cv_.notify_all();
    link_.stop();
    if (gatherer_.joinable()) gatherer_.join();
    if (feedback_.joinable()) feedback_.join();
    if (decoder_.joinable()) decoder_.join();
  }

  std::vector<std::pair<std::string, uint16_t>> stun_;
  Relay relay_;
  Hooks hooks_;
  const bool loopback_only_;
  const std::array<uint8_t, 32> key_;
  const uint32_t session_;
  rdpplus::rdpt::RelayToken token_{};
  rdpplus::rdpt::UdpLink link_;
  std::atomic<bool> running_{false}, streaming_{false}, first_shown_{false}, decoder_failed_{false}, key_wanted_{false};
  State state_ = State::gathering;
  std::string reason_, path_ = "-";
  int64_t started_ms_ = 0, active_at_ms_ = 0, active_for_ms_ = 0, suspect_since_ = 0, last_key_ask_ms_ = 0;
  std::deque<int64_t> recovery_times_;
  uint64_t last_recovery_frames_ = 0;
  bool suspect_ = false;
  std::atomic<size_t> local_cands_{0}, stun_cands_{0}, remote_cands_{0};
  std::atomic<int64_t> last_frame_ms_{0};
  std::atomic<uint64_t> frames_{0}, bytes_{0};
  std::atomic<int> decode_errors_{0};
  std::thread gatherer_, feedback_, decoder_;
  std::mutex mutex_;
  std::string offer_, offer_note_;
  bool offer_ready_ = false;
  std::mutex rx_mutex_;
  rdpplus::rdpt::Receiver receiver_;
  rdpplus::rdpt::QueueDelay delay_;
  uint64_t packets_ = 0, lost_ = 0;
  std::mutex decode_mutex_;
  std::condition_variable decode_cv_;
  std::deque<rdpplus::rdpt::Frame> decode_queue_;
  bool waiting_key_ = false;
};
