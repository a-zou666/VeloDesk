// Standalone test executable. Compile this translation unit in place of
// viewer.cpp to exercise the signaling thread without a host or TURN server.
#include "viewer.cpp"
#include <cstdlib>
#include <iostream>
#define CHECK(x) do { if (!(x)) { std::cerr << "failed line " << __LINE__ << ": " #x "\n"; std::abort(); } } while (0)

static_assert(!viewer_mf::Decoder::hevc_available());

class TestChannel : public webrtc::DataChannelInterface {
 public:
  explicit TestChannel(std::string name, DataState state = kOpen) : name_(std::move(name)), state_(state) {}
  void RegisterObserver(webrtc::DataChannelObserver* observer) override { observer_ = observer; }
  void UnregisterObserver() override { observer_ = nullptr; }
  std::string label() const override { return name_; }
  bool reliable() const override { return true; }
  int id() const override { return 1; }
  DataState state() const override { return state_; }
  uint32_t messages_sent() const override { return sent_; }
  uint64_t bytes_sent() const override { return 0; }
  uint32_t messages_received() const override { return 0; }
  uint64_t bytes_received() const override { return 0; }
  uint64_t buffered_amount() const override { return buffered; }
  void Close() override { CHECK(!observer_); state_ = kClosed; }
  uint64_t buffered = 0;
  std::string last_text;
  bool Send(const webrtc::DataBuffer& data) override {
    CHECK(state_ == kOpen);
    if (!data.binary) last_text.assign(data.data.cdata<char>(), data.size());
    ++sent_;
    return true;
  }
  void welcome() {
    CHECK(observer_);
    std::vector<uint8_t> dimensions;
    rp::put(dimensions, 640, 4);
    rp::put(dimensions, 480, 4);
    auto wire = rp::encode(rp::Type::welcome, 1, 1, dimensions);
    CHECK(!wire.empty());
    observer_->OnMessage(webrtc::DataBuffer(webrtc::CopyOnWriteBuffer(wire.data(), wire.size()), true));
  }
  void takeover() {
    CHECK(observer_);
    observer_->OnMessage(webrtc::DataBuffer("session-takeover"));
  }
  void session_closed(const std::string& reason) {
    CHECK(observer_);
    observer_->OnMessage(webrtc::DataBuffer("session-closed:" + reason));
  }
 private:
  std::string name_;
  webrtc::DataChannelObserver* observer_ = nullptr;
  DataState state_ = kOpen;
  uint32_t sent_ = 0;
};

static void check_welcome(bool ready) {
  rpv_session s;
  s.signaling = webrtc::Thread::Create();
  CHECK(s.signaling->Start());
  s.signal_started = true;
  auto input = webrtc::make_ref_counted<TestChannel>("rdpplus-input-v1");
  auto control = webrtc::make_ref_counted<TestChannel>("rdpplus-rdpt-v1",
      ready ? TestChannel::kOpen : TestChannel::kConnecting);
  s.signaling->BlockingCall([&] {
    s.primary = s.active_video = 1;
    s.peers[1] = std::make_unique<Peer>();
    s.started = true;
    s.connect_at = now();
    s.next_ping = s.next_stats = s.connect_at + 30000;
    s.watch(1, input);
    s.watch(1, webrtc::make_ref_counted<TestChannel>("rdpplus-clipboard-v1"));
    s.watch(1, control);
    CHECK(!s.rdpt_attempted && !control->messages_sent());
    input->welcome();
    CHECK(s.welcomed && s.epoch == 1 && s.rdpt_start_deadline > s.connect_at);
    const auto deadline = s.rdpt_start_deadline;
    input->welcome();
    CHECK(s.rdpt_start_deadline == deadline);
    if (ready) {
      CHECK(s.rdpt_attempted && control->messages_sent() == 1 && control->last_text == "rdpt-strict");
      // The offline fixture intentionally has no relay. begin() must reach
      // that check immediately, with no cursor traffic or network access.
      CHECK(s.rdpt && s.rdpt->reason() == "no_relay");
    } else {
      CHECK(!s.rdpt_attempted);
      s.rdpt_start_deadline = now() - 1;
      s.tick();
      CHECK(s.state == RPV_FAILED);
      CHECK(s.diagnostics.find("RDPT_GIVE_UP reason=startup_timeout") != std::string::npos);
      CHECK(s.diagnostics.find("RDPT_WELCOME") != std::string::npos);
    }
  });
}

