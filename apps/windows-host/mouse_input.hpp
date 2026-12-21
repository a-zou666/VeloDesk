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

// Raw pointer counts, exactly like a local mouse: games that read raw input
// (Minecraft, FPS titles) see a relative delta instead of a cursor warp.
inline std::optional<INPUT> relative_mouse_input(int dx,int dy) {
  if(dx<-32767||dx>32767||dy<-32767||dy>32767)return {};
  if(!dx&&!dy)return {};
  INPUT in{};in.type=INPUT_MOUSE;
  in.mi.dx=dx;in.mi.dy=dy;
  // Keep every count: coalescing reshapes a fast flick and games that read raw
  // input then see a different delta than the client sent.
  in.mi.dwFlags=MOUSEEVENTF_MOVE|MOUSEEVENTF_MOVE_NOCOALESCE;
  return in;
}
