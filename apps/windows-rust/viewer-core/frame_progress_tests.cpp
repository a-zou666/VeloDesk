// Standalone C++20 tests, no graphics adapter or transport required.
#include "frame_progress.hpp"
#include "rdpt_fallback_policy.hpp"
#include <cassert>
#include <iostream>
using namespace viewer_rdpt;
static_assert(!can_request_startup_fallback(false, false));
static_assert(!accepts_video_frame(1, 99, 1, true, true));
static_assert(accepts_video_frame(99, 99));

int main() {
  FrameWatermark frames;
  frames.begin(1);
  assert(frames.accept(1, 1));
  assert(frames.accept(1, 3)); // direct final frame, already consumed by the UI
  assert(!frames.accept(1, 2)); // delayed signaling task, no more frames during idle
  assert(!frames.accept(1, 3));
  frames.stop();
  assert(!frames.accept(1, 4));
  frames.begin(2);
  assert(!frames.accept(1, 5));
  assert(frames.accept(2, 1));

  IdleFence i;
  assert(i.request(1, 5, 100));
  i.update(110, 111, false);
  assert(!i.active());
  assert(i.decoded(5, true));
  i.update(99, 120, false);
  assert(!i.active());
  i.update(121, 122, false);
  assert(i.acknowledgement() == 1);
  assert(!i.request(1, 5, 123)); // repeated idle cannot postpone the proof
  assert(i.live(1));
  assert(!i.request(1, 5, 124));
  assert(!i.acknowledgement());
  assert(i.live(3));
  assert(!i.request(2, 7, 130));
  assert(!i.request(3, 7, 131));
  assert(i.request(4, 8, 132));
  i.observe(9); // first live shard raced ahead of SCTP
  assert(!i.decoded(8, true));
  assert(!i.live(3));
  i.update(133, 134, false);
  assert(!i.active() && !i.request(4, 8, 135));
  assert(i.decoded(9, false));
  assert(!i.decoded(8, true));
  assert(i.decoded_frame() == 9);
  assert(i.request(5, 9, 136)); // sender skipped optional refinement
  i.update(137, 138, false);
  assert(i.active());
  i.update(137, 3000138, false);
  assert(!i.active());
  assert(i.live(5));
  assert(!i.request(6, 8, 3000140));
  assert(i.request(7, 9, 3000150));
  i.update(3000160, 3000161, false);
  assert(i.active());
  assert(!i.live(5));
  assert(i.live(8) && !i.active());
  SampleRing ring;
  ring.push({10, 1, 0, false, {}});
  ring.push({20, 2, 1, false, {}});
  ring.push({30, 3, 3, true, {}});
  assert(ring.take(10)->frame_id == 0);
  assert(!ring.take(19));
  auto last = ring.take(30);
  assert(last && last->frame_id == 3 && last->final_static);
  assert(!ring.take(20) && !ring.take(30));
  for (uint32_t n = 1; n < 1000; ++n) ring.push({n, n, n*2, false, {}});
  assert(!ring.take(1));
  assert(ring.take(999)->frame_id == 1998);
  ring.clear();
  assert(!ring.take(999));
  std::cout << "Frame progress and relay policy checks passed\n";
}