static void check_frame_generation() {
  rpv_session s;
  s.signaling = webrtc::Thread::Create();
  CHECK(s.signaling->Start());
  s.signal_started = true;
  s.signaling->BlockingCall([&] {
    s.cb.on_frame = [](void*, rpv_frame* frame) { CHECK(frame->generation == 2); };
    for (uint64_t generation : {1, 2}) {
      // Advance the watermark while both tasks are still queued.
      s.video_generation = generation;
      s.frame_watermark.begin(generation);
      s.on_rgba_frame(s.rdpt_peer, generation, 2, 2, 0, viewer_mf::pooled_pixels(2, 2));
      CHECK(s.frame_pending == generation);
    }
  });
  s.signaling->BlockingCall([&] {
    CHECK(!s.frame_pending && !s.latest && s.width == 2 && s.rdpt_committed);
  });
}

static void check_nv12_crop() {
  std::array<uint8_t, 8*9> rows{};
  for (size_t i = 0; i < rows.size(); ++i) rows[i] = uint8_t(i);
  viewer_mf::CachedNV12 cache;
  D3D11_MAPPED_SUBRESOURCE view{rows.data(), 8, 0};
  cache.copy(view, 6, 2, 2, 3, 3);
  CHECK(cache.y_stride == 3 && cache.uv_stride == 4 && cache.uv_offset == 9);
  CHECK(cache.bytes == std::vector<uint8_t>({18,19,20,26,27,28,34,35,36,58,59,60,61,66,67,68,69}));
  const auto* storage = cache.y();
  rows.fill(0);
  CHECK(cache.y()[0] == 18 && cache.uv()[0] == 58);
  cache.copy(view, 6, 2, 2, 3, 3);
  CHECK(cache.y() == storage && cache.y()[0] == 0 && cache.uv()[0] == 0);
}

static void check_processor_errors() {
  for (auto hr : {DXGI_ERROR_DEVICE_REMOVED, DXGI_ERROR_DEVICE_RESET,
                  E_OUTOFMEMORY, E_INVALIDARG, DXGI_ERROR_UNSUPPORTED}) {
    try {
      viewer_mf::check_vp_view(hr, "input view");
      CHECK(false);
    } catch (const viewer_mf::HResultError& error) {
      CHECK(error.code == hr);
      CHECK(error.unsupported_processor() == (hr == E_INVALIDARG || hr == DXGI_ERROR_UNSUPPORTED));
      CHECK(viewer_mf::device_lost(error.code) ==
            (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET));
    }
  }
  CHECK(!viewer_mf::HResultError(E_INVALIDARG, "VideoProcessorBlt").unsupported_processor());
}

