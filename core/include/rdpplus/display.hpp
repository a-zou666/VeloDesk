#pragma once
#include <cstdint>

namespace rdpplus {
struct DisplayGeometry {
  int width=0, height=0, origin_x=0, origin_y=0, native_width=0, native_height=0;
  bool operator==(const DisplayGeometry&) const = default;
  bool contains(int x, int y) const { return x>=0 && y>=0 && x<width && y<height; }
  // Map both endpoints exactly, including the last pixel on downscaled desktops.
  static int scale(int value, int from, int to) {
    if(from<=1 || to<=0)return 0;
    const int64_t numerator=int64_t(value)*(to-1), half=(from-1)/2;
    return int((numerator+(numerator>=0?half:-half))/(from-1));
  }
  int native_x(int x) const { return origin_x + scale(x, width, native_width); }
  int native_y(int y) const { return origin_y + scale(y, height, native_height); }
  int remote_x(int x) const { return scale(x-origin_x, native_width, width); }
  int remote_y(int y) const { return scale(y-origin_y, native_height, height); }
};
}
