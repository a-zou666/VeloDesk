// RDPT unit tests and a deterministic weak-network comparison (tests/rdpt_tests.cpp).
#ifdef _WIN32
#include "rdpplus/rdpt/udp_link.hpp"  // winsock2 before any windows.h
#include <mutex>
#include <thread>
#endif
#include "rdpplus/rdpt/control.hpp"
#include "rdpplus/rdpt/relay.hpp"
#include "rdpplus/rdpt/envelope.hpp"
#include "rdpplus/rdpt/rate.hpp"
#include "rdpplus/rdpt/stun.hpp"
#include "rdpplus/rdpt/gf256.hpp"
#include "rdpplus/rdpt/rs.hpp"
#include "rdpplus/rdpt/wire.hpp"
#include "rdpplus/rdpt/sender.hpp"
#include "rdpplus/rdpt/receiver.hpp"
#include <cstdio>
#include <cstdlib>
#include <map>
#include <queue>
#include <string>
#define CHECK(value) do { if (!(value)) { std::fprintf(stderr, "Failed %s:%d: %s\n", __FILE__, __LINE__, #value); std::exit(1); } } while (0)
using namespace rdpplus::rdpt;
#ifdef _WIN32
#include "rdpt_test_relay.hpp"
#endif

namespace {
struct Rng {
  uint64_t s;
  uint64_t next() { uint64_t z = (s += 0x9E3779B97F4A7C15ull); z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull; z = (z ^ (z >> 27)) * 0x94D049BB133111EBull; return z ^ (z >> 31); }
  double unit() { return double(next() >> 11) / double(1ull << 53); }
  int range(int lo, int hi) { return lo + int(next() % uint64_t(hi - lo + 1)); }
  double gauss(double mean, double sd) { double u = unit(), v = unit(); if (u < 1e-12) u = 1e-12; return mean + sd * std::sqrt(-2 * std::log(u)) * std::cos(6.283185307179586 * v); }
};
std::string hex(const std::vector<uint8_t>& v) { static const char* d = "0123456789abcdef"; std::string s; for (auto b : v) { s += d[b >> 4]; s += d[b & 15]; } return s; }
std::vector<uint8_t> unhex(const std::string& s) { std::vector<uint8_t> v; for (size_t i = 0; i + 1 < s.size(); i += 2) v.push_back(uint8_t(std::stoi(s.substr(i, 2), nullptr, 16))); return v; }

void vectors() {
  // Shared with apps/android RdptVectorsTest: the two implementations must agree byte for byte.
  CHECK(gf_mul(0x53, 0xCA) == 0x8F);
  CHECK(gf_inv(0x53) == 0x8C);
  CHECK(gf_mul(0x53, gf_inv(0x53)) == 1);
  CHECK(cauchy(5, 0, 0) == 167 && cauchy(5, 2, 4) == 244);
  std::vector<std::vector<uint8_t>> data;
  for (int i = 0; i < 5; ++i) { std::vector<uint8_t> d; for (int t = 0; t < 8; ++t) d.push_back(uint8_t((i * 31 + t * 7 + 3) & 0xFF)); data.push_back(d); }
  std::vector<const uint8_t*> ptrs;
  for (auto& d : data) ptrs.push_back(d.data());
  const char* expected[] = {"06ba7bba45b06e0b", "3436652de1f63b56", "0f1c829df4306317"};
  std::vector<std::vector<uint8_t>> parity;
  for (int j = 0; j < 3; ++j) { std::vector<uint8_t> p(8); encode_parity(ptrs, 8, 5 + j, p.data()); CHECK(hex(p) == expected[j]); parity.push_back(p); }
  ShardHeader h;
  h.session = 0x01020304; h.seq = 7; h.frame = 42; h.size = 5000; h.capture_ms = 123456; h.block = 0; h.blocks = 1; h.k = 5; h.index = 6; h.flags = 1; h.len = 8;
  auto wire = encode_shard(h, parity[1].data());
  CHECK(hex(wire) == "5254010104030201070000002a0000008813000040e2010000010506010008003436652de1f63b56");
  auto back = decode_shard(wire.data(), wire.size());
  CHECK(back && back->frame == 42 && back->size == 5000 && back->index == 6 && back->key() && back->len == 8);
  wire.pop_back();
  CHECK(!decode_shard(wire.data(), wire.size()));
  Feedback fb;
  fb.session = 0x01020304; fb.seq = 9; fb.received = 100; fb.lost = 3; fb.runs = 2; fb.key_request = true; fb.nacks = {{42, 0, 3}, {43, whole_frame, 0}};
  auto fw = encode_feedback(fb);
  CHECK(hex(fw) == "525401020403020109000000640000000300000002000000010200002a000000000300002b000000ff000000");
  auto fd = decode_feedback(fw.data(), fw.size());
  CHECK(fd && fd->key_request && fd->nacks.size() == 2 && fd->nacks[1].block == whole_frame && fd->received == 100);
  struct L { uint32_t size; uint16_t len; std::vector<uint8_t> ks; };
  for (const L& c : {L{1, 1, {1}}, L{200, 200, {1}}, L{1100, 1100, {1}}, L{1101, 551, {2}}, L{5000, 1000, {5}}, L{70400, 1100, {64}}, L{70401, 1084, {33, 32}}, L{150000, 1095, {46, 46, 45}}}) {
    auto l = layout(c.size);
    CHECK(l && l->shard_len == c.len && l->ks == c.ks);
  }
  CHECK(!layout(0));
}

void erasure() {
  Rng rng{1};
  for (int trial = 0; trial < 300; ++trial) {
    const int k = rng.range(1, 64), m = rng.range(0, 40);
    const size_t len = size_t(rng.range(1, 64));
    std::vector<std::vector<uint8_t>> shards(size_t(k + m), std::vector<uint8_t>(len));
    std::vector<const uint8_t*> data;
    for (int i = 0; i < k; ++i) { for (auto& b : shards[size_t(i)]) b = uint8_t(rng.next()); data.push_back(shards[size_t(i)].data()); }
    for (int j = 0; j < m; ++j) encode_parity(data, len, k + j, shards[size_t(k + j)].data());
    // Keep exactly k random shards.
    std::vector<int> order(size_t(k + m));
    for (int i = 0; i < k + m; ++i) order[size_t(i)] = i;
    for (int i = k + m - 1; i > 0; --i) std::swap(order[size_t(i)], order[size_t(rng.range(0, i))]);
    std::vector<const uint8_t*> got(max_shards, nullptr);
    for (int i = 0; i < k; ++i) got[size_t(order[size_t(i)])] = shards[size_t(order[size_t(i)])].data();
    std::vector<std::vector<uint8_t>> out;
    CHECK(recover(k, len, got, out));
    for (int i = 0; i < k; ++i) CHECK(out[size_t(i)] == shards[size_t(i)]);
    if (k > 1) { got[size_t(order[0])] = nullptr; CHECK(!recover(k, len, got, out)); }
  }
}

void loss_window() {
  LossWindow w;
  for (uint32_t s = 100; s < 400; ++s) if (s != 150 && s != 151 && s != 300) w.add(s == 200 ? 201 : s == 201 ? 200 : s);  // reordered pair, a burst of 2, one loss
  auto c = w.take();
  CHECK(c.lost == 3 && c.runs == 2 && c.received + c.lost == 400 - 100 - LossWindow::reorder);
}

struct Mode { const char* name; SenderConfig cfg; };
struct Result { double on_time, overhead, worst_stall_ms; uint64_t frames, corrupt; };

// Gilbert-Elliott channel: average loss `loss`, mean burst `burst` packets.
struct Channel {
  Rng rng; double p_bg, p_gb; bool bad = false;
  Channel(uint64_t seed, double loss, double burst) : rng{seed}, p_bg(1 / burst), p_gb(loss > 0 ? loss * (1 / burst) / (1 - loss) : 0) {}
  bool lose() { if (bad) { if (rng.unit() < p_bg) bad = false; } else if (rng.unit() < p_gb) bad = true; return bad; }
};

struct SimEncoderRef {
  int short_refs = 4;  // maxNumRefFrames(6) - ltrNumFrames(2)
  uint32_t last_key = 0;
  std::array<uint32_t, 2> ltr_fids{UINT32_MAX, UINT32_MAX};
  int since_ltr = 0;
  void on_encode(uint32_t fid, bool key, uint32_t acked, bool has_ack) {
    if (key) { last_key = fid; ltr_fids = {UINT32_MAX, UINT32_MAX}; since_ltr = 0; return; }
    if (ltr_fids[0] == UINT32_MAX || since_ltr >= 30) {
      int slot = ltr_fids[0] == UINT32_MAX ? 0 : (ltr_fids[1] == UINT32_MAX ? 1 : -1);
      if (slot < 0) {
        const bool c0 = has_ack && ltr_fids[0] <= acked;
        const bool c1 = has_ack && ltr_fids[1] <= acked;
        if (c0 && !c1) slot = 1;
        else if (!c0 && c1) slot = 0;
        else slot = ltr_fids[0] <= ltr_fids[1] ? 0 : 1;
      }
      ltr_fids[size_t(slot)] = fid;
      since_ltr = 0;
    } else {
      ++since_ltr;
    }
  }
  // 0 = fallback IDR needed, 1 = short-term DPB hit, 2 = LTR hit.
  // Purges any unreceived/poisoned LTR marked after `ack_frame`.
  int try_rfi(uint32_t cur_fid, uint32_t ack_frame) {
    for (uint32_t& ltr : ltr_fids) if (ltr != UINT32_MAX && ltr > ack_frame) ltr = UINT32_MAX;
    if (ack_frame < last_key) return 0;
    if (cur_fid > ack_frame && int(cur_fid - ack_frame) < short_refs) return 1;
    for (uint32_t ltr : ltr_fids) if (ltr != UINT32_MAX && ltr <= ack_frame) return 2;
    return 0;
  }
};

Result simulate(const Mode& mode, double loss, double burst, double rtt_ms, int seconds = 20, uint64_t seed = 7) {
  constexpr int fps = 60;
  constexpr double media_bps = 8e6, capacity_bps = 20e6;
  Rng rng{seed};
  Channel down(seed * 31 + 1, loss, burst), up(seed * 77 + 5, loss, burst);
  struct Event { int64_t t; uint64_t order; int kind; std::vector<uint8_t> bytes; uint32_t frame; };
  auto later = [](const Event& a, const Event& b) { return a.t != b.t ? a.t > b.t : a.order > b.order; };
  std::priority_queue<Event, std::vector<Event>, decltype(later)> q(later);
  uint64_t order = 0;
  auto push = [&](int64_t t, int kind, std::vector<uint8_t> bytes = {}, uint32_t frame = 0) { q.push({t, order++, kind, std::move(bytes), frame}); };
  enum { frame_event, packet_event, feedback_tick, feedback_event };
  Sender sender(0xABCD, mode.cfg);
  sender.set_rtt_ms(rtt_ms);
  Receiver receiver(0xABCD, true);
  receiver.set_rtt_ms(rtt_ms);
  const int64_t owd = int64_t(rtt_ms * 500);
  double link_free = 0;
  auto transmit = [&](int64_t t, std::vector<uint8_t> pkt) {
    const double start = std::max(double(t), link_free), dur = double(pkt.size() + 28) * 8e6 / capacity_bps;
    link_free = start + dur;
    if (!down.lose()) push(int64_t(start + dur) + owd + int64_t(rng.unit() * 1000), packet_event, std::move(pkt));
  };
  const int frames = seconds * fps;
  for (int f = 0; f < frames; ++f) push(int64_t(f) * 1000000 / fps, frame_event, {}, uint32_t(f));
  const int64_t end = int64_t(seconds) * 1000000 + 400000;
  for (int64_t t = 500; t < end; t += 10000) push(t, feedback_tick);
  std::map<uint32_t, std::vector<uint8_t>> originals;
  std::map<uint32_t, int64_t> delivered;
  uint64_t media = 0, corrupt = 0;
  bool key_pending = false, rfi_pending = false, has_ack = false;
  uint32_t pending_rfi_ack = 0, last_ack = 0;
  int64_t last_idr = INT64_MIN / 2;
  SimEncoderRef sim_enc;
  auto take = [&](int64_t t, std::vector<Frame> got) {
    for (auto& fr : got) {
      auto it = originals.find(fr.id);
      if (it == originals.end() || it->second != fr.data) ++corrupt;
      delivered[fr.id] = t;
      originals.erase(originals.begin(), originals.upper_bound(fr.id));
    }
  };
  while (!q.empty()) {
    Event e = q.top();
    q.pop();
    if (e.t > end) break;
    if (e.kind == frame_event) {
      if (sender.take_key_request()) key_pending = true;
      uint32_t ack = 0;
      if (sender.take_rfi_request(ack)) { rfi_pending = true; pending_rfi_ack = ack; }
      int rfi_mode = 0;
      bool want_key = e.frame == 0 || key_pending;
      bool rec = false;
      if (!want_key && rfi_pending) {
        rfi_pending = false;
        rfi_mode = sim_enc.try_rfi(e.frame, pending_rfi_ack);
        if (rfi_mode > 0) rec = true;
        else want_key = true;
      }
      const bool key = e.frame == 0 || (want_key && e.t - last_idr >= std::max<int64_t>(400000, int64_t(1500 * sender.rtt_ms())));
      if (key) { key_pending = false; rfi_pending = false; rec = false; last_idr = e.t; }
      sim_enc.on_encode(e.frame, key, last_ack, has_ack);
      const double avg = media_bps / 8 / fps;
      const double mult = key ? 5.0 : (rfi_mode == 2 ? 1.6 : 1.0);
      const int size = std::max(1500, int(rng.gauss(avg * mult, avg * (key ? 1.0 : 0.25))));
      std::vector<uint8_t> data(static_cast<size_t>(size));
      for (auto& b : data) b = uint8_t(rng.next());
      originals[e.frame] = data;
      media += uint64_t(size);
      for (auto& p : sender.on_frame(e.t, e.frame, std::move(data), key, rec)) transmit(e.t, std::move(p));
    } else if (e.kind == packet_event) {
      take(e.t, receiver.on_packet(e.t, e.bytes.data(), e.bytes.size()));
    } else if (e.kind == feedback_tick) {
      take(e.t, receiver.poll(e.t));
      auto fb = encode_feedback(receiver.feedback(e.t));
      if (!up.lose()) push(e.t + owd, feedback_event, std::move(fb));
    } else {
      auto fb = decode_feedback(e.bytes.data(), e.bytes.size());
      CHECK(fb);
      if (fb->has_ack) { last_ack = fb->ack_frame; has_ack = true; }
      for (auto& p : sender.on_feedback(e.t, *fb)) transmit(e.t, std::move(p));
    }
  }
  int on_time = 0, run = 0, worst = 0;
  for (int f = 0; f < frames; ++f) {
    auto it = delivered.find(uint32_t(f));
    const bool ok = it != delivered.end() && it->second - int64_t(f) * 1000000 / fps <= 100000;
    on_time += ok;
    run = ok ? 0 : run + 1;
    worst = std::max(worst, run);
  }
  return {double(on_time) / frames, double(sender.sent_bytes()) / double(media) - 1, worst * 1000.0 / fps, uint64_t(frames), corrupt};
}

void weak_network(const char* report_path) {
  FILE* report = report_path ? std::fopen(report_path, "w") : nullptr;
  SenderConfig nack;  nack.fec = false;
  SenderConfig fixed; fixed.fixed_rate = 0.2;
  const Mode modes[] = {{"nack_only", nack}, {"fixed_fec20", fixed}, {"rdpt", SenderConfig{}}};
  struct Case { double loss, burst, rtt; };
  const Case cases[] = {{0, 1, 40}, {0.01, 1.5, 40}, {0.03, 2, 70}, {0.05, 3, 70}, {0.10, 3, 70}, {0.10, 6, 70}, {0.20, 4, 70}, {0.05, 3, 120}};
  std::map<std::string, Result> r;
  for (const auto& c : cases)
    for (const auto& m : modes) {
      auto res = simulate(m, c.loss, c.burst, c.rtt);
      CHECK(res.corrupt == 0);  // every delivered frame is byte-identical to what was sent
      char key[64];
      std::snprintf(key, sizeof key, "%s/%.2f/%.0f/%.0f", m.name, c.loss, c.burst, c.rtt);
      r[key] = res;
      char line[256];
      std::snprintf(line, sizeof line, "RDPT_SIM loss=%.0f%% burst=%.1f rtt=%.0fms mode=%-11s on_time=%5.1f%% overhead=%5.1f%% worst_stall=%.0fms\n",
                    c.loss * 100, c.burst, c.rtt, m.name, res.on_time * 100, res.overhead * 100, res.worst_stall_ms);
      std::fputs(line, stdout);
      if (report) std::fputs(line, report);
    }
  if (report) std::fclose(report);
  // A clean link costs nothing extra: no parity is sent without loss.
  CHECK(r["rdpt/0.00/1/40"].on_time == 1.0);
  CHECK(r["rdpt/0.00/1/40"].overhead < r["nack_only/0.00/1/40"].overhead + 0.005);
  // Lossy cross-carrier and congested-cell cases: clearly ahead of NACK-only and of fixed FEC.
  for (const char* c : {"0.05/3/70", "0.10/3/70", "0.20/4/70", "0.05/3/120"}) {
    CHECK(r[std::string("rdpt/") + c].on_time >= r[std::string("nack_only/") + c].on_time + 0.25);
    CHECK(r[std::string("rdpt/") + c].on_time >= r[std::string("fixed_fec20/") + c].on_time);
  }
}

void control_messages() {
  Offer o;
  for (int i = 0; i < 32; ++i) o.key[size_t(i)] = uint8_t(i);
  o.session = 77;
  o.candidates = {{"192.168.1.20", 50000}, {"2001:db8::5", 50001}};
  const auto text = encode_offer(o);
  CHECK(control_kind(text) == "rdpt-offer");
  auto back = decode_offer(text);
  CHECK(back && back->session == 77 && back->key == o.key && back->candidates == o.candidates);
  CHECK(!decode_offer("rdpt-offer 1\nkey 00\nsession 1\ncand 1.2.3.4 5\n"));
  CHECK(!decode_offer(text.substr(0, text.find("cand"))));
  CHECK(!decode_offer("rdpt-offer 1\nkey " + std::string(64, 'a') + "\nsession 0\ncand 1.2.3.4 5\n"));
  CHECK(!parse_candidate("1.2.3.4 70000") && !parse_candidate("evil;host 5") && !parse_candidate("1.2.3.4 5 6"));
  auto answer = decode_answer(encode_answer({{"10.0.0.2", 4000}}));
  CHECK(answer && answer->size() == 1 && (*answer)[0].port == 4000);
  CHECK(!decode_answer("rdpt-answer 1\n"));
  // Relay lines: optional, ignored by older peers, and an answer may then carry no candidate.
  Offer r = o;
  r.relay = true;
  for (int i = 0; i < 16; ++i) r.relay_token[size_t(i)] = uint8_t(0xA0 + i);
  r.relays = {{"203.0.113.10", 3478}, {"2001:db8::7", 3478}, {"9.9.9.9", 1}};
  Offer rfi_o = o; rfi_o.rfi = true;
  const auto rfi_offer = encode_offer(rfi_o);
  auto rfi_back = decode_offer(rfi_offer);
  CHECK(rfi_back && rfi_back->rfi && !decode_offer(text)->rfi);
  CHECK(answer_rfi(encode_answer({{"10.0.0.2", 4000}}, false, true)));
  CHECK(!answer_rfi(encode_answer({{"10.0.0.2", 4000}}, false, false)));
  const auto rt = encode_offer(r);
  CHECK(rt.find("relay a0a1a2a3a4a5a6a7a8a9aaabacadaeaf\nrcand 203.0.113.10 3478\nrcand 2001:db8::7 3478\n") != std::string::npos);
  CHECK(rt.find("9.9.9.9") == std::string::npos);
  auto rb = decode_offer(rt);
  CHECK(rb && rb->relay && rb->relay_token == r.relay_token && rb->relays.size() == 2 && rb->relays[1].ip == "2001:db8::7");
  CHECK(!decode_offer(text)->relay);
  CHECK(!decode_offer("rdpt-offer 1\nkey " + std::string(64, 'a') + "\nsession 3\nrelay 00\nrcand 1.2.3.4 5\n"));  // short token, no cand
  auto ro = decode_offer("rdpt-offer 1\nkey " + std::string(64, 'a') + "\nsession 3\nrelay " + std::string(32, 'b') + "\nrcand 1.2.3.4 5\n");
  CHECK(ro && ro->candidates.empty() && ro->relay);
  auto relay_only = encode_answer({}, true);
  CHECK(answer_relay(relay_only) && decode_answer(relay_only) && decode_answer(relay_only)->empty());
  CHECK(!answer_relay(encode_answer({{"10.0.0.2", 4000}})));
  const auto second = encode_second({{"2408:8000::9", 40000}, {"111.1.2.3", 40001}});
  CHECK(control_kind(second) == "rdpt-second" && second == "rdpt-second 1\ncand 2408:8000::9 40000\ncand 111.1.2.3 40001\n");
  auto sb = decode_second(second);
  CHECK(sb && sb->size() == 2 && (*sb)[1].port == 40001);
  CHECK(!decode_second("rdpt-second 1\n") && !decode_second("rdpt-offer 1\ncand 1.2.3.4 5\n"));
  CHECK(std::string(address_class("192.168.3.4")) == "lan4" && std::string(address_class("100.80.1.1")) == "cgnat4");
  CHECK(std::string(address_class("8.8.8.8")) == "wan4" && std::string(address_class("2408:8000::1")) == "ipv6");
  CHECK(control_kind("rdpt-stop silent") == "rdpt-stop");
  CHECK(control_kind("rdpt-strict") == "rdpt-strict");
  auto video = video_payload(1920, 1080, true, reinterpret_cast<const uint8_t*>("\0\0\0\1g"), 5);
  CHECK(hex(video) == "800738040100000000000001" "67");
  auto vh = decode_video_header(video.data(), video.size());
  CHECK(vh && vh->width == 1920 && vh->height == 1080 && vh->key);
  Feedback fb; fb.session = 1; fb.delay_ms = 0x1234;
  auto fw = encode_feedback(fb);
  CHECK(fw[26] == 0x34 && fw[27] == 0x12 && decode_feedback(fw.data(), fw.size())->delay_ms == 0x1234);
}

void envelope() {
  ReplayWindow w;
  CHECK(w.check(5)); w.accept(5);
  CHECK(!w.check(5) && w.check(4) && w.check(6));
  w.accept(4); CHECK(!w.check(4));
  w.accept(2000); CHECK(!w.check(900) && w.check(1999) && !w.check(2000));
  w.accept(1999); CHECK(!w.check(1999) && w.check(1500));
#ifdef _WIN32
  // Shared with apps/android RdptCryptoTest; generated with an independent AES-GCM implementation.
  std::array<uint8_t, 32> key{};
  for (int i = 0; i < 32; ++i) key[size_t(i)] = uint8_t(i);
  Aead aead(key);
  CHECK(aead.ok());
  auto ping = encode_ping(Type::ping, 0x01020304, 7, 0x0A0B0C0D);
  CHECK(hex(ping) == "5254010304030201070000000d0c0b0a");
  CHECK(hex(aead.seal(to_client, 5, ping.data(), ping.size())) == "d7010500000000000000d85a280cbfcb6dc9abdc45ae894be0a83f23faded715ff4fc9d5b2ae54ef5024");
  auto sealed = aead.seal(to_host, 0x1122334455ull, ping.data(), ping.size());
  CHECK(hex(sealed) == "d70255443322110000000f0693fa3c808f347bc9e7b0349079d6fde348db94bde55e4e9f76afc4728cd8");
  auto opened = aead.open(sealed.data(), sealed.size());
  CHECK(opened && *opened == ping);
  sealed[12] ^= 1; CHECK(!aead.open(sealed.data(), sealed.size()));
  sealed[12] ^= 1; sealed[1] = to_client; CHECK(!aead.open(sealed.data(), sealed.size()));  // the header is authenticated
#endif
}

void relay_wire() {
  const auto abc = sha1(reinterpret_cast<const uint8_t*>("abc"), 3);
  CHECK(hex(std::vector<uint8_t>(abc.begin(), abc.end())) == "a9993e364706816aba3e25717850c26c9cd0d89d");
  RelayToken t{};
  for (int i = 0; i < 16; ++i) t[size_t(i)] = uint8_t(i);
  // Shared with services/signal/rdpt_relay_test.go and apps/android RdptRelayTest.
  CHECK(hex(encode_relay_bind(relay_client, t, 0x0102030405060708ull, "1700000000:room123:client", "c2VjcmV0cGFzc3dvcmQ=")) ==
        "a5010102000102030405060708090a0b0c0d0e0f080706050403020119313730303030303030303a726f6f6d3132333a636c69656e74badb6422446b50bd186f74a81f6092ccfca12ba9");
  std::vector<uint8_t> bound = {0xA5, 1, 2, 1};
  bound.insert(bound.end(), t.begin(), t.end()); bound.push_back(1);
  auto r = decode_relay_reply(bound.data(), bound.size());
  CHECK(r && r->type == RelayType::bound && r->role == relay_host && r->token == t && r->value == 1);
  bound[2] = 1; CHECK(!decode_relay_reply(bound.data(), bound.size()));
}

void stun_parsing() {
  std::array<uint8_t, 12> txn{};
  for (int i = 0; i < 12; ++i) txn[size_t(i)] = uint8_t(i + 1);
  auto req = stun_request(txn);
  CHECK(req.size() == 20 && is_stun(req.data(), req.size()));
  auto v4 = unhex("010100182112a4420102030405060708090a0b0c802200056162636465000000002000080001f523ea12d547");
  auto m = stun_mapped(v4.data(), v4.size(), txn);
  CHECK(m && !m->v6 && m->port == 54321 && m->ip[0] == 203 && m->ip[1] == 0 && m->ip[2] == 113 && m->ip[3] == 5);
  auto v6 = unhex("010100182112a4420102030405060708090a0b0c002000140002f5230113a9fa0102030405060708090a0b0d");
  m = stun_mapped(v6.data(), v6.size(), txn);
  CHECK(m && m->v6 && m->port == 54321 && m->ip[0] == 0x20 && m->ip[1] == 0x01 && m->ip[15] == 1);
  auto other = txn; other[0] ^= 1;
  CHECK(!stun_mapped(v4.data(), v4.size(), other));
  auto s = stun_server_from_url("turn:relay.example.com:3478?transport=udp");
  CHECK(s && s->first == "relay.example.com" && s->second == 3478);
  CHECK(!stun_server_from_url("turn:relay.example.com:443?transport=tcp"));
  s = stun_server_from_url("turn:[2001:db8::1]:5349");
  CHECK(s && s->first == "2001:db8::1" && s->second == 5349);
  s = stun_server_from_url("stun:1.2.3.4");
  CHECK(s && s->second == 3478);
}

void desktop_mixed_traffic(const char* report_path) {
  constexpr int fps = 60, seconds = 15, frames = fps * seconds;
  constexpr double capacity_bps = 20e6, loss = 0.05, burst = 2.5, rtt_ms = 70.0;
  auto run = [&](const Mode& mode) {
    Rng rng{19};
    Channel down(503, loss, burst), up(709, loss, burst);
    struct Event { int64_t t; uint64_t order; int kind; std::vector<uint8_t> bytes; uint32_t frame; };
    auto later = [](const Event& a, const Event& b) { return a.t != b.t ? a.t > b.t : a.order > b.order; };
    std::priority_queue<Event, std::vector<Event>, decltype(later)> q(later);
    uint64_t order = 0;
    auto push = [&](int64_t t, int kind, std::vector<uint8_t> bytes = {}, uint32_t frame = 0) { q.push({t, order++, kind, std::move(bytes), frame}); };
    enum { frame_event, packet_event, feedback_tick, feedback_event };
    Sender sender(0xBEEF, mode.cfg);
    sender.set_rtt_ms(rtt_ms);
    Receiver receiver(0xBEEF, true);
    receiver.set_rtt_ms(rtt_ms);
    const int64_t owd = int64_t(rtt_ms * 500);
    double link_free = 0;
    auto transmit = [&](int64_t t, std::vector<uint8_t> pkt) {
      const double start = std::max(double(t), link_free), dur = double(pkt.size() + 28) * 8e6 / capacity_bps;
      link_free = start + dur;
      if (!down.lose()) push(int64_t(start + dur) + owd + int64_t(rng.unit() * 1000), packet_event, std::move(pkt));
    };
    for (int f = 0; f < frames; ++f) push(int64_t(f) * 1000000 / fps, frame_event, {}, uint32_t(f));
    const int64_t end = int64_t(seconds) * 1000000 + 400000;
    for (int64_t t = 500; t < end; t += 10000) push(t, feedback_tick);
    std::map<uint32_t, std::vector<uint8_t>> originals;
    std::map<uint32_t, int64_t> delivered;
    uint64_t media = 0, corrupt = 0;
    bool key_pending = false, rfi_pending = false, has_ack = false;
    uint32_t pending_ack = 0, last_ack = 0;
    int64_t last_idr = INT64_MIN / 2;
    SimEncoderRef sim_enc;
    auto take = [&](int64_t t, std::vector<Frame> got) {
      for (auto& fr : got) {
        auto it = originals.find(fr.id);
        if (it == originals.end() || it->second != fr.data) ++corrupt;
        delivered[fr.id] = t;
        originals.erase(originals.begin(), originals.upper_bound(fr.id));
      }
    };
    while (!q.empty()) {
      Event e = q.top(); q.pop();
      if (e.t > end) break;
      if (e.kind == frame_event) {
        if (sender.take_key_request()) key_pending = true;
        uint32_t ack = 0;
        if (sender.take_rfi_request(ack)) { rfi_pending = true; pending_ack = ack; }
        int rfi_mode = 0;
        bool want_key = e.frame == 0 || key_pending;
        bool rec = false;
        if (!want_key && rfi_pending) {
          rfi_pending = false;
          rfi_mode = sim_enc.try_rfi(e.frame, pending_ack);
          if (rfi_mode > 0) rec = true;
          else want_key = true;
        }
        const bool key = e.frame == 0 || (want_key && e.t - last_idr >= 400000);
        if (key) { key_pending = false; rfi_pending = false; rec = false; last_idr = e.t; }
        sim_enc.on_encode(e.frame, key, last_ack, has_ack);
        // 80% small 1-3 KB desktop cursor/UI updates, 20% 25-75 KB scroll/window redraws.
        const int base_size = key ? rng.range(45000, 75000) : (rng.range(0, 99) < 80 ? rng.range(1000, 3000) : rng.range(25000, 75000));
        const int size = (!key && rfi_mode == 2) ? int(base_size * 1.6) : base_size;
        std::vector<uint8_t> data(static_cast<size_t>(size));
        for (auto& b : data) b = uint8_t(rng.next());
        originals[e.frame] = data; media += uint64_t(size);
        for (auto& p : sender.on_frame(e.t, e.frame, std::move(data), key, rec)) transmit(e.t, std::move(p));
      } else if (e.kind == packet_event) {
        take(e.t, receiver.on_packet(e.t, e.bytes.data(), e.bytes.size()));
      } else if (e.kind == feedback_tick) {
        take(e.t, receiver.poll(e.t));
        auto fb = encode_feedback(receiver.feedback(e.t));
        if (!up.lose()) push(e.t + owd, feedback_event, std::move(fb));
      } else {
        auto fb = decode_feedback(e.bytes.data(), e.bytes.size());
        CHECK(fb);
        if (fb->has_ack) { last_ack = fb->ack_frame; has_ack = true; }
        for (auto& p : sender.on_feedback(e.t, *fb)) transmit(e.t, std::move(p));
      }
    }
    int on_time = 0, run_bad = 0, worst = 0;
    for (int f = 0; f < frames; ++f) {
      auto it = delivered.find(uint32_t(f));
      const bool ok = it != delivered.end() && it->second - int64_t(f) * 1000000 / fps <= 100000;
      on_time += ok; run_bad = ok ? 0 : run_bad + 1; worst = std::max(worst, run_bad);
    }
    return Result{double(on_time) / frames, double(sender.sent_bytes()) / double(media) - 1, worst * 1000.0 / fps, uint64_t(frames), corrupt};
  };
  SenderConfig nack; nack.fec = false;
  const Result r_nack = run({"nack_only", nack});
  const Result r_rdpt = run({"rdpt", SenderConfig{}});
  CHECK(r_nack.corrupt == 0 && r_rdpt.corrupt == 0);
  CHECK(r_rdpt.on_time > r_nack.on_time + 0.15 && r_rdpt.on_time >= 0.85);
  char line[256];
  std::snprintf(line, sizeof line, "RDPT_DESKTOP_SIM loss=5%% burst=2.5 rtt=70ms nack_on_time=%.1f%% rdpt_on_time=%.1f%% overhead=%.1f%% worst_stall=%.0fms\n",
                r_nack.on_time * 100, r_rdpt.on_time * 100, r_rdpt.overhead * 100, r_rdpt.worst_stall_ms);
  std::fputs(line, stdout);
  if (FILE* report = report_path ? std::fopen(report_path, "a") : nullptr) { std::fputs(line, report); std::fclose(report); }
}

void policer_closed_loop() {
  // True closed-loop test through LossEstimator + real 4 Mbps token-bucket policer (zero queue delay).
  auto run_bucket = [](double extra_random_loss, uint64_t seed) {
    Rng rng{seed};
    LossEstimator est;
    RateController rc(8000000, 500000, 20000000);
    rc.on_rtt(50);
    constexpr double cap_bps = 4000000.0;
    constexpr double bucket_bits = 400000.0;  // 100 ms burst tolerance
    constexpr double pkt_bits = 1200.0 * 8.0;
    double tokens = bucket_bits;
    for (int64_t t = 0; t < 30000000; t += 20000) {
      tokens = std::min(bucket_bits, tokens + cap_bps * 0.02);
      const int pkts = std::max(4, int(std::round(double(rc.rate()) * 0.02 / pkt_bits)));
      uint32_t got = 0, lost = 0, runs = 0;
      bool prev_lost = false;
      for (int i = 0; i < pkts; ++i) {
        bool drop = false;
        if (tokens >= pkt_bits) tokens -= pkt_bits;
        else drop = true;
        if (!drop && extra_random_loss > 0 && rng.unit() < extra_random_loss) drop = true;
        if (drop) { ++lost; if (!prev_lost) ++runs; prev_lost = true; }
        else { ++got; prev_lost = false; }
      }
      est.observe(t, got, lost, runs);
      rc.on_feedback(t, 1, est.loss(t), est.raw_loss(t));
    }
    return std::pair<uint32_t, uint32_t>{rc.policer_cap(), rc.rate()};
  };

  // 1) Pure 4 Mbps UDP token-bucket policer through LossEstimator.
  const auto [cap1, rate1] = run_bucket(0.0, 101);
  CHECK(cap1 > 0 && cap1 <= 4800000 && rate1 <= 4800000);

  // 2) 4 Mbps UDP policer + 2% random wireless loss through LossEstimator.
  const auto [cap2, rate2] = run_bucket(0.02, 202);
  CHECK(cap2 > 0 && cap2 <= 4800000 && rate2 <= 4800000);

  // 3) Pure 12% random wireless loss (no policer) through LossEstimator: Probe-Down must NOT cap bitrate.
  Rng rng{303};
  LossEstimator w_est;
  RateController wireless(8000000, 500000, 20000000);
  wireless.on_rtt(50);
  for (int64_t t = 0; t < 30000000; t += 20000) {
    const int pkts = std::max(8, int(std::round(double(wireless.rate()) * 0.02 / 9600.0)));
    uint32_t got = 0, lost = 0, runs = 0;
    bool prev_lost = false;
    for (int i = 0; i < pkts; ++i) {
      if (rng.unit() < 0.12) { ++lost; if (!prev_lost) ++runs; prev_lost = true; }
      else { ++got; prev_lost = false; }
    }
    w_est.observe(t, got, lost, runs);
    wireless.on_feedback(t, 1, w_est.loss(t), w_est.raw_loss(t));
  }
  CHECK(wireless.policer_cap() == 0 && wireless.rate() > 10000000);
}

void rfi_recovery_and_dual_loss() {
  Feedback fb;
  fb.session = 0x11223344; fb.seq = 12; fb.has_ack = true; fb.ref_invalid = true; fb.ack_frame = 42;
  auto enc = encode_feedback(fb);
  auto dec = decode_feedback(enc.data(), enc.size());
  CHECK(dec && dec->has_ack && dec->ref_invalid && dec->ack_frame == 42 && !dec->key_request);

  // Legacy receiver (`rfi_enabled = false`) emits exact legacy feedback byte length without 4-byte ack trailer.
  Receiver legacy(7, false);
  for (auto& p : Sender(7).on_frame(0, 0, std::vector<uint8_t>(1200, 0x11), true, false)) legacy.on_packet(1000, p.data(), p.size());
  auto lfb = legacy.feedback(5000);
  CHECK(!lfb.has_ack && !lfb.ref_invalid && encode_feedback(lfb).size() == feedback_header_size);

  // While waiting for key or recovery, incomplete P-frames must not generate NACKs and are fast-dropped.
  {
    Sender s7(7);
    Receiver rec7(7, true);
    for (auto& p : s7.on_frame(0, 0, std::vector<uint8_t>(2200, 0x11), true, false)) rec7.on_packet(1000, p.data(), p.size());
    s7.on_frame(16667, 1, std::vector<uint8_t>(2000, 0x22), false, false);
    for (auto& p : s7.on_frame(33333, 2, std::vector<uint8_t>(2000, 0x33), false, false)) rec7.on_packet(34000, p.data(), p.size());
    CHECK(rec7.poll(300000).empty());
    CHECK(rec7.recovery_needed());
    auto p3 = s7.on_frame(310000, 3, std::vector<uint8_t>(5000, 0x44), false, false);
    for (size_t i = 0; i + 1 < p3.size(); ++i) rec7.on_packet(311000, p3[i].data(), p3[i].size());
    CHECK(rec7.poll(311000).empty());
    auto fb_wait = rec7.feedback(320000);
    CHECK(fb_wait.ref_invalid && fb_wait.nacks.empty());
    auto rec_p = s7.on_frame(330000, 4, std::vector<uint8_t>(2200, 0x55), false, true);
    std::vector<Frame> out;
    for (auto& p : rec_p) for (auto& fr : rec7.on_packet(331000, p.data(), p.size())) out.push_back(std::move(fr));
    CHECK(out.size() == 1 && out[0].id == 4);
  }
  // Extreme loss (>50%) caps repair amplification and skips normal P-frame repairs.
  {
    Sender storm(7);
    storm.set_rtt_ms(40);
    auto k0 = storm.on_frame(0, 0, std::vector<uint8_t>(40000, 0xAA), true, false);
    auto p1 = storm.on_frame(16000, 1, std::vector<uint8_t>(40000, 0xBB), false, false);
    (void)k0; (void)p1;
    Feedback heavy;
    heavy.session = 7; heavy.received = 10; heavy.lost = 90; heavy.runs = 10;
    heavy.nacks = {{0, 0, 1}, {1, 0, 1}};
    auto rep = storm.on_feedback(200000, heavy);
    CHECK(!rep.empty() && rep.size() <= 20);  // key repaired with cap, P frame skipped at >50% loss
  }

  Sender sender(7);
  Receiver receiver(7, true);
  // Frame 0 (key) delivered.
  for (auto& p : sender.on_frame(0, 0, std::vector<uint8_t>(2500, 0xAA), true, false)) {
    receiver.on_packet(1000, p.data(), p.size());
  }
  // Frame 1 lost; frame 2 (normal P) arrives at 20 ms -> frame 1 times out at 300 ms -> RFI requested, no IDR needed yet.
  sender.on_frame(16667, 1, std::vector<uint8_t>(2000, 0xBB), false, false);
  for (auto& p : sender.on_frame(33333, 2, std::vector<uint8_t>(2000, 0xCC), false, false)) {
    receiver.on_packet(34000, p.data(), p.size());
  }
  CHECK(receiver.poll(300000).empty());
  auto fbr = receiver.feedback(300000);
  CHECK(fbr.ref_invalid && fbr.has_ack && fbr.ack_frame == 0 && !fbr.key_request);

  // Recovery P-frame (frame 3, recovery = true) restores delivery immediately without waiting for an IDR!
  std::vector<Frame> recovered_frames;
  for (auto& p : sender.on_frame(320000, 3, std::vector<uint8_t>(2200, 0xDD), false, true)) {
    for (auto& fr : receiver.on_packet(321000, p.data(), p.size())) recovered_frames.push_back(std::move(fr));
  }
  CHECK(recovered_frames.size() == 1 && recovered_frames[0].id == 3 && !recovered_frames[0].key);
  CHECK(!receiver.recovery_needed() && !receiver.key_needed());

  // Secondary path packets (`count_loss = false`) recover frames without touching primary LossWindow.
  Receiver dual(9);
  for (int i = 0; i < 40; ++i) {
    ShardHeader h; h.session = 9; h.seq = uint32_t(i); h.frame = uint32_t(i); h.size = 100; h.blocks = 1; h.k = 1; h.len = 100; h.flags = 1;
    std::vector<uint8_t> pay(100, 7);
    auto pkt = encode_shard(h, pay.data());
    dual.on_packet(1000 + i * 100, pkt.data(), pkt.size(), false);
  }
  auto df = dual.feedback(50000);
  CHECK(df.received == 0 && df.lost == 0);

  // LTR poisoning & short-term ref count regression:
  // 1) Poisoned LTR marked after lost frame (frame 110 > ack 100) must be cleared by try_rfi(112, 100).
  // 2) Short-term DPB cap is maxNumRefFrames(6) - ltrNumFrames(2) = 4, so after==4 falls back to LTR (2), not short-term (1).
  SimEncoderRef sim;
  sim.on_encode(0, true, 0, false);
  for (uint32_t fid = 1; fid <= 125; ++fid) {
    const uint32_t acked = fid <= 100 ? fid - 1 : 100;
    sim.on_encode(fid, false, acked, true);
  }
  // At fid=125 with ack=100, slot1 holds confirmed LTR 94 (<=100) while slot0 holds poisoned LTR 125 (>100).
  CHECK(sim.try_rfi(104, 100) == 2);  // after=4 >= short_refs(4): purges poisoned LTR 125 and uses good LTR 94
  for (uint32_t s : sim.ltr_fids) CHECK(s == UINT32_MAX || s <= 100);
  CHECK(sim.try_rfi(128, 125) == 1);  // after=3 < short_refs(4): short-term DPB hit
}

void rate_control() {
  // Random loss with an empty queue: FEC covers it, the rate keeps climbing.
  RateController a(4000000, 500000, 20000000);
  a.on_rtt(60);
  for (int64_t t = 0; t < 5000000; t += 20000) a.on_feedback(t, 2, 0.10);
  CHECK(a.rate() > 15000000 && a.cuts() == 0);
  // A growing queue is congestion: cut, then hold well below the start.
  RateController b(10000000, 500000, 20000000);
  b.on_rtt(60);
  for (int64_t t = 0; t < 3000000; t += 20000) b.on_feedback(t, 120, 0.0);
  CHECK(b.rate() < 4000000 && b.cuts() >= 3 && std::string(b.state()) != "probe");
  // Loss beyond what parity can cover also lowers it.
  RateController c(10000000, 500000, 20000000);
  for (int64_t t = 0; t < 3000000; t += 20000) c.on_feedback(t, 0, 0.4);
  CHECK(c.rate() < 6000000);
  // Never below the floor.
  for (int64_t t = 3000000; t < 30000000; t += 20000) b.on_feedback(t, 500, 0.0);
  CHECK(b.rate() == 500000);

  QueueDelay q;
  for (int64_t t = 0; t < 3000; t += 5) q.arrival(1000000 + t + (t % 17), uint32_t(t));
  CHECK(q.value() <= 2);
  for (int64_t t = 3000; t < 3600; t += 5) q.arrival(1000000 + t + 60, uint32_t(t));
  CHECK(q.value() >= 55 && q.value() <= 65);
  // Path switch (e.g. direct -> +50ms higher-RTT relay): reset prevents 60s of false queue cuts.
  q.reset();
  for (int64_t t = 4000; t < 6000; t += 5) q.arrival(1000000 + t + 50, uint32_t(t));
  CHECK(q.value() <= 5);
  b.on_path_change();
  const uint32_t before_path = b.rate();
  for (int64_t t = 30000000; t < 33000000; t += 20000) b.on_feedback(t, q.value(), 0.0, 0.0);
  CHECK(b.rate() >= before_path);
}

#ifdef _WIN32
// Real sockets on the loopback interface: probing, encryption, pacing, feedback and repair,
// with 5% of the host's datagrams dropped at the client in pairs.
void udp_loopback(const char* report_path) {
  std::array<uint8_t, 32> key{};
  for (int i = 0; i < 32; ++i) key[size_t(i)] = uint8_t(200 - i);
  std::mutex mutex;
  Sender sender(99);
  Receiver receiver(99);
  std::map<uint32_t, std::vector<uint8_t>> got;
  UdpLink host(key, to_client, to_host), client(key, to_host, to_client);
  CHECK(host.open([&](const uint8_t* p, size_t n) {
    auto fb = decode_feedback(p, n);
    if (!fb) return;
    std::vector<std::vector<uint8_t>> repairs;
    { std::lock_guard lock(mutex); sender.set_rtt_ms(std::max(1.0, host.rtt_ms())); repairs = sender.on_feedback(link_now_us(), *fb); }
    if (!repairs.empty()) host.queue(std::move(repairs), true);
  }));
  CHECK(client.open([&](const uint8_t* p, size_t n) {
    std::lock_guard lock(mutex);
    for (auto& f : receiver.on_packet(link_now_us(), p, n)) got[f.id] = std::move(f.data);
  }));
  client.simulate_loss(50, 2);
  host.set_remote(client.local_candidates(true));
  client.set_remote(host.local_candidates(true));
  for (int i = 0; i < 200 && !(host.locked() && client.locked()); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  CHECK(host.locked() && client.locked());
  host.set_pacing_bps(40000000);
  Rng rng{7};
  std::map<uint32_t, std::vector<uint8_t>> sent;
  const int frames = 150;
  int64_t next_feedback = 0;
  for (int f = 0; f < frames; ++f) {
    std::vector<uint8_t> data(size_t(f % 30 == 0 ? 60000 : rng.range(3000, 20000)));
    for (auto& b : data) b = uint8_t(rng.next());
    sent[uint32_t(f)] = data;
    std::vector<std::vector<uint8_t>> packets;
    { std::lock_guard lock(mutex); packets = sender.on_frame(link_now_us(), uint32_t(f), data, f % 30 == 0); }
    host.queue(std::move(packets));
    const int64_t until = link_now_us() + 16667;
    while (link_now_us() < until) {
      if (link_now_us() >= next_feedback) {
        Feedback fb;
        { std::lock_guard lock(mutex); for (auto& fr : receiver.poll(link_now_us())) got[fr.id] = std::move(fr.data); fb = receiver.feedback(link_now_us()); }
        client.send_now(encode_feedback(fb));
        next_feedback = link_now_us() + 10000;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(400));
  { std::lock_guard lock(mutex); for (auto& fr : receiver.poll(link_now_us())) got[fr.id] = std::move(fr.data); }
  int ok = 0, corrupt = 0;
  for (auto& [id, data] : got) { if (sent[id] == data) ++ok; else ++corrupt; }
  char line[256];
  std::snprintf(line, sizeof line, "RDPT_LOOPBACK real UDP 5%% loss (pairs) delivered=%d/%d corrupt=%d rtt_ms=%.3f received_packets=%llu repairs=%llu pongs=%llu\n", ok, frames, corrupt,
                host.rtt_ms(), (unsigned long long)client.received_packets(), (unsigned long long)sender.repair_shards(), (unsigned long long)host.pongs());
  std::fputs(line, stdout);
  if (FILE* report = report_path ? std::fopen(report_path, "a") : nullptr) { std::fputs(line, report); std::fclose(report); }
  CHECK(corrupt == 0);
  CHECK(ok >= frames * 9 / 10);
  CHECK(host.pongs() > 0 && host.rtt_ms() > 0 && host.rtt_ms() < 200);
  host.stop(); client.stop();
}
// Real sockets: (1) relay-only path, (2) direct path that dies and fails over to the warm relay
// within a second, then returns to direct once it answers again.
void udp_relay(const char* report_path) {
  std::array<uint8_t, 32> key{};
  for (int i = 0; i < 32; ++i) key[size_t(i)] = uint8_t(7 * i);
  RelayToken token{};
  for (int i = 0; i < 16; ++i) token[size_t(i)] = uint8_t(0x30 + i);
  TestRelay relay("pw");
  const std::vector<Candidate> relays = {{"127.0.0.1", relay.port()}};
  std::atomic<int> got{0};
  // Datagrams the client's handler sees from the host over the current path in ms milliseconds.
  auto stream = [&](UdpLink& from, int ms) {
    const int before = got.load();
    for (int t = 0; t < ms; t += 10) {
      Feedback fb; fb.session = 5;
      from.send_now(encode_feedback(fb));
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return got.load() - before;
  };
  char line[320];
  {
    UdpLink host(key, to_client, to_host), client(key, to_host, to_client);
    CHECK(host.open([](const uint8_t*, size_t) {}));
    CHECK(client.open([&](const uint8_t* p, size_t n) { if (decode_feedback(p, n)) ++got; }));
    host.set_relay(relays, token, relay_host, "u", "pw");
    client.set_relay(relays, token, relay_client, "u", "pw");
    host.set_remote({}); client.set_remote({});  // relay only
    for (int i = 0; i < 300 && !(host.locked() && client.locked() && host.relay_peer_bound()); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(host.locked() && client.locked() && host.relayed() && client.relayed());
    CHECK(host.path_kind() == "relay4" && host.relay_bound() && host.relay_peer_bound());
    const int n = stream(host, 300);
    std::snprintf(line, sizeof line, "RDPT_RELAY relay-only lock ok path=%s delivered=%d forwarded=%d binds=%d\n", host.path_kind().c_str(), n, relay.forwarded(), relay.binds());
    std::fputs(line, stdout);
    if (FILE* report = report_path ? std::fopen(report_path, "a") : nullptr) { std::fputs(line, report); std::fclose(report); }
    CHECK(n >= 20);
    host.stop(); client.stop();
  }
  {
    // A wrong password is never bound: the relay stays silent and the link gives up binding.
    UdpLink bad(key, to_client, to_host);
    CHECK(bad.open([](const uint8_t*, size_t) {}));
    bad.set_relay(relays, token, relay_host, "u", "wrong");
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK(!bad.relay_bound());
    bad.stop();
  }
  {
    UdpLink host(key, to_client, to_host), client(key, to_host, to_client);
    host.set_failback_timing_ms(800, 800);
    client.set_failback_timing_ms(800, 800);
    CHECK(host.open([](const uint8_t*, size_t) {}));
    CHECK(client.open([&](const uint8_t* p, size_t n) { if (decode_feedback(p, n)) ++got; }));
    RelayToken t2 = token; t2[0] ^= 0xFF;
    host.set_relay(relays, t2, relay_host, "u", "pw");
    client.set_relay(relays, t2, relay_client, "u", "pw");
    host.set_remote(client.local_candidates(true), 300); client.set_remote(host.local_candidates(true), 300);
    for (int i = 0; i < 300 && !(host.locked() && client.locked() && host.relay_peer_bound() && client.relay_peer_bound()); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    std::this_thread::sleep_for(std::chrono::milliseconds(400));  // past the probe window
    CHECK(host.locked() && !host.relayed() && !client.relayed() && host.path_kind() == "loopback");
    // Direct path dies both ways: both ends move to the relay after ~1.5 s, no renegotiation.
    host.block_direct(true); client.block_direct(true);
    const int64_t cut = link_now_us();
    int64_t moved = 0;
    while (link_now_us() - cut < 3500000) {
      Feedback fb; fb.session = 5;
      host.send_now(encode_feedback(fb)); client.send_now(encode_feedback(fb));
      if (host.relayed() && client.relayed()) { moved = link_now_us() - cut; break; }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(moved > 0);
    const int after = stream(host, 300);
    // Direct comes back: stays on relay during cooldown, then returns after steady answers.
    host.block_direct(false); client.block_direct(false);
    const int64_t back_at = link_now_us();
    int64_t back = 0;
    bool stayed_during_cooldown = true;
    while (link_now_us() - back_at < 6000000) {
      Feedback fb; fb.session = 5;
      host.send_now(encode_feedback(fb)); client.send_now(encode_feedback(fb));
      const int64_t elapsed = link_now_us() - back_at;
      if (elapsed < 600000 && (!host.relayed() || !client.relayed())) stayed_during_cooldown = false;
      if (!host.relayed() && !client.relayed()) { back = elapsed; break; }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::snprintf(line, sizeof line, "RDPT_FAILOVER direct->relay_ms=%lld delivered_on_relay=%d relay->direct_ms=%lld path_changes=%u/%u\n",
                  (long long)(moved / 1000), after, (long long)(back / 1000), host.path_changes(), client.path_changes());
    std::fputs(line, stdout);
    if (FILE* report = report_path ? std::fopen(report_path, "a") : nullptr) { std::fputs(line, report); std::fclose(report); }
    CHECK(moved >= 1200000 && moved < 2500000);
    CHECK(after >= 20);
    CHECK(stayed_during_cooldown);
    CHECK(back >= 750000);
    // Relay dies under a long failback cooldown: both ends must escape to direct promptly.
    host.set_failback_timing_ms(600000, 600000);
    client.set_failback_timing_ms(600000, 600000);
    host.block_direct(true); client.block_direct(true);
    const int64_t cut2 = link_now_us();
    while (link_now_us() - cut2 < 3500000 && !(host.relayed() && client.relayed())) {
      Feedback fb; fb.session = 5;
      host.send_now(encode_feedback(fb)); client.send_now(encode_feedback(fb));
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(host.relayed() && client.relayed());
    host.block_direct(false); client.block_direct(false);
    host.block_relay(true); client.block_relay(true);
    const int64_t escape_at = link_now_us();
    int64_t escape_ms = 0;
    while (link_now_us() - escape_at < 3500000) {
      Feedback fb; fb.session = 5;
      host.send_now(encode_feedback(fb)); client.send_now(encode_feedback(fb));
      if (!host.relayed() && !client.relayed()) { escape_ms = (link_now_us() - escape_at) / 1000; break; }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(escape_ms > 0 && escape_ms < 3500);
    // Degraded relay under a long failback cooldown: escapes back to direct even while relay keeps answering.
    host.block_relay(false); client.block_relay(false);
    host.block_direct(true); client.block_direct(true);
    const int64_t cut3 = link_now_us();
    while (link_now_us() - cut3 < 3500000 && !(host.relayed() && client.relayed())) {
      Feedback fb; fb.session = 5;
      host.send_now(encode_feedback(fb)); client.send_now(encode_feedback(fb));
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(host.relayed() && client.relayed());
    host.block_direct(false); client.block_direct(false);
    host.set_relay_degraded(true); client.set_relay_degraded(true);
    const int64_t deg_at = link_now_us();
    int64_t deg_ms = 0;
    while (link_now_us() - deg_at < 3500000) {
      Feedback fb; fb.session = 5;
      host.send_now(encode_feedback(fb)); client.send_now(encode_feedback(fb));
      if (!host.relayed() && !client.relayed()) { deg_ms = (link_now_us() - deg_at) / 1000; break; }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(deg_ms > 0 && deg_ms < 3500);
    host.stop(); client.stop();
  }
  {
    // Asymmetric outages and shard blackhole: fresh pair where host follows client FEEDBACK.
    UdpLink host(key, to_client, to_host), client(key, to_host, to_client);
    host.set_failback_timing_ms(200, 200);
    client.set_failback_timing_ms(200, 200);
    CHECK(host.open([](const uint8_t*, size_t) {}));
    CHECK(client.open([&](const uint8_t* p, size_t n) { if (decode_feedback(p, n)) ++got; }));
    RelayToken t3 = token; t3[0] ^= 0x55;
    host.set_relay(relays, t3, relay_host, "u", "pw");
    client.set_relay(relays, t3, relay_client, "u", "pw");
    host.set_remote(client.local_candidates(true), 300); client.set_remote(host.local_candidates(true), 300);
    for (int i = 0; i < 300 && !(host.locked() && client.locked() && host.relay_peer_bound() && client.relay_peer_bound()); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    std::this_thread::sleep_for(std::chrono::milliseconds(400));
    CHECK(host.locked() && !host.relayed() && !client.relayed());

    // A) Asymmetric downlink dead: client drops direct, host keeps receiving client's direct side-pings.
    // Host must follow client's FEEDBACK onto relay4 instead of staying pinned to direct by pings.
    client.block_direct(true);
    const int64_t asym_down = link_now_us();
    int64_t asym_down_ms = 0;
    while (link_now_us() - asym_down < 4000000) {
      Feedback fb; fb.session = 5;
      client.send_now(encode_feedback(fb));
      if (host.relayed() && client.relayed()) { asym_down_ms = (link_now_us() - asym_down) / 1000; break; }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(asym_down_ms > 0 && asym_down_ms < 3500);
    CHECK(stream(host, 200) >= 10);

    // Return to direct before B).
    client.block_direct(false);
    for (int i = 0; i < 200 && (host.relayed() || client.relayed()); ++i) {
      Feedback fb; fb.session = 5;
      client.send_now(encode_feedback(fb));
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(!host.relayed() && !client.relayed());

    // B) Asymmetric uplink dead: host drops direct (so client gets no PONGs on direct), while host keeps
    // sending Feedback packets to client over direct. Client must detect missing PONGs (>2.5s) and switch.
    const uint64_t pongs_before = client.pongs();
    for (int i = 0; i < 100 && client.pongs() == pongs_before; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(client.pongs() > pongs_before);
    host.block_direct(true);
    const int64_t asym_up = link_now_us();
    int64_t asym_up_ms = 0;
    while (link_now_us() - asym_up < 5500000) {
      Feedback fb; fb.session = 5;
      host.send_now(encode_feedback(fb));
      client.send_now(encode_feedback(fb));
      if (host.relayed() && client.relayed()) { asym_up_ms = (link_now_us() - asym_up) / 1000; break; }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(asym_up_ms > 0 && asym_up_ms < 5000);

    // Return to direct before C).
    host.block_direct(false);
    for (int i = 0; i < 300 && (host.relayed() || client.relayed()); ++i) {
      Feedback fb; fb.session = 5;
      client.send_now(encode_feedback(fb));
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(!host.relayed() && !client.relayed());

    // C) Shard blackhole: PING/PONG keeps working on direct, but shards stop arriving.
    {
      ShardHeader sh; sh.session = 5; sh.seq = 1; sh.frame = 0; sh.size = 10; sh.blocks = 1; sh.k = 1; sh.len = 10;
      std::vector<uint8_t> pay(10, 0x42);
      host.queue({encode_shard(sh, pay.data())});
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const int64_t blackhole = link_now_us();
    int64_t blackhole_ms = 0;
    while (link_now_us() - blackhole < 4000000) {
      Feedback fb; fb.session = 5;
      client.send_now(encode_feedback(fb));
      if (host.relayed() && client.relayed()) { blackhole_ms = (link_now_us() - blackhole) / 1000; break; }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(blackhole_ms > 0 && blackhole_ms < 3500);
    host.stop(); client.stop();
  }
}
// Client with two networks (Wi-Fi + cellular): key frames and repairs go over both, ordinary
// shards over the main one; when the main network dies the host moves to the second in < 1.2 s.
void udp_dual(const char* report_path) {
  std::array<uint8_t, 32> key{};
  for (int i = 0; i < 32; ++i) key[size_t(i)] = uint8_t(11 * i + 3);
  std::atomic<int> got_a{0}, got_b{0};
  UdpLink host(key, to_client, to_host), wifi(key, to_host, to_client), cell(key, to_host_alt, to_client);
  CHECK(host.open([](const uint8_t*, size_t) {}));
  CHECK(wifi.open([&](const uint8_t* p, size_t n) { if (decode_feedback(p, n)) ++got_a; }));
  CHECK(cell.open([&](const uint8_t* p, size_t n) { if (decode_feedback(p, n)) ++got_b; }));
  host.set_remote(wifi.local_candidates(true), 300);
  wifi.set_remote(host.local_candidates(true));
  cell.set_remote(host.local_candidates(true));
  for (int i = 0; i < 300 && !(host.locked() && wifi.locked() && cell.locked() && host.alt_seen()); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  CHECK(host.locked() && host.alt_seen() && host.alt_alive());
  CHECK(host.peer()->port == wifi.port());
  Feedback fb; fb.session = 9;
  for (int i = 0; i < 20; ++i) host.queue({encode_feedback(fb)}, false, true);   // "key frame": both networks
  for (int i = 0; i < 20; ++i) host.queue({encode_feedback(fb)});                // ordinary: main only
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  const int a1 = got_a.load(), b1 = got_b.load();
  CHECK(a1 == 40 && b1 == 20 && host.duplicate_bytes() > 0);
  // Wi-Fi drops: the host hears only the cellular pings and moves the stream there.
  wifi.stop();
  const int64_t cut = link_now_us();
  int64_t moved = 0;
  while (link_now_us() - cut < 3000000) {
    if (host.peer() && host.peer()->port == cell.port()) { moved = link_now_us() - cut; break; }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  CHECK(moved > 0 && moved < 2400000);
  for (int i = 0; i < 20; ++i) host.queue({encode_feedback(fb)});
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  const int b2 = got_b.load() - b1;
  char line[200];
  std::snprintf(line, sizeof line, "RDPT_DUAL both=%d/20 main_only_on_second=%d dup_bytes=%llu wifi_down->cellular_ms=%lld after_move=%d/20\n",
                b1, b1 - 20, (unsigned long long)host.duplicate_bytes(), (long long)(moved / 1000), b2);
  std::fputs(line, stdout);
  if (FILE* report = report_path ? std::fopen(report_path, "a") : nullptr) { std::fputs(line, report); std::fclose(report); }
  CHECK(b2 == 20);
  host.stop(); cell.stop();
}
#endif
}  // namespace

int main(int argc, char** argv) {
  control_messages();
  envelope();
  relay_wire();
  stun_parsing();
  rate_control();
  policer_closed_loop();
  rfi_recovery_and_dual_loss();
  vectors();
  erasure();
  loss_window();
  weak_network(argc > 1 ? argv[1] : nullptr);
  desktop_mixed_traffic(argc > 1 ? argv[1] : nullptr);
#ifdef _WIN32
  udp_loopback(argc > 1 ? argv[1] : nullptr);
  udp_relay(argc > 1 ? argv[1] : nullptr);
  udp_dual(argc > 1 ? argv[1] : nullptr);
#endif
  std::puts("rdpt_tests passed");
  return 0;
}
