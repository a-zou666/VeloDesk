#pragma once
// RDPT video path of the host (docs/自研传输层设计.md): while it runs, NVENC (or Media Foundation H.264
// fallback where NVENC is absent) encodes the desktop and its frames go over rdpplus/rdpt/udp_link.hpp
// with Reed-Solomon protection instead of WebRTC RTP. The client asks for it on the "rdpplus-rdpt-v1"
// channel; a client that sent "rdpt-strict" never gets WebRTC video back, an old one falls back to it.
#include "rdpplus/rdpt/udp_link.hpp"
#include "firewall_check.hpp"
#include "rdpplus/rdpt/rate.hpp"
#include "rdpplus/rdpt/sender.hpp"
#include "rdpplus/rdpt/control.hpp"
#include "rdpplus/path_policy.hpp"
#include "mf_encoder.hpp"
#include "api/video/video_sink_interface.h"
#include "api/video/video_source_interface.h"
#include <condition_variable>
#include <cstdlib>
#include <iomanip>
#include <sstream>

// The room's TURN credentials and the relay entries the client sent (rdpplus/rdpt/relay.hpp).
struct RdptRelaySetup {
  std::vector<rdpplus::rdpt::Candidate> relays;
  std::string username, password;
  bool only = false;  // the account forbids revealing addresses: relay path alone, no direct candidates
};

class RdptHost : public webrtc::VideoSinkInterface<webrtc::VideoFrame>, public webrtc::EncodedImageCallback {
 public:
  RdptHost(const rdpplus::rdpt::Offer& offer, webrtc::VideoSourceInterface<webrtc::VideoFrame>* source, int fps,
           uint32_t start_bps, uint32_t max_bps, std::vector<std::pair<std::string, uint16_t>> stun, RdptRelaySetup relay = {})
      : offer_(offer), source_(source), fps_(std::max(1, fps)), stun_(std::move(stun)), relay_(std::move(relay)),
        link_(offer.key, rdpplus::rdpt::to_client, rdpplus::rdpt::to_host), sender_(offer.session),
        rate_(start_bps, std::min<uint32_t>(250000, max_bps), max_bps), max_bps_(max_bps), created_us_(rdpplus::rdpt::link_now_us()) {
    const char* pref = std::getenv("RDPPLUS_RDPT_ENCODER");
    force_mf_ = pref && (std::string(pref) == "mf" || std::string(pref) == "software");
    use_nvenc_ = !force_mf_ && NvEncoder::available();
    sender_.set_rfi_enabled(offer_.rfi && use_nvenc_);
  }
  ~RdptHost() override { stop(); }

