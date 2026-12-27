// End-to-end RDPT video on one machine (tests/rdpt_host_tests.cpp): synthetic desktop frames ->
// NVENC in RdptHost (apps/windows-host/rdpt_host.hpp) -> encrypted, paced UDP with 8% loss in
// pairs -> the same receiver the Android client mirrors. Skipped where there is no NVIDIA GPU.
#include <winsock2.h>
#include <windows.h>
#include <atomic>
#include <mfapi.h>
#include <mmsystem.h>
#include <algorithm>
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
#include "api/peer_connection_interface.h"
#include "api/video/i420_buffer.h"
#include "api/video/video_frame.h"
#include "api/video_codecs/builtin_video_encoder_factory.h"
#include "media/base/video_broadcaster.h"
#include "rtc_base/time_utils.h"
#include "rdpt_host.hpp"
#include "../apps/windows-rust/viewer-core/rdpt_viewer.hpp"
#include "ice_config.hpp"
#include "rdpplus/rdpt/receiver.hpp"
#include "rdpplus/scale_ladder.hpp"
#define CHECK(value) do { if (!(value)) { std::fprintf(stderr, "Failed %s:%d: %s\n", __FILE__, __LINE__, #value); std::exit(1); } } while (0)
using namespace rdpplus::rdpt;
#include "rdpt_test_relay.hpp"

static void relay_config_tests() {
  const auto relay_config=[](const std::string& first,const std::string& second) {
    return "rdpplus-ice-v1\n"+first+"\n"+second+"\nuser\npassword\nrelay\n";
  };
  const std::string udp="turn:203.0.113.7:3478?transport=udp",tcp="turn:203.0.113.7:3478?transport=tcp";
  const std::string base=relay_config(udp,tcp);
  auto config=IceConfig::parse(base);
  CHECK(config.urls==std::vector<std::string>({udp,tcp}));
  CHECK(config.username=="user"&&config.password=="password");
  CHECK(config.allows_rdpt_relay({"203.0.113.7",3478}));
  CHECK(!config.allows_rdpt_relay({"203.0.113.8",3478}));
  CHECK(!config.allows_rdpt_relay({"2001:db8::7",3478}));
  CHECK(!config.allows_rdpt_relay({"203.0.113.7",3479}));
  Offer wrong_first;
  wrong_first.relays = {{"203.0.113.8",3478},{"203.0.113.7",3478}};
  CHECK(!config.selected_relay(wrong_first));
  config=IceConfig::parse(base+"rdpt-relay 203.0.113.7:3478\nrdpt-relay [2001:0db8:0:0:0:0:0:7]:3478\n");
  CHECK(config.rdpt_relays.size()==2);
  CHECK(config.allows_rdpt_relay({"2001:db8::7",3478}));
  CHECK(!config.allows_rdpt_relay({"2001:db8::8",3478}));
  auto rejects=[](const std::string& text) {
    try { IceConfig::parse(text); return false; }
    catch(const std::runtime_error&) { return true; }
  };
  auto tcp_only=IceConfig::parse(relay_config(tcp,tcp));
  CHECK(tcp_only.urls==std::vector<std::string>({tcp}));
  CHECK(tcp_only.rdpt_relays.empty());
  CHECK(!tcp_only.allows_rdpt_relay({"203.0.113.7",3478}));
  webrtc::PeerConnectionInterface::RTCConfiguration tcp_rtc;tcp_only.apply(tcp_rtc);
  CHECK(tcp_rtc.type==webrtc::PeerConnectionInterface::kRelay&&tcp_rtc.servers.size()==1);
  CHECK(tcp_rtc.servers[0].urls==tcp_only.urls&&tcp_rtc.servers[0].username=="user"&&tcp_rtc.servers[0].password=="password");
  tcp_only=IceConfig::parse(relay_config(tcp,"turn:[2001:db8::7]:5349?transport=tcp"));
  CHECK(tcp_only.urls.size()==2&&tcp_only.rdpt_relays.empty());
  auto mixed=IceConfig::parse(relay_config(tcp,"turn:[2001:0db8:0:0:0:0:0:7]:5349?transport=udp"));
  CHECK(mixed.rdpt_relays.size()==1&&mixed.allows_rdpt_relay({"2001:db8::7",5349}));
  CHECK(!mixed.allows_rdpt_relay({"203.0.113.7",3478}));
  mixed=IceConfig::parse(relay_config(udp,"turn:[2001:db8::7]:5349?transport=udp"));
  CHECK(mixed.rdpt_relays.size()==2&&mixed.allows_rdpt_relay({"203.0.113.7",3478})&&mixed.allows_rdpt_relay({"2001:db8::7",5349}));
  mixed=IceConfig::parse(relay_config(tcp,tcp)+"rdpt-relay 203.0.113.8:3479\n");
  CHECK(mixed.rdpt_relays.size()==1&&mixed.allows_rdpt_relay({"203.0.113.8",3479}));
  CHECK(!mixed.allows_rdpt_relay({"203.0.113.7",3478}));
  // TURN defaults to UDP and port 3478 when these optional fields are absent.
  mixed=IceConfig::parse(relay_config("turn:203.0.113.7","turn:[2001:db8::7]?transport=tcp"));
  CHECK(mixed.rdpt_relays.size()==1&&mixed.allows_rdpt_relay({"203.0.113.7",3478}));
  for(const auto& invalid:std::vector<std::string>{
      "stun:203.0.113.7:3478", "turns:203.0.113.7:5349?transport=tcp",
      "turn:relay.example.com:3478?transport=tcp", "turn:203.0.113.999:3478?transport=udp",
      "turn:203.0.113.7:0?transport=tcp", "turn:203.0.113.7:65536?transport=udp",
      "turn:203.0.113.7:-1?transport=tcp", "turn:203.0.113.7:3478junk?transport=udp",
      "turn:203.0.113.7:3478?transport=quic", "turn:203.0.113.7:3478?transport=",
      "turn:203.0.113.7:3478?transport=udp&transport=tcp", "turn:203.0.113.7:3478?transport=tcp#fragment",
      "turn:203.0.113.7:3478?Transport=udp", "turn:203.0.113.7:3478?",
      "turn:[2001:db8::7:3478?transport=tcp", "turn:2001:db8::7:3478?transport=udp",
      "turn:[2001:db8::invalid]:3478?transport=tcp", "turn:[203.0.113.7]:3478?transport=udp",
      "turn:user@203.0.113.7:3478?transport=tcp", "turn:203.0.113.7:3478 ?transport=udp",
      "turn:203.0.113.7:3478/path?transport=tcp", "turn:203.0.113.7:3478\t?transport=udp",
      std::string("turn:203.0.113.7")+std::string(1,'\0')+":3478?transport=tcp"}) {
    CHECK(rejects(relay_config(invalid,tcp)));
    CHECK(rejects(relay_config(udp,invalid)));
  }
  CHECK(rejects(base+"rdpt-relay [::ffff:invalid]:3478\n"));
  CHECK(rejects(base+"rdpt-relay relay.example.com:3478\n"));
  CHECK(rejects(base+"rdpt-relay [2001:db8::7]:3478\nrdpt-relay [2001:db8::8]:3478\n"));
  CHECK(rejects(base+"cand 192.168.1.1 3478\n"));
  CHECK(rejects(base.substr(0,base.size()-6)+"all\n"));
  webrtc::PeerConnectionInterface::RTCConfiguration rtc;config.apply(rtc);
  CHECK(rtc.type==webrtc::PeerConnectionInterface::kRelay&&rtc.servers.size()==1);
}

