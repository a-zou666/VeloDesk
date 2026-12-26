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
      if (delivered > 0 && t == 400000) CHECK(rc.rate() <= 1400000);
    }
    CHECK(low <= 1400000);
    CHECK(rc.rate() <= 1400000);
    CHECK(rc.rate() < start / 2);
  };
  run(12000000, 1000000); // correct delivery measurement drives the fast path
  run(12000000, 0);       // lost feedback still allows severe-loss probing
  run(3000000, 0);        // reconnect/restart bitrate against the same policer
}

void severe_delivery_bottleneck_never_restores_probe_rate() {
  RateController rc(3'400'000, 250'000, 12'000'000);
  uint32_t peak = rc.rate();
  for (int64_t now = 0; now <= 2'000'000; now += 100'000) {
    rc.on_feedback(now, 0, 0.70, 0.70, true, 750'000, 3'400'000);
    peak = std::max(peak, rc.rate());
  }
  CHECK(peak <= 3'400'000);
  CHECK(rc.rate() <= 1'200'000);
  CHECK(std::string(rc.state()) == "policer_cap" || rc.rate() <= 1'200'000);
}

void policer_rollercoaster_metrics() {
  RateController rc(12'000'000, 250'000, 12'000'000);
  rc.on_rtt(78);
  uint32_t p1_end = 0, p2_min = UINT32_MAX, p2_end = 0;
  uint32_t p3_max = 0, p3_end = 0, p4_min = UINT32_MAX, p4_end = 0;
  uint32_t p5_end = 0, p5_3s = 0;
  int64_t p2_conv_ms = -1, p4_conv_ms = -1;
  for (int64_t now = 0; now <= 28'000'000; now += 50'000) {
    int phase = 0;
    uint32_t cap = 0;
    if (now < 4'000'000) {
      phase = 1; cap = 12'000'000;
    } else if (now < 10'000'000) {
      phase = 2; cap = 900'000;
    } else if (now < 16'000'000) {
      phase = 3; cap = 4'000'000;
    } else if (now < 22'000'000) {
      phase = 4; cap = 600'000;
    } else {
      phase = 5; cap = 12'000'000;
    }
    const uint32_t sent = rc.rate();
    const uint32_t deliv = std::min(sent, cap);
    const double loss = sent > cap ? double(sent - cap) / double(sent) : 0.0;
    rc.on_feedback(now, 1, loss, loss, true, deliv, sent);
    const uint32_t rate = rc.rate();
    if (phase == 1) {
      p1_end = rate;
    } else if (phase == 2) {
      p2_min = std::min(p2_min, rate);
      p2_end = rate;
      if (p2_conv_ms < 0 && rate <= 1'100'000)
        p2_conv_ms = (now - 4'000'000) / 1000;
    } else if (phase == 3) {
      p3_max = std::max(p3_max, rate);
      p3_end = rate;
    } else if (phase == 4) {
      p4_min = std::min(p4_min, rate);
      p4_end = rate;
      if (p4_conv_ms < 0 && rate <= 750'000)
        p4_conv_ms = (now - 16'000'000) / 1000;
    } else {
      p5_end = rate;
      if (now == 25'000'000) p5_3s = rate;
    }
  }
  std::printf("STRESS_RATE rollercoaster p1_end=%u p2_min=%u p2_end=%u p2_conv_ms=%lld "
              "p3_max=%u p3_end=%u p4_min=%u p4_end=%u p4_conv_ms=%lld "
              "p5_end=%u p5_3s=%u cuts=%u cap=%u state=%s\n",
              p1_end, p2_min, p2_end, static_cast<long long>(p2_conv_ms),
              p3_max, p3_end, p4_min, p4_end, static_cast<long long>(p4_conv_ms),
              p5_end, p5_3s, rc.cuts(), rc.policer_cap(), rc.state());
  CHECK(rc.rate() >= 250'000 && rc.rate() <= 12'000'000);
  CHECK(p2_min <= 1'200'000);
  CHECK(p4_min <= 900'000);
  CHECK(p2_conv_ms >= 100 && p2_conv_ms <= 400);
  CHECK(p4_conv_ms >= 100 && p4_conv_ms <= 400);
  CHECK(p3_end > 1'800'000);
  CHECK(p5_end > 2'500'000);
}

void rollercoaster_drain_does_not_restore_probe_rate() {
  auto run_case = [](uint32_t cut_delivered, uint32_t draining_sent,
                     uint32_t draining_delivered, double loss) {
    RateController rc(3'000'000, 250'000, 12'000'000);
    rc.on_rtt(78);
    // Keep the original 3 Mbps probe baseline, then reproduce the deep cut seen
    // on the 600 kbps rollercoaster link.
    rc.on_feedback(0, 1, loss, loss, true, 1'351'000, 3'000'000);
    rc.on_feedback(100'000, 1, loss, loss, true, 1'351'000, 3'000'000);
    rc.on_feedback(400'000, 1, loss, loss, true, cut_delivered, 3'000'000);
    const uint32_t cut_rate = rc.rate();
    CHECK(cut_rate < 600'000);

    // The encoder is still sending above the provisional target while delivery
    // remains below 78% of wire sending. This must stay a pending cap, never a
    // rollback to the 3 Mbps pre-probe rate.
    rc.on_feedback(800'000, 1, loss, loss, true, draining_delivered, draining_sent);
    CHECK(rc.rate() == cut_rate);
    rc.on_feedback(3'000'000, 1, loss, loss, true, draining_delivered, draining_sent);
    CHECK(rc.rate() == cut_rate);
    CHECK(rc.rate() < 1'000'000);
  };

  run_case(570'000, 1'351'000, 575'000, 0.57);
  run_case(489'000, 1'496'000, 601'000, 0.60);
}

void random_loss_15pct_with_delivery_feedback() {
  RateController rc(12'000'000, 250'000, 12'000'000);
  rc.on_rtt(78);
  uint32_t rng = 0x7A31D5E9u;
  uint32_t min_rate = rc.rate();
  for (int64_t now = 0; now <= 30'000'000; now += 50'000) {
    int lost = 0;
    for (int packet = 0; packet < 100; ++packet) {
      rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
      if (double(rng) / 4294967296.0 < 0.15) ++lost;
    }
    const double loss = double(lost) / 100.0;
    const uint32_t sent = rc.rate();
    const uint32_t deliv = uint32_t(double(sent) * (1.0 - loss));
    rc.on_feedback(now, 2, loss, loss, true, deliv, sent);
    min_rate = std::min(min_rate, rc.rate());
  }
  std::printf("STRESS_RATE random15_deliv min=%u final=%u cap=%u cuts=%u state=%s\n",
              min_rate, rc.rate(), rc.policer_cap(), rc.cuts(), rc.state());
  CHECK(rc.policer_cap() == 0);
  CHECK(rc.rate() >= 10'000'000);
}

void random_loss_15pct_with_jitter_spikes() {
  RateController rc(12'000'000, 250'000, 12'000'000);
  rc.on_rtt(78);
  uint32_t rng = 0x51F2A9C3u;
  uint32_t min_rate = rc.rate();
  for (int64_t now = 0; now <= 14'000'000; now += 50'000) {
    int lost = 0;
    for (int packet = 0; packet < 100; ++packet) {
      rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
      if (double(rng) / 4294967296.0 < 0.15) ++lost;
    }
    const double loss = double(lost) / 100.0;
    const bool spike_q = (now >= 2'000'000) && ((now % 2'000'000) < 200'000);
    const bool spike_dip = (now >= 2'000'000) && ((now % 2'000'000) == 0);
    uint16_t q_ms = 2;
    if (spike_q) q_ms = uint16_t(120 + (rng % 81));
    const uint32_t sent = rc.rate();
    uint32_t deliv = uint32_t(double(sent) * (1.0 - loss));
    if (spike_dip) deliv /= 2;
    rc.on_feedback(now, q_ms, loss, loss, true, deliv, sent);
    min_rate = std::min(min_rate, rc.rate());
  }
  std::printf("STRESS_RATE random15_jitter min=%u final=%u cap=%u cuts=%u state=%s\n",
              min_rate, rc.rate(), rc.policer_cap(), rc.cuts(), rc.state());
  CHECK(rc.policer_cap() == 0);
  CHECK(rc.rate() >= 8'000'000);
}

void low_jitter_loss_matrix() {
  for (int pct : {1, 3, 5, 8, 15, 25, 30}) {
    for (double fraction : {0.5, 1.0}) {
      for (int rtt : {78, 100, 250, 500}) {
        RateController rc(12'000'000, 250'000, 12'000'000);
        rc.on_rtt(rtt);
        uint32_t rng = 0x89ABCDEFu;
        uint64_t sum = 0;
        int probing = 0;
        for (int step = 0; step < 1500; ++step) {
          rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
          const double loss = pct * 0.01 + (int(rng % 101) - 50) * 0.0001;
          const uint32_t sent = uint32_t(rc.rate() * fraction);
          rc.on_feedback(step * 40000LL, uint16_t(rng % 5), loss, loss, true,
                         uint32_t(sent * (1 - loss)), sent);
          if (step < 75) continue;
          sum += rc.rate();
          // A deliberate 900ms probe is not a policer verdict. Bound its
          // duration AND require full steady-state throughput between probes.
          probing = rc.policer_probe_active() ? probing + 1 : 0;
          if (rc.policer_cap() || probing > 25 || (!probing && rc.rate() < 10'000'000))
            std::fprintf(stderr, "loss=%d%% fraction=%.1f rtt=%d t_ms=%d cap=%u rate=%u state=%s\n",
                         pct, fraction, rtt, step * 40, rc.policer_cap(), rc.rate(), rc.state());
          CHECK(rc.policer_cap() == 0);
          CHECK(probing <= 25);
          if (!probing) CHECK(rc.rate() >= 10'000'000);
        }
        CHECK(sum / 1425 >= 11'000'000);
      }
    }
  }
}

void sustained_random_loss_with_delivery_does_not_latch_a_cap() {
  for (const double base_loss : {0.30, 0.36, 0.38, 0.40, 0.42}) {
    for (const double source_fraction : {0.5, 1.0}) {
      for (const double rtt_ms : {78.0, 220.0, 500.0}) {
        RateController rc(12'000'000, 250'000, 12'000'000);
        rc.on_rtt(rtt_ms);
        uint32_t rng = 0x89ABCDEFu;
        for (int64_t now = 0; now <= 60'000'000; now += 50'000) {
          rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
          const double loss = base_loss + (double(rng % 401) - 200.0) / 10000.0;
          const uint32_t sent = uint32_t(rc.rate() * source_fraction);
          const uint32_t delivered = uint32_t(sent * (1.0 - loss));
          rc.on_feedback(now, 2, loss, loss, true, delivered, sent);
          // One short rate experiment is allowed. Unchanged loss must reject it,
          // including with an app-limited encoder and throughout the cooldown.
          if (now >= 3'000'000) {
            CHECK(rc.policer_cap() == 0);
            CHECK(rc.rate() >= 10'000'000);
          }
        }
        // A genuinely new ceiling must still be detected during random-loss cooldown.
        bool converged = false;
        for (int64_t now = 60'050'000; now <= 60'450'000; now += 50'000) {
          const uint32_t sent = uint32_t(rc.rate() * source_fraction);
          const uint32_t delivered = std::min(sent, 900'000u);
          const double loss = 1.0 - double(delivered) / sent;
          rc.on_feedback(now, 2, loss, loss, true, delivered, sent);
          if (rc.rate() <= 1'100'000) converged = true;
        }
        CHECK(converged);
      }
    }
  }
}

void delivery_window_dips_do_not_deep_cut_moderate_random_loss() {
  RateController rc(12'000'000, 250'000, 12'000'000);
  rc.on_rtt(220);
  for (int64_t now = 0; now <= 5'000'000; now += 50'000) {
    const uint32_t sent = uint32_t(rc.rate() * 0.8);
    // Delayed feedback may temporarily undercount bytes without a corresponding
    // increase in packet loss. It cannot justify cascading deep cuts.
    const uint32_t delivered = uint32_t(sent * (now < 700'000 ? 0.10 : 0.82));
    rc.on_feedback(now, 2, 0.18, 0.18, true, delivered, sent);
    CHECK(rc.rate() >= 9'000'000);
    if (now >= 3'000'000) CHECK(rc.policer_cap() == 0);
  }
  for (int64_t now = 5'050'000; now <= 5'550'000; now += 50'000)
    rc.on_feedback(now, 180, 0.18, 0.18, true, uint32_t(rc.rate() * 0.82), rc.rate());
  const uint32_t after_queue = rc.rate();
  CHECK(after_queue < 10'000'000);
  for (int64_t now = 5'600'000; now <= 20'000'000; now += 50'000)
    rc.on_feedback(now, 2, 0.18, 0.18, true, uint32_t(rc.rate() * 0.82), rc.rate());
  CHECK(rc.policer_cap() == 0);
  CHECK(rc.rate() > after_queue * 1.15);
  CHECK(rc.rate() >= 11'000'000);
}

void random_loss_with_wire_overhead_rejects_the_cap() {
  for (const double loss : {0.40, 0.41, 0.42}) {
    for (const double source_fraction : {0.5, 1.0}) {
      for (const double rtt_ms : {78.0, 500.0}) {
        RateController rc(3'000'000, 250'000, 3'000'000);
        rc.on_rtt(rtt_ms);
        const uint32_t pre_probe = rc.rate();
        bool saw_pending = false;
        for (int64_t now = 1'000'000; now <= 6'000'000; now += 50'000) {
          const uint32_t sent = uint32_t(rc.rate() * source_fraction);
          // Wire sending includes ~106 B headers for each 1100 B shard payload.
          const uint32_t delivered = uint32_t(double(sent) * (1.0 - loss) * 0.91);
          rc.on_feedback(now, 1, loss, loss, true, delivered, sent);
          saw_pending = saw_pending || rc.policer_probe_active();
          if (now >= 3'000'000) {
            CHECK(rc.rate() == pre_probe);
            CHECK(rc.policer_cap() == 0);
            CHECK(!rc.policer_probe_active());
          }
        }
        CHECK(saw_pending);
      }
    }
  }
}

void clean_feedback_after_pending_deadline_keeps_the_cut() {
  RateController rc(3'000'000, 250'000, 12'000'000);
  rc.on_rtt(78);
  rc.on_feedback(1'000'000, 1, .30, .30, true, 1'000'000, 3'000'000);
  rc.on_feedback(1'100'000, 1, .30, .30, true, 1'000'000, 3'000'000);
  rc.on_feedback(1'600'000, 1, .30, .30, true, 570'000, 3'000'000);
  const uint32_t cut_rate = rc.rate();
  CHECK(cut_rate == 501'600);
  // The wire encoder remains above target for >2.5 s after the last cut.
  // Residual loss is below the severe threshold and has not improved enough
  // relative to the original 30% loss to confirm a cap on its own.
  for (int64_t now = 1'650'000; now <= 4'200'000; now += 50'000) {
    rc.on_feedback(now, 1, .237, .237, true, 575'000, 1'351'000);
    CHECK(rc.rate() == cut_rate);
    CHECK(rc.policer_probe_active() == (now < 3'600'000));
  }
  // The first clean sample arrives after the 3.6 s deadline retained the cap.
  for (int64_t now = 4'250'000; now <= 4'750'000; now += 50'000) {
    const uint32_t sent = rc.rate();
    rc.on_feedback(now, 1, 0, 0, true, sent, sent);
    CHECK(rc.rate() == cut_rate);
    CHECK(rc.policer_cap() > 0);
    CHECK(!rc.policer_probe_active());
  }
}

void zero_delivery_confirms_the_cap_at_pending_expiry() {
  RateController rc(3'000'000, 250'000, 12'000'000);
  rc.on_rtt(78);
  rc.on_feedback(1'000'000, 1, .40, .40, true, 700'000, 3'000'000);
  rc.on_feedback(1'100'000, 1, .40, .40, true, 700'000, 3'000'000);
  const uint32_t pending_rate = rc.rate();
  CHECK(pending_rate == 658'000 && rc.policer_probe_active());
  for (int64_t now = 1'150'000; now <= 3'100'000; now += 50'000) {
    rc.on_feedback(now, 1, .237, .237, true, 0, 1'028'000);
    CHECK(rc.rate() == pending_rate);
    CHECK(rc.policer_cap() > 0);
    CHECK(rc.policer_probe_active() == (now < 3'100'000));
  }
}

void zero_delivery_severe_policer_cuts_fast_and_settles() {
  for (const uint32_t sent : {2'500'000u, 4'221'000u, 9'092'000u}) {
    RateController rc(9'092'000, 250'000, 12'000'000);
    rc.on_rtt(83);
    int64_t cut_at = 0;
    for (int64_t now = 1'000'000; now <= 1'300'000; now += 50'000) {
      rc.on_feedback(now, 2, .80, .80, true, 0, sent);
      if (rc.policer_cap() > 0) { cut_at = now; break; }
      CHECK(rc.rate() == 9'092'000);
    }
    CHECK(cut_at >= 1'150'000 && cut_at <= 1'300'000);
    const uint32_t cut_rate = rc.rate();
    const double surviving = double(sent) * (1.0 - .80);
    CHECK(std::abs(double(cut_rate) - surviving * .94) <= 1);
    CHECK(cut_rate > 250'000 && cut_rate < 2'000'000);
    CHECK(rc.policer_probe_active());
    CHECK(std::string(rc.state()) == "policer_cap");

    RateController held = rc;
    // Missing delivery and stale wire bursts must end the provisional state
    // after two seconds without restoring or repeatedly re-probing 9 Mbps.
    for (int64_t now = cut_at + 50'000; now <= cut_at + 3'000'000; now += 50'000) {
      held.on_feedback(now, 2, .80, .80, true, 0, sent);
      CHECK(held.rate() == cut_rate && held.policer_cap() == cut_rate);
      CHECK(held.policer_probe_active() == (now < cut_at + 2'000'000));
    }
    // Once delivery returns, the retained ceiling can still test recovery.
    // A ceiling that remains in force must reject those upward experiments.
    bool probed_up = false;
    for (int64_t now = cut_at + 3'050'000; now <= cut_at + 10'000'000; now += 50'000) {
      const uint32_t wire = held.rate();
      const uint32_t delivered = std::min(wire, uint32_t(surviving));
      const double loss = 1.0 - double(delivered) / wire;
      held.on_feedback(now, 2, loss, loss, true, delivered, wire);
      probed_up = probed_up || held.rate() > cut_rate;
      CHECK(held.rate() >= 250'000 && held.rate() < surviving * 2.3);
    }
    CHECK(probed_up);
    CHECK(held.policer_cap() > 0);

    // Clean nonzero delivery before the deadline confirms the cut, then
    // releases it through cautious upward probes when capacity has recovered.
    for (int64_t now = cut_at + 50'000; now <= cut_at + 8'000'000; now += 50'000) {
      const uint32_t wire = rc.rate();
      rc.on_feedback(now, 2, 0, 0, true, wire, wire);
      if (now <= cut_at + 550'000) {
        CHECK(rc.rate() == cut_rate && rc.policer_cap() == cut_rate);
        CHECK(rc.policer_probe_active() == (now < cut_at + 550'000));
      }
    }
    CHECK(!rc.policer_probe_active());
    CHECK(rc.policer_cap() == 0 && rc.rate() > cut_rate * 1.25);
  }
}

void zero_delivery_probe_rejects_random_loss_and_honors_cooldown() {
  for (const double loss : {.50, .60, .80}) {
    for (const double payload_fraction : {1.0, .91}) {
      RateController rc(9'092'000, 250'000, 12'000'000);
      rc.on_rtt(83);
      for (int64_t now = 1'000'000; now <= 1'200'000; now += 50'000)
        rc.on_feedback(now, 2, loss, loss, true, 0, 2'500'000);
      CHECK(rc.policer_cap() > 0 && rc.policer_probe_active());
      // Real delivery follows the rate cut with unchanged independent loss,
      // including payload/wire overhead absent from the inferred baseline.
      for (int64_t now = 1'250'000; now <= 3'000'000; now += 50'000) {
        const uint32_t sent = rc.rate();
        rc.on_feedback(now, 2, loss, loss, true,
                       uint32_t(sent * (1.0 - loss) * payload_fraction), sent);
      }
      CHECK(rc.rate() == 9'092'000 && rc.policer_cap() == 0);
      CHECK(!rc.policer_probe_active());
      // Both zero and nonzero delivery must honor the rejected-loss cooldown.
      for (int64_t now = 3'050'000; now <= 10'000'000; now += 50'000) {
        const uint32_t sent = rc.rate();
        const uint32_t delivered = now % 1'000'000 < 500'000 ? 0 :
            uint32_t(sent * (1.0 - loss) * payload_fraction);
        rc.on_feedback(now, 2, loss, loss, true, delivered, sent);
        CHECK(rc.rate() == 9'092'000 && rc.policer_cap() == 0);
        CHECK(!rc.policer_probe_active());
      }
      // A materially worse new policer bypasses that cooldown in <=300 ms.
      for (const uint32_t delivered : {0u, 150'000u}) {
        RateController new_ceiling = rc;
        const double severe_loss = loss < .80 ? .80 : .98;
        for (int64_t now = 10'050'000; now <= 10'350'000; now += 50'000)
          new_ceiling.on_feedback(now, 2, severe_loss, severe_loss, true, delivered, 9'092'000);
        CHECK(new_ceiling.policer_cap() > 0 && new_ceiling.rate() < 2'000'000);
      }
    }
  }
  // Ordinary random loss with missing delivery must not enter the fast path.
  for (const double loss : {.10, .20, .30, .40}) {
    RateController rc(9'092'000, 250'000, 12'000'000);
    for (int64_t now = 1'000'000; now <= 1'300'000; now += 50'000) {
      rc.on_feedback(now, 2, loss, loss, true, 0, 2'500'000);
      CHECK(rc.rate() >= 9'092'000 && rc.policer_cap() == 0);
      CHECK(!rc.policer_probe_active());
    }
  }
}

void delivery_cuts_at_the_floor_do_not_extend_pending() {
  RateController rc(3'000'000, 250'000, 12'000'000);
  rc.on_rtt(78);
  rc.on_feedback(1'000'000, 1, .70, .70, true, 500'000, 3'000'000);
  rc.on_feedback(1'100'000, 1, .70, .70, true, 500'000, 3'000'000);
  rc.on_feedback(1'600'000, 1, .70, .70, true, 100'000, 3'000'000);
  CHECK(rc.rate() == 250'000 && rc.policer_probe_active());
  const uint32_t cuts_at_floor = rc.cuts();
  CHECK(cuts_at_floor > 0);
  for (int64_t now = 1'650'000; now <= 3'600'000; now += 50'000) {
    rc.on_feedback(now, 1, .70, .70, true, 100'000, 1'000'000);
    CHECK(rc.rate() == 250'000);
    CHECK(rc.cuts() == cuts_at_floor);
    CHECK(rc.policer_cap() > 0);
    CHECK(rc.policer_probe_active() == (now < 3'600'000));
  }
}

void confirmed_cap_expires_despite_persistent_random_loss() {
  RateController rc(3'000'000, 250'000, 12'000'000);
  rc.on_rtt(78);
  rc.on_feedback(1'000'000, 1, .40, .40, true, 700'000, 3'000'000);
  rc.on_feedback(1'100'000, 1, .40, .40, true, 700'000, 3'000'000);
  for (int64_t now = 1'150'000; now <= 1'650'000; now += 50'000) {
    const uint32_t sent = rc.rate();
    rc.on_feedback(now, 1, 0, 0, true, sent, sent);
  }
  const uint32_t old_cap = rc.policer_cap();
  CHECK(old_cap == 658'000 && !rc.policer_probe_active());
  // Capacity has recovered, but 10% independent loss prevents clean up-probes.
  // The 45 s lifetime must still release the confirmed ceiling.
  for (int64_t now = 1'700'000; now <= 56'750'000; now += 50'000) {
    const uint32_t sent = rc.rate();
    rc.on_feedback(now, 1, .10, .10, true, uint32_t(sent * 0.90), sent);
    if (now < 46'650'000) CHECK(rc.policer_cap() == old_cap);
    if (now >= 46'750'000) CHECK(rc.policer_cap() == 0);
    CHECK(!rc.policer_probe_active());
  }
  CHECK(rc.rate() > old_cap * 2);
}

void pending_cap_releases_to_normal_queue_control() {
  // High queue releases immediately into cuts. Moderate queue releases at the
  // pending deadline, retaining the cut while ordinary queue control holds it.
  for (const uint16_t queue : {30, 100}) {
    RateController rc(3'000'000, 250'000, 12'000'000);
    rc.on_rtt(78);
    rc.on_feedback(1'000'000, 1, .36, .36, true, 1'920'000, 3'000'000);
    rc.on_feedback(1'100'000, 1, .36, .36, true, 1'920'000, 3'000'000);
    const uint32_t pending_rate = rc.rate();
    const uint32_t pending_cuts = rc.cuts();
    CHECK(pending_rate < 3'000'000 && rc.policer_probe_active());
    for (int64_t now = 1'150'000; now <= 3'500'000; now += 50'000) {
      const uint32_t sent = rc.rate();
      rc.on_feedback(now, queue, .36, .36, true, uint32_t(sent * 0.64), sent);
      CHECK(rc.rate() <= pending_rate);
      if (now >= (queue == 100 ? 1'700'000 : 3'100'000)) CHECK(!rc.policer_probe_active());
    }
    if (queue == 100) {
      CHECK(rc.rate() < pending_rate);
      CHECK(rc.cuts() > pending_cuts);
    } else {
      CHECK(rc.rate() == pending_rate);
      CHECK(rc.cuts() == pending_cuts);
    }
    CHECK(!rc.policer_probe_active());
    CHECK(rc.policer_cap() == 0);
    CHECK(std::string(rc.state()) == "queue" || std::string(rc.state()) == "hold");
  }
}

void pending_cap_requires_consecutive_clean_feedback() {
  RateController rc(12'000'000, 250'000, 12'000'000);
  rc.on_rtt(78);
  for (int64_t now = 0; now <= 150'000; now += 50'000)
    rc.on_feedback(now, 2, 0.40, 0.40, true, 7'200'000, 12'000'000);
  CHECK(rc.policer_probe_active());
  for (int64_t now = 200'000; now <= 1'400'000; now += 50'000) {
    const double loss = now % 300'000 == 0 ? 0.06 : 0.02;
    const uint32_t sent = rc.rate();
    rc.on_feedback(now, 2, loss, loss, true, uint32_t(sent * (1.0 - loss)), sent);
    CHECK(rc.policer_probe_active());
  }
  // A real reduction to consistently clean loss still confirms the same cap.
  for (int64_t now = 1'450'000; now <= 2'100'000; now += 50'000) {
    const uint32_t sent = rc.rate();
    rc.on_feedback(now, 2, 0.02, 0.02, true, uint32_t(sent * 0.98), sent);
  }
  CHECK(!rc.policer_probe_active());
  CHECK(rc.policer_cap() > 0);
}

void moderate_loss_policer_reaches_ceiling_without_stalling() {
  RateController rc(1'960'000, 250'000, 12'000'000);
  rc.on_rtt(83);
  // Exact 1200 kbps sawtooth feedback: the encoder sends just below 65% of
  // the target. Require sustained evidence, then reach below the ceiling in
  // two 200 ms feedback intervals rather than stopping at 1529 kbps.
  for (int64_t now = 1'000'000; now <= 1'400'000; now += 200'000) {
    rc.on_feedback(now, 1, .247, .247, true, 809'000, 1'267'000);
    if (now < 1'400'000) {
      CHECK(rc.rate() == 1'960'000);
      CHECK(rc.policer_cap() == 0);
    }
  }
  CHECK(rc.rate() == 760'460); // 0.94 * delivered_bps
  CHECK(rc.rate() < 1'200'000);
  CHECK(rc.policer_cap() > 0 && rc.policer_probe_active());

  // If the first window only warranted a bounded probe, the same residual
  // shortfall must still cut when sending is below the provisional target.
  // Delivery is neither pinned to the baseline nor proportional to sending.
  RateController pending(1'960'000, 250'000, 12'000'000);
  pending.on_rtt(83);
  for (int64_t now = 1'000'000; now <= 1'200'000; now += 100'000)
    pending.on_feedback(now, 1, .218, .218, true, 1'000'000, 2'000'000);
  CHECK(pending.rate() > 1'500'000 && pending.rate() < 1'600'000);
  const uint32_t provisional = pending.rate();
  for (int64_t now = 1'450'000; now <= 1'700'000; now += 250'000) {
    pending.on_feedback(now, 1, .247, .247, true, 809'000, 1'267'000);
    if (now == 1'450'000) CHECK(pending.rate() == provisional);
  }
  CHECK(pending.rate() < 1'200'000);
  CHECK(pending.policer_cap() > 0 && pending.policer_probe_active());

  // One misaligned moderate-loss sample cannot start a deep probe.
  RateController brief(1'960'000, 250'000, 12'000'000);
  brief.on_feedback(1'000'000, 1, .247, .247, true, 809'000, 1'267'000);
  CHECK(brief.rate() == 1'960'000 && brief.policer_cap() == 0);
  brief.on_feedback(1'200'000, 1, .02, .02, true, 1'240'000, 1'267'000);
  CHECK(brief.rate() >= 1'960'000 && brief.policer_cap() == 0);
}

void sawtooth_policer_cuts_converge_and_survive_encoder_drain() {
  RateController rc(1'968'000, 250'000, 12'000'000);
  rc.on_rtt(83);
  // The moderate-loss guard initially leaves the target above the 1200 kbps
  // ceiling. Delivery can rise as old bursts drain, so it need not stay pinned
  // to the first, short delivery window (832 kbps).
  for (int64_t now = 1'000'000; now <= 1'200'000; now += 50'000)
    rc.on_feedback(now, 1, .218, .218, true, 832'000, 2'700'000);
  CHECK(rc.policer_probe_active());
  CHECK(rc.rate() > 1'200'000 && rc.rate() < 1'600'000);
  for (int64_t now = 1'250'000; now <= 1'700'000; now += 50'000) {
    rc.on_feedback(now, 1, .237, .237, true, 1'073'000, 1'937'000);
    CHECK(rc.policer_cap() > 0);
  }
  CHECK(rc.rate() < 1'200'000);

  // A second ceiling arrives before the provisional cut has settled. Its
  // delivery window is no longer pinned to the 1200 kbps path, either.
  for (int64_t now = 1'750'000; now <= 2'200'000; now += 50'000)
    rc.on_feedback(now, 1, .40, .40, true, 626'000, 1'574'000);
  CHECK(rc.rate() < 700'000);
  CHECK(rc.rate() > 500'000);
  const uint32_t cut_rate = rc.rate();
  // Resize/keyframe traffic exceeds the new target while the network drains.
  // Neither a nonzero window near the cut rate nor missing delivery at expiry
  // proves that the loss is independent of bitrate. Exercise both, including
  // loss below the severe-bottleneck threshold and a transient 22 ms queue.
  for (const uint32_t delivered : {545'000u, 0u}) {
    RateController draining = rc;
    for (int64_t now = 2'250'000; now <= 5'000'000; now += 50'000) {
      const uint16_t queue = now < 2'500'000 ? 22 : 1;
      const double loss = now < 2'500'000 ? .492 : .237;
      draining.on_feedback(now, queue, loss, loss, true, delivered, 1'028'000);
      CHECK(draining.rate() <= cut_rate);
      CHECK(draining.policer_cap() > 0);
      // Both missing and ambiguous returning delivery retain the reduced cap
      // and end the provisional state at the drain deadline.
      CHECK(draining.policer_probe_active() == (now < 4'200'000));
    }
    // Clean delivery after the drain confirms the cut and can later probe up
    // when capacity returns; holding the cap must not freeze recovery.
    for (int64_t now = 5'050'000; now <= 9'000'000; now += 50'000) {
      const uint32_t sent = draining.rate();
      draining.on_feedback(now, 1, 0, 0, true, sent, sent);
    }
    CHECK(draining.rate() > cut_rate * 1.5);
  }

  // Reproduce the exact 1574 -> 551 kbps experiment independently of the
  // first ceiling. Even severe residual loss must not compound a successful
  // cut when delivered bytes already exceed the current target.
  RateController cut(1'574'000, 250'000, 12'000'000);
  cut.on_rtt(83);
  for (int64_t now = 10'000'000; now <= 10'100'000; now += 50'000)
    cut.on_feedback(now, 1, .40, .40, true, 587'000, 1'574'000);
  const uint32_t below_ceiling = cut.rate();
  CHECK(below_ceiling >= 550'000 && below_ceiling <= 552'000);
  for (const uint32_t delivered : {545'000u, 0u}) {
    RateController draining = cut;
    for (int64_t now = 10'150'000; now <= 13'000'000; now += 50'000) {
      const double loss = now < 10'500'000 ? .492 : .237;
      draining.on_feedback(now, 1, loss, loss, true, delivered, 1'028'000);
      CHECK(draining.rate() == below_ceiling);
      CHECK(draining.policer_cap() > 0);
    }
  }
}
void blackout_returning_window_does_not_restore_pre_cut_rate() {
  RateController rc(7'834'000, 250'000, 12'000'000);
  rc.on_rtt(83);
  for (int64_t now = 1'000'000; now <= 1'150'000; now += 50'000)
    rc.on_feedback(now, 1, .687, .687, true, 0, 3'614'000);
  const uint32_t cut_rate = rc.rate();
  CHECK(cut_rate >= 1'063'000 && cut_rate <= 1'064'000);
  CHECK(rc.policer_probe_active());
  // Returning bytes can exceed this send window without proving random loss:
  // the zero-delivery baseline and current sending are still misaligned.
  for (int64_t now = 1'200'000; now <= 3'150'000; now += 50'000) {
    rc.on_feedback(now, 1, .687, .687, true, 1'748'000, 1'400'000);
    CHECK(rc.rate() == cut_rate && rc.policer_cap() == cut_rate);
    CHECK(rc.policer_probe_active() == (now < 3'150'000));
    CHECK(std::string(rc.state()) == "policer_cap");
  }
}

void ambiguous_shortfall_ends_pending_and_retained_cap_expires() {
  RateController rc(3'000'000, 250'000, 12'000'000);
  rc.on_rtt(78);
  for (int64_t now = 1'000'000; now <= 1'200'000; now += 100'000)
    rc.on_feedback(now, 1, .12, .12, true, 1'900'000, 3'000'000);
  CHECK(rc.rate() == 2'340'000 && rc.policer_probe_active());
  // This shortfall is neither severe nor proportional to the baseline, and
  // must not keep the provisional state alive beyond its two-second deadline.
  for (int64_t now = 1'250'000; now <= 3'200'000; now += 50'000) {
    rc.on_feedback(now, 1, .12, .12, true, 1'670'000, 2'200'000);
    CHECK(rc.rate() == 2'340'000 && rc.policer_cap() == 2'340'000);
    CHECK(rc.policer_probe_active() == (now < 3'200'000));
    CHECK(std::string(rc.state()) == "policer_cap");
  }
  // With no new ceiling evidence and no clean up-probes, the retained cap
  // lasts 45 seconds from pending expiry, then releases on a control tick.
  // Align 100 ms control ticks with that deadline rather than the 50 ms
  // feedback-only ticks, which intentionally do not update the rate.
  for (int64_t now = 3'300'000; now <= 48'200'000; now += 100'000) {
    const uint32_t sent = rc.rate();
    rc.on_feedback(now, 1, .10, .10, true, uint32_t(sent * .90), sent);
    CHECK(!rc.policer_probe_active());
    CHECK(rc.policer_cap() == (now < 48'200'000 ? 2'340'000u : 0u));
  }
  CHECK(rc.rate() > 2'340'000);
}

void moderate_loss_without_evidence_retains_cap_on_expiry() {
  RateController rc(3'000'000, 250'000, 12'000'000);
  rc.on_rtt(78);
  for (int64_t now = 1'000'000; now <= 1'200'000; now += 100'000)
    rc.on_feedback(now, 1, .12, .12, true, 1'900'000, 3'000'000);
  CHECK(rc.rate() == 2'340'000 && rc.policer_probe_active());

  for (int64_t now = 1'250'000; now <= 3'200'000; now += 50'000) {
    rc.on_feedback(now, 1, .10, .10, true, 1'670'000, 2'200'000);
    CHECK(rc.rate() != 3'000'000);
    if (now == 3'200'000) {
      CHECK(!rc.policer_probe_active());
      CHECK(rc.policer_cap() == 2'340'000);
    }
  }
  rc.on_feedback(3'250'000, 1, .10, .10, true, 1'670'000, 2'200'000);
  CHECK(!rc.policer_probe_active());
  CHECK(rc.policer_cap() == 2'340'000);
  rc.on_feedback(3'300'000, 1, .10, .10, true, 1'670'000, 2'200'000);
  CHECK(!rc.policer_probe_active());
  CHECK(rc.policer_cap() == 2'340'000);
  CHECK(!rc.policer_probe_active());
  CHECK(rc.policer_cap() == 2'340'000);
  rc.on_feedback(48'300'000, 1, 0, 0, true, 3'000'000, 3'000'000);
  CHECK(!rc.policer_probe_active());
  CHECK(rc.policer_cap() == 0);
}

void moderate_loss_draining_ends_pending_on_expiry() {
  RateController rc(3'000'000, 250'000, 12'000'000);
  rc.on_rtt(78);
  for (int64_t now = 1'000'000; now <= 1'200'000; now += 100'000)
    rc.on_feedback(now, 1, .12, .12, true, 1'900'000, 3'000'000);
  CHECK(rc.rate() == 2'340'000 && rc.policer_probe_active());

  for (int64_t now = 1'250'000; now <= 3'200'000; now += 50'000) {
    rc.on_feedback(now, 1, .10, .10, true, 1'670'000, 3'000'000);
    CHECK(rc.rate() != 3'000'000);
    if (now == 3'200'000) {
      CHECK(!rc.policer_probe_active());
      CHECK(rc.policer_cap() == 2'340'000);
    }
  }
  rc.on_feedback(3'250'000, 1, .10, .10, true, 1'670'000, 3'000'000);
  CHECK(!rc.policer_probe_active());
  CHECK(rc.policer_cap() == 2'340'000);
  rc.on_feedback(3'300'000, 1, .10, .10, true, 1'670'000, 3'000'000);
  CHECK(!rc.policer_probe_active());
  CHECK(rc.policer_cap() == 2'340'000);
  CHECK(!rc.policer_probe_active());
  CHECK(rc.policer_cap() == 2'340'000);
  rc.on_feedback(60'200'000, 1, 0, 0, true, 3'000'000, 3'000'000);
  CHECK(!rc.policer_probe_active());
  CHECK(rc.policer_cap() == 0);
}

void conflicting_ceiling_evidence_does_not_restore_pre_cut_rate() {
  RateController rc(3'000'000, 250'000, 12'000'000);
  rc.on_rtt(78);
  for (int64_t now : {1'000'000, 1'100'000, 1'200'000})
    rc.on_feedback(now, 1, .12, .12, true, 1'900'000, 3'000'000);
  CHECK(rc.rate() == 2'340'000 && rc.policer_probe_active());

  for (int64_t now = 1'250'000; now <= 3'200'000; now += 50'000) {
    rc.on_feedback(now, 1, .06, .06, true, 1'850'000, 2'550'000);
    CHECK(rc.rate() != 3'000'000);
    if (now == 3'200'000) {
      CHECK(!rc.policer_probe_active());
      CHECK(rc.policer_cap() == 2'340'000);
    }
  }
  rc.on_feedback(48'300'000, 1, 0, 0, true, 3'000'000, 3'000'000);
  CHECK(!rc.policer_probe_active());
  CHECK(rc.policer_cap() == 0);
}

void active_policer_up_probe_preserves_state_until_completion() {
  RateController rc(3'000'000, 250'000, 3'000'000);
  rc.on_rtt(78);
  rc.on_feedback(1'000'000, 1, 0, 0, true, 3'000'000, 3'000'000);
  rc.on_feedback(1'100'000, 1, .40, .40, true, 700'000, 3'000'000);
  rc.on_feedback(1'200'000, 1, .40, .40, true, 700'000, 3'000'000);
  CHECK(rc.rate() == 658'000 && rc.policer_probe_active());
  for (int64_t now = 1'250'000; now <= 3'750'000; now += 50'000) {
    const uint32_t sent = rc.rate();
    rc.on_feedback(now, 1, 0, 0, true, sent, sent);
    CHECK(rc.policer_probe_up() == (now == 3'750'000));
  }
  CHECK(!rc.policer_probe_active());
  CHECK(std::string(rc.state()) == "policer_probe_up");
  CHECK(rc.rate() > 658'000 && rc.rate() <= 658'000 * 1.20);
  // A token bucket may run dry only at the very end of a clean probe.
  RateController late_loss = rc;
  for (int64_t now = 3'800'000; now <= 4'750'000; now += 50'000) {
    const double loss = now == 4'750'000 ? .11 : 0;
    const auto sent = late_loss.rate();
    late_loss.on_feedback(now, 1, loss, loss, true, uint32_t(sent * (1 - loss)), sent);
  }
  CHECK(!late_loss.policer_probe_up());
  CHECK(late_loss.rate() == 658'000 && late_loss.policer_cap() == 658'000);
  // Exercise ordinary recover, probe, effective-max and hold paths during
  // the same one-second up-probe without allowing their labels to hide it.
  for (const std::string branch : {"recover", "probe", "max", "hold"}) {
    RateController probing = rc;
    if (branch == "recover" || branch == "probe") probing.cap_rate(rc.rate() / 2);
    const double loss = branch == "recover" ? 0 : branch == "hold" ? .06 : .04;
    for (int64_t now = 3'800'000; now < 4'750'000; now += 50'000) {
      const uint32_t before = probing.rate();
      const uint32_t delivered = branch == "hold" ? uint32_t(before * .70) : before;
      probing.on_feedback(now, 1, loss, loss, true, delivered, before);
      CHECK(probing.policer_probe_up());
      CHECK(std::string(probing.state()) == "policer_probe_up");
      if (now == 3'850'000) {
        if (branch == "recover" || branch == "probe") CHECK(probing.rate() > before);
        else CHECK(probing.rate() == before);
      }
    }
    // A non-clean sample prevents immediately chaining another up-probe.
    const uint32_t sent = probing.rate();
    probing.on_feedback(4'750'000, 1, .08, .08, true, sent, sent);
    CHECK(!probing.policer_probe_up());
    CHECK(std::string(probing.state()) != "policer_probe_up");
  }
}
}  // namespace

void app_limited_traffic_does_not_clear_policer_cap() {
  RateController rc(12'000'000, 250'000, 12'000'000);
  rc.on_rtt(83);
  // Latch policer_cap near ~1 Mbps using a real 1 Mbps token-bucket policer.
  for (int64_t now = 0; now <= 2'000'000; now += 50'000) {
    const uint32_t sent = rc.rate();
    const uint32_t delivered = std::min(sent, 1'000'000u);
    const double loss = sent > delivered ? 1.0 - double(delivered) / sent : 0.0;
    rc.on_feedback(now, 2, loss, loss, true, delivered, sent);
  }
  CHECK(rc.policer_cap() > 0 && rc.policer_cap() <= 1'500'000);

  // Feed 60 seconds of quiet/app-limited Douyin traffic (400-650 kbps) with 0% loss.
  // Blind up-probes must not clear policer_cap or jump back to 12 Mbps.
  for (int64_t now = 2'050'000; now <= 62'000'000; now += 50'000) {
    const uint32_t sent = 400'000u + uint32_t(((now / 50'000) % 6) * 50'000u);
    rc.on_feedback(now, 2, 0.0, 0.0, true, sent, sent);
    CHECK(rc.policer_cap() > 0);
    CHECK(rc.rate() <= 1'500'000);
  }

  // Once active traffic actually tests and succeeds above the cap, recovery still works.
  for (int64_t now = 62'050'000; now <= 70'000'000; now += 50'000) {
    const uint32_t sent = rc.rate();
    rc.on_feedback(now, 2, 0.0, 0.0, true, sent, sent);
  }
  CHECK(rc.policer_cap() == 0);
  CHECK(rc.rate() > 3'000'000);
}

void aligned_sent_payload_rate_avoids_overhead_distortion() {
  RateController rc(4'000'000, 250'000, 12'000'000);
  rc.on_rtt(60);
  // 250 ms window carrying 31,250 payload bytes == 1,000,000 bps.
  rc.on_sent_payload(0, 10'000);
  rc.on_sent_payload(125'000, 10'000);
  rc.on_sent_payload(250'000, 11'250);
  CHECK(rc.sent_payload_bps() == 1'000'000);

  // Calling on_feedback with sent_bps=0 uses the aligned payload rate, so ~15% random
  // loss with matching delivered payload bytes (850 kbps) does not latch a false cap.
  for (int64_t t = 300'000; t <= 1'000'000; t += 100'000)
    rc.on_feedback(t, 2, 0.15, 0.15, true, 850'000, 0);
  CHECK(rc.policer_cap() == 0);
  CHECK(rc.rate() >= 3'900'000);

  // Cumulative helper tracks UdpLink::payload_sent_bytes() deltas on 250 ms windows.
  rc.reset_sent_payload();
  CHECK(rc.sent_payload_bps() == 0);
  rc.observe_sent_payload_total(1'000'000, 50'000);
  rc.observe_sent_payload_total(1'250'000, 112'500);
  CHECK(rc.sent_payload_bps() == 2'000'000);
}

void payload_rate_policer_up_probe_recovers_while_idle_holds_cap() {
  // Latch policer_cap near ~6 Mbps on a 12 Mbps max link using payload-aligned send rates.
  RateController rc(12'000'000, 250'000, 12'000'000);
  rc.on_rtt(70);
  constexpr double kPayloadRatio = 1100.0 / 1206.0;
  uint64_t total_payload_bytes = 0;
  for (int64_t now = 0; now <= 2'000'000; now += 50'000) {
    const uint32_t wire_bps = rc.rate();
    const uint32_t payload_bps = uint32_t(double(wire_bps) * kPayloadRatio);
    total_payload_bytes += uint64_t(payload_bps) * 50'000 / 8'000'000;
    rc.observe_sent_payload_total(now, total_payload_bytes);
    const uint32_t delivered = std::min(payload_bps, uint32_t(6'000'000.0 * kPayloadRatio));
    const double loss = payload_bps > delivered ? 1.0 - double(delivered) / payload_bps : 0.0;
    rc.on_feedback(now, 2, loss, loss, true, delivered, 0);
  }
  const uint32_t latched_cap = rc.policer_cap();
  CHECK(latched_cap >= 4'500'000 && latched_cap <= 6'500'000);

  // Idle/app-limited payload traffic (~50% of cap) must NOT clear policer_cap.
  RateController idle = rc;
  uint64_t idle_bytes = total_payload_bytes;
  for (int64_t now = 2'050'000; now <= 10'000'000; now += 50'000) {
    const uint32_t payload_bps = uint32_t(double(latched_cap) * 0.50 * kPayloadRatio);
    idle_bytes += uint64_t(payload_bps) * 50'000 / 8'000'000;
    idle.observe_sent_payload_total(now, idle_bytes);
    idle.on_feedback(now, 2, 0.0, 0.0, true, payload_bps, 0);
    CHECK(idle.policer_cap() > 0);
    CHECK(idle.rate() <= latched_cap);
  }

  // Active clean traffic sending at the +20% probed wire rate (~91% payload) MUST pass
  // tested_above_prev_cap and release policer_cap instead of falsely reverting.
  for (int64_t now = 2'050'000; now <= 10'000'000; now += 50'000) {
    const uint32_t wire_bps = rc.rate();
    const uint32_t payload_bps = uint32_t(double(wire_bps) * kPayloadRatio);
    total_payload_bytes += uint64_t(payload_bps) * 50'000 / 8'000'000;
    rc.observe_sent_payload_total(now, total_payload_bytes);
    rc.on_feedback(now, 2, 0.0, 0.0, true, payload_bps, 0);
  }
  CHECK(rc.policer_cap() == 0);
  CHECK(rc.rate() > latched_cap * 1.25);
}

void inter_frame_10ms_feedback_slices_do_not_latch_false_policer_cap() {
  for (const double base_loss : {0.25, 0.38}) {
    RateController rc(12'000'000, 250'000, 12'000'000);
    rc.on_rtt(83);
    constexpr double kPayloadRatio = 1100.0 / 1206.0;
    uint64_t total_payload_bytes = 0;
    uint32_t delivered_slice_bytes = 0;
    uint32_t rng = base_loss > 0.30 ? 0x1234ABCDu : 0xCAFEBABEu;
    int64_t next_frame_us = 0;
    int64_t next_fb_us = 10'000;
    for (int64_t now = 0; now <= 10'000'000; now += 1'000) {
      if (now >= next_frame_us) {
        // 60 FPS frame bursts sized to the current rate target (~10.9 Mbps payload at 12 Mbps wire).
        const uint32_t frame_bytes = std::max<uint32_t>(1200, uint32_t(double(rc.rate()) * kPayloadRatio / (8.0 * 60.0)));
        total_payload_bytes += frame_bytes;
        const int shards = std::max(1, int(frame_bytes / 1100));
        const uint32_t shard_bytes = frame_bytes / uint32_t(shards);
        for (int s = 0; s < shards; ++s) {
          rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
          if (double(rng) / 4294967296.0 >= base_loss) delivered_slice_bytes += shard_bytes;
        }
        next_frame_us += 16'667;
      }
      if (now >= next_fb_us) {
        rc.observe_sent_payload_total(now, total_payload_bytes);
        const uint32_t deliv_bps = rc.observe_delivered_window(now, delivered_slice_bytes, 10);
        delivered_slice_bytes = 0;
        rc.on_feedback(now, 2, base_loss, base_loss, true, deliv_bps, 0);
        next_fb_us += 10'000;
      }
    }
    CHECK(rc.policer_cap() == 0);
    CHECK(rc.rate() >= 9'500'000);
  }
  // A genuine 800 kbps token-bucket policer must still converge quickly with 10 ms slices.
  {
    RateController rc(12'000'000, 250'000, 12'000'000);
    rc.on_rtt(83);
    constexpr double kPayloadRatio = 1100.0 / 1206.0;
    uint64_t total_payload_bytes = 0;
    uint32_t delivered_slice_bytes = 0;
    double token_bytes = 800'000.0 / 8.0 * 0.05;
    int64_t next_frame_us = 0;
    int64_t next_fb_us = 10'000;
    bool converged = false;
    for (int64_t now = 0; now <= 2'000'000; now += 1'000) {
      token_bytes = std::min(800'000.0 / 8.0 * 0.05, token_bytes + (800'000.0 / 8.0) * 0.001);
      if (now >= next_frame_us) {
        const uint32_t frame_bytes = uint32_t(double(rc.rate()) * kPayloadRatio / (8.0 * 60.0));
        total_payload_bytes += frame_bytes;
        const uint32_t pass_bytes = std::min(frame_bytes, uint32_t(token_bytes));
        token_bytes -= pass_bytes;
        delivered_slice_bytes += pass_bytes;
        next_frame_us += 16'667;
      }
      if (now >= next_fb_us) {
        rc.observe_sent_payload_total(now, total_payload_bytes);
        const uint32_t deliv_bps = rc.observe_delivered_window(now, delivered_slice_bytes, 10);
        const double sent_bps = double(rc.sent_payload_bps());
        const double loss = sent_bps > 0 ? std::max(0.0, 1.0 - double(deliv_bps) / sent_bps) : 0.0;
        delivered_slice_bytes = 0;
        rc.on_feedback(now, 2, loss, loss, true, deliv_bps, 0);
        if (now <= 1'500'000 && rc.rate() <= 950'000) converged = true;
        next_fb_us += 10'000;
      }
    }
    CHECK(converged);
  }
}

void deep_queue_tracks_delivery_before_rtt_settles() {
  for (int step_ms : {10, 50, 100}) {
    RateController rc(8'000'000, 250'000, 8'000'000);
    rc.on_rtt(80);
    uint64_t total = 0;
    for (int ms = step_ms; ms <= 900; ms += step_ms) {
      const int64_t now = ms * 1000;
      total += 900 * step_ms;
      rc.observe_sent_payload_total(now, total);
      // 800 kbps with an empty feedback interval between packets at 10 ms.
      const int bytes = ms <= 500 ? 900 * step_ms :
          step_ms == 10 ? (ms % 20 ? 0 : 2000) : 100 * step_ms;
      const auto delivered = rc.observe_delivered_window(now, bytes, step_ms);
      const int queue = std::max(0, ms - 600) * 9 / 10;
      rc.on_rtt(80 + queue);
      rc.on_feedback(now, queue, 0, 0, bytes > 0, delivered);
    }
    CHECK(rc.rate() >= 550'000 && rc.rate() < 800'000);
    CHECK(rc.policer_cap() == 0);
    const auto drain_rate = rc.rate();
    // Old packets keep arriving at link capacity while the sender has
    // already slowed down. The deep queue takes more than one RTT to empty.
    for (int ms = 1000; ms <= 2500; ms += 100) {
      const int64_t now = ms * 1000;
      const auto delivered = rc.observe_delivered_window(now, ms < 1400 ? 10000 : 8500, 100);
      const int queue = 480 - (ms - 1000) / 5;
      rc.on_rtt(80 + queue);
      rc.on_feedback(now, queue, 0, 0, true, delivered, drain_rate * 9 / 10);
      CHECK(rc.rate() == drain_rate);
    }
    // A second bandwidth drop must still trigger a new cut.
    // Allow a full 1.5 RTT periodic cut interval after the mixed window.
    for (int ms = 2600; ms <= 3300; ms += 100) {
      const int64_t now = ms * 1000;
      const auto delivered = rc.observe_delivered_window(now, 4000, 100);
      rc.on_feedback(now, 350, 0, 0, true, delivered, drain_rate);
    }
    CHECK(rc.rate() < 320'000);
  }
}

void isolated_queue_spike_does_not_collapse_delivery_target() {
  RateController rc(8'000'000, 250'000, 8'000'000);
  rc.on_rtt(80);
  for (int ms = 100; ms <= 600; ms += 100) {
    const int64_t now = ms * 1000;
    const auto delivered = rc.observe_delivered_window(now, 10000, 100);
    // A late feedback burst at a scene change skews the send/delivery ratio.
    rc.on_feedback(now, ms == 400 ? 350 : 0, 0, 0, true, delivered, 7'200'000);
  }
  CHECK(rc.rate() > 5'000'000);
}

void missing_feedback_backs_off_but_idle_heartbeats_do_not() {
  RateController high_floor(3'000'000, 2'000'000, 8'000'000);
  high_floor.on_rtt(500);
  high_floor.on_feedback(0, 0, 0, 0, false);
  CHECK(!high_floor.backoff_without_feedback(1'500'000));
  CHECK(high_floor.backoff_without_feedback(2'000'000));
  CHECK(high_floor.rate() == 2'000'000);
  RateController rc(8'000'000, 250'000, 8'000'000);
  CHECK(!rc.backoff_without_feedback(5'000'000));
  for (int i = 0; i < 10; ++i) {
    rc.on_feedback(i * 500'000, 0, 0, 0, false);
    CHECK(!rc.backoff_without_feedback(i * 500'000 + 499'999));
  }
  CHECK(rc.backoff_without_feedback(5'500'000));
  CHECK(rc.rate() == 4'000'000);
  CHECK(!rc.backoff_without_feedback(5'600'000));
  CHECK(rc.backoff_without_feedback(6'500'000));
  CHECK(rc.backoff_without_feedback(7'500'000));
  CHECK(!rc.backoff_without_feedback(8'500'000));
  CHECK(rc.rate() == 1'000'000);
  for (int i = 0; i < 20; ++i) rc.on_feedback(9'000'000 + i * 100'000, 0, 0);
  CHECK(rc.rate() > 1'000'000);
  rc.reset_sent_payload();
  CHECK(!rc.backoff_without_feedback(15'000'000));
}

void provisional_cap_corrects_mixed_delivery_window() {
  RateController rc(8'000'000, 250'000, 8'000'000);
  for (int ms = 100; ms <= 900; ms += 100) {
    const bool initial = ms <= 200;
    auto delivered = rc.observe_delivered_window(ms * 1000, initial ? 14000 : 10500, 100);
    rc.on_feedback(ms * 1000, 2, 0.5, initial ? 0.70 : 0.16, true, delivered,
                   initial ? 4'000'000 : 1'000'000);
    if (ms == 200) CHECK(rc.rate() > 1'000'000);
  }
  CHECK(rc.rate() >= 750'000 && rc.rate() < 840'000);
}

int main() {
  provisional_cap_corrects_mixed_delivery_window();
  missing_feedback_backs_off_but_idle_heartbeats_do_not();
  deep_queue_tracks_delivery_before_rtt_settles();
  isolated_queue_spike_does_not_collapse_delivery_target();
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
  severe_delivery_bottleneck_never_restores_probe_rate();
  video_burst_then_idle_heartbeats();
  recovered_queue_does_not_compound_cuts();
  policer_rollercoaster_metrics();
  rollercoaster_drain_does_not_restore_probe_rate();
  random_loss_15pct_with_delivery_feedback();
  random_loss_15pct_with_jitter_spikes();
  sustained_random_loss_with_delivery_does_not_latch_a_cap();
  low_jitter_loss_matrix();
  delivery_window_dips_do_not_deep_cut_moderate_random_loss();
  random_loss_with_wire_overhead_rejects_the_cap();
  clean_feedback_after_pending_deadline_keeps_the_cut();
  zero_delivery_confirms_the_cap_at_pending_expiry();
  zero_delivery_severe_policer_cuts_fast_and_settles();
  zero_delivery_probe_rejects_random_loss_and_honors_cooldown();
  delivery_cuts_at_the_floor_do_not_extend_pending();
  confirmed_cap_expires_despite_persistent_random_loss();
  pending_cap_releases_to_normal_queue_control();
  pending_cap_requires_consecutive_clean_feedback();
  moderate_loss_policer_reaches_ceiling_without_stalling();
  sawtooth_policer_cuts_converge_and_survive_encoder_drain();
  blackout_returning_window_does_not_restore_pre_cut_rate();
  ambiguous_shortfall_ends_pending_and_retained_cap_expires();
  moderate_loss_without_evidence_retains_cap_on_expiry();
  moderate_loss_draining_ends_pending_on_expiry();
  conflicting_ceiling_evidence_does_not_restore_pre_cut_rate();
  active_policer_up_probe_preserves_state_until_completion();
  app_limited_traffic_does_not_clear_policer_cap();
  aligned_sent_payload_rate_avoids_overhead_distortion();
  payload_rate_policer_up_probe_recovers_while_idle_holds_cap();
  inter_frame_10ms_feedback_slices_do_not_latch_false_policer_cap();
  std::puts("rdpt_rate_tests passed");
}