  // Binds the socket and gathers candidates in the background; false means reject.
  bool open() {
    if (!link_.open([this](const uint8_t* p, size_t n) { on_packet(p, n); })) return false;
    running_ = true;
    const bool use_relay = !relay_.relays.empty() && !relay_.username.empty();
    if (use_relay) link_.set_relay(relay_.relays, offer_.relay_token, rdpplus::rdpt::relay_host, relay_.username, relay_.password);
    gatherer_ = std::thread([this, use_relay] {
      std::vector<rdpplus::rdpt::Candidate> cands;
      if (!relay_.only) {
        cands = link_.local_candidates(loopback_only_);
        if (!loopback_only_)
          for (const auto& c : link_.stun(stun_, 700))
            if (std::find(cands.begin(), cands.end(), c) == cands.end() && cands.size() < rdpplus::rdpt::max_candidates) cands.push_back(c);
      }
      // Relay-only: never probe the client's own addresses either, the relay carries everything.
      link_.set_remote(relay_.only ? std::vector<rdpplus::rdpt::Candidate>{} : offer_.candidates);
      std::lock_guard lock(mutex_);
      answer_ = cands.empty() && !use_relay ? std::string("rdpt-reject no_candidates") : rdpplus::rdpt::encode_answer(cands, use_relay, offer_.rfi && use_nvenc_);
      std::ostringstream line;
      line << "RDPT_GATHERED local=" << cands.size() << " remote=" << offer_.candidates.size() << " relay=" << (use_relay ? (relay_.only ? "only" : "standby") : "none")
           << " firewall=" << firewall_rule_state();
      std::cout << line.str() << '\n';
    });
    encoder_thread_ = std::thread([this] { encode_loop(); });
    return true;
  }
  std::optional<std::string> take_answer() { std::lock_guard lock(mutex_); auto a = std::move(answer_); answer_.reset(); return a; }
  std::optional<std::string> take_control() { std::lock_guard lock(mutex_); auto c = std::move(control_out_); control_out_.reset(); return c; }
  bool locked() const { return link_.locked(); }
  // Kind of path only (lan4, ipv6, wan4...); logs never carry addresses.
  std::string peer() const { return link_.path_kind(); }
  bool relayed() const { return link_.relayed(); }
  // The client's second network came up (rdpt-second); relay-only hosts never probe addresses.
  void second_network(const std::vector<rdpplus::rdpt::Candidate>& cands) { if (!relay_.only) link_.add_probe(cands); }
  // Tests: answer with the loopback address only, no STUN.
  void loopback_only() { loopback_only_ = true; }
  rdpplus::rdpt::UdpLink& link() { return link_; }
  void start() {
    if (streaming_.exchange(true)) return;
    force_key_ = true;
    source_->AddOrUpdateSink(this, webrtc::VideoSinkWants());
    std::cout << "RDPT_STREAM start path=" << peer() << " rtt_ms=" << int(link_.rtt_ms()) << " rate_kbps=" << current_rate() / 1000 << '\n';
  }
  bool streaming() const { return streaming_; }
  uint32_t rate_bps() { return current_rate(); }
  bool failed() const { return failed_; }
  bool software_fallback() const { return mf_hw_fallback_.load(); }
  // No path within 12 s, or the client silent for 20 s while streaming (clients keep a session
  // through outages up to 15 s and rebuild it after that; link pings keep the path warm meanwhile).
  bool dead() const {
    const int64_t now = rdpplus::rdpt::link_now_us(), heard = link_.last_heard_us();
    if (!link_.locked()) return now - created_us_ > 8000000;
    return streaming_ && heard && now - heard > 20000000;
  }
  void stop() {
    if (streaming_.exchange(false)) source_->RemoveSink(this);
    if (!running_.exchange(false)) { link_.stop(); return; }
    cv_.notify_all();
    link_.stop();  // also ends a STUN wait in the gatherer
    if (gatherer_.joinable()) gatherer_.join();
    if (encoder_thread_.joinable()) encoder_thread_.join();
  }

  void OnFrame(const webrtc::VideoFrame& frame) override {
    std::lock_guard lock(frame_mutex_);
    pending_ = frame;
    cv_.notify_one();
  }
  Result OnEncodedImage(const webrtc::EncodedImage& image, const webrtc::CodecSpecificInfo*) override {
    const bool key = image._frameType == webrtc::VideoFrameType::kVideoFrameKey;
    const bool had_recovery = next_frame_recovery_.exchange(false);
    const bool recovery = !key && had_recovery;
    const uint32_t fid = frame_id_++;
    if (nvenc_) nvenc_->tag_encoded_frame(fid, key);
    auto payload = rdpplus::rdpt::video_payload(uint16_t(image._encodedWidth), uint16_t(image._encodedHeight), key, image.data(), image.size());
    std::vector<std::vector<uint8_t>> packets;
    {
      std::lock_guard lock(sender_mutex_);
      packets = sender_.on_frame(rdpplus::rdpt::link_now_us(), fid, std::move(payload), key, recovery);
    }
    frames_ += 1; keyframes_ += key ? 1 : 0;
    // Key and RFI recovery frames also go over the client's second network when active.
    link_.queue(std::move(packets), false, key || recovery);
    return Result(Result::OK);
  }

