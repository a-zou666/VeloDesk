#pragma once
#include <windows.h>
#include <algorithm>
#include <optional>

inline std::optional<INPUT> absolute_mouse_input(int x,int y,int left,int top,int width,int height) {
  if(width<=0||height<=0||x<left||y<top||int64_t(x)>=int64_t(left)+width||int64_t(y)>=int64_t(top)+height)return {};
  INPUT in{};in.type=INPUT_MOUSE;
  // Aim at the pixel centre in Windows' 65536-unit virtual-desktop space.
  in.mi.dx=LONG(std::min<int64_t>(65535,(int64_t(x-left)*65536+32768)/width));
  in.mi.dy=LONG(std::min<int64_t>(65535,(int64_t(y-top)*65536+32768)/height));
  in.mi.dwFlags=MOUSEEVENTF_MOVE|MOUSEEVENTF_ABSOLUTE|MOUSEEVENTF_VIRTUALDESK;
  return in;
}