static void ltr_anchor_tests() {
  using nvenc_detail::ltr_mark_slot;
  std::array<nvenc_detail::LtrSlot, 2> slots{};
  CHECK(ltr_mark_slot({}, true, false) == -1);
  CHECK(ltr_mark_slot(slots, true, true) == -1);
  CHECK(ltr_mark_slot(slots, true, false) == 0);
  slots[0] = {true, false, 323, 1, true};
  CHECK(ltr_mark_slot(std::span(slots).first(1), false, false) == -1);
  // Feedback arrives after two marking intervals and skips the IDR.
  for (uint32_t offset : {9u, 18u}) {
    CHECK(ltr_mark_slot(slots, false, false) == 1);
    slots[1] = {true, false, 323 + offset, 1 + offset, false};
  }
  slots[0].observe_decode(322);
  CHECK(!slots[0].confirmed);
  slots[0].observe_decode(325);
  CHECK(slots[0].confirmed);
  slots[1].observe_decode(342);
  CHECK(!slots[1].confirmed && ltr_mark_slot(slots, false, false) == 1);
  slots[1] = {true, false, 350, 28, false};
  slots[1].observe_decode(350);
  CHECK(slots[1].confirmed && ltr_mark_slot(slots, false, false) == 0);
  slots[0] = {true, false, UINT32_MAX, 32, true};
  slots[0].observe_decode(0);
  CHECK(slots[0].confirmed);
}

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
  CHECK(gate.check(1450000, 1200000, 15) == Decision::wait);
  CHECK(gate.check(2700000, 1500000, 15) == Decision::resync);
  CHECK(gate.check(2750000, 1500000, 15) == Decision::wait);
  CHECK(gate.check(3100000, 15000, 15) == Decision::encode);

  // At 300 kbps, a 12 KB IDR takes about 320 ms to drain. Its progressing
  // queue must not be flushed every 250 ms and restarted as another IDR.
  Gate idr_gate;
  constexpr uint32_t low_rate = 300000;
  constexpr size_t idr_bytes = 12000;
  idr_gate.keyframe_queued(0, idr_bytes);
  for (int64_t now = 50000; now <= 250000; now += 50000) {
    const size_t remaining = idr_bytes - size_t(now) * low_rate / 8000000;
    idr_gate.queue_progress(now, remaining);
    CHECK(idr_gate.check(now, Gate::delay_us(remaining, low_rate), 15) == Decision::wait);
  }
  idr_gate.queue_progress(300000, idr_bytes - size_t(300000) * low_rate / 8000000);
  CHECK(idr_gate.check(300000, Gate::delay_us(750, low_rate), 15) == Decision::encode);
  idr_gate.queue_progress(350000, 0);
  CHECK(idr_gate.check(350000, 0, 15) == Decision::encode);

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

