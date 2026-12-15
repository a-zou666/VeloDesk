#include "rdpplus/rdpt/receiver.hpp"
#include <cstdio>
#include <cstdlib>

#define CHECK(value) do { if (!(value)) { std::fprintf(stderr, "Failed %s:%d: %s\n", __FILE__, __LINE__, #value); std::exit(1); } } while (0)
using namespace rdpplus::rdpt;

namespace {
std::vector<uint8_t> shard(uint32_t frame, uint32_t size, uint8_t index, bool key, bool recovery = false) {
  const auto l = layout(size);
  CHECK(l && l->ks.size() == 1 && index < l->ks[0]);
  ShardHeader h;
  h.session = 7; h.seq = frame * 10 + index; h.frame = frame; h.size = size;
  h.blocks = 1; h.k = l->ks[0]; h.index = index; h.len = l->shard_len;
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
  CHECK(receive(receiver, 1000, shard(0, 100, 0, true)).size() == 1);
  CHECK(receive(receiver, 20000, shard(2, 100, 0, false)).empty());
  CHECK(receiver.poll(200000).empty() && receiver.recovery_needed());
  CHECK(receive(receiver, 210000, shard(3, 3300, 0, false, true)).empty());
  auto out = receive(receiver, 220000, shard(4, 100, 0, false, true));
  CHECK(out.size() == 1 && out[0].id == 4 && out[0].recovery);
  CHECK(!receiver.recovery_needed() && !receiver.key_needed());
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
}
int main() {
  progressing_startup_key_with_later_delta();
  duplicate_shards_do_not_extend_startup();
  newer_complete_key_bypasses_stalled_key();
  newer_complete_recovery_bypasses_stalled_recovery();
  late_startup_key_recovers_after_early_delta();
  std::puts("rdpt_receiver_deadlines_tests passed");
}
