// Windows viewer RDPT end to end on one machine (tests/rdpt_viewer_tests.cpp): synthetic desktop
// -> NVENC in RdptHost -> encrypted UDP with loss -> RdptViewer (apps/windows-rust/viewer-core)
// -> Media Foundation H264 decode through the fixed relay. The control channel
// is played by this test exactly as host.cpp process_rdpt() does. Skipped without NVENC.
#include <winsock2.h>
#include <windows.h>
#include <mfapi.h>
#include <atomic>
#include <iostream>
#include <cstdio>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include "api/make_ref_counted.h"
#include "api/video/i420_buffer.h"
#include "api/video_codecs/builtin_video_encoder_factory.h"
#include "api/video/video_frame.h"
#include "media/base/video_broadcaster.h"
#include "rtc_base/time_utils.h"
#include "rdpt_host.hpp"
#include "rdpt_viewer.hpp"
#define CHECK(value) do { if (!(value)) { std::fprintf(stderr, "Failed %s:%d: %s\n", __FILE__, __LINE__, #value); std::exit(1); } } while (0)
using namespace rdpplus::rdpt;
#include "rdpt_test_relay.hpp"

static void check_playback_watchdog_rules() {
  CHECK(!viewer_rdpt::has_media_progress(0, 0, 0));
  CHECK(viewer_rdpt::has_media_progress(1, 0, 0));
  CHECK(viewer_rdpt::has_media_progress(0, 1, 0));
  CHECK(viewer_rdpt::has_media_progress(0, 0, 123));

  // A one-frame-per-second recovery remains below the playback-age deadline.
  for (int second = 0; second < 60; ++second)
    CHECK(!viewer_rdpt::client_stall_due(false, 1000));
  // A fresh frame at 14.9 s leaves the next frame its full deadline.
  CHECK(!viewer_rdpt::client_stall_due(false, 14900));
  CHECK(viewer_rdpt::client_stall_due(false, 15001));
  CHECK(!viewer_rdpt::client_stall_due(true, 60000));

  // The suspect transition preserves the prior IDR request timestamp.
  CHECK(!viewer_rdpt::keyframe_request_due(10040, 10000, 1250));
  CHECK(viewer_rdpt::keyframe_request_due(11250, 10000, 1250));
}

static void check_relay_configuration() {
  TestRelay relay("pw");
  std::optional<Offer> offer;
  RdptViewer::Hooks hooks;
  hooks.send = [&](const std::string& text) { if(control_kind(text)=="rdpt-offer")offer=decode_offer(text);return true; };
  hooks.event = [](const std::string&) {};
  RdptViewer viewer({{{"127.0.0.1", relay.port()}}, "100:room:client", "pw"}, hooks);
  viewer.begin();
  CHECK(offer && offer->relays.size() == 1 && offer->relays[0].port==relay.port());
  CHECK(!offer->idle && offer->decack);
  CHECK(encode_offer(*offer).find("\ncand ")==std::string::npos);
  viewer.stop("test_end", false);
  RdptViewer missing({},hooks);missing.begin();
  CHECK(missing.stopped()&&missing.reason()=="no_relay");
}

class Source : public webrtc::VideoSourceInterface<webrtc::VideoFrame> {
 public:
  void AddOrUpdateSink(webrtc::VideoSinkInterface<webrtc::VideoFrame>* sink, const webrtc::VideoSinkWants& wants) override { broadcaster_.AddOrUpdateSink(sink, wants); }
  void RemoveSink(webrtc::VideoSinkInterface<webrtc::VideoFrame>* sink) override { broadcaster_.RemoveSink(sink); }
  void push(int n) {
    auto b = webrtc::I420Buffer::Create(1280, 720);
    for (int y = 0; y < 720; ++y) for (int x = 0; x < 1280; ++x) b->MutableDataY()[y * b->StrideY() + x] = uint8_t((x + y + n * 4) & 0xFF);
    std::memset(b->MutableDataU(), 128, size_t(b->StrideU()) * 360);
    std::memset(b->MutableDataV(), 128, size_t(b->StrideV()) * 360);
    broadcaster_.OnFrame(webrtc::VideoFrame::Builder().set_video_frame_buffer(b).set_timestamp_us(webrtc::TimeMicros()).set_rotation(webrtc::kVideoRotation_0).build());
  }
 private:
  webrtc::VideoBroadcaster broadcaster_;
};

struct Result { uint64_t shown; int width, height; bool active; std::string path, sample, events; };

