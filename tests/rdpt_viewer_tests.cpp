// Windows viewer RDPT end to end on one machine (tests/rdpt_viewer_tests.cpp): synthetic desktop
// -> NVENC in RdptHost -> encrypted UDP with loss -> RdptViewer (apps/windows-rust/viewer-core)
// -> Media Foundation H264 decode. Both directly and through a relay alone. The control channel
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

// A loopback STUN endpoint returns a documentation address that cannot be confused
// with a real adapter. Stop at the offer, before any connectivity checks can begin.
static void check_discovery(bool relay_only, bool respond) {
  TestRelay relay("pw");
  SOCKET stun = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  CHECK(stun != INVALID_SOCKET);
  sockaddr_in address{}; address.sin_family = AF_INET; address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  CHECK(bind(stun, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
  int size = sizeof(address);
  CHECK(getsockname(stun, reinterpret_cast<sockaddr*>(&address), &size) == 0);
  u_long nonblocking = 1; CHECK(ioctlsocket(stun, FIONBIO, &nonblocking) == 0);
  std::optional<Offer> offer;
  RdptViewer::Hooks hooks;
  hooks.send = [&](const std::string& text) { offer = decode_offer(text); return true; };
  hooks.event = [](const std::string&) {};
  RdptViewer viewer({{"127.0.0.1", ntohs(address.sin_port)}},
                    {{{"127.0.0.1", relay.port()}}, "100:room:client", "pw", relay_only}, hooks);
  viewer.begin();
  bool requested = false;
  const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (!offer && std::chrono::steady_clock::now() < until) {
    uint8_t packet[32]{};
    sockaddr_in client{}; int length = sizeof(client);
    const int n = recvfrom(stun, reinterpret_cast<char*>(packet), sizeof(packet), 0, reinterpret_cast<sockaddr*>(&client), &length);
    if (n == SOCKET_ERROR) CHECK(WSAGetLastError() == WSAEWOULDBLOCK);
    else {
      CHECK(n == 20 && is_stun(packet, n));
      requested = true;
      if (respond) {
        // Binding success, MAPPED-ADDRESS = 203.0.113.17:4567. Echo the transaction ID.
        packet[0] = 1; packet[3] = 12;
        const uint8_t mapped[] = {0, 1, 0, 8, 0, 1, 0x11, 0xd7, 203, 0, 113, 17};
        std::memcpy(packet + 20, mapped, sizeof(mapped));
        CHECK(sendto(stun, reinterpret_cast<const char*>(packet), sizeof(packet), 0, reinterpret_cast<sockaddr*>(&client), length) == sizeof(packet));
      }
    }
    viewer.tick();
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  viewer.stop("test_end", false);
  closesocket(stun);
  CHECK(offer && offer->relay && offer->relays.size() == 1);
  CHECK(requested == !relay_only);
  if (relay_only) CHECK(offer->candidates.empty());
  CHECK(std::count(offer->candidates.begin(), offer->candidates.end(), Candidate{"203.0.113.17", 4567}) == int(!relay_only && respond));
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

// stall_steps > 0: the source stays dark for that many 16 ms steps after frame 200 (a brief outage the viewer must ride out).
static Result run(bool relay_only, int loss_permille, int stall_steps = 0) {
  std::optional<TestRelay> relay;
  RdptViewer::Relay viewer_relay;
  if (relay_only) {
    relay.emplace("pw");
    viewer_relay = {{{"127.0.0.1", relay->port()}}, "100:room:client", "pw", true};
  }
  std::mutex mutex;
  std::deque<std::string> to_host, to_viewer;
  std::atomic<int> width{0}, height{0};
  std::string events;
  RdptViewer::Hooks hooks;
  hooks.send = [&](const std::string& t) { std::lock_guard lock(mutex); to_host.push_back(t); return true; };
  hooks.frame = [&](const webrtc::VideoFrame& f) { width = f.width(); height = f.height(); };
  hooks.event = [&](const std::string& e) { events += e + "\n"; std::printf("  %s\n", e.c_str()); };
  RdptViewer viewer({}, viewer_relay, hooks, true);
  viewer.begin();
  if (loss_permille) viewer.link().simulate_loss(loss_permille, 2);
  Source source;
  std::unique_ptr<RdptHost> host;
  bool start_wanted = false;
  for (int n = 0; n < 420 + stall_steps; ++n) {
    std::deque<std::string> inbox;
    { std::lock_guard lock(mutex); inbox.swap(to_host); }
    for (auto& text : inbox) {
      const auto kind = control_kind(text);
      if (kind == "rdpt-offer") {
        auto offer = decode_offer(text);
        CHECK(offer);
        if (relay_only) CHECK(offer->candidates.empty() && offer->relay);
        RdptRelaySetup setup;
        if (relay_only) setup = {offer->relays, "100:room:host", "pw", true};
        host = std::make_unique<RdptHost>(*offer, &source, 60, 4000000, 12000000, std::vector<std::pair<std::string, uint16_t>>{}, setup);
        host->loopback_only();
        CHECK(host->open());
      } else if (kind == "rdpt-start") start_wanted = true;
    }
    if (host) {
      if (auto a = host->take_answer()) viewer.control(*a);
      if (start_wanted && host->locked()) { start_wanted = false; host->start(); }
    }
    viewer.tick();
    CHECK(!viewer.stopped());
    if (n < 200 || n >= 200 + stall_steps) source.push(n);
    std::this_thread::sleep_for(std::chrono::milliseconds(16));
  }
  Result r{viewer.frames(), width.load(), height.load(), viewer.active(), viewer.path(), viewer.sample(), events};
  viewer.stop("test_end", false);
  if (host) host->stop();
  return r;
}

int main(int argc, char** argv) {
  CHECK(SUCCEEDED(MFStartup(MF_VERSION)));
  check_discovery(false, true);
  check_discovery(false, false);
  check_discovery(true, true);
  std::puts("RDPT_VIEWER standby STUN, timeout and relay-only checks passed");
  if (!NvEncoder::available() && !MfH264Encoder::available()) { std::puts("RDPT_VIEWER_TEST skipped: no NVENC or MF H264"); MFShutdown(); return 0; }
  char line[512];
  std::string report;
  auto direct = run(false, 50);
  std::snprintf(line, sizeof line, "RDPT_VIEWER direct 5%% loss: shown=%llu size=%dx%d active=%d path=%s | %s\n", (unsigned long long)direct.shown, direct.width, direct.height, direct.active, direct.path.c_str(), direct.sample.c_str());
  std::fputs(line, stdout); report += line;
  CHECK(direct.active && direct.width == 1280 && direct.height == 720 && direct.path == "loopback");
  CHECK(direct.shown >= 250);
  auto relayed = run(true, 0);
  std::snprintf(line, sizeof line, "RDPT_VIEWER relay-only: shown=%llu size=%dx%d active=%d path=%s | %s\n", (unsigned long long)relayed.shown, relayed.width, relayed.height, relayed.active, relayed.path.c_str(), relayed.sample.c_str());
  std::fputs(line, stdout); report += line;
  CHECK(relayed.active && relayed.path == "relay4" && relayed.shown >= 250);
  // A 4 s outage while active: suspect, not stopped (run() checks that on every tick), then recovered.
  auto outage = run(false, 0, 250);
  std::snprintf(line, sizeof line, "RDPT_VIEWER outage: shown=%llu active=%d suspect=%d recovered=%d\n", (unsigned long long)outage.shown, outage.active,
                outage.events.find("RDPT_SUSPECT") != std::string::npos, outage.events.find("RDPT_RECOVERED") != std::string::npos);
  std::fputs(line, stdout); report += line;
  CHECK(outage.active && outage.events.find("RDPT_SUSPECT") != std::string::npos && outage.events.find("RDPT_RECOVERED") != std::string::npos);
  if (FILE* f = argc > 1 ? std::fopen(argv[1], "w") : nullptr) { std::fputs(report.c_str(), f); std::fclose(f); }
  MFShutdown();
  std::puts("rdpt_viewer_tests passed");
  return 0;
}