int main() {
  check_processor_errors();
  check_nv12_crop();
  check_frame_generation();
  check_welcome(true);
  check_welcome(false);
  rpv_session s;
  s.signaling = webrtc::Thread::Create();
  CHECK(s.signaling->Start());
  s.signal_started = true;
  auto input = webrtc::make_ref_counted<TestChannel>("rdpplus-input-v1");
  auto clip = webrtc::make_ref_counted<TestChannel>("rdpplus-clipboard-v1");
  s.signaling->BlockingCall([&] {
    s.cb.on_signal_request = [](void*, const rpv_signal_request* req) {
      auto body = j::parse(copy(req->action_json));
      CHECK(body.at("action").str() == "resume-connect");
      CHECK(body.at("handle").str() == "original");
      CHECK(body.at("qualityChange").boolean_value());
      CHECK(body.at("sessionId").str() == "exchange");
    };
    s.cb.on_stream = [](void*, uint64_t generation, rpv_bytes quality, rpv_bytes error) {
      CHECK(generation == 1 && copy(quality) == "smooth" && error.size);
    };
    s.handle = "original";
    s.exchange_id = "exchange";
    s.owner_device = "123";
    s.quality = "smooth";
    s.video_generation = 1;
    s.frame_watermark.begin(1);
    s.primary = 1;
    s.peers[1] = std::make_unique<Peer>();
    s.state = RPV_CONNECTED;
    s.epoch = 1;
    s.connect_at = now();
    s.welcomed = s.clipboard = true;
    s.watch(1, input);
    s.watch(1, clip);
    CHECK(clip->messages_sent() == 1);
    for (auto response : {R"({"error":"需要重新获取连接授权"})", R"({"status":403})",
                          R"({"handle":"other","accessTicket":"fresh"})", "{}",
                          R"({"handle":"original","iceServers":[]})"}) {
      s.set_quality("fast");
      CHECK(s.primary == 1 && s.welcomed && s.epoch && s.quality == "smooth");
      s.reply(s.request_sequence, 200, response);
      CHECK(s.pending_quality.empty() && s.quality == "smooth" && s.state == RPV_CONNECTED);
      CHECK(s.primary == 1 && s.video_generation == 1 && s.peers.contains(1));
    }
    s.set_quality("fast");
    s.reply(s.request_sequence, 500, R"({"error":"network timeout"})");
    CHECK(s.state == RPV_CONNECTED && s.epoch && s.send(rp::Type::release_all, {}));

    // The first callback hands off to direct delivery. A queued earlier
    // image must never roll back either pixels or the dimensions used for input.
    s.cb.on_frame = [](void*, rpv_frame* frame) { CHECK(frame->sequence == 3); };
    rpv_frame older, newer;
    older.generation = newer.generation = 1;
    older.peer = newer.peer = s.rdpt_peer;
    older.width = older.height = older.sequence = 2;
    newer.width = newer.height = newer.sequence = 3;
    s.publish_frame(&newer);
    s.deliver_video_frame(&older);
    CHECK(s.width == 3 && s.height == 3 && s.dropped == 1);

    s.accept_resume(j::parse(R"({"handle":"original","iceServers":[{"urls":["turn:127.0.0.1:3478"],"username":"test","credential":"test"}],"rdptRelay":["127.0.0.1:1234"]})"));
    CHECK(s.relays.rdpt.entries.size() == 1 && s.relays.ice.size() == 1);
    s.access_ticket = "retained";
    s.exchange_id = "old-exchange";
    s.accept_resume(j::parse(R"({"handle":"original","iceServers":[{"urls":["turn:127.0.0.1:3478"],"username":"test","credential":"test"}],"rdptRelay":["127.0.0.1:1234"]})"));
    CHECK(s.access_ticket == "retained");
    s.accept_resume(j::parse(R"({"handle":"original","freshAdmission":true,"iceServers":[{"urls":["turn:127.0.0.1:3478"],"username":"test","credential":"test"}],"rdptRelay":["127.0.0.1:1234"]})"));
    CHECK(s.exchange_id.empty());

    s.has_pending_clipboard = true;
    s.pending_clipboard = {65, 0};
    CHECK(rpv_set_clipboard(&s, 1, bytes("queued")) == RPV_OK);
    CHECK(rpv_send_text(&s, bytes("queued")) == RPV_OK);
    input->buffered = 1;
    input->takeover();
    CHECK(input->last_text == "session-takeover-ack");
    CHECK(s.state == RPV_FAILED && !s.epoch && s.pending_clipboard.empty());
    CHECK(!s.has_pending_clipboard && !s.send(rp::Type::release_all, {}));
    s.flush_clipboard_channel();
    CHECK(s.peers.contains(1)); // observer still on the stack during failure
  });
  s.signaling->BlockingCall([&] {
    CHECK(s.state == RPV_FAILED && s.peers.contains(1) && input->state() == TestChannel::kOpen);
    input->buffered = 0;
    s.tick();
    CHECK(s.state == RPV_FAILED && s.peers.empty() && s.channels.empty());
    CHECK(!s.input && !s.clip && !s.rdpt && !s.has_pending_clipboard);
    CHECK(input->messages_sent() == 3); // test release, takeover ack, final release
    CHECK(clip->messages_sent() == 1);
    CHECK(input->state() == TestChannel::kClosed && clip->state() == TestChannel::kClosed);
  });
  struct Capture {
    rpv_session* session;
    TestChannel* channel;
    int snapshots = 0;
    std::string reason;
  };
  rpv_session closed;
  auto closed_input = webrtc::make_ref_counted<TestChannel>("rdpplus-input-v1");
  Capture capture{&closed, closed_input.get()};
  closed.signaling = webrtc::Thread::Create();
  CHECK(closed.signaling->Start());
  closed.signal_started = true;
  closed.cb.user = &capture;
  closed.cb.on_stats = [](void* user, const rpv_stats* stats) {
    auto& c = *static_cast<Capture*>(user);
    CHECK(++c.snapshots == 1 && c.reason.empty());
    CHECK(c.channel->last_text == "session-closed-ack");
    CHECK(c.session->active_video == 1 && c.session->peers.contains(1));
    CHECK(stats->struct_size == sizeof(*stats) && stats->generation == 7);
    CHECK(!stats->frames_received && !stats->frames_presented);
    auto text = copy(stats->diagnostics);
    CHECK(text.find("terminal=1 zero_frames=1") != std::string::npos);
    CHECK(text.find("before_close") != std::string::npos);
    CHECK(text.find("session-closed:capture_failed:rdp_disconnected") != std::string::npos);
  };
  closed.cb.on_state = [](void* user, rpv_state state, rpv_bytes reason) {
    if (state != RPV_FAILED) return;
    auto& c = *static_cast<Capture*>(user);
    CHECK(c.snapshots == 1 && c.session->active_video == 0);
    c.reason = copy(reason);
  };
  closed.signaling->BlockingCall([&] {
    closed.primary = closed.active_video = 1;
    closed.video_generation = 7;
    closed.peers[1] = std::make_unique<Peer>();
    closed.state = RPV_CONNECTED;
    closed.connect_at = now();
    closed.watch(1, closed_input);
    closed.event("before_close");
    closed_input->buffered = 1;
    closed_input->session_closed("capture_failed:rdp_disconnected");
    CHECK(closed.state == RPV_FAILED);
    closed.fail("duplicate");
  });
  closed.signaling->BlockingCall([&] {
    CHECK(capture.reason.find("session-closed:capture_failed:rdp_disconnected") != std::string::npos);
    CHECK(closed_input->messages_sent() == 1);
    closed.ack_deadline = now() - 1;
    closed.tick();
    CHECK(closed_input->state() == TestChannel::kClosed && closed.peers.empty());
  });
  // A normal reconnect rejection is terminal and retains the upstream reason.
  int retired_snapshots = 0;
  s.signaling->BlockingCall([&] {
    s.cb.on_signal_request = [](void*, const rpv_signal_request* req) {
      CHECK(!j::parse(copy(req->action_json)).has("qualityChange"));
    };
    s.reconnect();
    CHECK(s.active_video == 0 && s.peers.empty());
    s.cb.user = &retired_snapshots;
    s.cb.on_stats = [](void* user, const rpv_stats* stats) {
      CHECK(copy(stats->diagnostics).find("SESSION_FAILED reason=revoked (HTTP 403)") != std::string::npos);
      ++*static_cast<int*>(user);
    };
    s.cb.on_state = [](void*, rpv_state state, rpv_bytes reason) {
      if(state == RPV_FAILED) CHECK(copy(reason) == "revoked (HTTP 403)");
    };
    CHECK(rpv_signal_reply(&s, s.request_sequence, 500, bytes(R"json({"error":"revoked (HTTP 403)"})json")) == RPV_OK);
  });
  s.signaling->BlockingCall([&] {
    CHECK(s.state == RPV_FAILED && s.requests.empty() && retired_snapshots == 1);
  });
  std::cout << "Viewer signaling, publication and retirement checks passed\n";
}
