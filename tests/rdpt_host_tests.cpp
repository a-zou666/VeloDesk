// End-to-end RDPT video on one machine (tests/rdpt_host_tests.cpp): synthetic desktop frames ->
// NVENC in RdptHost (apps/windows-host/rdpt_host.hpp) -> encrypted, paced UDP with 8% loss in
// pairs -> the same receiver the Android client mirrors. Skipped where there is no NVIDIA GPU.
#include <winsock2.h>
#include <windows.h>
#include <atomic>
#include <cstdio>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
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
#include "rdpplus/rdpt/receiver.hpp"
#define CHECK(value) do { if (!(value)) { std::fprintf(stderr, "Failed %s:%d: %s\n", __FILE__, __LINE__, #value); std::exit(1); } } while (0)
using namespace rdpplus::rdpt;
#include "rdpt_test_relay.hpp"

static void admission_tests() {
  EncoderProgress progress;
  for (int i = 0; i < 20; ++i) CHECK(!progress.stalled(i * 50000));
  CHECK(progress.stalled(1000000)); // continual input but no callback
  progress.output();
  CHECK(!progress.stalled(1050000));
  CHECK(!progress.stalled(1550000));
  CHECK(!progress.stalled(5000000)); // capture and pacing pauses do not count
  for (int i = 1; i <= 10; ++i) {
    progress.output();
    CHECK(!progress.stalled(5000000 + i * 500000));
  }
  using Gate = rdpt_host_detail::FrameAdmission;
  using Decision = Gate::Decision;
  Gate gate;
  CHECK(Gate::delay_us(16000, 250000) == 512000);
  CHECK(gate.check(0, Gate::delay_us(4000, 250000), 10) == Decision::wait);
  CHECK(gate.check(125000, Gate::delay_us(4000, 4000000), 60) == Decision::encode);
  // A large but progressing key frame must finish without a flush.
  for (int i = 0; i < 9; ++i) CHECK(gate.check(200000 + i * 100000, 900000 - i * 100000, 15) == Decision::wait);
  CHECK(gate.check(1100000, 0, 15) == Decision::encode);
  CHECK(gate.check(1200000, 1500000, 15) == Decision::wait);
  CHECK(gate.check(1450000, 1200000, 15) == Decision::resync);
  CHECK(gate.check(1500000, 1500000, 15) == Decision::wait);
  CHECK(gate.check(1850000, 1150000, 15) == Decision::wait);
  CHECK(gate.check(1900000, 15000, 15) == Decision::encode);

  rdpt_host_detail::IdleDesktop idle;
  auto a = webrtc::I420Buffer::Create(128, 72);
  auto b = webrtc::I420Buffer::Create(128, 72, 144, 72, 72);
  webrtc::I420Buffer::SetBlack(a.get());
  webrtc::I420Buffer::SetBlack(b.get());
  idle.accepted(a, 0);
  CHECK(!idle.skip(a, 100000));  // allow refinement
  CHECK(idle.skip(a, 300000));
  CHECK(idle.skip(b, 499999));  // identical pixels, different stride
  CHECK(!idle.skip(b, 500000)); // keep the decoder and watchdog alive
  ++b->MutableDataV()[35 * b->StrideV() + 63];
  CHECK(!idle.skip(b, 400000)); // a one-pixel colour change is still visible
}

