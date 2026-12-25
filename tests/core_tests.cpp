#include "rdpplus/protocol.hpp"
#include "rdpplus/display.hpp"
#include "rdpplus/text.hpp"
#include "rdpplus/quality.hpp"
#include "rdpplus/video_stall.hpp"
#include "rdpplus/scale_ladder.hpp"
#include "rdpplus/clipboard.hpp"
#include "rdpplus/connection_grace.hpp"
#include "rdpplus/cursor_image.hpp"
#include "rdpplus/path_policy.hpp"
#include "rdpplus/keyframe_gate.hpp"
#include "rdpplus/resilience.hpp"
#include "rdpplus/fec_policy.hpp"
#ifdef _WIN32
#include "../apps/windows-host/touch_input.hpp"
#include "../apps/windows-host/session_display.hpp"
#include "../apps/windows-host/mouse_input.hpp"
#undef near
#undef far
#endif
#include <string>
#include <cstdlib>
#include <iostream>
#define CHECK(value) do { if (!(value)) { std::cerr << "Failed line " << __LINE__ << '\n'; std::exit(1); } } while (0)
int main() {
  using namespace rdpplus;
#ifdef _WIN32
  const std::string match="a=x-rdpplus-match-display:1\r\n";
  const std::string portrait="a=x-rdpplus-display:1080x1920\r\n";
  const std::string windowsClient="a=x-rdpplus-client:windows\r\n";
  const DisplayRequest expected_portrait{1080, 1920, 0};
  const DisplayRequest expected_portrait_dpi{1080, 1920, 125};
  CHECK(requested_display(windowsClient+match+portrait)==expected_portrait);
  CHECK(requested_display(windowsClient+match+portrait+"a=x-rdpplus-dpi:125\r\n")==expected_portrait_dpi);
  CHECK(!requested_display(windowsClient+portrait));
  CHECK(!requested_display("a=x-rdpplus-client:android\r\n"+match+portrait));
  CHECK(!requested_display(windowsClient+match+portrait+portrait));
  CHECK(!requested_display(windowsClient+portrait+"m=video\r\n"+match));
  CHECK(better_mode({1920,1080},{1920,1080},DisplaySize(1280,720)));
  CHECK(better_mode({1920,1080},{1600,900},DisplaySize(1280,720)));
  CHECK(!better_mode({1920,1080},{1920,1200},std::nullopt));
#endif
  CHECK(quality_from_offer("a=x-rdpplus-quality:fast\r\n").fps==120);
  CHECK(quality_from_offer("a=x-rdpplus-quality:smooth\r\n").lock_resolution);
  CHECK(quality_from_offer("a=x-rdpplus-quality:fast\r\n").lock_resolution);
  CHECK(quality_from_offer("a=x-rdpplus-quality:saver\r\n").lock_resolution);
  CHECK(!quality_from_offer("a=x-rdpplus-quality:auto\r\n").lock_resolution);
  // Retired tiers map onto current ones: ultra (144) -> fast (120), clear120/native -> clear60.
  CHECK(quality_from_offer("a=x-rdpplus-quality:ultra\r\n").fps==120);
  CHECK(quality_from_offer("a=x-rdpplus-quality:clear60\r\n").fps==60&&quality_from_offer("a=x-rdpplus-quality:clear60\r\n").width==3840);
  CHECK(quality_from_offer("a=x-rdpplus-quality:clear120\r\n").fps==60);
  CHECK(quality_from_offer("a=x-rdpplus-quality:native\r\n").fps==60&&quality_from_offer("a=x-rdpplus-quality:native\r\n").width==3840);
  // Pixel-exact video for clients that report their screen.
  CHECK(!display_hint("a=x-rdpplus-display:100x100"));CHECK(!display_hint("a=x-rdpplus-display:2560x"));CHECK(!display_hint("a=x-rdpplus-display:2560x1600z"));
  CHECK(display_hint("a=x-rdpplus-display:2560x1600")->first==2560);
  auto tablet=quality_from_offer("a=x-rdpplus-quality:smooth\r\na=x-rdpplus-display:2560x1600\r\n");
  CHECK(tablet.width==2560&&tablet.height==1600&&tablet.fps==60&&tablet.bitrate==25000000);
  auto phone=quality_from_offer("a=x-rdpplus-display:2400x1080\r\na=x-rdpplus-quality:clear60\r\n");
  CHECK(phone.width==2400&&phone.height==1080&&phone.fps==60&&phone.bitrate>=7000000&&phone.bitrate<=8000000);
  auto saved=quality_from_offer("a=x-rdpplus-quality:saver\r\na=x-rdpplus-display:2560x1600\r\n");
  CHECK(saved.width==1280&&saved.bitrate==3500000);
  auto weak=quality_from_offer("a=x-rdpplus-quality:smooth\r\na=x-rdpplus-display:2560x1600\r\na=x-rdpplus-network:cellular\r\n");
  CHECK(weak.width==1920&&weak.bitrate==4000000&&weak.fps==60);
  {
    KeyframeGate gate;
    CHECK(gate.want(0,false,true));                         // the first frame is always an IDR
    CHECK(!gate.want(100000,true,false)&&gate.pending());   // a PLI 100 ms later waits
    CHECK(!gate.want(200000,true,false));                   // repeats are coalesced
    CHECK(gate.want(400000,false,false)&&!gate.pending());  // served once the gap ends
    CHECK(!gate.want(500000,false,false));                  // no request, no IDR
    CHECK(gate.want(900000,true,false));                    // an isolated PLI is served at once
    CHECK(gate.sent()==3&&gate.deferred()==2);
    gate.reset();CHECK(gate.want(900001,true,false));
  }
  {
    // Queue delay drives the rate cap.
    ResilienceController r;int64_t t=0;ResilienceDecision d;
    for(;t<=4000;t+=1000)d=r.update(t,0.05,0.0,10e6,0u);
    CHECK(d.bps==0&&d.fps==240&&d.keyframe_gap_us==400000);
    d=r.update(5000,0.15,0.0,10e6,0u);CHECK(d.bps==0);                 // one high second waits
    d=r.update(6000,0.15,0.0,10e6,0u);CHECK(d.bps>6900000&&d.bps<7100000&&std::string(d.state)=="queue");
    d=r.update(7000,0.15,0.0,10e6,0u);CHECK(d.bps>6900000&&d.bps<7100000);  // cuts are spaced 2 s
    d=r.update(8000,0.15,0.0,10e6,0u);CHECK(d.bps>4800000&&d.bps<5000000);
    for(t=9000;t<=10000;t+=1000)d=r.update(t,0.05,0.0,10e6,0u);
    CHECK(d.bps>4800000&&d.bps<5000000);                                  // raise waits 3 s
    d=r.update(11000,0.05,0.0,10e6,0u);CHECK(d.bps>5500000&&d.bps<5800000&&std::string(d.state)=="recovering");
    for(t=12000;t<=40000;t+=1000)d=r.update(t,0.05,0.0,10e6,0u);
    CHECK(d.bps==0&&std::string(d.state)=="normal");                     // removed once it stops binding
  }
  {
    // Random radio loss: the probe does not reduce it, so the rate is restored.
    ResilienceController r;ResilienceDecision d;
    d=r.update(0,0.05,0.10,10e6,0u);CHECK(d.bps>6900000&&std::string(d.state)=="loss_probe");
    d=r.update(1000,0.05,0.10,10e6,0u);d=r.update(2000,0.05,0.10,10e6,0u);CHECK(d.bps>6900000);
    d=r.update(3000,0.05,0.10,10e6,0u);CHECK(d.bps==0&&std::string(d.state)=="random_loss");
    d=r.update(4000,0.05,0.10,10e6,0u);CHECK(d.bps==0);                   // no new probe for 30 s
    d=r.update(33000,0.05,0.10,10e6,0u);CHECK(d.bps>6900000);             // then it tests again
  }
  {
    // Congestion loss: loss falls with the rate, so the cap stays.
    ResilienceController r;ResilienceDecision d;
    d=r.update(0,0.05,0.10,10e6,0u);d=r.update(1000,0.05,0.04,10e6,0u);d=r.update(2000,0.05,0.04,10e6,0u);
    d=r.update(3000,0.05,0.04,10e6,0u);CHECK(d.bps>6900000&&std::string(d.state)=="congestion_loss");
  }
  {
    // Unrepaired frames lower the frame rate; release is stepwise after 10 quiet seconds.
    ResilienceController r;ResilienceDecision d;uint32_t pli=0;
    d=r.update(0,0.05,0.0,10e6,pli);
    for(int64_t t=1000;t<=5000;t+=1000){pli+=3;d=r.update(t,0.05,0.0,10e6,pli);if(t==2000)CHECK(d.fps==30);}
    CHECK(d.fps==20);
    for(int64_t t=6000;t<=17000;t+=1000)d=r.update(t,0.05,0.0,10e6,pli);
    CHECK(d.fps==20);
    d=r.update(18000,0.05,0.0,10e6,pli);CHECK(d.fps==30);
    for(int64_t t=19000;t<=28000;t+=1000)d=r.update(t,0.05,0.0,10e6,pli);
    CHECK(d.fps==240&&d.bps==0);
  }
  {
    // Key frames are spaced by 1.5 x RTT, within 0.4-1.5 s; a low cap also holds 30 FPS.
    ResilienceController r;
    CHECK(r.update(0,0.6,0.0,10e6,std::nullopt).keyframe_gap_us==900000);
    CHECK(r.update(1000,2.0,0.0,10e6,std::nullopt).keyframe_gap_us==1500000);
    ResilienceController low;ResilienceDecision d;
    for(int64_t t=0;t<=2000;t+=1000)d=low.update(t,0.05,0.0,2e6,0u);
    d=low.update(3000,0.2,0.0,2e6,0u);d=low.update(4000,0.2,0.0,2e6,0u);
    CHECK(d.bps==1400000||(d.bps>1390000&&d.bps<1410000));CHECK(d.fps==30);
    KeyframeGate gate;CHECK(gate.want(0,false,true));CHECK(!gate.want(500000,true,false,900000));CHECK(gate.want(900000,false,false,900000));
  }
  {
    ConnectionGrace g;CHECK(g.begin(0));
    CHECK(g.expired(3000));CHECK(!g.expired(14999,ConnectionGrace::cellular_ms));CHECK(g.expired(15000,ConnectionGrace::cellular_ms));
  }
  {
    // No FEC on a clean link.
    FecPolicy f;f.observe(0,std::vector<bool>(100,false),30,0);
    CHECK(f.plan(8000000).delta_rate==0&&!f.plan(8000000).bursty);
  }
  {
    // Random 5% loss: light FEC with a short RTT, about twice as much once RTT reaches the deadline.
    std::vector<bool> random(100,false);for(int i=0;i<100;i+=20)random[i]=true;
    FecPolicy near,far;near.observe(0,random,30,0);far.observe(0,random,120,0);
    for(int i=1;i<10;++i){near.observe(0,random,30,i*100);far.observe(0,random,120,i*100);}
    auto a=near.plan(8000000),b=far.plan(8000000);
    CHECK(!a.bursty&&a.delta_rate>=25&&a.delta_rate<=40);
    CHECK(b.delta_rate>a.delta_rate*3/2&&b.delta_rate<=FecPolicy::max_delta_rate);
    CHECK(a.key_rate>=a.delta_rate&&a.key_rate<=FecPolicy::max_key_rate);
  }
  {
    // Bursts select bursty masks and more protection than the same random loss.
    std::vector<bool> bursty(100,false);for(int i=0;i<5;++i)for(int j=0;j<3;++j)bursty[i*20+j]=true;  // 15%, runs of 3
    std::vector<bool> random(100,false);for(int i=0;i<15;++i)random[i*6]=true;                      // 15%, runs of 1
    FecPolicy pb,pr;pb.observe(0,bursty,60,0);pr.observe(0,random,60,0);
    CHECK(pb.burst()>2.9&&pr.burst()<1.1);
    CHECK(pb.plan(8000000).bursty&&!pr.plan(8000000).bursty);
    CHECK(pb.plan(8000000).delta_rate>=pr.plan(8000000).delta_rate);
  }
  {
    // Protection outlives a burst (3 s half-life) and is capped on a very low rate.
    FecPolicy f;f.observe(51,{},150,0);                       // 20% from receiver reports alone
    for(int64_t t=100;t<=500;t+=100)f.observe(0,{},150,t);
    CHECK(f.loss()>0.15&&f.plan(8000000).delta_rate==FecPolicy::max_delta_rate);
    CHECK(f.plan(400000).delta_rate==FecPolicy::low_rate_cap);
    for(int64_t t=1000;t<=20000;t+=1000)f.observe(0,{},150,t);CHECK(f.plan(8000000).delta_rate==0);
    CHECK(f.plan(8000000).overhead<=FecPolicy::max_overhead);
  }
  CHECK(path_cap(true).fps==60&&path_cap(true).bps==16000000);
  CHECK(path_cap(false).fps==240&&path_cap(false).bps==0);
  CHECK(capped_bitrate(24000000,path_cap(true).bps)==16000000);
  CHECK(capped_bitrate(4000000,path_cap(true).bps)==4000000);
  CHECK(capped_bitrate(24000000,path_cap(false).bps)==24000000);
  CHECK(valid_clipboard(std::vector<uint8_t>{}));
  CHECK(valid_clipboard(std::vector<uint8_t>{0x3d,0xd8,0,0xde}));
  CHECK(!valid_clipboard(std::vector<uint8_t>{0,0}));
  CHECK(!valid_clipboard(std::vector<uint8_t>{0x3d,0xd8}));
  CHECK(!valid_clipboard(std::vector<uint8_t>{0,0xde}));
  CHECK(!valid_clipboard(std::vector<uint8_t>(65538,1)));
  {
    const char16_t with_nul_and_bad[] = {
      0x4F60, 0x597D, 0xD83D, 0x4E16, 0x754C, 0xDC00, 0xD83E, 0xDDEA, 0x0000, u'i', u'g'
    };
    auto clean = sanitize_clipboard_utf16(std::u16string_view(with_nul_and_bad, 11));
    CHECK(valid_clipboard(clean));
    // Expected: U+4F60 U+597D + FFFD + U+4E16 U+754C + FFFD + U+1F9EA(2 units) = 8 units = 16 bytes
    CHECK(clean.size() == 16);
    CHECK((clean[4] == 0xfd && clean[5] == 0xff));
    CHECK((clean[10] == 0xfd && clean[11] == 0xff));
    CHECK((clean[12] == 0x3e && clean[13] == 0xd8 && clean[14] == 0xea && clean[15] == 0xdd));

    std::u16string huge(kMaxClipboardUnits - 1, u'a');
    huge.push_back(char16_t(0xD83E));
    huge.push_back(char16_t(0xDDEA));
    auto truncated = sanitize_clipboard_utf16(huge);
    CHECK(valid_clipboard(truncated));
    CHECK(truncated.size() == (kMaxClipboardUnits - 1) * 2);

    std::u16string lf_text = u"line1\nline2\r\nline3\n";
    auto lf_bytes = sanitize_clipboard_utf16(lf_text);
    auto crlf_bytes = normalize_clipboard_crlf_utf16(lf_bytes);
    auto expected_crlf = sanitize_clipboard_utf16(std::u16string_view(u"line1\r\nline2\r\nline3\r\n"));
    CHECK(crlf_bytes == expected_crlf);
    CHECK(normalize_clipboard_crlf_utf16(expected_crlf) == expected_crlf);
  }
  CHECK(quality_from_offer("v=0\r\na=x-rdpplus-quality:saver\r\n").width==1280);
  CHECK(quality_from_offer("v=0\r\na=x-rdpplus-quality:balanced\r\n").fps==30);
  CHECK(quality_from_offer("v=0\r\na=x-rdpplus-quality:smooth\r\n").fps==60);
  CHECK(quality_from_offer("v=0\r\na=x-rdpplus-quality:clear\r\n").width==3840);
  CHECK(quality_from_offer("a=x-rdpplus-quality:clear-malformed\r\n").width==1920);
  auto cell=quality_from_offer("v=0\r\na=x-rdpplus-quality:ultra\r\na=x-rdpplus-network:cellular\r\nm=video\r\n");
  CHECK(cell.cellular&&cell.width==1920&&cell.fps==60&&cell.bitrate==4000000);
  cell=quality_from_offer("a=x-rdpplus-network:cellular\r\na=x-rdpplus-quality:saver\r\n");
  CHECK(cell.width==1280&&cell.fps==30&&cell.bitrate==3500000);
  CHECK(!quality_from_offer("a=x-rdpplus-quality:fast\r\n").cellular);
  CHECK(media_start_bitrate(Quality{},15000000)==12000000);
  CHECK(media_start_bitrate(Quality{},100000)==8000000);
  CHECK(media_start_bitrate(quality_from_offer("a=x-rdpplus-quality:saver\r\n"),16000000)==3500000);
  CHECK(media_start_bitrate(cell,16000000)<=cell.bitrate);
  CHECK(!video_stalled(2000,0));CHECK(!video_stalled(1749,1000));CHECK(video_stalled(1750,1000));
  CHECK(!video_stalled(1800,1790));CHECK(!video_stalled(999,1000));
  std::vector<uint8_t> xy; put(xy, 1919, 4); put(xy, 1079, 4);
  auto wire = encode(Type::move, 42, 1, xy);
  auto message = decode(wire);
  CHECK(message && get(message->payload, 0, 4) == 1919);
  for (size_t i = 0; i < wire.size(); ++i) CHECK(!decode(std::span(wire).first(i)));
  auto corrupt = wire; corrupt[6] = 0xff; CHECK(!decode(corrupt));
  corrupt = wire; corrupt[5] = 200; CHECK(!decode(corrupt));
  corrupt = wire; corrupt.push_back(0); CHECK(!decode(corrupt));
  using Arrival = InputSequence::Arrival;
  auto at = [](uint64_t epoch, uint64_t seq) { static std::vector<uint8_t> wire; wire = encode(Type::release_all, epoch, seq); return *decode(wire); };
  InputSequence sequence; sequence.reset(42);
  CHECK(sequence.arrive(*message) == Arrival::fresh); CHECK(sequence.arrive(*message) == Arrival::duplicate);
  CHECK(sequence.arrive(at(41, 2)) == Arrival::invalid); CHECK(sequence.arrive(at(42, 0)) == Arrival::invalid);
  // Ordered input never applies an older message after a newer one.
  CHECK(sequence.arrive(at(42, 3)) == Arrival::fresh); CHECK(sequence.last() == 3);
  CHECK(sequence.arrive(at(42, 2)) == Arrival::duplicate); CHECK(sequence.last() == 3);
  CHECK(sequence.arrive(at(42, 3)) == Arrival::duplicate);
  CHECK(sequence.arrive(at(42, 3 + InputSequence::max_jump + 1)) == Arrival::invalid);
  CHECK(sequence.arrive(at(42, 2000)) == Arrival::fresh);
  CHECK(sequence.arrive(at(42, 976)) == Arrival::duplicate);
  CHECK(sequence.arrive(at(42, 1999)) == Arrival::duplicate); CHECK(sequence.arrive(at(42, 977)) == Arrival::duplicate);
  CHECK(sequence.arrive(at(42, 2001)) == Arrival::fresh); CHECK(sequence.arrive(at(42, 2001)) == Arrival::duplicate);
  sequence.reset(43); CHECK(sequence.arrive(*message) == Arrival::invalid);
  CHECK(encode(Type::key, 42, 3, xy).empty());
  std::vector<uint8_t> text{0x60,0x4f,0x7d,0x59,0x3d,0xd8,0x00,0xde};
  CHECK(text_units(text)->size()==4);
  auto textPacket=encode(Type::text,42,3,text);CHECK(decode(textPacket));
  for(size_t i=0;i<textPacket.size();++i)CHECK(!decode(std::span(textPacket).first(i)));
  CHECK(!text_units(std::vector<uint8_t>{0,0}));
  CHECK(!text_units(std::vector<uint8_t>{0x3d,0xd8}));
  CHECK(!text_units(std::vector<uint8_t>{0,0xde}));
  CHECK(!text_units(std::vector<uint8_t>{0x3d,0xd8,0x41,0}));
  CHECK(!text_units(std::vector<uint8_t>{0x41}));
  CHECK(!decode(encode(Type::text,42,3,std::vector<uint8_t>(4098,1))));
  DisplayGeometry display{1920,1080,-3840,0,3840,2160};
  CHECK(display.native_x(0)==-3840 && display.native_x(1919)==-1);
  CHECK(display.native_y(1079)==2159 && display.remote_y(2159)==1079);
  CHECK(display.remote_x(-3840)==0 && display.remote_x(-1)==1919);
  for(int x=0;x<display.width;++x) CHECK(display.remote_x(display.native_x(x))==x);
  for(int y=0;y<display.height;++y) CHECK(display.remote_y(display.native_y(y))==y);
  CHECK(!display.contains(-1,0) && !display.contains(1920,0) && display.contains(1919,1079));
  auto moved=display; moved.origin_x=0; CHECK(moved!=display);
  CHECK(DisplayGeometry::scale(0,1,1)==0);
  rdpplus::ConnectionGrace grace;
  CHECK(grace.begin(0));CHECK(!grace.expired(2999));CHECK(!grace.begin(2500));CHECK(grace.expired(3000));
  CHECK(grace.clear());CHECK(!grace.expired(10000));CHECK(!grace.clear());
  CHECK(grace.begin(10000));CHECK(!grace.expired(12999));CHECK(grace.expired(13000));
  std::cout << "Protocol: boundaries, malformed packets, stale sessions, sequence ordering and bounded connection recovery passed\n";
  // Cursor images: chunked within max_payload, deterministic ids, mirrored cache.
  CursorImage cursor{0,64,64,63,0,691,std::vector<uint8_t>(64*64*4,7)};
  CHECK(!valid_cursor_image(cursor)); cursor.id=cursor_id(cursor); CHECK(cursor.id && valid_cursor_image(cursor));
  auto chunks=cursor_image_payloads(cursor); CHECK(chunks.size()==5);
  size_t total=0;for(auto& c:chunks){auto w=encode(Type::cursor_image,42,9,c);CHECK(decode(w));total+=c.size()-cursor_header_size;CHECK(get(c,16,2)==5);}
  CHECK(total==cursor.bgra.size());
  CHECK(decode(encode(Type::cursor_image,42,9,cursor_select_payload(cursor.id))));
  CHECK(encode(Type::cursor_image,42,9,std::vector<uint8_t>(17)).empty());
  CHECK(decode(encode(Type::cursor_subscribe,42,9)));
  auto bad=cursor;bad.hot_x=64;CHECK(cursor_image_payloads(bad).empty());
  bad=cursor;bad.width=65;bad.bgra.resize(65*64*4);CHECK(!valid_cursor_image(bad));
  auto other=cursor;other.bgra[0]=8;CHECK(cursor_id(other)!=cursor.id);
  CursorCacheMirror mirror;for(uint32_t i=1;i<=65;++i)mirror.insert(i);
  CHECK(!mirror.contains(1)&&mirror.contains(2)&&mirror.contains(65));mirror.insert(2);mirror.insert(66);CHECK(!mirror.contains(2));
  {
    // Touch wire validation: 1..10 contacts (13..121 bytes, step 12).
    CHECK(encode(Type::touch, 42, 10, std::vector<uint8_t>(12, 0)).empty());
    CHECK(decode(encode(Type::touch, 42, 10, std::vector<uint8_t>(13, 0))));
    CHECK(decode(encode(Type::touch, 42, 10, std::vector<uint8_t>(121, 0))));
    CHECK(encode(Type::touch, 42, 10, std::vector<uint8_t>(122, 0)).empty());
  }
  {
    // Relative mouse: raw counts plus an explicit absolute/relative switch.
    std::vector<uint8_t> relative; put(relative, 40, 4); put(relative, 25, 4);
    auto message = decode(encode(Type::relative_move, 42, 11, relative));
    CHECK(message && get(message->payload, 0, 4) == 40 && get(message->payload, 4, 4) == 25);
    CHECK(encode(Type::relative_move, 42, 11, std::vector<uint8_t>(7, 0)).empty());
    CHECK(decode(encode(Type::mouse_mode, 42, 11, std::vector<uint8_t>{1})));
    CHECK(encode(Type::mouse_mode, 42, 11, std::vector<uint8_t>{1, 0}).empty());
    // Host identity handshake: the client can only learn the build if it asked.
    CHECK(decode(encode(Type::host_info_request, 42, 11, {})));
    CHECK(encode(Type::host_info_request, 42, 11, std::vector<uint8_t>{0}).empty());
    CHECK(decode(encode(Type::host_info, 42, 11, std::vector<uint8_t>{'0'})));
    CHECK(encode(Type::host_info, 42, 11, {}).empty());
    CHECK(encode(Type::host_info, 42, 11, std::vector<uint8_t>(197, 'a')).empty());
    // Cursor-lock capability bit must not collide with existing capability bits.
    constexpr uint16_t known_caps = 1 | 2 | 4 | 16 | 64 | 128 | 256 | 512 | 1024;
    CHECK(kCapabilityCursorLocked == 2048);
    CHECK((known_caps & kCapabilityCursorLocked) == 0);
  }
#ifdef _WIN32
  {
    DisplayGeometry g{1920, 1080, 0, 0, 3840, 2160};
    auto pack = [](std::initializer_list<TouchContact> list) {
      std::vector<uint8_t> p;
      p.push_back(uint8_t(list.size()));
      for (const auto& c : list) {
        put(p, c.id, 2);
        p.push_back(c.state);
        p.push_back(0);
        put(p, uint32_t(c.x), 4);
        put(p, uint32_t(c.y), 4);
      }
      return p;
    };
    std::vector<TouchContact> parsed;
    CHECK(!TouchInjector::parse_payload(std::vector<uint8_t>(13, 0), g, parsed)); // count=0 invalid
    CHECK(!TouchInjector::parse_payload(pack({TouchContact{0, kTouchDown, 1920, 100}}), g, parsed));
    CHECK(TouchInjector::parse_payload(pack({TouchContact{0, kTouchUp, 2500, -10}}), g, parsed) &&
          parsed.size() == 1 && parsed[0].x == 1919 && parsed[0].y == 0);

    TouchInjector inj;
    auto f1 = inj.build_frame({{7, kTouchDown, 100, 200}}, g);
    CHECK(f1.size() == 1 && inj.active_count() == 1);
    CHECK((f1[0].pointerInfo.pointerFlags & POINTER_FLAG_DOWN) != 0);
    CHECK(f1[0].pointerInfo.ptPixelLocation.x == g.native_x(100));
    // Win32 requires a lift at the last injected point; a real digitizer does
    // the same, so an UP that carries a newer client coordinate still injects
    // at the previous frame's position.
    TouchInjector lift;
    lift.build_frame({{7, kTouchDown, 100, 200}}, g);
    auto lifted = lift.build_frame({{7, kTouchUp, 500, 600}}, g);
    CHECK(lifted.size() == 1 && lift.active_count() == 0);
    CHECK((lifted[0].pointerInfo.pointerFlags & POINTER_FLAG_UP) != 0);
    CHECK(lifted[0].pointerInfo.ptPixelLocation.x == g.native_x(100));
    CHECK(lifted[0].pointerInfo.ptPixelLocation.y == g.native_y(200));
    // A finger contact area stays on the digitizer even at the outer pixel.
    TouchInjector edge_test;
    auto edge = edge_test.build_frame({{3, kTouchDown, 0, 0}}, g);
    CHECK(edge.size() == 1 && edge[0].rcContact.left >= g.origin_x && edge[0].rcContact.top >= g.origin_y);
    CHECK(edge[0].rcContact.right <= g.origin_x + g.native_width - 1);
    CHECK(edge[0].rcContact.bottom <= g.origin_y + g.native_height - 1);
    CHECK(edge[0].rcContact.right > edge[0].rcContact.left);
    // The primary contact is reported first, as real hardware does.
    TouchInjector ordered;
    ordered.build_frame({{7, kTouchDown, 100, 200}}, g);
    auto pair = ordered.build_frame({{9, kTouchDown, 300, 400}, {7, kTouchUpdate, 110, 210}}, g);
    CHECK(pair.size() == 2 && (pair[0].pointerInfo.pointerFlags & POINTER_FLAG_PRIMARY) == 0 &&
          pair[0].pointerInfo.ptPixelLocation.x == g.native_x(110) &&
          (pair[0].pointerInfo.pointerFlags & POINTER_FLAG_UPDATE) != 0);
    ordered.build_cancel_all();

    // Second finger down with first finger omitted still emits both (first as UPDATE).
    auto f2 = inj.build_frame({{9, kTouchDown, 300, 400}}, g);
    CHECK(f2.size() == 2 && inj.active_count() == 2);

    // Lift second finger -> first stays active as UPDATE.
    auto f3 = inj.build_frame({{9, kTouchUp, 300, 400}}, g);
    CHECK(f3.size() == 2 && inj.active_count() == 1);

    auto keepalive = inj.build_keepalive();
    CHECK(keepalive.size() == 1 &&
          (keepalive[0].pointerInfo.pointerFlags &
           (POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT)) ==
              (POINTER_FLAG_UPDATE | POINTER_FLAG_INRANGE | POINTER_FLAG_INCONTACT));

    auto cancel = inj.build_cancel_all();
    CHECK(cancel.size() == 1 && inj.active_count() == 0);
    CHECK(inj.build_keepalive().empty());
    CHECK((cancel[0].pointerInfo.pointerFlags & (POINTER_FLAG_UP | POINTER_FLAG_CANCELED)) ==
          (POINTER_FLAG_UP | POINTER_FLAG_CANCELED));

    CHECK(inj.build_frame({{1, kTouchDown, 100, 100}}, g).size() == 1);
    CHECK(inj.active_count() == 1);
    CHECK(inj.build_frame({{2, kTouchDown, 200, 200}}, g).size() == 2);
    CHECK(inj.active_count() == 2);
    auto partial_cancel = inj.build_cancel_except({2});
    CHECK(partial_cancel.size() == 1 && partial_cancel[0].pointerInfo.pointerId == 0);
    CHECK(inj.active_count() == 0);
  }
  {
    // CursorLockDetector: normal desktop, hidden cursor, wake-up, clip traps, multi-monitor.
    CursorLockDetector detector;
    const RECT desktop{0, 0, 1920, 1080};
    const POINT center{960, 540};
    CHECK(!detector.update(true, true, desktop, desktop, center, 100));
    CHECK(!detector.update(false, true, desktop, desktop, center, 116)); // single hidden tick waits for debounce
    CHECK(detector.update(false, true, desktop, desktop, center, 270));  // sustained hidden cursor locks
    CHECK(detector.update(true, true, desktop, desktop, center, 290));   // brief unlock hysteresis
    CHECK(!detector.update(true, true, desktop, desktop, center, 450));  // sustained wake-up restores desktop
    CHECK(detector.update(true, true, RECT{960, 540, 961, 541}, desktop, center, 460));  // 1x1 trap locks immediately
    CHECK(detector.update(true, false, RECT{0, 0, 0, 0}, desktop, center, 500));         // brief hold on GetClipCursor failure
    CHECK(!detector.update(true, false, RECT{0, 0, 0, 0}, desktop, center, 1550));       // persistent failure releases
    CHECK(detector.update(true, true, RECT{952, 532, 968, 548}, desktop, center, 1570)); // 16x16 trap
    CHECK(detector.update(true, true, RECT{952, 532, 969, 549}, desktop, center, 1590)); // 17x17 waits for unlock debounce
    CHECK(!detector.update(true, true, RECT{952, 532, 969, 549}, desktop, center, 1750));// 17x17 releases after debounce
    CHECK(!detector.update(true, true, RECT{0, 0, 0, 0}, desktop, center, 1770));        // empty/invalid clip
    const RECT multi{-1920, 0, 1920, 1080};
    CHECK(detector.update(true, true, RECT{-960, 540, -959, 541}, multi, POINT{-960, 540}, 1790)); // negative-origin trap
    detector.reset();
    CHECK(!detector.update(true, true, RECT{-2000, 0, -1999, 1}, multi, center, 1810));            // outside virtual screen
    CHECK(!detector.update(true, true, multi, multi, center, 1830));                               // full multi-monitor clip

    // relative_mouse_input validation and flags.
    CHECK(!relative_mouse_input(0, 0));
    CHECK(!relative_mouse_input(32768, 0));
    CHECK(!relative_mouse_input(-32768, 0));
    CHECK(!relative_mouse_input(0, 32768));
    CHECK(!relative_mouse_input(0, -32768));
    auto rel = relative_mouse_input(12, -7);
    CHECK(rel && rel->type == INPUT_MOUSE && rel->mi.dx == 12 && rel->mi.dy == -7 &&
          rel->mi.dwFlags == (MOUSEEVENTF_MOVE | MOUSEEVENTF_MOVE_NOCOALESCE));

    // absolute_mouse_input validation, virtual-desktop mapping, and flags.
    CHECK(!absolute_mouse_input(-1921, 0, -1920, 0, 3840, 1080));
    CHECK(!absolute_mouse_input(1920, 0, -1920, 0, 3840, 1080));
    auto abs_left = absolute_mouse_input(-1920, 0, -1920, 0, 3840, 1080);
    CHECK(abs_left && abs_left->type == INPUT_MOUSE &&
          abs_left->mi.dwFlags == (MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK) &&
          abs_left->mi.dx >= 0 && abs_left->mi.dy >= 0);
    auto abs_right = absolute_mouse_input(1919, 1079, -1920, 0, 3840, 1080);
    // Formula aims at pixel center: (3839 * 65536 + 32768) / 3840 = 65527.
    CHECK(abs_right && abs_right->mi.dx == 65527 && abs_right->mi.dy == 65505);
  }
#endif
}
