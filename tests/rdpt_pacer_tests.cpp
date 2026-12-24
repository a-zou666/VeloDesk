#include "rdpplus/rdpt/udp_link.hpp"
#include "rdpplus/rdpt/receiver.hpp"
#include "rdpplus/rdpt/sender.hpp"
#include <cstdio>
#include <cstdlib>

using namespace rdpplus::rdpt;
#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "Failed %s:%d: %s\n", __FILE__, __LINE__, #expr); std::exit(1); } } while (0)

#include "rdpt_test_relay.hpp"

namespace {
std::vector<uint8_t> make_shard(uint32_t frame, uint8_t index, uint8_t k, uint8_t flags, uint16_t len = 200) {
  ShardHeader h;
  h.session = 99; h.seq = frame * 10 + index; h.frame = frame; h.size = uint32_t(k) * len;
  h.blocks = 1; h.k = k; h.index = index; h.flags = flags; h.len = len;
  std::vector<uint8_t> payload(len, uint8_t(frame + index));
  return encode_shard(h, payload.data());
}
std::vector<uint8_t> make_swfec(uint32_t seq, uint16_t len = 200) {
  WindowParityHeader h;
  h.session = 99; h.seq = seq; h.base_seq = seq; h.window_len = 2; h.payload_len = len; h.seed = seq;
  std::vector<uint8_t> payload(len, uint8_t(seq));
  return encode_window_parity(h, payload.data());
}
void test_unified_pacer_priority_and_fifo() {
  UnifiedPacer pacer;
  auto t1_a = make_shard(1, 0, 1, shard_flag_droppable);
  auto t1_b = make_shard(2, 0, 1, shard_flag_droppable);
  auto swfec_a = make_swfec(10);
  auto rs_a = make_shard(3, 1, 1, 0);
  auto rs_b = make_shard(4, 1, 1, 1);  // RS parity of key frame still stays in RS parity tier
  auto repair_a = make_shard(5, 1, 1, 1);
  auto t0_a = make_shard(6, 0, 1, 0);
  auto t0_b = make_shard(7, 0, 1, 0);
  auto idr_a = make_shard(8, 0, 1, 1);
  auto rec_b = make_shard(9, 0, 1, 2);
  auto idr_repair = make_shard(10, 0, 1, 1);  // urgent IDR data repair stays in tier 0

  const size_t expected_wire =
      rdpt_wire_bytes(t1_a.size()) + rdpt_wire_bytes(t1_b.size()) +
      rdpt_wire_bytes(swfec_a.size()) + rdpt_wire_bytes(rs_a.size()) +
      rdpt_wire_bytes(rs_b.size()) + rdpt_wire_bytes(repair_a.size()) +
      rdpt_wire_bytes(t0_a.size()) + rdpt_wire_bytes(t0_b.size()) +
      rdpt_wire_bytes(idr_a.size()) + rdpt_wire_bytes(rec_b.size()) +
      rdpt_wire_bytes(idr_repair.size());

  pacer.enqueue(t1_a, false, 0);
  pacer.enqueue(t1_b, false, 0);
  pacer.enqueue(swfec_a, false, 0);
  pacer.enqueue(rs_a, false, 0);
  pacer.enqueue(rs_b, false, 0);
  pacer.enqueue(repair_a, true, 0);
  pacer.enqueue(t0_a, false, 0);
  pacer.enqueue(t0_b, false, 0);
  pacer.enqueue(idr_a, false, 0);
  pacer.enqueue(rec_b, false, 0);
  pacer.enqueue(idr_repair, true, 0);
  CHECK(pacer.queued_bytes() == expected_wire);

  std::vector<uint32_t> order;
  int64_t now = 0;
  for (int i = 0; i < 10 && pacer.queued_packets() > 0; ++i) {
    auto ready = pacer.take_ready(now, 0);  // unpaced: max 3 per wake
    CHECK(ready.size() <= UnifiedPacer::max_packets_per_wake);
    for (const auto& pkt : ready) {
      const auto c = decode_common(pkt.bytes.data(), pkt.bytes.size());
      CHECK(c);
      if (c->type == Type::window_parity) order.push_back(100 + c->seq);
      else {
        const auto h = decode_shard(pkt.bytes.data(), pkt.bytes.size());
        CHECK(h);
        order.push_back(h->frame);
      }
    }
    now += 1000;
  }
  const std::vector<uint32_t> expected{8, 9, 10, 5, 6, 7, 3, 4, 110, 1, 2};
  CHECK(order == expected);
  CHECK(pacer.queued_bytes() == 0);
}
void test_unified_pacer_burst_bounds_and_no_debt() {
  UnifiedPacer pacer;
  // 1) Long idle credit is clamped to burst_window_us (~4 ms) and max 3 packets per wake.
  auto tiny = make_shard(1, 0, 1, 0, 60);  // 92 + 74 = 166 wire bytes -> 332 us @ 4 Mbps
  CHECK(pacer.take_ready(0, 4000000).empty());
  for (int i = 0; i < 8; ++i) pacer.enqueue(tiny, false, 5000000);
  auto wake = pacer.take_ready(5000000, 4000000);
  CHECK(wake.size() == 3);
  CHECK(pacer.next_send_us() <= 5000000);  // still inside bounded 4 ms credit, never > 3 pkts

  // 2) Full-sized shard at 1 Mbps: interval_us = ceil(wire_bytes * 8e6 / 1e6).
  UnifiedPacer slow;
  auto big = make_shard(2, 0, 1, 0, 1100);
  const size_t wire = rdpt_wire_bytes(big.size());
  const int64_t expected_interval = int64_t((uint64_t(wire) * 8000000ULL + 1000000 - 1) / 1000000);
  slow.enqueue(big, false, 10000);
  slow.enqueue(big, false, 10000);
  auto first = slow.take_ready(10000, 1000000);
  CHECK(first.size() == 1);
  CHECK(slow.next_send_us() == 10000 + expected_interval);
  CHECK(slow.take_ready(10000 + expected_interval - 1, 1000000).empty());
  auto second = slow.take_ready(10000 + expected_interval, 1000000);
  CHECK(second.size() == 1);
  CHECK(slow.next_send_us() == 10000 + 2 * expected_interval);
}
void test_swfec_staleness_and_backup_expiry() {
  UnifiedPacer pacer;
  // Age expiry (> 120 ms)
  pacer.enqueue(make_swfec(1, 200), false, 0);
  pacer.enqueue(make_swfec(2, 200), false, 100000);
  auto ready = pacer.take_ready(150000, 0);
  CHECK(pacer.expired_swfec() == 1);
  CHECK(ready.size() == 1);
  CHECK(decode_common(ready[0].bytes.data(), ready[0].bytes.size())->seq == 2);
  CHECK(pacer.queued_bytes() == 0);

  // Backup expiry (queued_bytes > 80 ms of pacing rate)
  UnifiedPacer backed;
  for (int i = 0; i < 12; ++i) backed.enqueue(make_shard(uint32_t(i), 0, 1, 0, 1000), false, 0);
  backed.enqueue(make_swfec(99, 200), false, 0);
  const size_t before_bytes = backed.queued_bytes();
  CHECK(backed.expire_stale_swfec(1000, 1000000) == 1);  // 80 ms @ 1 Mbps = 10 KB < ~13 KB
  CHECK(backed.expired_swfec() == 1);
  CHECK(backed.queued_bytes() < before_bytes);
}
void test_t1_staleness_and_backup_expiry() {
  // (a) An entirely unsent T1 frame is NOT silently dropped into a reference-chain gap.
  UnifiedPacer unsent;
  unsent.enqueue(make_shard(1, 0, 2, shard_flag_droppable, 200), false, 0);
  unsent.enqueue(make_shard(1, 1, 2, shard_flag_droppable, 200), false, 0);
  const size_t unsent_bytes = unsent.queued_bytes();
  CHECK(unsent.expire_stale_t1(200000, 0) == 0);
  CHECK(unsent.expired_t1() == 0);
  CHECK(unsent.queued_bytes() == unsent_bytes);

  // (b) Once a T1 frame's first shard has been sent, stale remaining shards AND its
  // queued RS parity shards ARE expired cleanly while fresher T1 frames are preserved.
  UnifiedPacer pacer;
  pacer.enqueue(make_shard(1, 0, 3, shard_flag_droppable, 1100), false, 0);
  pacer.enqueue(make_shard(1, 1, 3, shard_flag_droppable, 1100), false, 0);
  pacer.enqueue(make_shard(1, 2, 3, shard_flag_droppable, 1100), false, 100000);
  pacer.enqueue(make_shard(2, 0, 1, shard_flag_droppable, 200), false, 100000);
  // Pop shard 0 of frame 1 (1 Mbps pacing allows 1 full shard per wake).
  auto first = pacer.take_ready(0, 1000000);
  CHECK(first.size() == 1);
  const auto first_h = decode_shard(first[0].bytes.data(), first[0].bytes.size());
  CHECK(first_h && first_h->frame == 1 && first_h->index == 0);
  // Queue an RS parity shard for frame 1 and an unrelated RS parity shard for frame 2.
  const auto rs_f1 = make_shard(1, 3, 3, shard_flag_droppable, 1100);
  const auto rs_f2 = make_shard(2, 1, 1, shard_flag_droppable, 200);
  pacer.enqueue(rs_f1, false, 0);
  pacer.enqueue(rs_f2, false, 100000);
  const size_t expected_after_expiry =
      rdpt_wire_bytes(make_shard(2, 0, 1, shard_flag_droppable, 200).size()) +
      rdpt_wire_bytes(rs_f2.size());
  // Frame 1 is now stale (> 120 ms): remaining 2 T1 shards + 1 RS parity shard expire.
  CHECK(pacer.expire_stale_t1(150000, 0) == 3);
  CHECK(pacer.expired_t1() == 3);
  CHECK(pacer.queued_bytes() == expected_after_expiry);
  auto ready = pacer.take_ready(150000, 0);
  CHECK(ready.size() == 2);
  for (const auto& pkt : ready) {
    const auto h = decode_shard(pkt.bytes.data(), pkt.bytes.size());
    CHECK(h && h->frame == 2);
  }
  CHECK(pacer.queued_bytes() == 0);

  // Backup expiry: unsent frames are not dropped; once frame 1 has started, its
  // remaining shards + RS parity expire cleanly when backlog exceeds 120 ms of pacing rate.
  UnifiedPacer backed;
  for (uint32_t f = 1; f <= 3; ++f) {
    for (uint8_t i = 0; i < 6; ++i)
      backed.enqueue(make_shard(f, i, 6, shard_flag_droppable, 1000), false, 0);
  }
  CHECK(backed.expire_stale_t1(1000, 1000000) == 0);
  auto started = backed.take_ready(0, 1000000);
  CHECK(started.size() == 1);
  const auto started_h = decode_shard(started[0].bytes.data(), started[0].bytes.size());
  CHECK(started_h && started_h->frame == 1 && started_h->index == 0);
  const auto backed_rs1 = make_shard(1, 6, 6, shard_flag_droppable, 1000);
  backed.enqueue(backed_rs1, false, 0);
  const size_t one_shard_wire = rdpt_wire_bytes(backed_rs1.size());
  const size_t before_backup = backed.queued_bytes();
  // Dropping frame 1's remaining 5 data shards + 1 RS parity shard leaves frames 2 & 3 intact.
  CHECK(backed.expire_stale_t1(1000, 1000000) == 6);
  CHECK(backed.expired_t1() == 6);
  CHECK(backed.queued_bytes() == before_backup - 6 * one_shard_wire);
  backed.clear();
  CHECK(backed.queued_bytes() == 0);
}
void test_sender_external_wire_and_t1_whole_frame_skip() {
  Sender sender(77);
  Feedback loss_fb;
  loss_fb.received = 90; loss_fb.lost = 10; loss_fb.runs = 2;
  sender.on_feedback(1000, loss_fb);
  CHECK(sender.on_frame(1000, 1, std::vector<uint8_t>(20000, 5), false).size() > 0);
  const uint32_t baseline = sender.encoder_budget_bps(2000, 4000000);
  sender.record_external_wire(2000, 12000);
  const uint32_t with_swfec = sender.encoder_budget_bps(3000, 4000000);
  CHECK(with_swfec < baseline);
  CHECK(with_swfec >= 2000000);  // floored at 50% of pacing_bps

  Sender t1_sender(78);
  t1_sender.set_send_budget(4000000, 0);
  CHECK(!t1_sender.on_frame(0, 1, std::vector<uint8_t>(4000, 3), false, false, true).empty());
  Feedback nack;
  nack.received = 20; nack.lost = 0; nack.nacks = {{1, whole_frame, 0}};
  CHECK(t1_sender.on_feedback(5000, nack).empty());
}
}  // namespace

