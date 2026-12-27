// Standalone test executable. Compile this translation unit in place of
// viewer.cpp to exercise the signaling thread without a host or TURN server.
#include "viewer.cpp"
#include <cstdlib>
#include <iostream>
#define CHECK(x) do { if (!(x)) { std::cerr << "failed line " << __LINE__ << ": " #x "\n"; std::abort(); } } while (0)

static_assert(!viewer_mf::Decoder::hevc_available());

class TestChannel : public webrtc::DataChannelInterface {
 public:
  explicit TestChannel(std::string name) : name_(std::move(name)) {}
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
  uint64_t buffered_amount() const override { return 0; }
  void Close() override { CHECK(!observer_); state_ = kClosed; }
  bool Send(const webrtc::DataBuffer&) override { ++sent_; return true; }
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

int main() {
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
    input->takeover();
    CHECK(s.state == RPV_FAILED && !s.epoch && s.pending_clipboard.empty());
    CHECK(!s.has_pending_clipboard && !s.send(rp::Type::release_all, {}));
    s.flush_clipboard_channel();
    CHECK(s.peers.contains(1)); // observer still on the stack during failure
  });
  s.signaling->BlockingCall([&] {
    CHECK(s.state == RPV_FAILED && s.peers.empty() && s.channels.empty());
    CHECK(!s.input && !s.clip && !s.rdpt && !s.has_pending_clipboard);
    CHECK(input->messages_sent() == 3); // test release, takeover ack, final release
    CHECK(clip->messages_sent() == 1);
    CHECK(input->state() == TestChannel::kClosed && clip->state() == TestChannel::kClosed);
  });
  std::string closed_reason;
  rpv_session closed;
  closed.signaling = webrtc::Thread::Create();
  CHECK(closed.signaling->Start());
  closed.signal_started = true;
  closed.cb.user = &closed_reason;
  closed.cb.on_state = [](void* user, rpv_state state, rpv_bytes reason) {
    if (state == RPV_FAILED) *static_cast<std::string*>(user) = copy(reason);
  };
  auto closed_input = webrtc::make_ref_counted<TestChannel>("rdpplus-input-v1");
  closed.signaling->BlockingCall([&] {
    closed.primary = 1;
    closed.state = RPV_CONNECTED;
    closed.connect_at = now();
    closed.watch(1, closed_input);
    closed_input->session_closed("capture_failed:rdp_disconnected");
    CHECK(closed.state == RPV_FAILED);
  });
  closed.signaling->BlockingCall([&] {
    CHECK(closed_reason.find("session-closed:capture_failed:rdp_disconnected") != std::string::npos);
  });
  // A normal reconnect rejection is terminal and retains the upstream reason.
  s.signaling->BlockingCall([&] {
    s.cb.on_signal_request = [](void*, const rpv_signal_request* req) {
      CHECK(!j::parse(copy(req->action_json)).has("qualityChange"));
    };
    s.reconnect();
    s.cb.on_state = [](void*, rpv_state state, rpv_bytes reason) {
      if(state == RPV_FAILED) CHECK(copy(reason) == "revoked (HTTP 403)");
    };
    CHECK(rpv_signal_reply(&s, s.request_sequence, 500, bytes(R"json({"error":"revoked (HTTP 403)"})json")) == RPV_OK);
  });
  s.signaling->BlockingCall([&] { CHECK(s.state == RPV_FAILED && s.requests.empty()); });
  std::cout << "Viewer signaling, publication and retirement checks passed\n";
}
