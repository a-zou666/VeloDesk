#pragma once
#include <algorithm>
#include <cstdint>
#include <optional>

namespace rdpplus {
// Low-bandwidth ladder for the encoded video size. At a few Mbps a 1728x1080 stream can only
// carry ~20-40 frames a second at readable detail, and the host slows capture to that, which
// feels laggy. A smaller picture keeps the frame rate up. Only the encoded size changes: the
// session geometry that input and cursor positions use stays the full capture size.
class ScaleLadder {
 public:
  static constexpr int levels=3;
  static constexpr int percent[levels]={100,80,65};
  static constexpr double bits_per_pixel=0.04;
  static constexpr int64_t down_after_ms=3000,up_after_ms=2000;
  ScaleLadder(int base_width,int base_height,int fps,int ceiling_bps):w_(base_width),h_(base_height),ceiling_(ceiling_bps) {
    down_fps_=std::min(15.0,double(fps));
    // Never ask for more than the session is configured for, nor than the ceiling could carry.
    up_fps_=std::min<double>(30.0,fps);
  }
  static int even(int value) { return std::max(2,value&~1); }
  static int width(int base,int level) { return even(base*percent[std::clamp(level,0,levels-1)]/100); }
  int width(int level) const { return width(w_,level); }
  int height(int level) const { return width(h_,level); }
  int level() const { return level_; }
  bool same_base(int base_width,int base_height) const { return w_==base_width&&h_==base_height; }
  // The caller could not apply a level; keep the ladder in step with what is actually encoded.
  void hold(int level) { level_=level;low_since_.reset();high_since_.reset(); }
  // Frames per second the rate carries at `bits_per_pixel`, at a ladder level's size.
  double fps_at(int level,double bps) const { return bps/(bits_per_pixel*double(width(level))*height(level)); }
  // Feed the encoder's target rate; returns the new level when it changed.
  std::optional<int> update(int64_t now,uint32_t target_bps) {
    if(!target_bps)return std::nullopt;
    const double bps=target_bps;
    const bool low=level_+1<levels&&fps_at(level_,bps)<down_fps_;
    // A ceiling that cannot reach the nominal rate at the larger size must not block stepping back up.
    const double up=level_>0?std::max(down_fps_,std::min(up_fps_,0.9*fps_at(level_-1,ceiling_))):0;
    const bool high=level_>0&&fps_at(level_-1,bps)>=up;
    if(!low)low_since_.reset();else if(!low_since_)low_since_=now;
    if(!high)high_since_.reset();else if(!high_since_)high_since_=now;
    int next=level_;
    if(low&&now-*low_since_>=down_after_ms)next=level_+1;
    else if(high&&now-*high_since_>=up_after_ms){
      next=level_-1;
      while(next>0&&fps_at(next-1,bps)>=std::max(down_fps_,std::min(up_fps_,0.9*fps_at(next-1,ceiling_))))--next;
    }
    if(next==level_)return std::nullopt;
    level_=next;low_since_.reset();high_since_.reset();return level_;
  }
 private:
  int w_,h_,ceiling_,level_=0;double down_fps_,up_fps_;
  std::optional<int64_t> low_since_,high_since_;
};
}
