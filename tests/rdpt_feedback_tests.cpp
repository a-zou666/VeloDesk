#include <cstdlib>
#include <iostream>
#include <vector>
#include "rdpplus/rdpt/receiver.hpp"
#include "rdpplus/rdpt/sender.hpp"
#include "rdpplus/rdpt/control.hpp"

using namespace rdpplus::rdpt;

namespace {
void check(bool ok, const char* message) {
  if (!ok) { std::cerr << message << '\n'; std::exit(1); }
}

std::vector<uint8_t> shard(uint32_t seq, uint32_t frame, size_t size, uint8_t index) {
  const auto lay = layout(uint32_t(size));
  std::vector<uint8_t> body(lay->shard_len, uint8_t(index));
  ShardHeader h;
  h.session = 7; h.seq = seq; h.frame = frame; h.size = uint32_t(size); h.capture_ms = 0;
  h.block = 0; h.blocks = uint8_t(lay->ks.size()); h.k = lay->ks[0]; h.index = index;
  h.flags = 1; h.len = lay->shard_len;
  return encode_shard(h, body.data());
}
}

int main() {
  {
    Feedback f; f.session = 19; f.seq = 23; f.has_delivery = true;
    f.delivered_bytes = 987654; f.delivery_window_ms = 125;
    for (bool ack : {false, true}) {
      f.has_ack = ack; f.ack_frame = ack ? 0x12345678u : 0;
      const auto bytes = encode_feedback(f);
      const auto decoded = decode_feedback(bytes.data(), bytes.size());
      check(bool(decoded) && decoded->has_delivery && decoded->delivered_bytes == f.delivered_bytes &&
            decoded->delivery_window_ms == f.delivery_window_ms && decoded->has_ack == ack &&
            (!ack || decoded->ack_frame == f.ack_frame), "delivery feedback did not roundtrip with ack variants");
    }
    ShardHeader h; h.session = 7; h.seq = 1; h.frame = 2; h.size = 1; h.blocks = h.k = h.len = 1;
    h.flags = uint8_t(shard_flag_droppable | shard_flag_gdr);
    const uint8_t b = 0xA5; auto packet = encode_shard(h, &b); auto sh = decode_shard(packet.data(), packet.size());
    check(sh && sh->droppable() && sh->gdr(), "shard droppable/GDR flags did not roundtrip");
    const uint8_t au[] = {1, 2, 3}; auto vp = video_payload(1280, 720, false, au, sizeof au, 2);
    auto vh = decode_video_header(vp.data(), vp.size());
    check(vh && vh->codec == 2 && !vh->key, "video codec field did not roundtrip");
    Offer offer; offer.session = 77; offer.relays.push_back({"203.0.113.1", 3478});
    offer.prio = offer.t1 = offer.deliv = offer.swfec = offer.hevc = true;
    auto decoded_offer = decode_offer(encode_offer(offer));
    check(decoded_offer && decoded_offer->prio && decoded_offer->t1 && decoded_offer->deliv && decoded_offer->swfec && decoded_offer->hevc,
          "offer capability flags did not roundtrip");
    auto decoded_answer = decode_answer("rdpt-answer 1\nrelay 1\nprio 1\nt1 1\ndeliv 1\nswfec 1\nhevc 1\n");
    check(decoded_answer && decoded_answer->prio && decoded_answer->t1 && decoded_answer->deliv && decoded_answer->swfec && decoded_answer->hevc,
          "answer capability flags did not roundtrip");
  }
  {
    // A burst leaves 48 KB queued on a ~2 Mbps path. Preserve key-frame repair
    // while suppressing ordinary P-frame repairs.
    Sender sender(7);
    sender.on_frame(0, 0, std::vector<uint8_t>(60'000, 0xA5), true);
    sender.on_frame(1, 1, std::vector<uint8_t>(60'000, 0xA5), false);
    Feedback fb; fb.session = 7; fb.nacks = {{1, whole_frame, 0}, {0, whole_frame, 0}};
    fb.received = 40; fb.lost = 60; fb.runs = 4; fb.delay_ms = 236;
    sender.set_send_budget(2'000'000, 48'000);
    check(!sender.on_feedback(60'000, fb).empty() && sender.repair_shards() > 0,
          "queued sender suppressed key-frame repair");
    check(sender.fec_rate(60'000, false) <= 0.04 && sender.fec_rate(60'000, true) >= 0.15,
          "congestion inflated parity and prevented the queue from draining");
    sender.set_send_budget(2'000'000, 0);
    size_t wire = 0;
    for (int64_t t = 70'000; t <= 270'000; t += 10'000) {
      for (const auto& packet : sender.on_feedback(t, fb)) wire += packet.size() + envelope_overhead + 48;
    }
    check(wire > 0 && wire <= 3000 + 4000, "repair storm escaped wire budget or starved a recovery key");
    sender.discard_pending_frames();
    check(sender.on_feedback(330'000, fb).empty(), "repaired an abandoned frame after a queue flush");
    check(sender.estimator().loss(330'000) > 0.5, "discarding frames erased path statistics");
  }
  {
    Sender sender(7);
    sender.set_rtt_ms(60);
    Feedback fb; fb.has_ack = true; fb.received = 89; fb.lost = 11; fb.runs = 1;
    sender.on_feedback(0, fb);
    check(sender.effective_repair_horizon_us() == 172'000, "RFI repair horizon diverged from receiver formula");
    check(sender.fec_rate(0, false) < 0.30, "moderate loss drove FEC excessively high");
    Sender severe(7);
    fb.received = 65; fb.lost = 35; fb.has_ack = false;
    severe.on_feedback(0, fb);
    check(severe.fec_rate(0, false) <= 0.20, "extreme loss exceeded policer-safe FEC cap");
  }
  {
    Sender sender(7);
    sender.set_send_budget(4'000'000, 0);
    Feedback fb; fb.received = 90; fb.lost = 10; fb.runs = 5;
    sender.on_feedback(0, fb);
    check(sender.fec_rate(0, false) > 0.15, "random loss lost proactive protection");
    const auto packets = sender.on_frame(10'000, 0, std::vector<uint8_t>(5000), true);
    const auto budget = sender.encoder_budget_bps(10'000, 4'000'000);
    size_t bytes = 0;
    for (const auto& packet : packets) bytes += packet.size() + envelope_overhead + 48;
    check(uint64_t(budget) * bytes <= 4'000'000ULL * 5000, "rounded key parity escaped the encoder budget");
    fb.nacks.push_back({0, 0, 4});
    check(!sender.on_feedback(70'000, fb).empty(), "available path failed to repair");
    check(sender.encoder_budget_bps(70'000, 4'000'000) < budget, "reactive repairs not charged to encoder");
    check(sender.encoder_budget_bps(70'000, 4'000'000) >= 2'000'000,
          "repair burst collapsed encoder budget below pacing floor");
    check(sender.fec_rate(7'000'000, false) == 0, "idle loss estimate never expired");
    Feedback clean; clean.received = 20;
    sender.on_feedback(7'000'000, clean);
    check(sender.fec_rate(7'000'000, false) == 0, "new delivery revived a stale loss estimate");
    sender.on_frame(7'000'000, 1, std::vector<uint8_t>(30), false);
    check(sender.encoder_budget_bps(7'000'000, 4'000'000) > 3'500'000, "stale costs suppressed resumed video");
  }
  {
    Sender sender(7);
    sender.set_send_budget(250'000, 0);
    Feedback fb; fb.received = 10; fb.lost = 20; fb.runs = 1; fb.delay_ms = 466;
    size_t count = 0;
    for (uint32_t frame = 0; frame < 100; ++frame) {
      const auto now = int64_t(frame) * 100'000;
      sender.on_feedback(now, fb);
      count += sender.on_frame(now, frame, std::vector<uint8_t>(900), false).size();
    }
    check(count >= 103 && count <= 104, "one-shard frames rounded drain parity up to 100 percent");
  }
  {
    Receiver slow(7), stalled(7);
    const auto count = layout(5000)->ks[0];
    for (uint8_t i = 0; i < count; ++i) {
      const auto part = shard(i, 0, 5000, i);
      const auto frames = slow.on_packet(100000 * i, part.data(), part.size());
      check(frames.size() == size_t(i + 1 == count), "lost a slowly paced startup key");
    }
    auto part = shard(0, 0, 5000, 0);
    stalled.on_packet(0, part.data(), part.size());
    stalled.on_packet(200000, part.data(), part.size());
    stalled.poll(300000);
    check(stalled.dropped_frames() == 1, "duplicates extended a stalled key");
  }
  {
    LossWindow loss;
    loss.add(100);
    for (uint32_t seq = 102; seq <= 108; ++seq) { loss.add(seq); loss.add(seq); }
    loss.add(101); // seven newer shards arrived first, but the late shard is still in-window
    for (uint32_t seq = 109; seq <= 140; ++seq) loss.add(seq);
    const auto counts = loss.take();
    check(counts.lost == 0 && counts.runs == 0 && counts.received == 41 - LossWindow::reorder,
          "reordering or duplicates inflated the loss counters");
  }
  {
    LossWindow loss;
    loss.add(200);
    for (uint32_t seq = 202; seq <= 240; ++seq) loss.add(seq);
    const auto counts = loss.take();
    check(counts.lost == 1 && counts.runs == 1, "a persistent one-shard hole was not counted once");
  }
  {
    Receiver receiver(7);
    const auto first = shard(0, 0, 5000, 0);
    receiver.on_packet(0, first.data(), first.size());
    const auto early = receiver.feedback(10'000);
    check(early.nacks.empty(), "short jitter pause triggered an early NACK");
    const auto settled = receiver.feedback(20'000);
    check(settled.nacks.size() == 1 && settled.nacks[0].frame == 0 && settled.nacks[0].have == 1,
          "settled incomplete block did not produce one useful NACK");
  }
  {
    Sender sender(7);
    sender.on_frame(0, 0, std::vector<uint8_t>(5000, 0xA5), true);
    Feedback fb; fb.session = 7; fb.nacks.push_back({0, 0, 4});
    const auto repairs = sender.on_feedback(300'000, fb);
    check(repairs.empty(), "sender repaired after its capture-based horizon without queue evidence");
    fb.delay_ms = 100;
    const auto delayed_repairs = sender.on_feedback(300'000, fb);
    check(!delayed_repairs.empty(), "reported queue delay did not preserve the key-frame repair window");
  }
  {
    Sender sender(7);
    const auto first = sender.on_frame(0, 0, std::vector<uint8_t>(60'000, 0x5A), true);
    check(first.size() == 55, "unexpected one-block layout in repair budget check");
    Feedback fb; fb.session = 7; fb.nacks.push_back({0, whole_frame, 0});
    size_t repairs = sender.on_feedback(0, fb).size();
    repairs += sender.on_feedback(55'000, fb).size();
    repairs += sender.on_feedback(110'000, fb).size();
    check(repairs == 55, "repeated whole-frame NACKs exceeded one block's bounded repair budget");
    check(sender.on_feedback(165'000, fb).empty(), "sender continued a repair storm after exhausting its budget");
  }
  std::cout << "RDPT feedback checks passed\n";
}
