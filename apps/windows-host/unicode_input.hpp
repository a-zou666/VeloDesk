#pragma once
#include "rdpplus/text.hpp"

inline std::optional<std::vector<INPUT>> unicode_input(std::span<const uint8_t> bytes) {
  auto units=rdpplus::text_units(bytes);if(!units)return std::nullopt;
  std::vector<INPUT> events;
  for(auto unit:*units){
    INPUT down{};down.type=INPUT_KEYBOARD;down.ki.wScan=unit;down.ki.dwFlags=KEYEVENTF_UNICODE;
    events.push_back(down);down.ki.dwFlags|=KEYEVENTF_KEYUP;events.push_back(down);
  }
  return events;
}
