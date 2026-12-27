#include "rdpplus/rdpt/receiver.hpp"
#include "rdpplus/rdpt/rate.hpp"
#include "rdpplus/rdpt/sender.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <queue>

#define CHECK(value) do { if (!(value)) { std::fprintf(stderr, "Failed %s:%d: %s\n", __FILE__, __LINE__, #value); std::exit(1); } } while (0)
using namespace rdpplus::rdpt;

namespace {
std::vector<uint8_t> shard(uint32_t frame, uint32_t size, uint8_t index, bool key, bool recovery = false, bool droppable = false) {
  const auto l = layout(size);
  CHECK(l && l->ks.size() == 1 && index < l->ks[0]);
  ShardHeader h;
  h.session = 7; h.seq = frame * 10 + index; h.frame = frame; h.size = size;
  h.blocks = 1; h.k = l->ks[0]; h.index = index; h.len = l->shard_len;
  h.flags = uint8_t((key ? 1 : 0) | (recovery ? 2 : 0) | (droppable ? 4 : 0));
  std::vector<uint8_t> data(h.len, uint8_t(frame + index));
  return encode_shard(h, data.data());
}
std::vector<uint8_t> shard(uint32_t frame, uint32_t size, uint8_t index, bool key, uint32_t capture_ms,
                           bool recovery = false) {
  const auto l = layout(size);
  CHECK(l && l->ks.size() == 1 && index < l->ks[0]);
  ShardHeader h;
  h.session = 7; h.seq = frame * 10 + index; h.frame = frame; h.size = size;
  h.capture_ms = capture_ms; h.blocks = 1; h.k = l->ks[0]; h.index = index; h.len = l->shard_len;
  h.flags = uint8_t((key ? 1 : 0) | (recovery ? 2 : 0));
  std::vector<uint8_t> data(h.len, uint8_t(frame + index));
  return encode_shard(h, data.data());
}
std::vector<Frame> receive(Receiver& receiver, int64_t at, const std::vector<uint8_t>& packet) {
  return receiver.on_packet(at, packet.data(), packet.size());
}
void progressing_startup_key_with_later_delta() {
  Receiver receiver(7);
  CHECK(receive(receiver, 1000, shard(0, 3300, 0, true)).empty());
  CHECK(receive(receiver, 200000, shard(0, 3300, 1, true)).empty());
  CHECK(receive(receiver, 230000, shard(1, 100, 0, false)).empty());
  CHECK(receiver.poll(260001).empty());
  CHECK(receiver.dropped_frames() == 0);
  auto out = receive(receiver, 300000, shard(0, 3300, 2, true));
  CHECK(out.size() == 2 && out[0].id == 0 && out[0].key && out[1].id == 1);
  CHECK(!receiver.key_needed());
}
void duplicate_shards_do_not_extend_startup() {
  Receiver receiver(7);
  const auto first = shard(0, 3300, 0, true);
  CHECK(receive(receiver, 1000, first).empty());
  CHECK(receive(receiver, 200000, shard(0, 3300, 1, true)).empty());
  CHECK(receive(receiver, 400000, first).empty());
  CHECK(receiver.poll(450001).empty());
  CHECK(receiver.dropped_frames() == 1 && receiver.key_needed());
}
void newer_complete_key_bypasses_stalled_key() {
  Receiver receiver(7);
  CHECK(receive(receiver, 1000, shard(0, 3300, 0, true)).empty());
  auto out = receive(receiver, 20000, shard(2, 100, 0, true));
  CHECK(out.size() == 1 && out[0].id == 2 && out[0].key);
  CHECK(receiver.dropped_frames() == 2 && !receiver.key_needed());
}
void newer_complete_recovery_bypasses_stalled_recovery() {
  Receiver receiver(7, true);
  CHECK(receive(receiver, 1000, shard(0, 100, 0, true, 1u)).size() == 1);
  CHECK(receive(receiver, 20000, shard(2, 100, 0, false, 20u)).empty());
  CHECK(receiver.poll(200000).empty() && receiver.recovery_needed());
  CHECK(receive(receiver, 210000, shard(3, 3300, 0, false, 210u, true)).empty());
  auto out = receive(receiver, 220000, shard(4, 100, 0, false, 220u, true));
  CHECK(out.size() == 1 && out[0].id == 4 && out[0].recovery);
  CHECK(!receiver.recovery_needed() && !receiver.key_needed());
}
void late_recovery_can_beat_requested_key_unless_decoder_reset() {
  for (bool reset : {false, true}) {
    Receiver receiver(7, true);
    CHECK(receive(receiver, 1000, shard(0, 100, 0, true, 1u)).size() == 1);
    CHECK(receive(receiver, 20000, shard(2, 100, 0, false, 20u)).empty());
    CHECK(receiver.poll(200000).empty() && receiver.recovery_needed());
    CHECK(receiver.poll(710000).empty() && receiver.feedback(710000).key_request);
    if (reset) receiver.require_key();
    CHECK(receive(receiver, 720000, shard(3, 100, 0, false, 720u)).empty());
    auto out = receive(receiver, 730000, shard(4, 100, 0, false, 730u, true));
    if (reset) {
      CHECK(out.empty() && receiver.key_needed());
    } else {
      CHECK(out.size() == 1 && out[0].id == 4 && out[0].recovery);
      CHECK(!receiver.key_needed() && !receiver.recovery_needed());
    }
  }
}
void late_startup_key_recovers_after_early_delta() {
  Receiver receiver(7);
  CHECK(receive(receiver, 1000, shard(1, 100, 0, false)).empty());
  CHECK(receiver.key_needed() && receiver.dropped_frames() == 1);
  std::vector<Frame> out;
  for (uint8_t i = 0; i < 3; ++i) {
    auto frames = receive(receiver, 20000 + i * 1000, shard(0, 3300, i, true));
    for (auto& frame : frames) out.push_back(std::move(frame));
  }
  CHECK(out.size() == 1 && out[0].id == 0 && out[0].key);
  CHECK(!receiver.key_needed());
}

void time_varying_queue_burst_loss_reorder_and_replay() {
  struct Event { int64_t at_us; uint64_t order; std::vector<uint8_t> packet; uint32_t source_frame; bool replay; };
  auto later = [](const Event& a, const Event& b) {
    return a.at_us != b.at_us ? a.at_us > b.at_us : a.order > b.order;
  };
  std::priority_queue<Event, std::vector<Event>, decltype(later)> events(later);
  uint64_t order = 0;
  constexpr uint32_t frame_count = 90;
  constexpr int64_t frame_period_us = 40'000;
  QueueDelay delay;
  uint32_t lost_packets = 0;

  // Use one independently complete shard per frame so this test isolates the
  // receiver's ordering, expiry and playback-progress behavior. Delay varies by
  // epoch and a few isolated late packets force deterministic reordering.
  for (uint32_t frame = 0; frame < frame_count; ++frame) {
    if (frame >= 25 && frame <= 27) { ++lost_packets; continue; }  // one short burst
    const int64_t sent_us = int64_t(frame) * frame_period_us;
    int64_t queue_us = 30'000;
    if (sent_us >= 600'000 && sent_us < 1'000'000) queue_us = 90'000;
    else if (sent_us >= 1'000'000 && sent_us < 1'500'000) queue_us = 170'000;
    else if (sent_us >= 1'500'000 && sent_us < 1'900'000) queue_us = 320'000;
    else if (sent_us >= 1'900'000 && sent_us < 2'300'000) queue_us = 70'000;  // queue drains
    const int64_t jitter_us = int64_t((frame * 7) % 5) * 5'000;
    const int64_t reorder_us = frame % 13 == 4 ? 85'000 : 0;
    const bool key = frame == 0 || frame == 30 || frame == 55;
    auto packet = shard(frame, 100, 0, key, uint32_t(sent_us / 1000));
    const int64_t arrival_us = sent_us + queue_us + jitter_us + reorder_us;
    events.push({arrival_us, order++, packet, frame, false});
    if (frame == 8 || frame == 20 || frame == 46) {
      // A duplicated authenticated datagram arrives after the original frame's
      // playback deadline. It must not create another frame or reset progress.
      events.push({arrival_us + 340'000, order++, packet, frame, true});
    }
  }

  Receiver receiver(7);
  std::map<uint32_t, int64_t> displayed_at;
  std::vector<int64_t> display_latencies_us;
  int64_t last_progress_us = -1, max_progress_gap_us = 0;
  uint32_t last_frame_id = 0, highest_arrival_frame = 0;
  bool have_displayed = false, have_arrival = false;
  uint32_t reordered_packets = 0, replay_events = 0;

  auto collect = [&](int64_t now_us, std::vector<Frame> frames) {
    for (auto& frame : frames) {
      CHECK(!have_displayed || frame.id > last_frame_id);  // never replay stale display frames
      have_displayed = true;
      last_frame_id = frame.id;
      displayed_at[frame.id] = now_us;
      display_latencies_us.push_back(now_us - frame.capture_ms * 1000);
      if (last_progress_us >= 0) max_progress_gap_us = std::max(max_progress_gap_us, now_us - last_progress_us);
      last_progress_us = now_us;
    }
  };

  while (!events.empty()) {
    Event event = events.top(); events.pop();
    if (!event.replay) {
      if (have_arrival && event.source_frame < highest_arrival_frame) ++reordered_packets;
      highest_arrival_frame = std::max(highest_arrival_frame, event.source_frame);
      have_arrival = true;
      const auto header = decode_shard(event.packet.data(), event.packet.size());
      CHECK(header);
      delay.arrival(event.at_us / 1000, header->capture_ms);
      receiver.set_queue_delay_ms(delay.value());
    } else {
      ++replay_events;
    }
    collect(event.at_us, receive(receiver, event.at_us, event.packet));
  }
  collect(int64_t(frame_count) * frame_period_us + 500'000,
          receiver.poll(int64_t(frame_count) * frame_period_us + 500'000));

  std::vector<int64_t> sorted_latency = display_latencies_us;
  std::sort(sorted_latency.begin(), sorted_latency.end());
  const size_t p95_index = sorted_latency.empty() ? 0 : (sorted_latency.size() - 1) * 95 / 100;
  const int64_t p95_latency_us = sorted_latency.empty() ? 0 : sorted_latency[p95_index];
  uint32_t missed_100ms_deadline = 0;
  for (const auto& [frame, at_us] : displayed_at)
    if (at_us - int64_t(frame) * frame_period_us > 100'000) ++missed_100ms_deadline;

  // Experience indicators for deterministic network replay:
  // - frame output IDs stay strictly increasing, so late duplicates never rewind playback
  // - missed_100ms_deadline counts visible frames that arrived beyond a 100 ms freshness budget
  // - max_progress_gap_us is the longest interval with no decoded frame progress
  // - dropped_frames exposes receiver-side expiry/recovery work
  CHECK(lost_packets == 3 && reordered_packets > 0 && replay_events == 3);
  CHECK(displayed_at.size() >= 40);  // a fresh key frame restores the stream after stale-frame drops
  CHECK(receiver.dropped_frames() >= lost_packets);
  CHECK(max_progress_gap_us >= 200'000);  // the burst and decoder recovery are visible in the trace
  CHECK(p95_latency_us > 0 && p95_latency_us < 250'000);
  CHECK(missed_100ms_deadline < 25);  // stale queued frames are skipped at the receiver
  std::printf("RDPT_WEAKNET_TRACE displayed=%zu lost=%u dropped=%llu reordered=%u replays=%u p95_latency_ms=%lld late_100ms=%u no_progress_ms=%lld\n",
              displayed_at.size(), lost_packets, static_cast<unsigned long long>(receiver.dropped_frames()),
              reordered_packets, replay_events, static_cast<long long>(p95_latency_us / 1000), missed_100ms_deadline,
              static_cast<long long>(max_progress_gap_us / 1000));
}

void incomplete_frame_is_not_discarded_while_queue_is_high() {
  Receiver receiver(7);
  CHECK(receive(receiver, 1000, shard(0, 100, 0, true, 1u)).size() == 1);
  receiver.set_queue_delay_ms(250);
  CHECK(receive(receiver, 2000, shard(1, 3300, 0, false, 2u)).empty());
  CHECK(receiver.dropped_frames() == 0 && !receiver.key_needed());
  receiver.set_queue_delay_ms(0);
  CHECK(receive(receiver, 3000, shard(1, 3300, 1, false, 3u)).empty());
  auto complete = receive(receiver, 4000, shard(1, 3300, 2, false, 4u));
  CHECK(complete.size() == 1 && complete[0].id == 1 && !complete[0].key);
}

void high_queue_preserves_complete_recovery_points() {
  {
    Receiver receiver(7);
    CHECK(receive(receiver, 1000, shard(0, 100, 0, true)).size() == 1);
    receiver.set_queue_delay_ms(500);
    auto key = receive(receiver, 2000, shard(1, 100, 0, true));
    CHECK(key.size() == 1 && key[0].id == 1 && key[0].key);
  }
  {
    Receiver receiver(7, true);
    CHECK(receive(receiver, 1000, shard(0, 100, 0, true)).size() == 1);
    CHECK(receive(receiver, 2000, shard(1, 3300, 0, false)).empty());
    CHECK(receiver.poll(252001).empty() && receiver.recovery_needed());
    receiver.set_queue_delay_ms(500);
    auto recovery = receive(receiver, 253000, shard(2, 100, 0, false, 253u, true));
    CHECK(recovery.size() == 1 && recovery[0].id == 2 && recovery[0].recovery);
    CHECK(!receiver.recovery_needed());
  }
}

void rtt_deadline_allows_one_nack_round_trip() {
  Receiver receiver(7, true);
  receiver.set_rtt_ms(250.0);
  CHECK(receive(receiver, 1000, shard(0, 100, 0, true)).size() == 1);
  CHECK(receive(receiver, 2000, shard(1, 3300, 0, false)).empty());
  CHECK(receive(receiver, 251000, shard(1, 3300, 1, false)).empty());
  auto completed = receive(receiver, 252000, shard(1, 3300, 2, false));
  CHECK(completed.size() == 1 && completed[0].id == 1);
  CHECK(receiver.dropped_frames() == 0);
}

void stable_large_path_latency_does_not_mark_frames_stale() {
  Receiver receiver(7);
  QueueDelay delay;
  constexpr int64_t path_offset_us = 30'000'000;
  for (uint32_t frame = 0; frame < 20; ++frame) {
    const int64_t capture_us = int64_t(frame) * 40'000;
    const int64_t arrival_us = path_offset_us + capture_us + 50'000;
    auto packet = shard(frame, 100, 0, frame == 0, uint32_t(capture_us / 1000));
    const auto header = decode_shard(packet.data(), packet.size());
    CHECK(header);
    delay.arrival(arrival_us / 1000, header->capture_ms);
    receiver.set_queue_delay_ms(delay.value());
    auto result = receive(receiver, arrival_us, packet);
    CHECK(result.size() == 1 && result[0].id == frame);
  }
  CHECK(delay.value() < 15);
  CHECK(receiver.dropped_frames() == 0);
}

void droppable_t1_skip_and_delivery_windows() {
  Receiver receiver(7, true);
  CHECK(receive(receiver, 1000, shard(0, 100, 0, true)).size() == 1);
  CHECK(receive(receiver, 2000, shard(1, 3300, 0, false, false, true)).empty());
  CHECK(receive(receiver, 20000, shard(2, 100, 0, false)).empty());
  const auto skipped = receiver.poll(50000);
  CHECK(skipped.size() == 1 && skipped[0].id == 2 && !skipped[0].droppable);
  CHECK(receiver.t1_dropped() > 0 && !receiver.key_needed() && !receiver.recovery_needed());

  auto t1_complete = receive(receiver, 55000, shard(3, 100, 0, false, false, true));
  CHECK(t1_complete.size() == 1 && t1_complete[0].id == 3 && t1_complete[0].droppable);

  receiver.set_delivery_enabled(true);
  auto p = shard(4, 100, 0, false);
  CHECK(receive(receiver, 60000, p).size() == 1);
  auto first = receiver.feedback(160000);
  CHECK(first.has_delivery && first.delivered_bytes > 0 && first.delivery_window_ms >= 99);
  auto second = receiver.feedback(260000);
  CHECK(second.has_delivery && second.delivered_bytes == 0 && second.delivery_window_ms >= 99);
}

void sustained_t1_backlog_preserves_every_base_reference() {
  Receiver receiver(7, true);
  CHECK(receive(receiver, 1000, shard(0, 100, 0, true)).size() == 1);
  for (uint32_t i = 1; i <= 4000; i += 2) {
    const int64_t t = 2000 + int64_t(i - 1) * 25000;
    const auto enhancement = shard(i, 3300, 0, false, false, true);
    CHECK(receive(receiver, t, enhancement).empty());
    CHECK(receive(receiver, t + 16000, shard(i + 1, 100, 0, false)).empty());
    CHECK(receiver.feedback(t + 19000).nacks.empty());
    const auto base = receiver.poll(t + 47000);
    CHECK(base.size() == 1 && base[0].id == i + 1 && !base[0].droppable);
    CHECK(!receiver.key_needed() && !receiver.recovery_needed());
    CHECK(receive(receiver, t + 48000, enhancement).empty());
  }
  CHECK(receiver.t1_dropped() == 2000);
  // A missing T0 cannot be skipped as though it were T1.
  CHECK(receive(receiver, 100010000, shard(4001, 2200, 0, false)).empty());
  CHECK(receive(receiver, 100020000, shard(4002, 100, 0, false)).empty());
  CHECK(receiver.poll(100060000).empty());
  auto repaired = receive(receiver, 100070000, shard(4001, 2200, 1, false));
  CHECK(repaired.size() == 2 && repaired[0].id == 4001 && repaired[1].id == 4002);
}

void unique_payload_across_wrap_and_synthetic_recovery() {
  Receiver rx(7);
  rx.set_delivery_enabled(true);
  for (uint32_t i = 0; i < 32; ++i) {
    auto packet = shard(i, 100, 0, i == 0);
    CHECK(set_shard_sequence(packet, 0xfffffff0u + i));
    const bool synthetic = i == 15 || i == 16;
    CHECK(rx.on_packet(1000 + i * 1000, packet.data(), packet.size(), !synthetic).size() == 1);
    if (!synthetic) CHECK(receive(rx, 1100 + i * 1000, packet).empty());
  }
  const Feedback f = rx.feedback(60000);
  std::printf("WIRE unique_bytes=%u received=%u lost=%u runs=%u\n", f.delivered_bytes, f.received, f.lost, f.runs);
  CHECK(f.has_delivery && f.delivered_bytes == 3000);
  CHECK(f.received == 22 && f.lost == 2 && f.runs == 1);
  CHECK(rx.feedback(100000).delivered_bytes == 0);
}

void jitter_adapts_stale_queue_threshold() {
  Receiver receiver(7);
  receiver.set_delivery_enabled(true);
  for (const auto& sample : {std::pair{0, 140}, std::pair{20, 180}, std::pair{40, 240}}) {
    receiver.set_jitter_ms(sample.first);
    CHECK(receiver.effective_stale_queue_ms() == sample.second);
  }
  receiver.set_jitter_ms(100);
  CHECK(receiver.effective_stale_queue_ms() == 320);
}
void bounded_whole_frame_gap_recovers_before_full_deadline() {
  Receiver receiver(7, true);
  receiver.set_rtt_ms(60.0);  // full RFI deadline = 172 ms; gap_limit = 115 ms
  CHECK(receive(receiver, 1000, shard(0, 100, 0, true)).size() == 1);
  // Frame 1 is completely missing (0 shards received); frame 2 arrives complete.
  CHECK(receive(receiver, 20000, shard(2, 100, 0, false)).empty());
  CHECK(receiver.poll(130000).empty() && !receiver.recovery_needed());
  CHECK(receiver.poll(136000).empty() && receiver.recovery_needed());
  CHECK(receiver.dropped_frames() == 2);

  // At high RTT (> 130 ms), gap_limit_us must still honor 1.5*RTT + 25 ms up to limit_us.
  Receiver high_rtt(7, true);
  high_rtt.set_rtt_ms(160.0);  // limit_us = 392 ms; gap_limit = 265 ms (must not clamp to 220 ms)
  CHECK(receive(high_rtt, 1000, shard(0, 100, 0, true)).size() == 1);
  CHECK(receive(high_rtt, 20000, shard(2, 100, 0, false)).empty());
  CHECK(high_rtt.poll(270000).empty() && !high_rtt.recovery_needed());
  CHECK(high_rtt.poll(286000).empty() && high_rtt.recovery_needed());
  CHECK(high_rtt.dropped_frames() == 2);
}

void disposable_loss_at_85ms() {
  Receiver rx(7);
  rx.set_rtt_ms(85);
  CHECK(receive(rx, 0, shard(0, 100, 0, true)).size() == 1);
  CHECK(receive(rx, 16000, shard(1, 3300, 0, false, false, true)).empty());
  CHECK(receive(rx, 33000, shard(2, 100, 0, false)).empty());
  const auto base = rx.poll(38000);
  CHECK(base.size() == 1 && base[0].id == 2 && rx.t1_dropped() == 1);
  CHECK(rx.feedback(38000).nacks.empty() && !rx.recovery_needed() && !rx.key_needed());

  // Lose every original of frame 3. Only the sender's repair marker can
  // establish that this hole is disposable. Charge a full RTT for the reply.
  Sender sender(7);
  sender.set_rtt_ms(85);
  CHECK(sender.on_frame(50000, 3, std::vector<uint8_t>(3300), false, false, true).size() == 3);
  CHECK(receive(rx, 67000, shard(4, 100, 0, false)).empty());
  CHECK(rx.poll(72000).empty() && rx.recovery_needed());
  const auto fb = rx.feedback(72000);
  CHECK(!fb.key_request && !fb.ref_invalid && fb.nacks.size() == 1);
  CHECK(fb.nacks[0].frame == 3 && fb.nacks[0].block == whole_frame);
  const auto marker = sender.on_feedback(72000 + 42500, fb);
  CHECK(marker.size() == 1);
  const auto released = receive(rx, 72000 + 85000, marker.front());
  CHECK(released.size() == 1 && released[0].id == 4 && rx.t1_dropped() == 2);
  CHECK(rx.dropped_frames() == 2 && !rx.key_needed() && !rx.recovery_needed());
}

void reference_loss_at_85ms() {
  for (bool rfi : {false, true}) {
    Receiver rx(7, rfi);
    rx.set_rtt_ms(85);
    CHECK(receive(rx, 0, shard(0, 100, 0, true)).size() == 1);
    CHECK(receive(rx, 16000, shard(1, 3300, 0, false)).empty());
    CHECK(receive(rx, 17000, shard(1, 3300, 2, false)).empty());
    CHECK(rx.poll(22000).empty() && rx.recovery_needed());
    const auto nack = rx.feedback(22000);
    CHECK(!nack.key_request && !nack.ref_invalid && nack.nacks.size() == 1);
    CHECK(nack.nacks[0].frame == 1 && nack.nacks[0].block == 0 && nack.nacks[0].have == 2);
    CHECK(receive(rx, 33000, shard(2, 100, 0, false, false, true)).empty());
    CHECK(rx.poll(106000).empty() && rx.dropped_frames() == 0);
    const auto repaired = receive(rx, 22000 + 85000, shard(1, 3300, 1, false));
    CHECK(repaired.size() == 2 && repaired[0].id == 1 && repaired[1].id == 2);
    CHECK(!rx.recovery_needed() && !rx.key_needed());

    // Missing frame 3 has no flags. Never infer T1 from its ID or neighbors.
    CHECK(receive(rx, 110000, shard(4, 100, 0, false)).empty());
    CHECK(rx.poll(115000).empty() && rx.recovery_needed());
    const auto gap = rx.feedback(115000);
    CHECK(!gap.key_request && !gap.ref_invalid && gap.nacks.size() == 1);
    CHECK(gap.nacks[0].frame == 3 && gap.nacks[0].block == whole_frame);
    CHECK(rx.poll(200000).empty() && rx.dropped_frames() == 0);
    CHECK(rx.poll(270000).empty() && rx.dropped_frames() == 2 && rx.t1_dropped() == 0);
    const auto repair = rx.feedback(270000);
    CHECK(repair.nacks.empty() && repair.ref_invalid == rfi && repair.key_request == !rfi);
    const auto recovered = receive(rx, 280000, shard(5, 100, 0, !rfi, rfi));
    CHECK(recovered.size() == 1 && recovered[0].id == 5 && !rx.recovery_needed() && !rx.key_needed());
  }
}

void reordering_at_85ms() {
  Receiver rx(7, true);
  rx.set_rtt_ms(85);
  auto arrival = [&](int64_t at, uint32_t seq, std::vector<uint8_t> packet) {
    CHECK(set_shard_sequence(packet, seq));
    return receive(rx, at, packet);
  };
  CHECK(arrival(0, 0, shard(0, 100, 0, true)).size() == 1);
  CHECK(arrival(16000, 1, shard(1, 3300, 0, false)).empty());
  CHECK(arrival(17000, 3, shard(1, 3300, 2, false)).empty());
  CHECK(rx.poll(20000).empty() && !rx.recovery_needed() && rx.feedback(20000).nacks.empty());
  CHECK(arrival(21000, 2, shard(1, 3300, 1, false)).size() == 1);
  CHECK(arrival(34000, 5, shard(3, 100, 0, false)).empty());
  CHECK(rx.poll(37000).empty() && !rx.recovery_needed() && rx.feedback(37000).nacks.empty());
  const auto ordered = arrival(38000, 4, shard(2, 100, 0, false));
  CHECK(ordered.size() == 2 && ordered[0].id == 2 && ordered[1].id == 3);
  // A complete successor briefly overtakes the tail of either kind of frame.
  for (uint32_t i = 0; i < 4; ++i) {
    const uint32_t id = 4 + 2 * i, seq = 6 + 3 * i;
    const int64_t at = 49000 + 33000 * i;
    const bool t1 = i % 2 == 0;
    CHECK(arrival(at, seq, shard(id, 2200, 0, false, false, t1)).empty());
    CHECK(arrival(at + 16000, seq + 2, shard(id + 1, 100, 0, false)).empty());
    CHECK(rx.poll(at + 18000).empty() && !rx.recovery_needed());
    const auto fb = rx.feedback(at + 18000);
    CHECK(fb.nacks.empty() && !fb.lost && !fb.runs && !fb.key_request && !fb.ref_invalid);
    const auto complete = arrival(at + 19000, seq + 1, shard(id, 2200, 1, false, false, t1));
    CHECK(complete.size() == 2 && complete[0].id == id && complete[1].id == id + 1);
  }
  CHECK(!rx.recovery_needed() && !rx.key_needed());
  CHECK(rx.dropped_frames() == 0 && rx.t1_dropped() == 0);
}
}
int main() {
  progressing_startup_key_with_later_delta();
  duplicate_shards_do_not_extend_startup();
  newer_complete_key_bypasses_stalled_key();
  newer_complete_recovery_bypasses_stalled_recovery();
  late_startup_key_recovers_after_early_delta();
  late_recovery_can_beat_requested_key_unless_decoder_reset();
  time_varying_queue_burst_loss_reorder_and_replay();
  incomplete_frame_is_not_discarded_while_queue_is_high();
  high_queue_preserves_complete_recovery_points();
  rtt_deadline_allows_one_nack_round_trip();
  stable_large_path_latency_does_not_mark_frames_stale();
  droppable_t1_skip_and_delivery_windows();
  jitter_adapts_stale_queue_threshold();
  bounded_whole_frame_gap_recovers_before_full_deadline();
  disposable_loss_at_85ms();
  reference_loss_at_85ms();
  reordering_at_85ms();
  sustained_t1_backlog_preserves_every_base_reference();
  unique_payload_across_wrap_and_synthetic_recovery();
  std::puts("rdpt_receiver_deadlines_tests passed");
}
