#include "rdpplus/rdpt/udp_link.hpp"
#include "rdpplus/rdpt/receiver.hpp"
#include "rdpplus/rdpt/sender.hpp"
#include <cstdio>
#include <cstdlib>

using namespace rdpplus::rdpt;
#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "Failed %s:%d: %s\n", __FILE__, __LINE__, #expr); std::exit(1); } } while (0)

#include "rdpt_test_relay.hpp"

// A discarded batch never entered the network. A repair may also overtake a
// long video queue. Neither event should inflate the receiver's loss feedback.
int main() {
  TestRelay relay("pw");
  {
    // A recovery frame repairs the decoder reference chain. When the rate budget
    // can admit only one shard, it must win over an older P-frame NACK.
    Sender sender(99);
    sender.set_send_budget(250000, 0);
    const auto old_frame = sender.on_frame(0, 0, std::vector<uint8_t>(60000, 7), false);
    const auto recovery = sender.on_frame(1, 1, std::vector<uint8_t>(60000, 9), false, true);
    CHECK(!old_frame.empty() && !recovery.empty());
    Feedback fb;
    fb.nacks = {{0, whole_frame, 0}, {1, whole_frame, 0}};
    const auto repairs = sender.on_feedback(2, fb);
    CHECK(repairs.size() == 1);
    const auto repaired = decode_shard(repairs.front().data(), repairs.front().size());
    CHECK(repaired && repaired->frame == 1);
  }

  std::array<uint8_t, 32> key{};
  Sender sender(99);
  LossWindow all, one_missing;
  std::atomic<int> arrived{0};
  std::atomic<int64_t> max_queue_ms{0};
  UdpLink host(key, to_client, to_host), client(key, to_host, to_client);
  CHECK(host.open([](const uint8_t*, size_t) {}));
  CHECK(client.open([&](const uint8_t* p, size_t n) {
    auto shard = decode_shard(p, n);
    CHECK(shard && shard->session == 99);
    const int64_t q = int64_t(link_now_us() / 1000) - shard->capture_ms;
    int64_t prior = max_queue_ms.load();
    while (q > prior && !max_queue_ms.compare_exchange_weak(prior, q)) {}
    all.add(shard->seq);
    if (arrived != 5) one_missing.add(shard->seq);
    ++arrived;
  }));
  RelayToken token{}; token[0] = 87;
  const std::vector<Candidate> relays = {{"127.0.0.1", relay.port()}};
  CHECK(host.set_relay(relays, token, relay_host, "u", "pw"));
  CHECK(client.set_relay(relays, token, relay_client, "u", "pw"));
  for (int i = 0; i < 200 && !(host.locked() && client.locked()); ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  CHECK(host.locked() && client.locked());
  auto batch = [&](uint32_t id, unsigned shards) {
    return sender.on_frame(link_now_us(), id, std::vector<uint8_t>(shards * max_shard_payload, 42), true);
  };
  host.set_pacing_bps(1000000);
  host.queue(batch(0, 16));
  for (int i = 0; i < 200 && arrived < 16; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  CHECK(arrived == 16);
  // Model a repair budget rejection after packet construction.
  CHECK(batch(1, 200).size() == 200);
  host.queue(batch(2, 24));
  host.queue(batch(3, 2), true);
  for (int i = 0; i < 200 && arrived < 42; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  host.stop();
  client.stop();
  const auto intact = all.take(), missing = one_missing.take();
  std::printf("RDPT_PACER datagrams=%d intact_loss=%u single_drop_loss=%u\n", arrived.load(), intact.lost, missing.lost);
  CHECK(arrived == 42);
  CHECK(max_queue_ms < 150);
  CHECK(intact.lost == 0 && intact.received == 42 - LossWindow::reorder);
  CHECK(missing.lost == 1 && missing.runs == 1 && missing.received + 1 == intact.received);
}
