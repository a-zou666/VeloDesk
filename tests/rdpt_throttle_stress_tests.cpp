// End-to-end RDPT sudden-bandwidth-throttling stress suite (Windows-only).
// Real RdptHost (NVENC on RTX/NVIDIA GPU or MF H264) -> encrypted paced UDP ->
// ShapedTestRelay (byte-accurate token bucket / FIFO bufferbloat queue / jitter /
// loss / blackout) -> RdptViewer (Media Foundation H264 decode).
#include <winsock2.h>
#include <windows.h>
#include <mmsystem.h>
#include <process.h>
#include <mfapi.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <iostream>
#include <mutex>
#include <numeric>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "api/make_ref_counted.h"
#include "api/video/i420_buffer.h"
#include "api/video/video_frame.h"
#include "api/video_codecs/builtin_video_encoder_factory.h"
#include "media/base/video_broadcaster.h"
#include "rtc_base/time_utils.h"
#include "rdpt_host.hpp"
#include "rdpt_viewer.hpp"

#define CHECK(value)                                                                 \
  do {                                                                               \
    if (!(value)) {                                                                  \
      std::fprintf(stderr, "Failed %s:%d: %s\n", __FILE__, __LINE__, #value);       \
      std::exit(1);                                                                  \
    }                                                                                \
  } while (0)

using namespace rdpplus::rdpt;
#include "rdpt_test_relay.hpp"

namespace {

struct TimerPeriodGuard {
  TimerPeriodGuard() {
    // Keep background test runs on the requested timer cadence. A 15.6 ms
    // relay tick would add several ticks to the configured 78 ms round trip.
#ifdef PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION
    PROCESS_POWER_THROTTLING_STATE policy{};
    policy.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    policy.ControlMask = PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
    if (!SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &policy, sizeof(policy))) {
      std::fprintf(stderr, "Timer policy unavailable (Windows error %lu)\n", GetLastError());
    }
#endif
    CHECK(timeBeginPeriod(1) == TIMERR_NOERROR);
  }
  ~TimerPeriodGuard() { timeEndPeriod(1); }
};

struct LinkProfile {
  uint64_t rate_bps = 0;
  size_t burst_bytes = 24 * 1024;
  size_t max_queue_bytes = 0;
  int one_way_ms = 39;  // 78 ms base RTT matching live tablet-over-relay profile.
  int jitter_ms = 0;
  int spike_ms = 0;
  int spike_every_ms = 0;
  int spike_dur_ms = 0;
  unsigned loss_permille = 0, burst_packets = 0;
  bool blackout = false;
};

class ShapedTestRelay {
 public:
  explicit ShapedTestRelay(std::string password) : password_(std::move(password)) {
    WSADATA wsa{};
    CHECK(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
    socket_ = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    CHECK(socket_ != INVALID_SOCKET);
    u_long nonblocking = 1;
    CHECK(ioctlsocket(socket_, FIONBIO, &nonblocking) == 0);
    int rcvbuf = 4 * 1024 * 1024;
    int sndbuf = 4 * 1024 * 1024;
    setsockopt(socket_, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcvbuf), sizeof(rcvbuf));
    setsockopt(socket_, SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&sndbuf), sizeof(sndbuf));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(::bind(socket_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    int len = sizeof(addr);
    CHECK(getsockname(socket_, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
    port_ = ntohs(addr.sin_port);
    thread_ = std::thread([this] { loop(); });
  }

  ~ShapedTestRelay() {
    running_ = false;
    if (thread_.joinable()) thread_.join();
    closesocket(socket_);
    WSACleanup();
  }

  WireAudit audit;
  std::atomic<uint64_t> completed_bursts{}, backlog{};
  uint16_t port() const { return port_; }

  void profile(const LinkProfile& next) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (next.rate_bps != profile_.rate_bps && next.rate_bps > 0) {
      reset_tokens_ = true;
    }
    if (next.max_queue_bytes == 0 && profile_.max_queue_bytes > 0) {
      reset_fifo_ = true;
    }
    profile_ = next;
  }

  uint64_t total_ingress_bytes() const { return ingress_total_.load(); }
  uint64_t total_tx_bytes() const { return tx_total_.load(); }
  uint64_t dropped_video() const { return dropped_video_.load(); }
  uint64_t forwarded_video() const { return forwarded_video_.load(); }
  double ingress_kbps() const { return ingress_kbps_.load(); }
  double tx_kbps() const { return tx_kbps_.load(); }

 private:
  struct Packet {
    std::vector<uint8_t> bytes;
    sockaddr_in dest{};
    std::chrono::steady_clock::time_point due;
    size_t payload = 0;
    bool in_queue = false;
  };

  static uint32_t xorshift(uint32_t& state) {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
  }

  void loop() {
    using clock = std::chrono::steady_clock;
    std::array<uint8_t, 4096> buf{};
    auto start = clock::now();
    auto report_at = start;
    auto token_at = start;
    double tokens = 0.0;
    uint64_t ingress_win = 0;
    uint64_t tx_win = 0;
    size_t queued_bytes = 0;
    uint32_t rng = 0x5a17c9e3u;
    unsigned burst_left = 0, until_burst = 96;
    std::deque<Packet> queues[2];

    while (running_) {
      LinkProfile p;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        p = profile_;
        if (reset_fifo_) {
          last_video_due_ = {};
          reset_fifo_ = false;
        }
        if (reset_tokens_) {
          tokens = double(p.burst_bytes);
          token_at = clock::now();
          reset_tokens_ = false;
        }
      }

      sockaddr_in from{};
      int flen = sizeof(from);
      int n = 0;
      while ((n = ::recvfrom(socket_, reinterpret_cast<char*>(buf.data()), int(buf.size()), 0,
                             reinterpret_cast<sockaddr*>(&from), &flen)) > 0) {
        const auto now = clock::now();
        flen = sizeof(from);
        if (buf[0] == relay_magic && n > 49 && buf[2] == 1) {
          const size_t ulen = buf[28];
          if (size_t(n) != 29 + ulen + 20) continue;
          const int role = int(buf[3]) - 1;
          if (role < 0 || role > 1) continue;
          const auto mac = hmac_sha1(password_, buf.data(), 29 + ulen);
          std::lock_guard<std::mutex> lock(mutex_);
          uint8_t reply[21]{};
          std::memcpy(reply, buf.data(), 20);
          reply[2] = 2;
          reply[20] = have_[1 - role] ? 1 : 0;
          if (std::memcmp(mac.data(), buf.data() + 29 + ulen, 20) != 0) {
            reply[2] = 3;
            reply[20] = 1;
          } else if ((have_[0] || have_[1]) && std::memcmp(token_.data(), buf.data() + 4, 16) != 0) {
            reply[2] = 3;
            reply[20] = 3;
          } else {
            std::memcpy(token_.data(), buf.data() + 4, 16);
            ends_[role] = from;
            have_[role] = true;
          }
          ::sendto(socket_, reinterpret_cast<const char*>(reply), 21, 0,
                   reinterpret_cast<const sockaddr*>(&from), sizeof(from));
          continue;
        }

        if (buf[0] != envelope_magic) continue;
        int role = -1;
        sockaddr_in dest{};
        {
          std::lock_guard<std::mutex> lock(mutex_);
          for (int i = 0; i < 2; ++i) {
            if (have_[i] && ends_[i].sin_port == from.sin_port &&
                ends_[i].sin_addr.s_addr == from.sin_addr.s_addr) {
              role = i;
              if (have_[1 - i]) dest = ends_[1 - i];
              break;
            }
          }
          if (role < 0 || !have_[1 - role]) continue;
        }

        audit.observe(buf.data(), size_t(n));
        if (role == 0) {
          ingress_win += uint64_t(n);
          ingress_total_.fetch_add(uint64_t(n));
        }

        if (p.blackout) {
          if (role == 0) dropped_video_.fetch_add(1);
          continue;
        }
        if (role == 0 && p.burst_packets) {
          if (!burst_left && --until_burst == 0) {
            burst_left = p.burst_packets;
            until_burst = 140 + xorshift(rng) % 81;
          }
          if (burst_left) {
            if (--burst_left == 0) ++completed_bursts;
            ++dropped_video_;
            continue;
          }
        }
        if (role == 0 && p.loss_permille > 0 && (xorshift(rng) % 1000u) < p.loss_permille) {
          dropped_video_.fetch_add(1);
          continue;
        }

        int extra_ms = p.one_way_ms;
        if (role == 0 && p.jitter_ms > 0) {
          extra_ms += int(xorshift(rng) % uint32_t(p.jitter_ms + 1));
        }
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - start).count();
        if (role == 0 && p.spike_every_ms > 0 && (elapsed_ms % p.spike_every_ms) < p.spike_dur_ms) {
          extra_ms += p.spike_ms;
        }

        Packet pkt;
        pkt.bytes.assign(buf.begin(), buf.begin() + n);
        pkt.dest = dest;
        pkt.payload = size_t(n);
        pkt.due = now + std::chrono::milliseconds(extra_ms);

        if (role == 0 && p.rate_bps > 0) {
          if (p.max_queue_bytes == 0) {
            // Strict UDP policer: drop immediately above token-bucket ceiling (0 extra queue delay).
            const double dt = std::max(0.0, std::chrono::duration<double>(now - token_at).count());
            tokens = std::min(double(p.burst_bytes), tokens + dt * double(p.rate_bps) / 8.0);
            token_at = now;
            if (tokens < double(n)) {
              dropped_video_.fetch_add(1);
              continue;
            }
            tokens -= double(n);
          } else {
            // FIFO bufferbloat queue: serialize at rate_bps and tail-drop once max_queue_bytes is full.
            if (queued_bytes + size_t(n) > p.max_queue_bytes) {
              dropped_video_.fetch_add(1);
              continue;
            }
            const auto tx_dur = std::chrono::duration_cast<clock::duration>(
                std::chrono::duration<double>(double(n) * 8.0 / double(p.rate_bps)));
            const auto base = std::max(pkt.due, last_video_due_ + tx_dur);
            pkt.due = base;
            last_video_due_ = base;
            pkt.in_queue = true;
            queued_bytes += size_t(n);
          }
        }

        auto& q = queues[role];
        if (!q.empty() && pkt.due < q.back().due) pkt.due = q.back().due;
        q.push_back(std::move(pkt));
      }

      const auto now = clock::now();
      for (int q = 0; q < 2; ++q) {
        while (!queues[q].empty() && queues[q].front().due <= now) {
          Packet pkt = std::move(queues[q].front());
          queues[q].pop_front();
          if (q == 0 && pkt.in_queue) {
            queued_bytes = queued_bytes >= pkt.payload ? queued_bytes - pkt.payload : 0;
          }
          const int sent = ::sendto(socket_, reinterpret_cast<const char*>(pkt.bytes.data()),
                                    int(pkt.bytes.size()), 0,
                                    reinterpret_cast<const sockaddr*>(&pkt.dest), sizeof(pkt.dest));
          CHECK(sent == int(pkt.bytes.size()));
          if (q == 0) {
            forwarded_video_.fetch_add(1);
            tx_win += uint64_t(sent);
            tx_total_.fetch_add(uint64_t(sent));
          }
        }
      }

      backlog = queued_bytes;
      const double win_s = std::chrono::duration<double>(now - report_at).count();
      if (win_s >= 1.0) {
        ingress_kbps_.store(double(ingress_win) * 8.0 / (win_s * 1000.0));
        tx_kbps_.store(double(tx_win) * 8.0 / (win_s * 1000.0));
        ingress_win = 0;
        tx_win = 0;
        report_at = now;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

  std::string password_;
  SOCKET socket_ = INVALID_SOCKET;
  uint16_t port_ = 0;
  std::atomic<bool> running_{true};
  std::thread thread_;
  std::mutex mutex_;
  LinkProfile profile_{};
  bool reset_tokens_ = true, reset_fifo_ = false;
  std::chrono::steady_clock::time_point last_video_due_{};
  sockaddr_in ends_[2]{};
  RelayToken token_{};
  bool have_[2] = {false, false};
  std::atomic<uint64_t> ingress_total_{0}, tx_total_{0}, dropped_video_{0}, forwarded_video_{0};
  std::atomic<double> ingress_kbps_{0.0}, tx_kbps_{0.0};
};

class StressSource : public webrtc::VideoSourceInterface<webrtc::VideoFrame> {
 public:
  StressSource(int width, int height, bool high_detail) {
    uint32_t texture = 1;
    for (int k = 0; k < 10; ++k) {
      auto b = webrtc::I420Buffer::Create(width, height);
      uint8_t* y = b->MutableDataY();
      const int stride = b->StrideY();
      for (int row = 0; row < height; ++row) {
        uint8_t* dst = y + row * stride;
        for (int col = 0; col < width; ++col) {
          int v = ((col + k * 41) + (row * 2 + k * 19)) & 0xFF;
          if (((col / 96 + k) % 10) < 2 && row >= 160 && row < 1440) v = 235;
          if (col >= 220 + k * 140 && col < 440 + k * 140 && row >= 260 && row < 1340) v = 20;
          if ((row >= 700 + (k * 35) % 240 && row < 760 + (k * 35) % 240) && col >= 120 && col < 2440) {
            v = ((col / 16 + k) & 1) ? 245 : 15;
          }
          // Give the 10 Mbps policer a changing patch of fine detail. The
          // gradients alone compress below the cap even at NVENC's minimum QP.
          if (high_detail && row < 256 && col < 384) {
            texture = texture * 1664525u + 1013904223u;
            v = 96 + int(texture >> 26);
          }
          dst[col] = uint8_t(v);
        }
      }
      std::memset(b->MutableDataU(), 128, size_t(b->StrideU()) * b->ChromaHeight());
      std::memset(b->MutableDataV(), 128, size_t(b->StrideV()) * b->ChromaHeight());
      ring_.push_back(std::move(b));
    }
  }

  void AddOrUpdateSink(webrtc::VideoSinkInterface<webrtc::VideoFrame>* sink,
                       const webrtc::VideoSinkWants& wants) override {
    broadcaster_.AddOrUpdateSink(sink, wants);
  }
  void RemoveSink(webrtc::VideoSinkInterface<webrtc::VideoFrame>* sink) override {
    broadcaster_.RemoveSink(sink);
  }
  void push(int idx) {
    auto buf = ring_[size_t(idx) % ring_.size()];
    broadcaster_.OnFrame(webrtc::VideoFrame::Builder()
                             .set_video_frame_buffer(buf)
                             .set_timestamp_us(webrtc::TimeMicros())
                             .set_rotation(webrtc::kVideoRotation_0)
                             .build());
  }

 private:
  webrtc::VideoBroadcaster broadcaster_;
  std::vector<webrtc::scoped_refptr<webrtc::I420Buffer>> ring_;
};

struct Phase {
  double seconds;
  LinkProfile link;
};

LinkProfile make_profile(uint64_t rate_bps, size_t burst = 24 * 1024, size_t queue = 0) {
  LinkProfile p;
  p.rate_bps = rate_bps;
  p.burst_bytes = burst;
  p.max_queue_bytes = queue;
  p.one_way_ms = 39;
  return p;
}

std::vector<Phase> build_phases(const std::string& scenario) {
  const auto clean = make_profile(0);
  if (scenario == "normal") return {{30, clean}};
  if (scenario == "decoder") return {{15, clean}};
  for (int pct : {1, 3, 5, 8, 15, 25, 30}) {
    if (scenario == "loss_" + std::to_string(pct)) {
      auto lossy = clean;
      lossy.loss_permille = pct * 10;
      lossy.jitter_ms = 3;
      return {{3, clean}, {25, lossy}, {5, clean}};
    }
  }
  for (unsigned n = 2; n <= 12; ++n) {
    if (scenario == "burst_" + std::to_string(n)) {
      auto burst = clean;
      burst.burst_packets = n;
      burst.jitter_ms = 4;
      return {{3, clean}, {18, burst}, {6, clean}};
    }
  }
  for (int kbps : {250, 1000, 3000, 10000}) {
    if (scenario == "policer_" + std::to_string(kbps)) {
      auto policer = make_profile(kbps * 1000, std::max(4096, kbps * 6));
      return {{5, clean}, {30, policer}, {10, clean}};
    }
  }
  for (int rtt : {100, 200, 300, 400, 500}) {
    if (scenario == "bloat_" + std::to_string(rtt)) {
      auto queued = make_profile(2'000'000, 16384, 250000);
      queued.one_way_ms = rtt / 2;
      queued.jitter_ms = 30;
      return {{4, clean}, {15, queued}, {8, clean}};
    }
  }
  for (int ms : {500, 2000, 5000}) {
    if (scenario == "blackout_" + std::to_string(ms)) {
      auto black = clean;
      black.blackout = true;
      return {{3, clean}, {ms / 1000., black}, {7, clean}};
    }
  }
  if (scenario == "rollercoaster") {
    return {
        {4, make_profile(12'000'000, 64 * 1024)},
        {6, make_profile(900'000, 24 * 1024)},
        {6, make_profile(4'000'000, 32 * 1024)},
        {6, make_profile(600'000, 24 * 1024)},
        {6, make_profile(12'000'000, 64 * 1024)},
    };
  }
  if (scenario == "bufferbloat") {
    auto queued = make_profile(800'000, 200 * 1024, 200 * 1024);
    queued.jitter_ms = 40;
    return {
        {3, make_profile(12'000'000, 64 * 1024)},
        {6, queued},
        {5, make_profile(8'000'000, 64 * 1024)},
    };
  }
  if (scenario == "random_loss") {
    auto loss = make_profile(12'000'000, 64 * 1024);
    loss.loss_permille = 150;
    loss.spike_ms = 200;
    loss.spike_every_ms = 2500;
    loss.spike_dur_ms = 300;
    return {
        {2, make_profile(12'000'000, 64 * 1024)},
        {10, loss},
        {2, make_profile(12'000'000, 64 * 1024)},
    };
  }
  if (scenario == "sawtooth") {
    return {
        {3, make_profile(10'000'000, 48 * 1024)},
        {3, make_profile(1'200'000, 24 * 1024)},
        {3, make_profile(10'000'000, 48 * 1024)},
        {3, make_profile(700'000, 24 * 1024)},
        {3, make_profile(10'000'000, 48 * 1024)},
    };
  }
  if (scenario == "blackout") {
    auto black = make_profile(10'000'000, 48 * 1024);
    black.blackout = true;
    return {
        {3, make_profile(10'000'000, 48 * 1024)},
        {5, black},
        {6, make_profile(1'500'000, 32 * 1024)},
    };
  }
  return {};
}

struct PhaseStats {
  uint64_t start_shown = 0;
  uint64_t start_ingress = 0;
  uint64_t start_tx = 0;
  uint64_t start_drop = 0;
  uint64_t start_fwd = 0;
  uint64_t min_rate_bps = UINT64_MAX;
  int64_t stall_ms = 0;
  int64_t max_gap_ms = 0;
  int res_changes = 0;
};

std::string run_scenario(const std::string& scenario, bool locked_1080p) {
  using clock = std::chrono::steady_clock;
  const auto ps = build_phases(scenario);
  CHECK(!ps.empty());
  const auto duration = [](double seconds) { return std::chrono::milliseconds(std::llround(seconds * 1000)); };
  const double total_dur_s = std::accumulate(ps.begin(), ps.end(), 0.0,
                                          [](double sum, const Phase& p) { return sum + p.seconds; });
  const bool blackout = scenario.starts_with("blackout");
  const bool bloat = scenario.starts_with("bloat_");
  const bool burst = scenario.starts_with("burst_");
  const bool policer = scenario.starts_with("policer_");
  const bool random = scenario.starts_with("loss_");
  const bool normal = scenario == "normal";
  locked_1080p = locked_1080p || normal || scenario == "decoder";

  ShapedTestRelay relay("pw");
  relay.profile(make_profile(0));

  std::mutex msg_mutex;
  std::deque<std::string> inbox;
  std::atomic<int> cur_w{0}, cur_h{0};
  std::atomic<uint64_t> shown{0};
  std::atomic<bool> measuring{false};
  std::atomic<bool> wait_blackout_rec{false};
  std::atomic<int64_t> blackout_rec_ms{-1};
  clock::time_point blackout_end_tp{};

  std::mutex fm;
  bool have_prev_frame = false;
  clock::time_point last_frame_tp{};
  int prev_w = 0, prev_h = 0;
  int64_t total_stall_ms = 0;
  int64_t total_max_gap_ms = 0;
  int total_res_changes = 0;
  PhaseStats phase_cur{};

  RdptViewer::Hooks hooks;
  hooks.send = [&](const std::string& t) {
    std::lock_guard<std::mutex> lock(msg_mutex);
    inbox.push_back(t);
    return true;
  };
  hooks.frame = [&](const webrtc::VideoFrame& f) {
    const auto now = clock::now();
    const int fw = f.width();
    const int fh = f.height();
    cur_w.store(fw);
    cur_h.store(fh);
    shown.fetch_add(1);
    if (!measuring.load()) return;
    // Stall actual decoder callback processing for 90 ms every eight frames.
    if (scenario == "decoder" && shown.load() % 8 == 0)
      std::this_thread::sleep_for(std::chrono::milliseconds(90));

    std::lock_guard<std::mutex> lock(fm);
    if (have_prev_frame) {
      const int64_t gap_ms =
          std::chrono::duration_cast<std::chrono::milliseconds>(now - last_frame_tp).count();
      total_max_gap_ms = std::max(total_max_gap_ms, gap_ms);
      phase_cur.max_gap_ms = std::max(phase_cur.max_gap_ms, gap_ms);
      if (gap_ms > 200) {
        total_stall_ms += (gap_ms - 200);
        phase_cur.stall_ms += (gap_ms - 200);
      }
    }
    have_prev_frame = true;
    last_frame_tp = now;
    if (prev_w > 0 && (fw != prev_w || fh != prev_h)) {
      ++total_res_changes;
      ++phase_cur.res_changes;
    }
    prev_w = fw;
    prev_h = fh;
    if (wait_blackout_rec.exchange(false)) {
      blackout_rec_ms.store(
          std::chrono::duration_cast<std::chrono::milliseconds>(now - blackout_end_tp).count());
    }
  };
  hooks.event = [&](const std::string& event) {
    if (event.starts_with("RDPT_STOP") || event.starts_with("RDPT_SUSPECT") ||
        event.starts_with("RDPT_RECOVERED") || event.starts_with("RDPT_ANSWER"))
      std::fprintf(stderr, "[%s] %s\n", scenario.c_str(), event.c_str());
  };

  RdptViewer viewer({{{"127.0.0.1", relay.port()}}, "100:room:client", "pw"}, hooks);
  viewer.begin();
  StressSource source(locked_1080p ? 1920 : 2560, locked_1080p ? 1080 : 1600, scenario == "policer_10000");
  std::unique_ptr<RdptHost> host;
  bool start_wanted = false;
  int src_idx = 0;

  auto service = [&] {
    std::deque<std::string> q;
    {
      std::lock_guard<std::mutex> lock(msg_mutex);
      q.swap(inbox);
    }
    for (const auto& t : q) {
      const auto kind = control_kind(t);
      if (kind == "rdpt-offer") {
        auto offer = decode_offer(t);
        CHECK(!host && offer && offer->relays.size() == 1 && offer->relays.front().port == relay.port());
        CHECK(offer->relays.front().ip == "127.0.0.1");
        // NVENC LTR and disposable non-reference pictures are mutually
        // exclusive. Negotiate a T1-only viewer for the decoder backlog case.
        if (scenario == "decoder") {
          CHECK(offer->t1);
          offer->rfi = false;
        }
        relay.audit.attach(*offer);
        RdptRelaySetup setup{offer->relays, "100:room:host", "pw"};
        // Start above even the 10 Mbps ceiling so the policer is exercised.
        host = std::make_unique<RdptHost>(*offer, &source, 60, policer ? 12'000'000 : 4'000'000,
                                          12'000'000, setup);
        host->set_lock_resolution(locked_1080p);
        CHECK(host->open());
      } else if (kind == "rdpt-start") {
        start_wanted = true;
      }
    }
    if (host) {
      if (auto a = host->take_answer()) viewer.control(*a);
      if (auto c = host->take_control()) viewer.control(*c);
      if (start_wanted && host->locked()) {
        start_wanted = false;
        host->start();
      }
    }
    if (cur_w.load() > 0) viewer.submitted();
    viewer.tick();
  };

  // Warm up at 12 Mbps until viewer commits and starts showing frames.
  const auto warm_deadline = clock::now() + std::chrono::seconds(8);
  while (clock::now() < warm_deadline &&
         !(viewer.committed() && viewer.active() && shown.load() >= 10)) {
    service();
    source.push(src_idx++);
    std::this_thread::sleep_for(std::chrono::milliseconds(16));
  }
  CHECK(viewer.committed() && viewer.active() && shown.load() >= 1);

  std::string out;
  auto emit = [&](const char* line) {
    out += line;
    std::fputs(line, stdout);
    std::fflush(stdout);
  };

  auto start = clock::now();
  size_t phase_idx = 0;
  auto phase_end = start + duration(ps[0].seconds);
  auto& audit = relay.audit;
  auto key_base = audit.keys.load();
  auto media_base = audit.media_bytes.load();
  auto overhead_base = audit.rs_bytes + audit.sliding_bytes + audit.repair_bytes;
  uint64_t peak_queue = 0, tail_bytes = 0;
  int cap_samples = 0, cap_streak = 0;
  bool tail_started = false;
  relay.profile(ps[0].link);
  {
    std::lock_guard<std::mutex> lock(fm);
    have_prev_frame = true;
    last_frame_tp = start;
    prev_w = cur_w.load();
    prev_h = cur_h.load();
    phase_cur = PhaseStats{};
    phase_cur.start_shown = shown.load();
    phase_cur.start_ingress = relay.total_ingress_bytes();
    phase_cur.start_tx = relay.total_tx_bytes();
    phase_cur.start_drop = relay.dropped_video();
    phase_cur.start_fwd = relay.forwarded_video();
  }
  measuring.store(true);

  const uint64_t shown_at_t0 = shown.load();
  uint64_t prev_shown = shown_at_t0;
  uint64_t prev_drop = relay.dropped_video();
  uint64_t min_rate_bps = UINT64_MAX;
  int lifted_target_s = -1;
  if (scenario == "rollercoaster") lifted_target_s = 25;
  else if (scenario == "bufferbloat") lifted_target_s = 12;
  else if (scenario == "blackout") lifted_target_s = 11;
  double lifted_recovery_kbps = -1.0;

  auto flush_phase = [&](size_t idx, const clock::time_point& now) {
    CHECK(host && !host->failed() && !viewer.stopped() && host->peer() == "relay4");
    PhaseStats st;
    {
      std::lock_guard<std::mutex> lock(fm);
      st = phase_cur;
      phase_cur = PhaseStats{};
      phase_cur.start_shown = shown.load();
      phase_cur.start_ingress = relay.total_ingress_bytes();
      phase_cur.start_tx = relay.total_tx_bytes();
      phase_cur.start_drop = relay.dropped_video();
      phase_cur.start_fwd = relay.forwarded_video();
    }
    const double dur = double(ps[idx].seconds);
    const uint64_t p_shown = shown.load() - st.start_shown;
    const uint64_t p_in = relay.total_ingress_bytes() - st.start_ingress;
    const uint64_t p_tx = relay.total_tx_bytes() - st.start_tx;
    const uint64_t p_drop = relay.dropped_video() - st.start_drop;
    const uint64_t p_fwd = relay.forwarded_video() - st.start_fwd;
    const double drop_pct = (p_drop + p_fwd) > 0 ? 100.0 * double(p_drop) / double(p_drop + p_fwd) : 0.0;
    const uint64_t end_rate = host ? host->rate_bps() : 0;
    char pline[512];
    (void)now;
    std::snprintf(pline, sizeof pline,
                  "PHASE idx=%zu link_kbps=%llu dur_s=%.1f avg_fps=%.2f stall_ms=%lld max_gap_ms=%lld "
                  "min_rate_kbps=%llu end_rate_kbps=%llu avg_in_kbps=%.1f avg_tx_kbps=%.1f "
                  "drop_pct=%.1f res=%dx%d res_changes=%d\n",
                  idx, (unsigned long long)(ps[idx].link.rate_bps / 1000), dur,
                  double(p_shown) / dur, (long long)st.stall_ms, (long long)st.max_gap_ms,
                  (unsigned long long)((st.min_rate_bps == UINT64_MAX ? end_rate : st.min_rate_bps) / 1000),
                  (unsigned long long)(end_rate / 1000),
                  double(p_in) * 8.0 / (dur * 1000.0), double(p_tx) * 8.0 / (dur * 1000.0),
                  drop_pct, cur_w.load(), cur_h.load(), st.res_changes);
    emit(pline);
    const uint64_t data = audit.media_bytes - media_base;
    const uint64_t overhead = audit.rs_bytes + audit.sliding_bytes + audit.repair_bytes - overhead_base;
    const auto keys = audit.keys - key_base;
    std::snprintf(pline, sizeof pline,
        "BUDGET scenario=%s phase=%zu data=%llu overhead=%llu idrs=%u peak_queue=%llu "
        "bursts=%llu longest_cap_s=%d tail_kbps=%.1f\n", scenario.c_str(), idx,
        (unsigned long long)data, (unsigned long long)overhead, keys, (unsigned long long)peak_queue,
        (unsigned long long)relay.completed_bursts.load(), cap_samples,
        tail_started ? (relay.total_ingress_bytes() - tail_bytes) * 8.0 / 5000. : 0.);
    emit(pline);
    if (!ps[idx].link.blackout && (!p_shown || !data))
      std::fprintf(stderr, "No progress in %s phase %zu, shown=%llu data=%llu viewer=%s\n",
                   scenario.c_str(), idx, (unsigned long long)p_shown, (unsigned long long)data, viewer.sample().c_str());
    if (!ps[idx].link.blackout) CHECK(p_shown > 0 && data > 0);
    if (idx == 1 && (burst || random || policer || bloat)) {
      CHECK(keys <= unsigned(1 + dur / 2)); // no continuous recovery IDRs
      CHECK(overhead <= data); // all parity and retransmissions combined
      if (burst) CHECK(relay.completed_bursts >= 3 && p_drop >= 3 * ps[idx].link.burst_packets && audit.sliding_bytes > 0);
      if (random) CHECK(p_drop > 0 && cap_samples <= 2);
      if (policer) {
        const auto limit = ps[idx].link.rate_bps;
        CHECK(p_drop > 0 && tail_started);
        CHECK(end_rate >= limit * 0.65 && end_rate <= limit * 1.15);
        CHECK((relay.total_ingress_bytes() - tail_bytes) * 8 <= limit * 5 * 1.15);
        CHECK(overhead * 2 <= data);
      }
      if (bloat) CHECK(peak_queue > 0 && peak_queue <= ps[idx].link.max_queue_bytes);
    }
    if (ps[idx].link.blackout) CHECK(p_drop > 0);
    if (idx == 2 && (blackout || bloat || policer || burst || random)) CHECK(p_shown >= 12);
    if (normal) {
      CHECK(p_drop == 0 && p_shown >= 45 * dur);
      CHECK(audit.rs_bytes == 0 && audit.sliding_bytes == 0 && audit.keys == 1 && !audit.repair_bytes);
    }
    key_base = audit.keys.load();
    media_base = audit.media_bytes.load();
    overhead_base = audit.rs_bytes + audit.sliding_bytes + audit.repair_bytes;
    tail_started = false;
  };

  auto next_frame = start;
  auto next_tick = start + std::chrono::seconds(1);
  const auto end_tp = start + duration(total_dur_s);
  uint64_t sec_drop_start = prev_drop;

  while (clock::now() < end_tp) {
    const auto now = clock::now();
    if (now >= phase_end && phase_idx + 1 < ps.size()) {
      flush_phase(phase_idx, now);
      ++phase_idx;
      relay.profile(ps[phase_idx].link);
      phase_end += duration(ps[phase_idx].seconds);
      if (blackout && phase_idx == 2) {
        blackout_end_tp = now;
        wait_blackout_rec.store(true);
      }
    }

    service();
    if (viewer.stopped() || !host || host->failed() || !host->locked())
      std::fprintf(stderr, "INTERRUPTED scenario=%s phase=%zu host_failed=%d locked=%d reason=%s viewer=%s\n",
                   scenario.c_str(), phase_idx, host && host->failed(), host && host->locked(),
                   viewer.reason().c_str(), viewer.sample().c_str());
    CHECK(!viewer.stopped() && host && !host->failed() && host->locked());
    if (phase_idx == 1) {
      peak_queue = std::max(peak_queue, relay.backlog.load());
      if (!tail_started && phase_end - now <= std::chrono::seconds(5)) {
        tail_bytes = relay.total_ingress_bytes();
        tail_started = true;
      }
    }
    if (bloat && phase_idx == 2 && phase_end - now < std::chrono::seconds(6))
      CHECK(!relay.backlog && host->link().queued_bytes() < 256 * 1024);
    if (host) {
      const uint64_t r = host->rate_bps();
      min_rate_bps = std::min(min_rate_bps, r);
      std::lock_guard<std::mutex> lock(fm);
      phase_cur.min_rate_bps = std::min(phase_cur.min_rate_bps, r);
    }

    if (now >= next_frame) {
      source.push(src_idx++);
      next_frame += std::chrono::microseconds(16667);
      if (next_frame < now) next_frame = now + std::chrono::microseconds(16667);
    }

    const int64_t elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(now - start).count();
    if (lifted_target_s >= 0 && lifted_recovery_kbps < 0.0 && elapsed_ms >= lifted_target_s * 1000 && host) {
      lifted_recovery_kbps = double(host->rate_bps()) / 1000.0;
    }

    if (now >= next_tick) {
      const uint64_t cur_shown = shown.load();
      const uint64_t cur_drop = relay.dropped_video();
      const uint64_t fps = cur_shown - prev_shown;
      const uint64_t drop_d = cur_drop - sec_drop_start;
      prev_shown = cur_shown;
      sec_drop_start = cur_drop;
      int64_t gap_snap = 0;
      {
        std::lock_guard<std::mutex> lock(fm);
        gap_snap = total_max_gap_ms;
      }
      const uint64_t host_rate = host ? host->rate_bps() : 0;
      const std::string state = host ? host->rate_state() : "-";
      if (phase_idx == 1) {
        cap_streak = state == "policer_cap" ? cap_streak + 1 : 0;
        cap_samples = std::max(cap_samples, cap_streak);
      }
      char line[512];
      std::snprintf(line, sizeof line,
                    "[%s t=%llds] link_kbps=%llu host_rate_kbps=%llu state=%s in_kbps=%.1f "
                    "tx_kbps=%.1f drop_d=%llu shown=%llu fps=%llu res=%dx%d gap_max_ms=%lld\n",
                    scenario.c_str(), (long long)(elapsed_ms / 1000),
                    (unsigned long long)(ps[phase_idx].link.rate_bps / 1000),
                    (unsigned long long)(host_rate / 1000), state.c_str(),
                    relay.ingress_kbps(), relay.tx_kbps(), (unsigned long long)drop_d,
                    (unsigned long long)(cur_shown - shown_at_t0), (unsigned long long)fps,
                    cur_w.load(), cur_h.load(), (long long)gap_snap);
      emit(line);
      next_tick += std::chrono::seconds(1);
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }

  flush_phase(phase_idx, clock::now());
  measuring.store(false);

  const uint64_t final_shown = shown.load() - shown_at_t0;
  const double avg_fps = double(final_shown) / double(total_dur_s);
  const double final_rate_kbps = host ? double(host->rate_bps()) / 1000.0 : 0.0;
  if (lifted_recovery_kbps < 0.0) lifted_recovery_kbps = final_rate_kbps;

  CHECK(!viewer.stopped());
  CHECK(viewer.active());
  CHECK(shown.load() > 0);
  if (blackout) CHECK(blackout_rec_ms.load() >= 0 && blackout_rec_ms.load() <= 2500);
  if (locked_1080p) {
    CHECK(cur_w.load() == 1920 && cur_h.load() == 1080);
  }
  const std::string sample = viewer.sample();
  if (scenario == "decoder") {
    const auto at = sample.find("t1_q_drops=");
    std::printf("DECODER %s\n", sample.c_str());
    CHECK(at != sample.npos && std::stoull(sample.substr(at + 11)) > 0);
    CHECK(sample.find("decode_errors=0") != sample.npos && audit.keys == 1);
  }

  int64_t stall_snap = 0, max_gap_snap = 0;
  int res_chg_snap = 0;
  {
    std::lock_guard<std::mutex> lock(fm);
    stall_snap = total_stall_ms;
    max_gap_snap = total_max_gap_ms;
    res_chg_snap = total_res_changes;
    if (locked_1080p) CHECK(res_chg_snap == 0);
  }

  char summary[1024];
  std::snprintf(summary, sizeof summary,
                "SUMMARY scenario=%s dur_s=%.1f shown=%llu avg_fps=%.2f stall_ms=%lld "
                "max_gap_ms=%lld res_changes=%d min_rate_kbps=%.0f final_rate_kbps=%.0f "
                "lifted_recovery_kbps=%.0f blackout_rec_ms=%lld active=%d stopped=%d "
                "relay_drop=%llu viewer=%s\n",
                scenario.c_str(), total_dur_s, (unsigned long long)final_shown, avg_fps,
                (long long)stall_snap, (long long)max_gap_snap, res_chg_snap,
                double(min_rate_bps == UINT64_MAX ? 0 : min_rate_bps) / 1000.0,
                final_rate_kbps, lifted_recovery_kbps, (long long)blackout_rec_ms.load(),
                viewer.active() ? 1 : 0, viewer.stopped() ? 1 : 0,
                (unsigned long long)relay.dropped_video(), sample.c_str());
  emit(summary);

  viewer.stop("test_end", false);
  if (host) host->stop();
  return out;
}

}  // namespace

int main(int argc, char** argv) {
  TimerPeriodGuard timer_period_guard;
  std::string scenario = "all";
  bool locked_1080p = false;
  std::string report;
  bool append_report = false;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--scenario" && i + 1 < argc) scenario = argv[++i];
    else if (arg == "--report" && i + 1 < argc) report = argv[++i];
    else if (arg == "--append-report") append_report = true;
    else if (arg == "--locked-1080p") locked_1080p = true;
    else {
      std::fprintf(stderr, "Invalid or incomplete argument: %s\n", arg.c_str());
      return 2;
    }
  }
  CHECK(SUCCEEDED(MFStartup(MF_VERSION)));
  if (!NvEncoder::available() && !MfH264Encoder::available()) {
    std::puts("RDPT_THROTTLE_STRESS skipped: no NVENC or MF H264");
    MFShutdown();
    return 2;
  }
  std::vector<std::string> names =
      scenario == "all"
          ? std::vector<std::string>{"rollercoaster", "bufferbloat", "random_loss", "sawtooth", "blackout"}
          : std::vector<std::string>{scenario};
  if (scenario == "all") {
    names.insert(names.end(), {"normal", "decoder"});
    for (int pct : {1, 3, 5, 8, 15, 25, 30}) names.push_back("loss_" + std::to_string(pct));
    for (int n = 2; n <= 12; ++n) names.push_back("burst_" + std::to_string(n));
    for (int kbps : {250, 1000, 3000, 10000}) names.push_back("policer_" + std::to_string(kbps));
    for (int ms : {100, 200, 300, 400, 500}) names.push_back("bloat_" + std::to_string(ms));
    for (int ms : {500, 2000, 5000}) names.push_back("blackout_" + std::to_string(ms));
  }
  if (scenario == "all") {
    // CHECK terminates a failed scenario immediately, even on a socket thread.
    // Isolate scenarios so a single failure cannot hide later regressions.
    CHECK(SUCCEEDED(MFShutdown()));
    if (!report.empty()) {
      std::ofstream reset(report, std::ios::binary);
      CHECK(reset.good());
    }
    int failures = 0;
    const auto quoted = std::string("\"") + argv[0] + "\"";
    const auto output = std::string("\"") + report + "\"";
    for (const auto& name : names) {
      std::vector<const char*> args{quoted.c_str(), "--scenario", name.c_str()};
      if (locked_1080p) args.push_back("--locked-1080p");
      if (!report.empty()) args.insert(args.end(), {"--append-report", "--report", output.c_str()});
      args.push_back(nullptr);
      const auto status = _spawnv(_P_WAIT, argv[0], args.data());
      if (status != 0) ++failures;
      std::fprintf(stderr, "RESULT scenario=%s exit=%lld\n", name.c_str(), (long long)status);
      if (!report.empty()) {
        std::ofstream log(report, std::ios::app);
        CHECK(log << "RESULT scenario=" << name << " exit=" << status << '\n');
      }
    }
    std::printf("MATRIX scenarios=%zu failed=%d\n", names.size(), failures);
    return failures == 0 ? 0 : 1;
  }
  std::string full_output;
  for (const auto& name : names) full_output += run_scenario(name, locked_1080p);
  if (!report.empty()) {
    std::ofstream f(report, std::ios::binary | (append_report ? std::ios::app : std::ios::trunc));
    CHECK(bool(f));
    f << full_output;
  }
  MFShutdown();
  std::puts("rdpt_throttle_stress_tests passed");
  return 0;
}