 private:
  void on_packet(const uint8_t* p, size_t n) {
    auto fb = rdpplus::rdpt::decode_feedback(p, n);
    if (!fb || fb->session != offer_.session) return;
    const int64_t now = rdpplus::rdpt::link_now_us();
    std::vector<std::vector<uint8_t>> repairs;
    uint32_t cur_rate = 0;
    {
      std::lock_guard lock(sender_mutex_);
      const double rtt = link_.rtt_ms();
      if (rtt > 0) { sender_.set_rtt_ms(rtt); rate_.on_rtt(rtt); }
      repairs = sender_.on_feedback(now, *fb);
      if (fb->has_ack) { last_ack_frame_.store(fb->ack_frame); has_ack_.store(true); }
      rate_.on_feedback(now, fb->delay_ms, sender_.estimator().loss(now), sender_.estimator().raw_loss(now));
      cur_rate = rate_.rate();
      queue_ms_ = fb->delay_ms;
      link_.set_pacing_bps(cur_rate);
      // One IDR per gap however often the receiver repeats its request (rdpplus/keyframe_gate.hpp).
      if (rtt > 0) min_idr_gap_us_.store(std::clamp<int64_t>(int64_t(rtt * 1500), 400000, 1500000));
    }
    const size_t repair_budget = std::max<size_t>(16000, size_t(cur_rate) / 40);
    if (!repairs.empty() && link_.queued_bytes() <= repair_budget) link_.queue(std::move(repairs), true, true);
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
      if (mf_ && running_ && streaming_ && !failed_) mf_->poll();
      const int64_t now = rdpplus::rdpt::link_now_us();
      if (now >= next_log) { log(now, last_sent); next_log = now + 2000000; }
      if (!running_ || !frame || !streaming_ || failed_) continue;
      apply_path_cap(now);
      const int w = frame->width(), h = frame->height();
      const uint32_t target = encoder_rate(now);
      // Clarity-first degradation: lower FPS down to 15 before starving per-frame bits into mosaic.
      constexpr double clarity_bpp = 0.04;
      const int max_fps = use_nvenc_ ? fps_ : std::min(fps_, mf_hw_fallback_.load() ? 30 : 60);
      int enc_w = w, enc_h = h;
      if (mf_hw_fallback_.load() && (enc_w > 1280 || enc_h > 720)) {
        const double s = std::min(1280.0 / enc_w, 720.0 / enc_h);
        enc_w = std::max(2, int(enc_w * s) & ~1);
        enc_h = std::max(2, int(enc_h * s) & ~1);
      }
      int eff_fps = max_fps;
      const int min_fps = (relayed_ && target < 800000) ? 8 : 15;
      if (enc_w > 0 && enc_h > 0) {
        eff_fps = std::clamp(int(double(target) / (clarity_bpp * double(enc_w) * double(enc_h))), min_fps, max_fps);
      }
      // Through the relay every frame crosses the server twice: at most 60 per second (path_policy.hpp).
      if (relayed_) eff_fps = std::min(eff_fps, rdpplus::relay_fps_cap);
      if (eff_fps < fps_ && now - last_encode_us_ < 1000000 / eff_fps - 1500) {
        if (mf_) mf_->poll();
        continue;
      }
      last_encode_us_ = now;
      if (!encoder_ || enc_w != width_ || enc_h != height_) {
        nvenc_ = nullptr;
        mf_ = nullptr;
        encoder_.reset();
        webrtc::VideoCodec codec{};
        codec.codecType = webrtc::kVideoCodecH264; codec.width = uint16_t(enc_w); codec.height = uint16_t(enc_h);
        codec.maxFramerate = uint32_t(max_fps); codec.startBitrate = target / 1000; codec.maxBitrate = 200000; codec.minBitrate = 300;
        const webrtc::VideoEncoder::Settings settings(webrtc::VideoEncoder::Capabilities(false), 1, 1200);
        if (use_nvenc_) {
          auto nv = std::make_unique<NvEncoder>(nullptr, true);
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
        encoder_->RegisterEncodeCompleteCallback(this);
        width_ = enc_w; height_ = enc_h; applied_ = 0; applied_fps_ = 0; force_key_ = true;
      }
      if (!applied_ || eff_fps != applied_fps_ || target > applied_ / 100 * 103 || target < applied_ / 100 * 97) {
        webrtc::VideoBitrateAllocation allocation; allocation.SetBitrate(0, 0, target);
        encoder_->SetRates(webrtc::VideoEncoder::RateControlParameters(allocation, double(eff_fps)));
        applied_ = target;
        applied_fps_ = eff_fps;
      }
      // A queue the pacer cannot drain in 250 ms is stale: drop it and restart from a key frame.
      const size_t queued = link_.queued_bytes();
      if (queued > 16000 && queued * 8 > size_t(current_rate()) / 4) { link_.clear_queue(); force_key_ = true; ++flushes_; }
      const bool forced = force_key_.exchange(false);
      {
        std::lock_guard lock(sender_mutex_);
        if (sender_.take_key_request()) deferred_key_ = true;
        uint32_t ack = 0;
        if (sender_.take_rfi_request(ack)) { pending_rfi_ = true; pending_rfi_ack_ = ack; }
      }
      if (!forced && pending_rfi_) {
        const int64_t rfi_gap = std::clamp<int64_t>(int64_t(link_.rtt_ms() * 1000.0), 80000, 300000);
        if (now - last_rfi_us_ >= rfi_gap) {
          pending_rfi_ = false;
          if (nvenc_ && nvenc_->invalidate_refs_after(pending_rfi_ack_)) {
            next_frame_recovery_ = true;
            last_rfi_us_ = now;
            std::cout << "RDPT_RFI ack_frame=" << pending_rfi_ack_ << '\n';
          } else {
            deferred_key_ = true;
          }
        }
      }
      const bool key = forced || (deferred_key_ && (now - last_idr_us_ >= min_idr_gap_us_.load()));
      if (key) {
        if (link_.queued_bytes() > 16000) { link_.clear_queue(); ++flushes_; }
        deferred_key_ = false;
        pending_rfi_ = false;
        next_frame_recovery_ = false;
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
      if (encoder_->Encode(*enc_frame, &types) == 0) encode_errors_ = 0;
      else if (++encode_errors_ > 30) { std::cout << "RDPT_ENCODER encode_failed\n"; failed_ = true; }
      if (mf_ && !mf_hw_fallback_.load() && mf_->fell_back_to_software()) {
        mf_hw_fallback_.store(true);
        if (width_ > 1280 || height_ > 720 || max_fps > 30) {
          mf_ = nullptr;
          encoder_.reset();
          width_ = 0; height_ = 0;
        }
      }
    }
    // Destroy the encoder on the same thread that initialized its COM / Media Foundation state.
    nvenc_ = nullptr;
    mf_ = nullptr;
    encoder_.reset();
  }
  void apply_path_cap(int64_t now) {
    const bool relayed = link_.relayed();
    if (relayed == relayed_ && path_changes_seen_ == link_.path_changes()) return;
    relayed_ = relayed; path_changes_seen_ = link_.path_changes();
    const uint32_t cap = relayed ? std::min(max_bps_, rdpplus::relay_bps_cap) : max_bps_;
    link_.clear_queue();
    force_key_ = true;
    {
      std::lock_guard lock(sender_mutex_);
      rate_.on_path_change();
      rate_.set_max(cap);
      if (relayed) rate_.cap_rate(2500000);
    }
    std::cout << "RDPT_PATH now=" << peer() << " changes=" << path_changes_seen_ << " relay_bound=" << link_.relay_bound()
              << " max_kbps=" << cap / 1000 << " at_ms=" << (now - created_us_) / 1000 << '\n';
  }
  uint32_t current_rate() { std::lock_guard lock(sender_mutex_); return rate_.rate(); }
  // What the encoder may produce once parity and headers are paid for.
  uint32_t encoder_rate(int64_t now) {
    std::lock_guard lock(sender_mutex_);
    const double fec = sender_.fec_rate(now, false);
    const uint32_t floor_bps = relayed_ ? 180000u : 300000u;
    return std::max<uint32_t>(floor_bps, uint32_t(rate_.rate() / (1.0 + fec) * 0.94));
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
    line << "RDPT tx_kbps=" << (sent - last_sent) * 8 / 2000 << " rate_kbps=" << rate / 1000 << " enc_kbps=" << applied_ / 1000
         << " size=" << width_ << "x" << height_ << " fps=" << frames_.exchange(0) / 2 << " fec=" << fec * 100 << "% loss=" << loss * 100 << "% burst=" << burst
         << " rtt_ms=" << link_.rtt_ms() << " queue_ms=" << queue_ms_.load() << " state=" << state << " repairs=" << repairs
         << " keyframes=" << keyframes_.load() << " flushes=" << flushes_.load() << " pacer_kb=" << link_.queued_bytes() / 1024 << " path=" << peer()
         << " relay=" << (link_.relay_refused() ? "refused" : link_.relay_bound() ? (link_.relay_peer_bound() ? "ready" : "bound") : "-")
         << " second=" << (link_.alt_alive() ? link_.alt_kind() : "-") << " second_rtt_ms=" << link_.alt_rtt_ms() << " dup_kb=" << link_.duplicate_bytes() / 1024;
    std::cout << line.str() << '\n';
    last_sent = sent;
  }

  rdpplus::rdpt::Offer offer_;
  webrtc::VideoSourceInterface<webrtc::VideoFrame>* source_;
  const int fps_;
  std::vector<std::pair<std::string, uint16_t>> stun_;
  RdptRelaySetup relay_;
  rdpplus::rdpt::UdpLink link_;
  std::mutex sender_mutex_;
  rdpplus::rdpt::Sender sender_;
  rdpplus::rdpt::RateController rate_;
  const uint32_t max_bps_;
  const int64_t created_us_;
  bool relayed_ = false, loopback_only_ = false;
  uint32_t path_changes_seen_ = 0;
  int64_t last_encode_us_ = 0;
  std::atomic<bool> running_{false}, streaming_{false}, failed_{false}, force_key_{true};
  std::thread gatherer_, encoder_thread_;
  std::mutex mutex_;
  std::optional<std::string> answer_, control_out_;
  std::mutex frame_mutex_;
  std::condition_variable cv_;
  std::optional<webrtc::VideoFrame> pending_;
  std::unique_ptr<webrtc::VideoEncoder> encoder_;
  NvEncoder* nvenc_ = nullptr;
  MfH264Encoder* mf_ = nullptr;
  bool force_mf_ = false, use_nvenc_ = false;
  std::atomic<bool> mf_hw_fallback_{false};
  int width_ = 0, height_ = 0, encode_errors_ = 0, applied_fps_ = 0;
  uint32_t applied_ = 0, frame_id_ = 0, pending_rfi_ack_ = 0;
  int64_t last_idr_us_ = 0, last_rfi_us_ = 0;
  std::atomic<int64_t> min_idr_gap_us_{400000};
  bool deferred_key_ = false, pending_rfi_ = false;
  std::atomic<bool> next_frame_recovery_{false}, has_ack_{false};
  std::atomic<uint32_t> last_ack_frame_{0};
  std::atomic<uint32_t> frames_{0}, keyframes_{0}, flushes_{0};
  std::atomic<uint16_t> queue_ms_{0};
};