static void admission_at_85ms() {
  using Gate = rdpt_host_detail::FrameAdmission;
  using Decision = Gate::Decision;
  constexpr uint32_t bps = 3000000;
  constexpr int64_t rtt_us = 85000;
  constexpr size_t idr_bytes = 50000;
  Gate gate;
  CHECK(gate.check(0, 33333, 60) == Decision::encode);
  CHECK(gate.check(1, 33334, 60) == Decision::wait);
  CHECK(gate.check(2, 40000, 30) == Decision::encode);
  CHECK(gate.check(3, 40001, 30) == Decision::wait);
  CHECK(gate.check(4, 16667, 120) == Decision::wait);

  Sender sender(7);
  Receiver rx(7);
  sender.set_rtt_ms(rtt_us / 1000);
  rx.set_rtt_ms(rtt_us / 1000);
  UnifiedPacer pacer;
  // A required startup key must drain even after a much smaller prior IDR.
  gate.record_idr_size(12000);
  gate.record_idr_size(idr_bytes);
  for (auto& packet : sender.on_frame(0, 0, std::vector<uint8_t>(idr_bytes + video_header_size), true))
    pacer.enqueue(std::move(packet), false, 0);
  gate.keyframe_queued(0, pacer.queued_bytes());
  const auto idr_us = gate.estimated_idr_serialization_us(bps);
  CHECK(idr_us == Gate::delay_us(pacer.queued_bytes(), bps) && idr_us > 146000);
  CHECK(!Gate::allow_discretionary_idr(0, idr_us, 60));
  const auto faster = gate.estimated_idr_serialization_us(2 * bps);
  CHECK(Gate::allow_discretionary_idr(0, faster, 60));
  CHECK(!Gate::allow_discretionary_idr(33000, faster, 60));
  CHECK(!Gate::allow_discretionary_idr(0, gate.estimated_idr_serialization_us(
      2 * bps, 1920, 1080, 1280, 720), 60));
  CHECK(!Gate::allow_discretionary_idr(0, gate.estimated_idr_serialization_us(
      2 * bps, 1280, 720, 1280, 720, 0.5), 60));

  // Saturate the actual pacer with 60 FPS input. Try a fresh IDR every
  // half second and measure receiver progress over the fixed-delay path.
  int capture = 1, skipped = 0, attempts = 0;
  uint32_t sent = 1, shown = 0;
  int64_t next_refresh = 500000, last_shown = -1, max_gap = 0;
  for (int64_t now = 0; now <= 5200000; now += 500) {
    if (capture <= 300 && now >= int64_t(capture) * 1000000 / 60) {
      ++capture;
      const auto debt = Gate::delay_us(pacer.queued_bytes(), bps);
      gate.queue_progress(now, pacer.queued_bytes());
      const auto decision = gate.check(now, debt, 60);
      CHECK(decision != Decision::resync);
      if (decision == Decision::wait) {
        ++skipped;
      } else {
        CHECK(debt <= 33333);
        const bool refresh = now >= next_refresh;
        if (refresh) { ++attempts; next_refresh += 500000; }
        const bool key = refresh && Gate::allow_discretionary_idr(debt, idr_us, 60);
        const size_t bytes = (key ? idr_bytes : 6500) + video_header_size;
        for (auto& packet : sender.on_frame(now, sent++, std::vector<uint8_t>(bytes), key))
          pacer.enqueue(std::move(packet), false, now);
      }
    }
    for (const auto& packet : pacer.take_ready(now, bps)) {
      const auto arrival = now + rtt_us / 2;
      for (const auto& frame : rx.on_packet(arrival, packet.bytes.data(), packet.bytes.size())) {
        CHECK(frame.id == shown && frame.key == (shown == 0));
        if (last_shown >= 0) max_gap = std::max(max_gap, arrival - last_shown);
        last_shown = arrival;
        ++shown;
      }
    }
  }
  CHECK(skipped > 0 && attempts >= 9 && shown == sent && shown > 240);
  CHECK(max_gap < 150000 && rx.dropped_frames() == 0);
  std::printf("RDPT_ADMISSION_85MS idr_us=%lld shown=%u max_gap_us=%lld\n",
              static_cast<long long>(idr_us), shown, static_cast<long long>(max_gap));
}