static void resolution_budget_tests() {
  constexpr double clarity_bpp = 0.028;
  const auto healthy = rdpt_host_detail::adapt_resolution(1280, 720, 4000000, 60, clarity_bpp);
  CHECK(healthy.first == 1280 && healthy.second == 720);
  CHECK(rdpt_host_detail::clarity_bpp_for_queue(clarity_bpp, 0) == clarity_bpp);
  const double queued_bpp = rdpt_host_detail::clarity_bpp_for_queue(clarity_bpp, 160);
  CHECK(queued_bpp > clarity_bpp);
  const auto queued = rdpt_host_detail::adapt_resolution(1280, 720, 2500000, 60, queued_bpp);
  CHECK(queued.first < 1280 && queued.second < 720);
  CHECK(rdpt_host_detail::clarity_bpp_for_queue(clarity_bpp, 1000) == clarity_bpp * 4.0);

  const auto weak = rdpt_host_detail::adapt_resolution(1280, 720, 180000, 10, clarity_bpp);
  CHECK(weak.first < 1280 && weak.second < 720);
  CHECK((weak.first & 1) == 0 && (weak.second & 1) == 0);
  CHECK(double(weak.first) * weak.second * clarity_bpp * 10 <= 180000);

  const auto recovered = rdpt_host_detail::adapt_resolution(1280, 720, 1200000, 30, clarity_bpp);
  CHECK(recovered.first >= weak.first && recovered.second >= weak.second);
}

static void direct_candidate_tests() {
  const std::vector<Candidate> mapped = {
      {"198.51.100.7", 41000}, {"2001:db8::7", 41000}, {"198.51.100.7", 41000}};
  const auto paths = rdpt_host_detail::direct_candidates(mapped);
  CHECK(paths.size() == 2);
  CHECK(paths[0].ip == "198.51.100.7");
  CHECK(paths[1].ip == "2001:db8::7");
}

class Source : public webrtc::VideoSourceInterface<webrtc::VideoFrame> {
 public:
  void AddOrUpdateSink(webrtc::VideoSinkInterface<webrtc::VideoFrame>* sink, const webrtc::VideoSinkWants& wants) override { broadcaster_.AddOrUpdateSink(sink, wants); }
  void RemoveSink(webrtc::VideoSinkInterface<webrtc::VideoFrame>* sink) override { broadcaster_.RemoveSink(sink); }
  // A moving gradient with a sharp block, so every frame differs and P frames are not empty.
  void push(int n) {
    auto b = webrtc::I420Buffer::Create(1280, 720);
    for (int y = 0; y < 720; ++y) for (int x = 0; x < 1280; ++x) b->MutableDataY()[y * b->StrideY() + x] = uint8_t((x + y + n * 4) & 0xFF);
    for (int y = 200; y < 300; ++y) for (int x = (n * 8) % 1100; x < (n * 8) % 1100 + 100; ++x) b->MutableDataY()[y * b->StrideY() + x] = 250;
    std::memset(b->MutableDataU(), 128, size_t(b->StrideU()) * 360);
    std::memset(b->MutableDataV(), 128, size_t(b->StrideV()) * 360);
    broadcaster_.OnFrame(webrtc::VideoFrame::Builder().set_video_frame_buffer(b).set_timestamp_us(webrtc::TimeMicros()).set_rotation(webrtc::kVideoRotation_0).build());
  }
 private:
  webrtc::VideoBroadcaster broadcaster_;
};