// stall_steps > 0: the relay drops media for that many 16 ms steps after frame 200 (a brief outage the viewer must ride out).
static Result run(int loss_permille, int stall_steps = 0) {
  TestRelay relay("pw");
  RdptViewer::Relay viewer_relay={{{"127.0.0.1", relay.port()}}, "100:room:client", "pw"};
  std::mutex mutex;
  std::deque<std::string> to_host, to_viewer;
  std::atomic<int> width{0}, height{0};
  std::string events;
  RdptViewer::Hooks hooks;
  hooks.send = [&](const std::string& t) { std::lock_guard lock(mutex); to_host.push_back(t); return true; };
  hooks.frame = [&](const webrtc::VideoFrame& f) { width = f.width(); height = f.height(); };
  hooks.event = [&](const std::string& e) { events += e + "\n"; std::printf("  %s\n", e.c_str()); };
  RdptViewer viewer(viewer_relay, hooks);
  viewer.begin();
  if (loss_permille) viewer.link().simulate_loss(loss_permille, 2);
  Source source;
  std::unique_ptr<RdptHost> host;
  bool start_wanted = false;
  unsigned active_notifications = 0;
  for (int n = 0; n < 420 + stall_steps; ++n) {
    std::deque<std::string> inbox;
    { std::lock_guard lock(mutex); inbox.swap(to_host); }
    for (auto& text : inbox) {
      const auto kind = control_kind(text);
      if (kind == "rdpt-offer") {
        auto offer = decode_offer(text);
        CHECK(offer);
        CHECK(offer->relays.size()==1);
        RdptRelaySetup setup{offer->relays, "100:room:host", "pw"};
        host = std::make_unique<RdptHost>(*offer, &source, 60, 4000000, 12000000, setup);
        CHECK(host->open());
      } else if (kind == "rdpt-start") start_wanted = true;
      else if (kind == "rdpt-active") ++active_notifications;
    }
    if (host) {
      if (auto a = host->take_answer()) viewer.control(*a);
      while (auto m = host->take_control()) viewer.control(*m);
      if (start_wanted && host->locked()) { start_wanted = false; host->start(); }
    }
    // A frame can reach the renderer before the next signaling tick marks active.
    if(width.load()>0)viewer.submitted();
    viewer.tick();
    CHECK(!viewer.stopped());
    // A static source now negotiates idle. Exercise a real link outage
    // instead, keeping the source live and the selected UDP endpoint fixed.
    if (stall_steps && n == 200) relay.set_forwarding(false);
    if (stall_steps && n == 200 + stall_steps) relay.set_forwarding(true);
    source.push(n);
    std::this_thread::sleep_for(std::chrono::milliseconds(16));
  }
  CHECK(active_notifications == 1);
  Result r{viewer.frames(), width.load(), height.load(), viewer.active()&&viewer.committed(), viewer.path(), viewer.sample(), events};
  viewer.stop("test_end", false);
  if (host) host->stop();
  return r;
}

int main(int argc, char** argv) {
  CHECK(SUCCEEDED(MFStartup(MF_VERSION)));
  check_playback_watchdog_rules();
  check_relay_configuration();
  if (!NvEncoder::available() && !MfH264Encoder::available()) { std::puts("RDPT_VIEWER_TEST skipped: no NVENC or MF H264"); MFShutdown(); return 0; }
  char line[512];
  std::string report;
  auto lossy = run(50);
  std::snprintf(line, sizeof line, "RDPT_VIEWER relay 5%% loss: shown=%llu size=%dx%d active=%d path=%s | %s\n", (unsigned long long)lossy.shown, lossy.width, lossy.height, lossy.active, lossy.path.c_str(), lossy.sample.c_str());
  std::fputs(line, stdout); report += line;
  CHECK(lossy.active && lossy.width == 1280 && lossy.height == 720 && lossy.path == "relay4");
  CHECK(lossy.shown >= 250);
  auto relayed = run(0);
  std::snprintf(line, sizeof line, "RDPT_VIEWER relay-only: shown=%llu size=%dx%d active=%d path=%s | %s\n", (unsigned long long)relayed.shown, relayed.width, relayed.height, relayed.active, relayed.path.c_str(), relayed.sample.c_str());
  std::fputs(line, stdout); report += line;
  CHECK(relayed.active && relayed.path == "relay4" && relayed.shown >= 250);
  // A 4 s outage while active: suspect, not stopped (run() checks that on every tick), then recovered.
  auto outage = run(0, 250);
  std::snprintf(line, sizeof line, "RDPT_VIEWER outage: shown=%llu active=%d suspect=%d recovered=%d\n", (unsigned long long)outage.shown, outage.active,
                outage.events.find("RDPT_SUSPECT") != std::string::npos, outage.events.find("RDPT_RECOVERED") != std::string::npos);
  std::fputs(line, stdout); report += line;
  CHECK(outage.active && outage.events.find("RDPT_SUSPECT") != std::string::npos && outage.events.find("RDPT_RECOVERED") != std::string::npos);
  if (FILE* f = argc > 1 ? std::fopen(argv[1], "w") : nullptr) { std::fputs(report.c_str(), f); std::fclose(f); }
  MFShutdown();
  std::puts("rdpt_viewer_tests passed");
  return 0;
}