static void resolution_budget_tests() {
  constexpr double clarity_bpp = 0.028;
  CHECK(rdpt_host_detail::should_refine_static(28, 0, 1000000, 30));
  CHECK(!rdpt_host_detail::should_refine_static(23, 12000, 1000000, 30));
  CHECK(rdpt_host_detail::should_refine_static(23, 30000, 1000000, 30));
  CHECK(rdpt_host_detail::resolution_hold_us(true, true, 200) == 500000);
  CHECK(rdpt_host_detail::resolution_hold_us(false, true, 0) == 1200000);
  CHECK(rdpt_host_detail::resolution_hold_us(false, false, 24) == 1500000);
  CHECK(rdpt_host_detail::resolution_hold_us(false, false, 25) == 2500000);
  using rdpt_host_detail::ResolutionFloor;
  const auto default_floor = rdpt_host_detail::parse_resolution_floor("1280x800");
  CHECK(default_floor && default_floor->width == 1280 && default_floor->height == 800);
  const auto normalized_floor = rdpt_host_detail::parse_resolution_floor("1279X799");
  CHECK(normalized_floor && normalized_floor->width == 1280 && normalized_floor->height == 800);
  CHECK(!rdpt_host_detail::parse_resolution_floor("0x800"));
  CHECK(!rdpt_host_detail::parse_resolution_floor("1920x1080x2"));
  CHECK(!rdpt_host_detail::parse_resolution_floor("1920x1080 "));
  CHECK(!rdpt_host_detail::parse_resolution_floor("16385x720"));

  const auto healthy = rdpt_host_detail::adapt_resolution(1280, 720, 4000000, 60, clarity_bpp);
  CHECK(healthy.first == 1280 && healthy.second == 720);
  CHECK(healthy.floor_width == 1280 && healthy.floor_height == 720 && !healthy.at_floor);
  CHECK(rdpt_host_detail::clarity_bpp_for_queue(clarity_bpp, 0) == clarity_bpp);
  const double queued_bpp = rdpt_host_detail::clarity_bpp_for_queue(clarity_bpp, 160);
  CHECK(queued_bpp > clarity_bpp);
  const auto queued = rdpt_host_detail::adapt_resolution(2560, 1440, 2500000, 60, queued_bpp);
  CHECK(queued.first >= 1280 && queued.second >= 720);
  CHECK(rdpt_host_detail::clarity_bpp_for_queue(clarity_bpp, 1000) == clarity_bpp * 4.0);

  const auto weak = rdpt_host_detail::adapt_resolution(1280, 720, 180000, 10, clarity_bpp);
  CHECK(weak.first == 1280 && weak.second == 720 && weak.at_floor);
  CHECK((weak.first & 1) == 0 && (weak.second & 1) == 0);
  CHECK(double(weak.first) * weak.second * clarity_bpp * 10 > 180000); // floor is honored when the budget is insufficient

  const auto recovered = rdpt_host_detail::adapt_resolution(1280, 720, 1200000, 30, clarity_bpp);
  CHECK(recovered.first >= weak.first && recovered.second >= weak.second);
  CHECK(!recovered.at_floor);

  const auto landscape = rdpt_host_detail::adapt_resolution(2560, 1600, 100000, 10, clarity_bpp);
  CHECK(landscape.first == 1280 && landscape.second == 800 && landscape.at_floor);
  const auto widescreen = rdpt_host_detail::adapt_resolution(2560, 1440, 100000, 10, clarity_bpp);
  CHECK(widescreen.first == 1280 && widescreen.second == 720 && widescreen.at_floor);
  const auto portrait = rdpt_host_detail::adapt_resolution(1600, 2560, 100000, 10, clarity_bpp);
  CHECK(portrait.first == 800 && portrait.second == 1280 && portrait.at_floor);
  const auto ultrawide = rdpt_host_detail::adapt_resolution(3440, 1440, 100000, 10, clarity_bpp);
  CHECK(ultrawide.first == 1280 && ultrawide.second >= 536 && ultrawide.second <= 538 && ultrawide.at_floor);
  const auto super_ultrawide = rdpt_host_detail::adapt_resolution(5120, 1440, 100000, 10, clarity_bpp);
  CHECK(super_ultrawide.first == 1280 && super_ultrawide.second == 360 && super_ultrawide.at_floor);
  const auto tall_portrait = rdpt_host_detail::adapt_resolution(360, 1280, 100000, 10, clarity_bpp);
  CHECK(tall_portrait.first == 360 && tall_portrait.second == 1280 && tall_portrait.at_floor);
  const auto small_source = rdpt_host_detail::adapt_resolution(800, 600, 100000, 10, clarity_bpp);
  CHECK(small_source.first == 800 && small_source.second == 600 && small_source.at_floor);
  const auto tiny_source = rdpt_host_detail::adapt_resolution(640, 360, 100000, 10, clarity_bpp);
  CHECK(tiny_source.first == 640 && tiny_source.second == 360 && !tiny_source.at_floor);
  const auto odd_source = rdpt_host_detail::adapt_resolution(1919, 1079, 4000000, 60, clarity_bpp);
  CHECK(odd_source.first == 1918 && odd_source.second == 1078 && !odd_source.at_floor);
  const auto odd_fit = rdpt_host_detail::fit_even_resolution(1919, 1079, 1281, 721);
  CHECK(odd_fit.first == 1280 && odd_fit.second == 720);

  const auto default_box = *default_floor;
  auto scale_size = [](int w, int h, int level) {
    return std::pair{rdpplus::ScaleLadder::width(w, level), rdpplus::ScaleLadder::width(h, level)};
  };
  CHECK(rdpt_host_detail::maximum_scale_level_at_resolution_floor(1280, 720, default_box, 0, 0,
                                                                   rdpplus::ScaleLadder::levels,
                                                                   [&](int level) { return scale_size(1280, 720, level); }) == 0);
  CHECK(rdpt_host_detail::maximum_scale_level_at_resolution_floor(1920, 1080, default_box, 0, 0,
                                                                   rdpplus::ScaleLadder::levels,
                                                                   [&](int level) { return scale_size(1920, 1080, level); }) == 2);
  CHECK(rdpt_host_detail::maximum_scale_level_at_resolution_floor(1600, 900, default_box, 0, 0,
                                                                   rdpplus::ScaleLadder::levels,
                                                                   [&](int level) { return scale_size(1600, 900, level); }) == 1);
  CHECK(rdpt_host_detail::maximum_scale_level_at_resolution_floor(800, 600, default_box, 0, 0,
                                                                   rdpplus::ScaleLadder::levels,
                                                                   [&](int level) { return scale_size(800, 600, level); }) == 0);
  // With a software encoder envelope, the realizable floor clips to the
  // capped source. A large configured value never causes an upscale.
  const auto software_capped = rdpt_host_detail::adapt_resolution(1280, 720, 100000, 10, clarity_bpp,
                                                                  ResolutionFloor{2560, 1440});
  CHECK(software_capped.first == 1280 && software_capped.second == 720 && software_capped.at_floor);
  CHECK(rdpt_host_detail::maximum_scale_level_at_resolution_floor(1600, 900, default_box, 1280, 720,
                                                                   rdpplus::ScaleLadder::levels,
                                                                   [&](int level) { return scale_size(1600, 900, level); }) == 1);

  const auto custom = rdpt_host_detail::adapt_resolution(2560, 1600, 50000, 10, clarity_bpp, ResolutionFloor{640, 480});
  CHECK(custom.first == 640 && custom.second == 400 && custom.at_floor);

  // Below the floor's frame budget, resolution remains pinned while the
  // existing admission gate suppresses stale frames and permits a resync.
  for (const uint32_t very_low_rate : {100000u, 120000u, 180000u}) {
    const auto pinned = rdpt_host_detail::adapt_resolution(2560, 1600, very_low_rate, 10, clarity_bpp);
    CHECK(pinned.first == 1280 && pinned.second == 800 && pinned.at_floor);
  }
  rdpt_host_detail::FrameAdmission gate;
  using Decision = rdpt_host_detail::FrameAdmission::Decision;
  int waited = 0, resyncs = 0, admitted = 0;
  const int64_t debt = rdpt_host_detail::FrameAdmission::delay_us(2500, 100000);
  for (int64_t now = 0; now <= 850000; now += 16667) {
    const auto decision = gate.check(now, debt, 10);
    waited += decision == Decision::wait;
    resyncs += decision == Decision::resync;
    admitted += decision == Decision::encode || decision == Decision::resync;
  }
  CHECK(waited >= 50); // output cadence can fall below the nominal 10 fps floor
  CHECK(resyncs == 1 && admitted == 1); // stale backlog is cleared once, without changing resolution
  CHECK(gate.check(866667, 0, 10) == Decision::encode);
}