// The host behind an account that forbids revealing addresses: RDPT through the relay alone.
// The answer must carry no candidate, the path must be relay4 and frames must arrive.
static std::string relay_only_phase() {
  TestRelay relay("pw");
  Offer offer;
  for (int i = 0; i < 32; ++i) offer.key[size_t(i)] = uint8_t(i * 3 + 9);
  offer.session = 777;
  offer.relay = true;
  for (int i = 0; i < 16; ++i) offer.relay_token[size_t(i)] = uint8_t(0x60 + i);
  offer.relays = {{"127.0.0.1", relay.port()}};
  std::mutex mutex;
  Receiver receiver(offer.session);
  int delivered = 0;
  UdpLink client(offer.key, to_host, to_client);
  CHECK(client.open([&](const uint8_t* p, size_t n) {
    std::lock_guard lock(mutex);
    delivered += int(receiver.on_packet(link_now_us(), p, n).size());
  }));
  offer.candidates = client.local_candidates(true);
  client.set_relay(offer.relays, offer.relay_token, relay_client, "100:room:client", "pw");
  client.set_remote({});
  Source source;
  RdptRelaySetup setup{offer.relays, "100:room:host", "pw", true};
  RdptHost host(offer, &source, 60, 4000000, 12000000, {}, setup);
  CHECK(host.open());
  std::optional<std::string> answer;
  for (int i = 0; i < 300 && !answer; ++i) { answer = host.take_answer(); std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
  CHECK(answer && answer_relay(*answer));
  auto cands = decode_answer(*answer);
  CHECK(cands && cands->empty());  // nothing about the host's addresses leaves it
  for (int i = 0; i < 400 && !(client.locked() && host.locked()); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  CHECK(client.locked() && host.locked() && host.relayed() && host.peer() == "relay4");
  host.start();
  int64_t next_feedback = 0;
  for (int n = 0; n < 120; ++n) {
    source.push(n);
    const int64_t until = link_now_us() + 16667;
    while (link_now_us() < until) {
      if (link_now_us() >= next_feedback) {
        Feedback fb;
        { std::lock_guard lock(mutex); delivered += int(receiver.poll(link_now_us()).size()); fb = receiver.feedback(link_now_us()); }
        client.send_now(encode_feedback(fb));
        next_feedback = link_now_us() + 10000;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  const auto total = [&] { std::lock_guard lock(mutex); return delivered; };
  const int moving = total();
  // Reproduce a video session entering a backed-up path, then a static
  // desktop. Use real feedback counts so empty heartbeats cannot force cuts.
  auto phase = [&](int duration_ms, int delay_ms, bool still) {
    const int64_t end = link_now_us() + duration_ms * 1000;
    int frame = 0;
    while (link_now_us() < end) {
      source.push(still ? 0 : ++frame);
      Feedback fb;
      { std::lock_guard lock(mutex); delivered += int(receiver.poll(link_now_us()).size()); fb = receiver.feedback(link_now_us()); }
      fb.delay_ms = uint16_t(delay_ms);
      client.send_now(encode_feedback(fb));
      std::this_thread::sleep_for(std::chrono::milliseconds(16));
      CHECK(!host.failed());
    }
  };
  phase(3600, 460, false);
  const uint32_t low = host.rate_bps();
  const int after_pressure = total();
  phase(2500, 0, false);
  const uint32_t recovery = host.rate_bps();
  const int recovered = total() - after_pressure;
  phase(700, 0, true);
  const int settled = total();
  phase(1700, 0, true);
  const int keepalives = total() - settled;
  const int before_move = total();
  phase(650, 0, false);
  const int resumed = total() - before_move;
  std::printf("RDPT_HOST_PRESSURE low_kbps=%u recovery_kbps=%u recovered=%d idle_frames=%d resumed=%d\n",
              low / 1000, recovery / 1000, recovered, keepalives, resumed);
  CHECK(low < 1200000);
  CHECK(recovery > low);
  CHECK(recovered >= 12);
  CHECK(keepalives >= 1 && keepalives <= 7);
  CHECK(resumed >= 4);
  host.stop(); client.stop();
  char line[200];
  std::snprintf(line, sizeof line, "RDPT_HOST_RELAY relay-only answer_cands=0 path=relay4 delivered=%d/120 relayed_datagrams=%d firewall=%s\n", moving, relay.forwarded(), firewall_rule_state().c_str());
  std::fputs(line, stdout);
  CHECK(moving >= 100);
  const auto fw = firewall_rule_state();
  CHECK(fw == "allowed" || fw == "missing" || fw == "off" || fw == "unknown");
  return line;
}

int main(int argc, char** argv) {
  admission_tests();
  resolution_budget_tests();
  direct_candidate_tests();
  const char* enc_pref = std::getenv("RDPPLUS_RDPT_ENCODER");
  const bool force_mf = enc_pref && (std::string(enc_pref) == "mf" || std::string(enc_pref) == "software");
  const bool expect_rfi = !force_mf && NvEncoder::available();
  if (!NvEncoder::available() && !MfH264Encoder::available()) { std::puts("RDPT_HOST_TEST skipped: no NVENC or MF H264"); return 0; }
  const std::string relay_line = relay_only_phase();
  Offer offer;
  for (int i = 0; i < 32; ++i) offer.key[size_t(i)] = uint8_t(i * 7 + 1);
  offer.session = 4242;
  offer.rfi = true;
  std::mutex mutex;
  Receiver receiver(offer.session);
  QueueDelay delay;
  int delivered = 0, keys = 0, bad_header = 0, sps_first = -1;
  UdpLink client(offer.key, to_host, to_client);
  CHECK(client.open([&](const uint8_t* p, size_t n) {
    std::lock_guard lock(mutex);
    if (auto h = decode_shard(p, n)) delay.arrival(link_now_us() / 1000, h->capture_ms);
    for (auto& f : receiver.on_packet(link_now_us(), p, n)) {
      auto vh = decode_video_header(f.data.data(), f.data.size());
      if (!vh || vh->width != 1280 || vh->height != 720 || vh->key != f.key) { ++bad_header; continue; }
      const uint8_t* au = f.data.data() + video_header_size;
      const bool start_code = f.data.size() > video_header_size + 5 && au[0] == 0 && au[1] == 0 && (au[2] == 1 || (au[2] == 0 && au[3] == 1));
      if (!start_code) { ++bad_header; continue; }
      if (sps_first < 0) sps_first = (au[au[2] == 1 ? 3 : 4] & 0x1F) == 7 ? 1 : 0;  // the first frame opens with its SPS
      ++delivered; keys += f.key;
    }
  }));
  offer.candidates = client.local_candidates(true);
  Source source;
  RdptHost host(offer, &source, 60, 4000000, 12000000, {});
  CHECK(host.open());
  std::optional<std::string> answer;
  for (int i = 0; i < 300 && !answer; ++i) { answer = host.take_answer(); std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
  CHECK(answer && control_kind(*answer) == "rdpt-answer");
  auto cands = decode_answer(*answer);
  CHECK(cands && !cands->empty() && answer_rfi(*answer) == expect_rfi);
  receiver.set_rfi_enabled(answer_rfi(*answer));
  cands->push_back({"127.0.0.1", (*cands)[0].port});
  client.set_remote(*cands);
  for (int i = 0; i < 300 && !(client.locked() && host.locked()); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  CHECK(client.locked() && host.locked());
  client.simulate_loss(80, 2);
  host.start();
  const int frames = 300;
  int64_t next_feedback = 0;
  for (int n = 0; n < frames; ++n) {
    source.push(n);
    const int64_t until = link_now_us() + 16667;
    while (link_now_us() < until) {
      if (link_now_us() >= next_feedback) {
        Feedback fb;
        {
          std::lock_guard lock(mutex);
          for (auto& f : receiver.poll(link_now_us())) { ++delivered; keys += f.key; }
          fb = receiver.feedback(link_now_us());
          fb.delay_ms = delay.value();
        }
        client.send_now(encode_feedback(fb));
        next_feedback = link_now_us() + 10000;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(!host.failed());
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  host.stop();
  client.stop();
  char line[256];
  std::snprintf(line, sizeof line, "RDPT_HOST_TEST %s 1280x720 60fps, real UDP, 8%% loss (pairs): delivered=%d/%d keyframes=%d bad=%d rtt_ms=%.3f path=%s\n",
                expect_rfi ? "NVENC" : "MF", delivered, frames, keys, bad_header, client.rtt_ms(), host.peer().c_str());
  std::fputs(line, stdout);
  if (FILE* report = argc > 1 ? std::fopen(argv[1], "w") : nullptr) { std::fputs(line, report); std::fputs(relay_line.c_str(), report); std::fclose(report); }
  CHECK(bad_header == 0);
  CHECK(sps_first == 1);
  CHECK(delivered >= frames * 3 / 4);
  CHECK(keys >= 1);
  std::puts("rdpt_host_tests passed");
  return 0;
}