// A discarded batch never entered the network. A repair may also overtake a
// long video queue. Neither event should inflate the receiver's loss feedback.
int main() {
  test_unified_pacer_priority_and_fifo();
  test_unified_pacer_burst_bounds_and_no_debt();
  test_swfec_staleness_and_backup_expiry();
  test_t1_staleness_and_backup_expiry();
  test_sender_external_wire_and_t1_whole_frame_skip();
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
  std::printf("RDPT_PACER datagrams=%d intact_loss=%u single_drop_loss=%u payload_sent=%llu swfec_sent=%llu\n",
              arrived.load(), intact.lost, missing.lost,
              static_cast<unsigned long long>(host.payload_sent_bytes()),
              static_cast<unsigned long long>(host.swfec_sent_bytes()));
  CHECK(arrived == 42);
  CHECK(host.payload_sent_bytes() == 42 * max_shard_payload);
  CHECK(host.sent_bytes() >= host.payload_sent_bytes());
  CHECK(max_queue_ms < 150);
  CHECK(intact.lost == 0 && intact.received == 42 - LossWindow::reorder);
  CHECK(missing.lost == 1 && missing.runs == 1 && missing.received + 1 == intact.received);

  // Verify SWFEC parity flows through the unified pacer and handler_ex reports recovered flag.
  TestRelay relay2("pw");
  const std::vector<Candidate> relays2 = {{"127.0.0.1", relay2.port()}};
  UdpLink fec_host(key, to_client, to_host), fec_client(key, to_host, to_client);
  std::atomic<int> direct_seen{0}, recovered_seen{0};
  fec_client.set_packet_handler_ex([&](const uint8_t*, size_t, bool recovered) {
    if (recovered) ++recovered_seen;
    else ++direct_seen;
  });
  CHECK(fec_host.open([](const uint8_t*, size_t) {}));
  CHECK(fec_client.open([](const uint8_t*, size_t) {}));
  fec_host.set_v2_options(true, true);
  fec_client.set_v2_options(true, true);
  fec_host.set_swfec_loss(0.15, 2.0);
  RelayToken tok2{}; tok2[0] = 88;
  CHECK(fec_host.set_relay(relays2, tok2, relay_host, "u", "pw"));
  CHECK(fec_client.set_relay(relays2, tok2, relay_client, "u", "pw"));
  for (int i = 0; i < 200 && !(fec_host.locked() && fec_client.locked()); ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  CHECK(fec_host.locked() && fec_client.locked());
  fec_host.set_pacing_bps(4000000);
  Sender s2(101);
  fec_host.queue(s2.on_frame(link_now_us(), 0, std::vector<uint8_t>(12 * max_shard_payload, 11), true));
  for (int i = 0; i < 200 && fec_host.swfec_sent_bytes() == 0; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  CHECK(fec_host.swfec_sent_bytes() > 0);
  CHECK(fec_host.payload_sent_bytes() >= 12 * max_shard_payload);
  for (int i = 0; i < 50 && direct_seen < 12; ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  CHECK(direct_seen >= 12);
  fec_host.stop();
  fec_client.stop();
}