class Source : public webrtc::VideoSourceInterface<webrtc::VideoFrame> {
 public:
  void AddOrUpdateSink(webrtc::VideoSinkInterface<webrtc::VideoFrame>* sink, const webrtc::VideoSinkWants& wants) override { broadcaster_.AddOrUpdateSink(sink, wants); }
  void RemoveSink(webrtc::VideoSinkInterface<webrtc::VideoFrame>* sink) override { broadcaster_.RemoveSink(sink); }
  void present(const webrtc::scoped_refptr<webrtc::I420Buffer>& b) {
    broadcaster_.OnFrame(webrtc::VideoFrame::Builder().set_video_frame_buffer(b)
        .set_timestamp_us(webrtc::TimeMicros()).set_rotation(webrtc::kVideoRotation_0).build());
  }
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
  client.set_relay(offer.relays, offer.relay_token, relay_client, "100:room:client", "pw");
  Source source;
  RdptRelaySetup setup{offer.relays, "100:room:host", "pw"};
  RdptHost host(offer, &source, 60, 4000000, 12000000, setup);
  CHECK(host.open());
  std::optional<std::string> answer;
  for (int i = 0; i < 300 && !answer; ++i) { answer = host.take_answer(); std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
  CHECK(answer && decode_answer(*answer));
  CHECK(answer->find("cand ") == std::string::npos);  // nothing about the host's addresses leaves it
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
  std::snprintf(line, sizeof line, "RDPT_HOST_RELAY answer_cands=0 path=relay4 delivered=%d/120 relayed_datagrams=%d\n", moving, relay.forwarded());
  std::fputs(line, stdout);
  CHECK(moving >= 100);
  return line;
}

static void refinement_generation_test() {
  using namespace rdpt_host_detail;
  for (const bool negotiated : {false, true}) {
    DesktopActivity activity;
    activity.wake(0, true);
    int refinement = 0, keepalive = 0;
    uint32_t frame = 0;
    for (int64_t now = 0; now < 10'000'000; now += 1000) {
      auto due = activity.next(now, negotiated, true);
      if (!due) continue;
      refinement += *due == FramePurpose::refinement;
      keepalive += *due == FramePurpose::legacy_keepalive;
      FrameSubmission submission{*due, activity.generation(), 4000000, 60};
      activity.submitted(submission, now);
      // Every output reports high QP, including keepalives and the refinement.
      activity.output(submission, frame++, should_refine_static(35, 1024, 4000000, 60));
    }
    CHECK(refinement == 1 && keepalive == (negotiated ? 0 : 19));
    CHECK(frame == 2 + keepalive);
  }
}

static void input_activity_grace_test() {
  using namespace rdpt_host_detail;
  DesktopActivity activity;
  activity.wake(0, true);
  FrameSubmission changed{FramePurpose::changed_content, activity.generation(), 4000000, 60};
  activity.submitted(changed, 0);
  activity.output(changed, 1, false);
  CHECK(activity.next(120000, true, true) == std::nullopt);
  CHECK(activity.idle());

  // The first unchanged input gets one re-confirmation frame.
  CHECK(activity.wake(200000, false));
  CHECK(activity.next(200000, true, true) == FramePurpose::legacy_keepalive);
  FrameSubmission confirm{FramePurpose::legacy_keepalive, activity.generation(), 4000000, 60};
  activity.submitted(confirm, 200000);

  // Repeated input does not move quiet_since_ or create another frame inside
  // the bounded wake grace period, even when the desktop stays pixel-identical.
  activity.wake(300000, false);
  CHECK(activity.next(320000, true, true) == std::nullopt);
  activity.wake(400000, false);
  CHECK(activity.next(400000, true, true) == std::nullopt);
  CHECK(activity.idle());
  CHECK(activity.wake(800000, false));
  CHECK(activity.next(800000, false, true) == FramePurpose::legacy_keepalive);
}

// A real decoder drives the feedback. Never substitute transport delivery for
// a successfully decoded and presented reference.
static void negotiated_idle(int seconds, int repetitions) {
  CHECK(timeBeginPeriod(1) == TIMERR_NOERROR);
  CHECK(SUCCEEDED(MFStartup(MF_VERSION)));
  {
    TestRelay relay("pw");
    auto& audit = relay.audit;
    Source source;
    std::mutex mutex;
    std::deque<std::string> messages;
    std::atomic<unsigned> shown{}, warnings{};
    RdptViewer::Hooks hooks;
    hooks.send = [&](const std::string& text) {
      std::lock_guard lock(mutex);
      messages.push_back(text);
      return true;
    };
    hooks.frame = [&](const webrtc::VideoFrame& f) {
      CHECK(f.width() == 1920 && f.height() == 1080);
      ++shown;
    };
    hooks.event = [&](const std::string& text) {
      if (text.find("SUSPECT") != text.npos || text.find("STALLED") != text.npos ||
          text.find("FROZEN") != text.npos || text.find("RECONNECT") != text.npos) {
        std::fprintf(stderr, "IDLE_WARNING event=%s\n", text.c_str());
        ++warnings;
      }
    };
    const std::vector<Candidate> endpoint{{"127.0.0.1", relay.port()}};
    RdptViewer viewer({endpoint, "100:room:client", "pw"}, hooks);
    std::unique_ptr<RdptHost> host;
    bool start = false, negotiated = false;
    unsigned submitted = 0, renewals = 0, wakes = 0;
    uint32_t epoch = 0, final_frame = 0;
    int64_t live_us = 0;
    viewer.begin();
    auto pump = [&] {
      std::deque<std::string> q;
      { std::lock_guard lock(mutex); q.swap(messages); }
      for (const auto& m : q) {
        if (control_kind(m) == "rdpt-offer") {
          auto offer = decode_offer(m);
          CHECK(!host && offer && offer->idle && offer->decack && offer->swfec && offer->relays == endpoint);
          relay.observe(*offer);
          host = std::make_unique<RdptHost>(*offer, &source, 60, 12000000, 12000000,
                                            RdptRelaySetup{endpoint, "100:room:host", "pw"});
          host->set_lock_resolution(true);
          CHECK(host->open());
        } else if (m == "rdpt-start") start = true;
      }
      if (host) {
        if (auto a = host->take_answer()) {
          auto ans = decode_answer(*a);
          CHECK(ans && ans->idle && ans->decack && ans->swfec);
          negotiated = true;
          viewer.control(*a);
        }
        while (auto m = host->take_control()) {
          if (auto idle = decode_idle(*m)) {
            ++renewals;
            epoch = idle->epoch;
            final_frame = idle->final_frame;
          } else if (auto live = decode_live(*m)) {
            CHECK(*live == epoch);
            live_us = link_now_us();
            ++wakes;
          }
          viewer.control(*m);
        }
        if (start && host->locked()) { host->start(); start = false; }
        CHECK(!host->failed() && !host->dead());
      }
      const auto ready = shown.load();
      if (ready != submitted) { viewer.submitted(); submitted = ready; }
      viewer.tick();
      CHECK(!viewer.stopped());
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    };
    auto until = [&](int ms, auto done) {
      const auto end = link_now_us() + int64_t(ms) * 1000;
      while (!done() && link_now_us() < end) pump();
      if (!done()) {
        std::fprintf(stderr, "timeout=%dms epoch=%u final=%u ack_epoch=%u decoded=%u acks=%u warnings=%u viewer=%s\n",
                     ms, epoch, final_frame, audit.idle_epoch.load(), audit.decoded_frame.load(),
                     audit.idle_acks.load(), warnings.load(), viewer.sample().c_str());
      }
      CHECK(done());
    };
    until(5000, [&] { return host && host->streaming() && negotiated; });
    auto desktop = [](int y, int chroma) {
      auto b = webrtc::I420Buffer::Create(1920, 1080);
      std::memset(b->MutableDataY(), 90, size_t(b->StrideY()) * 1080);
      std::memset(b->MutableDataU(), 128, size_t(b->StrideU()) * 540);
      std::memset(b->MutableDataV(), 128, size_t(b->StrideV()) * 540);
      b->MutableDataY()[1079 * b->StrideY() + 1919] = uint8_t(y);
      b->MutableDataU()[539 * b->StrideU() + 959] = uint8_t(chroma);
      return b;
    };
    auto still = desktop(90, 128);
    auto moving = desktop(90, 128);
    for (int row = 128; row < 400; ++row)
      std::memset(moving->MutableDataY() + row * moving->StrideY() + 256, 220, 512);
    const auto begin = link_now_us();
    for (int i = 0; i < 180; ++i) {
      source.present(i % 2 ? still : moving);
      while (link_now_us() < begin + (i + 1) * 1000000LL / 60) pump();
    }
    std::printf("CLEAN shown=%u emitted=%u keys=%u requests=%u parity_bytes=%llu viewer=%s\n",
        shown.load(), audit.frames.load(), audit.keys.load(), audit.key_requests.load(),
        (unsigned long long)(audit.rs_bytes + audit.sliding_bytes), viewer.sample().c_str());
    CHECK(shown.load() >= 90 && audit.keys == 1);
    auto settled = [&](uint32_t old) {
      return epoch != old && audit.idle_acks > 0 && audit.idle_epoch == epoch && audit.decoded_frame == final_frame;
    };
    until(3000, [&] { return settled(0); });
    const auto media = audit.media_bytes.load(), wire = audit.wire_bytes.load();
    const auto frames = audit.frames.load(), keys = audit.key_requests.load(), presented = shown.load();
    const auto controls = renewals;
    const auto idle_start = link_now_us();
    int64_t duplicate_at = idle_start;
    while (link_now_us() - idle_start < seconds * 1000000LL) {
      if (link_now_us() >= duplicate_at) {
        source.present(still);
        duplicate_at += 100000;
      }
      pump();
      CHECK(viewer.active() && viewer.committed() && host->locked());
      CHECK(!viewer.suspect() && !warnings && audit.frames == frames && audit.media_bytes == media && shown == presented);
      CHECK(audit.key_requests == keys && audit.keys == 1 && !audit.repair_bytes);
    }
    CHECK(renewals - controls >= unsigned(seconds - 1));
    CHECK(audit.idle_acks >= unsigned(seconds));
    CHECK(audit.wire_bytes - wire <= uint64_t(seconds) * 1500);
    CHECK(!audit.rs_bytes && !audit.sliding_bytes && !host->link().swfec_sent_bytes());
    std::printf("IDLE seconds=%d media_frames=%u wire_bytes=%llu fec_bytes=%llu key_requests=%u warnings=%u\n",
        seconds, audit.frames - frames, (unsigned long long)(audit.wire_bytes - wire),
        (unsigned long long)(audit.rs_bytes + audit.sliding_bytes), audit.key_requests - keys, warnings.load());
    int y = 90, u = 128;
    for (const std::string kind : {"pixel", "chroma", "cursor", "input"}) {
      std::vector<int64_t> samples;
      for (int i = 0; i < repetitions; ++i) {
        if (kind == "pixel") y = 325 - y;
        if (kind == "chroma") u = 368 - u;
        auto changed = desktop(y, u);
        const bool pixels = kind == "pixel" || kind == "chroma";
        const auto old = epoch, before = audit.frames.load(), live = wakes, shown_before = shown.load();
        const auto t = link_now_us();
        if (pixels) source.present(changed);
        else host->notify_activity(); // cursor-only and input share the host activity signal
        until(1000, [&] { return wakes > live && (!pixels || audit.frames > before); });
        // First emitted shard includes admission, encoding, pacing and loopback.
        // A conservative upper bound for the host admission latency.
        samples.push_back((pixels ? audit.last_frame_us.load() : live_us) - t);
        until(3000, [&] { return settled(old); });
        if (!(wakes == live + 1 && audit.keys == 1 && !warnings)) {
          std::fprintf(stderr, "WAKE_CHECK_FAIL kind=%s i=%d wakes=%u live=%u keys=%u warnings=%u epoch=%u old=%u\n",
                       kind.c_str(), i, wakes, live, audit.keys.load(), warnings.load(), epoch, old);
        }
        CHECK(wakes == live + 1 && audit.keys == 1 && !warnings);
        if (pixels) CHECK(shown > shown_before && audit.frames <= before + 2);
        else CHECK(audit.frames == before);
      }
      std::sort(samples.begin(), samples.end());
      const auto p95 = samples[(samples.size() * 95 + 99) / 100 - 1];
      std::printf("WAKE kind=%s n=%d p95_us=%lld\n", kind.c_str(), repetitions, (long long)p95);
      CHECK(samples.front() >= 0 && p95 < 16000);
    }
    viewer.stop("test_end", false);
    host->stop();
  }
  CHECK(SUCCEEDED(MFShutdown()));
  CHECK(timeEndPeriod(1) == TIMERR_NOERROR);
}

static void windows_viewer_disables_idle() {
  TestRelay relay("pw");
  Source source;
  std::mutex mutex;
  std::deque<std::string> messages;
  std::atomic<unsigned> shown{}, warnings{};
  RdptViewer::Hooks hooks;
  hooks.send = [&](const std::string& text) {
    std::lock_guard lock(mutex);
    messages.push_back(text);
    return true;
  };
  hooks.frame = [&](const webrtc::VideoFrame& f) {
    CHECK(f.width() == 1920 && f.height() == 1080);
    ++shown;
  };
  hooks.event = [&](const std::string& text) {
    if (text.find("SUSPECT") != text.npos || text.find("STALLED") != text.npos ||
        text.find("FROZEN") != text.npos || text.find("RECONNECT") != text.npos) {
      std::fprintf(stderr, "LEGACY_WARNING event=%s\n", text.c_str());
      ++warnings;
    }
  };
  const std::vector<Candidate> endpoint{{"127.0.0.1", relay.port()}};
  RdptViewer viewer({endpoint, "100:room:client", "pw"}, hooks);
  std::unique_ptr<RdptHost> host;
  bool start = false, negotiated = false;
  viewer.begin();
  auto pump = [&] {
    std::deque<std::string> q;
    { std::lock_guard lock(mutex); q.swap(messages); }
    for (const auto& m : q) {
      if (control_kind(m) == "rdpt-offer") {
        auto offer = decode_offer(m);
        CHECK(!host && offer && !offer->idle && offer->decack && offer->swfec && offer->relays == endpoint);
        relay.observe(*offer);
        host = std::make_unique<RdptHost>(*offer, &source, 60, 12000000, 12000000,
                                          RdptRelaySetup{endpoint, "100:room:host", "pw"});
        host->set_lock_resolution(true);
        CHECK(host->open());
      } else if (m == "rdpt-start") start = true;
    }
    if (host) {
      if (auto a = host->take_answer()) {
        auto ans = decode_answer(*a);
        CHECK(ans && !ans->idle && ans->decack && ans->swfec);
        negotiated = true;
        viewer.control(*a);
      }
      while (auto m = host->take_control()) viewer.control(*m);
      if (start && host->locked()) { host->start(); start = false; }
      CHECK(!host->failed() && !host->dead());
    }
    viewer.tick();
    CHECK(!viewer.stopped());
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  };
  const auto end = link_now_us() + 5000000LL;
  while (!(host && host->streaming() && negotiated) && link_now_us() < end) pump();
  CHECK(host && host->streaming() && negotiated);
  auto still = webrtc::I420Buffer::Create(1920, 1080);
  std::memset(still->MutableDataY(), 90, size_t(still->StrideY()) * 1080);
  std::memset(still->MutableDataU(), 128, size_t(still->StrideU()) * 540);
  std::memset(still->MutableDataV(), 128, size_t(still->StrideV()) * 540);
  source.present(still);
  const auto wait_end = link_now_us() + 2500000LL;
  while (link_now_us() < wait_end) pump();
  CHECK(shown.load() >= 1 && !viewer.suspect() && !warnings.load());
  std::printf("WINDOWS_LEGACY_KEEPALIVE shown=%u warnings=%u viewer=%s\n",
              shown.load(), warnings.load(), viewer.sample().c_str());
  viewer.stop("test_end", false);
  host->stop();
}

int main(int argc, char** argv) {
  struct TimerPeriodGuard {
    TimerPeriodGuard() { CHECK(timeBeginPeriod(1) == TIMERR_NOERROR); }
    ~TimerPeriodGuard() { CHECK(timeEndPeriod(1) == TIMERR_NOERROR); }
  } timer_period_guard;
  refinement_generation_test();
  input_activity_grace_test();
  if (argc == 4 && std::string(argv[1]) == "--idle") {
    int seconds = std::stoi(argv[2]), n = std::stoi(argv[3]);
    CHECK(seconds >= 1 && n > 0);
    negotiated_idle(seconds, n);
    return 0;
  }
  relay_config_tests();
  ltr_anchor_tests();
  admission_tests();
  admission_at_85ms();
  resolution_budget_tests();
  const char* enc_pref = std::getenv("RDPPLUS_RDPT_ENCODER");
  const bool force_mf = enc_pref && (std::string(enc_pref) == "mf" || std::string(enc_pref) == "software");
  const bool expect_rfi = !force_mf && NvEncoder::available();
  if (!NvEncoder::available() && !MfH264Encoder::available()) { std::puts("RDPT_HOST_TEST skipped: no NVENC or MF H264"); return 0; }
  const std::string relay_line = relay_only_phase();
  if (argc == 2 && std::string(argv[1]) == "--legacy") {
    std::puts("Legacy keepalive checks passed");
    return 0;
  }
  windows_viewer_disables_idle();
  TestRelay relay("pw");
  Offer offer;
  for (int i = 0; i < 32; ++i) offer.key[size_t(i)] = uint8_t(i * 7 + 1);
  offer.session = 4242;
  offer.relays={{"127.0.0.1",relay.port()}};
  for(size_t i=0;i<offer.relay_token.size();++i)offer.relay_token[i]=uint8_t(i+17);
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
  Source source;
  CHECK(client.set_relay(offer.relays,offer.relay_token,relay_client,"100:room:client","pw"));
  RdptHost host(offer, &source, 60, 4000000, 12000000, {offer.relays,"100:room:host","pw"});
  CHECK(host.open());
  std::optional<std::string> answer;
  for (int i = 0; i < 300 && !answer; ++i) { answer = host.take_answer(); std::this_thread::sleep_for(std::chrono::milliseconds(10)); }
  CHECK(answer && control_kind(*answer) == "rdpt-answer");
  auto negotiated = decode_answer(*answer);
  CHECK(negotiated && negotiated->rfi == expect_rfi);
  receiver.set_rfi_enabled(negotiated->rfi);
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
