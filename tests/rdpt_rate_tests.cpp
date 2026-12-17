// Deterministic tests for RDPT sender rate control.
#include "rdpplus/rdpt/rate.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using rdpplus::rdpt::QueueDelay;
using rdpplus::rdpt::RateController;

namespace {
[[noreturn]] void fail(const char* expression, int line) {
  std::fprintf(stderr, "FAIL line %d: %s\n", line, expression);
  std::exit(1);
}
#define CHECK(expr) do { if (!(expr)) fail(#expr, __LINE__); } while (false)

struct Snapshot { uint32_t rate; double queue; uint32_t cuts; };

Snapshot queue_run(int feedback_ms) {
  RateController rc(12000000, 250000, 24000000);
  rc.on_rtt(70);
  const int64_t step = int64_t(feedback_ms) * 1000;
  for (int64_t now = 0; now <= 15000000; now += step) {
    // 5 seconds of a persistent 100 ms queue, then a fully drained path for 10 seconds.
    const uint16_t delay = now < 5000000 ? 100 : 0;
    rc.on_feedback(now, delay, 0.0, 0.0);
  }
  return {rc.rate(), rc.queue_ms(), rc.cuts()};
}

Snapshot burst_loss_run(int feedback_ms) {
  RateController rc(10000000, 250000, 24000000);
  rc.on_rtt(65);
  const int64_t step = int64_t(feedback_ms) * 1000;
  for (int64_t now = 0; now <= 12000000; now += step) {
    // A 600 ms loss burst followed by a clean path. Queue stays empty, isolating loss response.
    const double loss = now >= 1000000 && now < 1600000 ? 0.42 : 0.0;
    rc.on_feedback(now, 0, loss, loss);
  }
  return {rc.rate(), rc.queue_ms(), rc.cuts()};
}

void feedback_cadence_invariance() {
  const auto q50 = queue_run(50);
  const auto q100 = queue_run(100);
  const auto q250 = queue_run(250);
  const auto q500 = queue_run(500);
  const auto q_min = std::min({q50.rate, q100.rate, q250.rate, q500.rate});
  const auto q_max = std::max({q50.rate, q100.rate, q250.rate, q500.rate});
  std::printf("queue final bps: 50=%u(%u) 100=%u(%u) 250=%u(%u) 500=%u(%u)\n", q50.rate, q50.cuts, q100.rate, q100.cuts, q250.rate, q250.cuts, q500.rate, q500.cuts);
  // The final bitrate after equal pressure/recovery time must not depend strongly on sampling.
  CHECK(q_max < q_min * 1.7);
  CHECK(q50.cuts > 0 && q100.cuts > 0 && q250.cuts > 0 && q500.cuts > 0);
  CHECK(q50.queue < 15 && q100.queue < 15 && q250.queue < 15 && q500.queue < 15);

  const auto l50 = burst_loss_run(50);
  const auto l100 = burst_loss_run(100);
  const auto l250 = burst_loss_run(250);
  const auto l500 = burst_loss_run(500);
  const auto l_min = std::min({l50.rate, l100.rate, l250.rate, l500.rate});
  const auto l_max = std::max({l50.rate, l100.rate, l250.rate, l500.rate});
  CHECK(l_max < l_min * 1.35);
  CHECK(l50.rate > 250000 && l100.rate > 250000 && l250.rate > 250000 && l500.rate > 250000);
  std::printf("burst-loss final bps: 50=%u 100=%u 250=%u 500=%u\n",
              l50.rate, l100.rate, l250.rate, l500.rate);
}

void sustained_queue_reduction_and_recovery() {
  RateController rc(12000000, 250000, 24000000);
  rc.on_rtt(70);
  uint32_t clean_start = rc.rate();
  for (int64_t now = 0; now < 5000000; now += 100000)
    rc.on_feedback(now, 100, 0.0, 0.0);
  const uint32_t congested = rc.rate();
  CHECK(rc.cuts() >= 5);
  CHECK(congested < clean_start / 3);
  for (int64_t now = 5000000; now <= 20000000; now += 100000)
    rc.on_feedback(now, 0, 0.0, 0.0);
  CHECK(rc.rate() > congested * 2);
  CHECK(rc.rate() < clean_start * 1.5);
}

void queue_and_loss_evidence_are_separated() {
  auto run = [](double loss) {
    RateController rc(12000000, 250000, 24000000);
    rc.on_rtt(70);
    for (int64_t now = 0; now < 5000000; now += 100000)
      rc.on_feedback(now, 120, loss, loss);
    const auto congested_rate = rc.rate();
    const auto queue_cuts = rc.cuts();
    for (int64_t now = 5000000; now <= 6000000; now += 100000)
      rc.on_feedback(now, 0, loss, loss);
    return std::array<uint32_t, 4>{congested_rate, queue_cuts, rc.rate(), rc.cuts()};
  };
  const auto queue_only = run(0.0);
  const auto queue_and_loss = run(0.42);
  CHECK(queue_only[0] == queue_and_loss[0]);
  CHECK(queue_only[1] == queue_and_loss[1]);
  // Once the queue begins draining, loss evidence may hold recovery for its own
  // probe window, but it must not add another queue cut or become a confirmed cap.
  CHECK(queue_only[3] == queue_and_loss[3]);
}

void alternating_queue_samples_do_not_chain_cuts_and_clean_path_recovers() {
  RateController rc(12000000, 250000, 24000000);
  rc.on_rtt(70);
  for (int64_t now = 0; now < 5000000; now += 100000)
    rc.on_feedback(now, 120, 0.0, 0.0);
  const uint32_t after_congestion = rc.rate();
  const uint32_t cuts_before_jitter = rc.cuts();
  for (int64_t now = 5000000; now < 10000000; now += 100000) {
    const uint16_t delay_ms = (now / 100000) % 2 ? 100 : 0;
    rc.on_feedback(now, delay_ms, 0.0, 0.0);
  }
  const uint32_t after_jitter = rc.rate();
  const uint32_t jitter_cuts = rc.cuts() - cuts_before_jitter;
  CHECK(after_congestion > 250000);
  CHECK(after_jitter > 250000);
  CHECK(jitter_cuts <= 1);

  const uint32_t cuts_before_clean = rc.cuts();
  for (int64_t now = 10000000; now <= 20000000; now += 100000)
    rc.on_feedback(now, 0, 0.0, 0.0);
  CHECK(rc.cuts() == cuts_before_clean);
  CHECK(rc.rate() > after_jitter * 2);
}

void random_loss_does_not_drive_queue_cuts() {
  RateController rc(6000000, 250000, 24000000);
  rc.on_rtt(70);
  uint32_t rng = 0x7A31D5E9u;
  for (int64_t now = 0; now <= 30000000; now += 100000) {
    int lost = 0;
    for (int packet = 0; packet < 100; ++packet) {
      rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
      if (double(rng) / 4294967296.0 < 0.12) ++lost;
    }
    const double loss = double(lost) / 100.0;
    rc.on_feedback(now, 2, loss, loss);
  }
  CHECK(rc.policer_cap() == 0);
  CHECK(rc.rate() > 6000000);
  CHECK(rc.queue_ms() < 5);
}

void brief_heavy_random_loss_does_not_cut_bitrate() {
  RateController rc(10000000, 250000, 24000000);
  rc.on_rtt(65);
  for (int64_t now = 0; now <= 900000; now += 100000)
    rc.on_feedback(now, 0, 0.0, 0.0);
  const uint32_t before_burst = rc.rate();
  // A short, severe loss burst with an empty queue is not sufficient evidence of
  // congestion. Preserve the path rate while FEC handles transient random loss.
  for (int64_t now = 1000000; now <= 1600000; now += 100000)
    rc.on_feedback(now, 0, 0.42, 0.42);
  CHECK(rc.rate() == before_burst);
  CHECK(rc.policer_cap() == 0);
  CHECK(rc.cuts() == 0);
}

void sustained_loss_probes_then_distinguishes_random_loss_from_a_policer() {
  auto start_clean = [](RateController& rc) {
    for (int64_t now = 0; now <= 900000; now += 100000)
      rc.on_feedback(now, 0, 0.0, 0.0);
  };

  RateController random(10000000, 250000, 24000000);
  random.on_rtt(65);
  start_clean(random);
  const uint32_t random_pre_probe = random.rate();
  for (int64_t now = 1000000; now <= 2500000; now += 100000)
    random.on_feedback(now, 0, 0.42, 0.42);
  CHECK(random.rate() < random_pre_probe * 0.85);
  CHECK(std::string(random.state()) == "policer_probe");
  for (int64_t now = 2600000; now <= 3400000; now += 100000)
    random.on_feedback(now, 0, 0.42, 0.42);
  CHECK(random.rate() == random_pre_probe);
  CHECK(random.policer_cap() == 0);
  uint32_t sustained_min_rate = random.rate();
  int severe_probe_count = 1;
  bool was_probing = true;
  for (int64_t now = 3500000; now <= 45000000; now += 100000) {
    random.on_feedback(now, 0, 0.42, 0.42);
    sustained_min_rate = std::min(sustained_min_rate, random.rate());
    const bool probing = std::string(random.state()) == "policer_probe";
    if (probing && !was_probing) ++severe_probe_count;
    was_probing = probing;
  }
  // Keep one short confirmatory experiment, then leave persistent severe random loss
  // to FEC instead of visibly repeating a large bitrate dip every few seconds.
  CHECK(sustained_min_rate >= random_pre_probe * 0.44);
  CHECK(severe_probe_count == 1);
  CHECK(random.rate() == random_pre_probe);
  CHECK(random.policer_cap() == 0);

  RateController policer(10000000, 250000, 24000000);
  policer.on_rtt(65);
  start_clean(policer);
  const uint32_t policer_pre_probe = policer.rate();
  for (int64_t now = 1000000; now <= 2500000; now += 100000)
    policer.on_feedback(now, 0, 0.42, 0.42);
  CHECK(std::string(policer.state()) == "policer_probe");
  for (int64_t now = 2600000; now <= 3400000; now += 100000)
    policer.on_feedback(now, 0, 0.01, 0.01);
  CHECK(policer.policer_cap() > 250000);
  CHECK(policer.policer_cap() < policer_pre_probe);
  CHECK(std::string(policer.state()) == "policer_cap");
  // A confirmed capacity cap is time bounded; later clean delivery restores probing.
  for (int64_t now = 3500000; now <= 50000000; now += 100000)
    policer.on_feedback(now, 0, 0.0, 0.0);
  CHECK(policer.policer_cap() == 0);
  CHECK(policer.rate() > 250000);
}


void recovered_start_rate_is_bounded_and_preserved() {
  using rdpplus::rdpt::rdpt_start_rate_bps;
  CHECK(rdpt_start_rate_bps(24000000, 0) == 3000000);
  CHECK(rdpt_start_rate_bps(1000000, 0) == 1000000);
  CHECK(rdpt_start_rate_bps(24000000, 8000000) == 8000000);
  CHECK(rdpt_start_rate_bps(6000000, 8000000) == 6000000);
  CHECK(rdpt_start_rate_bps(24000000, 100000) == 250000);
  CHECK(rdpt_start_rate_bps(0, 8000000) == 0);
}

void video_burst_then_idle_heartbeats() {
  RateController rc(4'000'000, 250'000, 4'000'000);
  rc.on_rtt(125);
  for (int64_t t = 0; t < 1'000'000; t += 100'000) rc.on_feedback(t, 3, 0, 0);
  for (int64_t t = 1'000'000; t < 1'500'000; t += 100'000) rc.on_feedback(t, 466, .60, .60);
  const auto low = rc.rate(), cuts = rc.cuts();
  CHECK(low < 3'500'000 && low > 3'000'000 && cuts == 1);
  // A paused decoder repeats the most recent delay with empty loss counters. Neither
  // stale high delay nor a later heartbeat with zero delay proves a capacity change.
  for (int64_t t = 1'500'000; t < 5'000'000; t += 30'000) rc.on_feedback(t, 466, .60, 0, false);
  for (int64_t t = 5'000'000; t < 7'000'000; t += 30'000) rc.on_feedback(t, 0, 0, 0, false);
  CHECK(rc.rate() == low && rc.cuts() == cuts);
  for (int64_t t = 7'000'000; t < 8'000'000; t += 100'000) rc.on_feedback(t, 2, 0, 0);
  CHECK(rc.rate() > low && rc.cuts() == cuts);
  std::printf("video burst bps: queue=%u idle=%u after 1s fresh delivery=%u\n", low, low, rc.rate());
}

void recovered_queue_does_not_compound_cuts() {
  RateController rc(4'000'000, 250'000, 4'000'000);
  rc.on_rtt(90);
  rc.on_feedback(0, 600, .65, .65);
  const auto low = rc.rate();
  for (int64_t t = 100'000; t <= 500'000; t += 100'000) rc.on_feedback(t, 0, .65, 0);
  CHECK(rc.queue_ms() > 70 && rc.rate() == low && rc.cuts() == 1);
}

void queue_delay_baseline_survives_short_congestion_bursts() {
  QueueDelay delay;
  // Build a clean 30 ms path baseline, then add 120 ms of persistent queueing.
  for (uint32_t capture = 0; capture <= 7000; capture += 50)
    delay.arrival(int64_t(capture) + 30, capture);
  for (uint32_t capture = 7050; capture <= 16000; capture += 50)
    delay.arrival(int64_t(capture) + 150, capture);

  // An 8-second baseline forgets the clean route during this burst and reports zero,
  // making the sender probe into the same queue again. Keep the shared C++/Android
  // 15-second baseline so a short stall stays visible to congestion control.
  CHECK(delay.value() >= 100);
}

void policer_severe_loss_descends_without_restoring_cause() {
  RateController rc(12000000, 250000, 24000000);
  rc.on_rtt(82);
  uint32_t min_rate = rc.rate();
  for (int64_t now = 0; now <= 4000000; now += 100000) {
    const double loss = now < 500000 ? 0.0 : (rc.rate() <= 2500000 ? 0.10 : 0.90);
    rc.on_feedback(now, 1, loss, loss);
    min_rate = std::min(min_rate, rc.rate());
  }
  CHECK(min_rate <= 2600000);
  CHECK(rc.rate() < 12000000);
}

void app_limited_loss_does_not_trigger_policer_cap() {
  RateController app(4'000'000, 250'000, 12'000'000);
  for (int64_t t = 0; t <= 400'000; t += 50'000)
    app.on_feedback(t, 0, .15, .15, true, 300'000, 350'000);
  CHECK(app.policer_cap() == 0);
  CHECK(app.rate() >= 3'900'000);

  RateController saturated(10'000'000, 250'000, 24'000'000);
  bool converged = false;
  for (int64_t t = 0; t <= 400'000; t += 50'000) {
    saturated.on_feedback(t, 0, .20, .20, true, 4'000'000, 9'000'000);
    if (saturated.policer_cap() > 0 && saturated.rate() <= 8'000'000) { converged = true; break; }
  }
  CHECK(converged);
}

void low_policers_converge_even_with_missing_delivery_feedback() {
  auto run = [](uint32_t start, uint32_t delivered) {
    RateController rc(start, 250000, 24000000);
    rc.on_rtt(70);
    uint32_t low = start;
    for (int64_t t = 0; t <= 30000000; t += 100000) {
      const double loss = rc.rate() > 1100000 ? 0.885 : 0.02;
      rc.on_feedback(t, 1, loss, loss, true, delivered, start);
      low = std::min(low, rc.rate());
    }
    CHECK(low <= 1400000);
    CHECK(rc.rate() <= 1400000);
    CHECK(rc.rate() < start / 2);
  };
  run(12000000, 1000000); // correct delivery measurement drives the fast path
  run(12000000, 0);       // lost feedback still allows severe-loss probing
  run(3000000, 0);        // reconnect/restart bitrate against the same policer
}
}  // namespace

int main() {
  {
    RateController fast(10'000'000, 250'000, 24'000'000);
    bool converged = false;
    for (int64_t t = 0; t <= 400'000; t += 50'000) {
      fast.on_feedback(t, 0, .20, .20, true, 4'000'000);
      if (fast.rate() <= 8'000'000) { converged = true; break; }
    }
    CHECK(converged);
    RateController wireless(10'000'000, 250'000, 24'000'000);
    for (int64_t t = 0; t <= 400'000; t += 50'000)
      wireless.on_feedback(t, 0, .20, .20, true, 10'000'000);
    CHECK(wireless.rate() >= 9'500'000);
    RateController no_delivery(10'000'000, 250'000, 24'000'000);
    for (int64_t t = 0; t <= 400'000; t += 50'000)
      no_delivery.on_feedback(t, 0, .20, .20, true, 0);
    CHECK(no_delivery.rate() >= 9'500'000);
  }
  // Absolute monotonic timestamps and gaps between samples must not amplify one update.
  RateController rc(10000000, 250000, 24000000);
  const int64_t start = 86'400'000'000;
  rc.on_feedback(start, 0, 0);
  rc.on_feedback(start + 10000, 200, 0);
  CHECK(rc.queue_ms() < 15);
  rc.on_feedback(start + 1000000, 250, 0);
  const auto before = rc.rate();
  rc.on_feedback(start + 61000000, 250, 0);
  CHECK(rc.rate() > before / 2);
  feedback_cadence_invariance();
  sustained_queue_reduction_and_recovery();
  queue_and_loss_evidence_are_separated();
  alternating_queue_samples_do_not_chain_cuts_and_clean_path_recovers();
  random_loss_does_not_drive_queue_cuts();
  brief_heavy_random_loss_does_not_cut_bitrate();
  sustained_loss_probes_then_distinguishes_random_loss_from_a_policer();
  recovered_start_rate_is_bounded_and_preserved();
  queue_delay_baseline_survives_short_congestion_bursts();
  policer_severe_loss_descends_without_restoring_cause();
  app_limited_loss_does_not_trigger_policer_cap();
  low_policers_converge_even_with_missing_delivery_feedback();
  video_burst_then_idle_heartbeats();
  recovered_queue_does_not_compound_cuts();
  std::puts("rdpt_rate_tests passed");
}
