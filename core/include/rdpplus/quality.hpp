#pragma once
#include <algorithm>
#include <charconv>
#include <string>
#include <string_view>
#include <sstream>
#include <optional>
#include <utility>
namespace rdpplus {
struct Quality {int width=1920,height=1080,fps=60,bitrate=16000000;bool cellular=false;std::string client="unknown";bool lock_resolution=true;};
// Selectable tiers (services/signal/desktop/quality-tiers.json): smooth, clear60, fast, saver.
// Desktop content rarely benefits from more than 60 FPS while every extra frame costs bitrate,
// so the catalog tops out at 1080p120 for LAN use; older clients that still send the retired
// 144 FPS / 4K120 / "native" tiers are mapped onto the nearest current tier.
// "a=x-rdpplus-display:2560x1600": the viewer's screen in physical pixels, landscape first.
inline std::optional<std::pair<int,int>> display_hint(std::string_view line){
  constexpr std::string_view prefix="a=x-rdpplus-display:";
  if(!line.starts_with(prefix))return std::nullopt;
  line.remove_prefix(prefix.size());
  const auto x=line.find('x');if(x==std::string_view::npos)return std::nullopt;
  int w=0,h=0;
  auto a=std::from_chars(line.data(),line.data()+x,w);auto b=std::from_chars(line.data()+x+1,line.data()+line.size(),h);
  if(a.ec!=std::errc{}||a.ptr!=line.data()+x||b.ec!=std::errc{}||b.ptr!=line.data()+line.size())return std::nullopt;
  if(w<640||h<360||w>7680||h>4320)return std::nullopt;
  return std::pair<int,int>{w&~1,h&~1};
}
inline Quality quality_from_offer(std::string_view sdp) {
  std::istringstream input{std::string(sdp)};std::string line;
  Quality quality; // smooth: 1080p60, the default for unknown or missing tiers.
  bool chosen=false,cellular=false,scalable=true;std::string client="unknown";int display_w=0,display_h=0;
  while(std::getline(input,line)) {
    if(!line.empty()&&line.back()=='\r')line.pop_back();
    if(line=="a=x-rdpplus-network:cellular")cellular=true;
    if(auto hint=display_hint(line)){display_w=hint->first;display_h=hint->second;}
    // Which client kind connected; only for the host log, never for behaviour.
    if(line=="a=x-rdpplus-client:browser")client="browser";
    else if(line=="a=x-rdpplus-client:android")client="android";
    else if(line=="a=x-rdpplus-client:windows")client="windows";
    if(chosen)continue;
    chosen=true;
    if(line=="a=x-rdpplus-quality:fast"||line=="a=x-rdpplus-quality:ultra")quality={1920,1080,120,24000000};
    else if(line=="a=x-rdpplus-quality:clear60"||line=="a=x-rdpplus-quality:clear120"||line=="a=x-rdpplus-quality:native")quality={3840,2160,60,25000000};
    else if(line=="a=x-rdpplus-quality:saver"){quality={1280,720,30,3500000};scalable=false;}
    else if(line=="a=x-rdpplus-quality:balanced")quality={1920,1080,30,10000000};
    else if(line=="a=x-rdpplus-quality:clear")quality={3840,2160,30,30000000};
    else if(line=="a=x-rdpplus-quality:smooth")quality={};
    else if(line=="a=x-rdpplus-quality:auto"){quality={};quality.lock_resolution=false;}
    else chosen=false;
  }
  // Pixel-exact video: a client that reports its screen gets the picture encoded at that size
  // (the capture is still only ever scaled down, never up). A 2560x1600 tablet viewing a
  // 2560x1600 desktop then shows text 1:1 instead of 1728x1080 stretched back up. The ceiling
  // follows the pixel count; congestion control and the scale ladder still step down on a
  // weak link. Saver keeps its fixed 720p budget.
  // Not on cellular: at a 4 Mbps ceiling a 1080p base reads better than a stepped-down large one.
  if(display_w&&scalable&&!cellular){
    const double ratio=double(display_w)*display_h/(double(quality.width)*quality.height);
    quality.width=display_w;quality.height=display_h;
    quality.bitrate=std::clamp(int(quality.bitrate*ratio),4000000,25000000);
  }
  // Cell links buffer deeply: ramping toward 12 Mbps filled the queue, RTT reached seconds and the
  // estimate collapsed to a few hundred kbps, over and over. A lower ceiling keeps the queue short.
  if(cellular){quality.fps=std::min(quality.fps,60);quality.bitrate=std::min(quality.bitrate,4000000);quality.cellular=true;}
  quality.client=client;
  return quality;
}
// Cell links buffer deeply, so a session starts low and lets the estimate climb instead of
// filling the queue with an 8 Mbps burst. Other links may start fast.
inline int start_bitrate(const Quality& quality) {
  return std::min(quality.cellular?1500000:8000000,quality.bitrate);
}
// Healthy-path peak reference with 20% headroom; preserve the negotiated ceiling.
inline int media_start_bitrate(const Quality& quality,int stable_reference_bps) {
  return std::min(quality.bitrate,std::max(start_bitrate(quality),int(stable_reference_bps*.8)));
}
}
