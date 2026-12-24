#pragma once
#include <span>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>
namespace rdpplus {
// Text only, UTF-16LE, at most 32K code units. Empty text clears the clipboard.
constexpr size_t kMaxClipboardUnits = 32768;
constexpr size_t kMaxClipboardBytes = kMaxClipboardUnits * 2;

inline bool valid_clipboard(std::span<const uint8_t> b) {
  if (b.size() > kMaxClipboardBytes || b.size() % 2) return false;
  auto unit = [&](size_t i) { return uint16_t(b[i]) | (uint16_t(b[i + 1]) << 8); };
  for (size_t i = 0; i < b.size(); i += 2) {
    auto c = unit(i);
    if (!c) return false;
    if (c >= 0xd800 && c <= 0xdbff) {
      if (i + 3 >= b.size()) return false;
      auto low = unit(i + 2);
      if (low < 0xdc00 || low > 0xdfff) return false;
      i += 2;
    } else if (c >= 0xdc00 && c <= 0xdfff) {
      return false;
    }
  }
  return true;
}

inline void append_utf16le(std::vector<uint8_t>& out, uint16_t unit) {
  out.push_back(uint8_t(unit & 0xff));
  out.push_back(uint8_t(unit >> 8));
}

// Stops at the first NUL unit, replaces unpaired UTF-16 surrogates with U+FFFD,
// and truncates without splitting a surrogate pair to <= kMaxClipboardUnits.
inline std::vector<uint8_t> sanitize_clipboard_utf16(const uint16_t* data, size_t max_units) {
  std::vector<uint8_t> out;
  if (!data || max_units == 0) return out;
  out.reserve((max_units < kMaxClipboardUnits ? max_units : kMaxClipboardUnits) * 2);
  size_t units = 0;
  for (size_t i = 0; i < max_units && units < kMaxClipboardUnits; ++i) {
    const uint16_t c = data[i];
    if (!c) break;
    if (c >= 0xd800 && c <= 0xdbff) {
      if (i + 1 < max_units) {
        const uint16_t low = data[i + 1];
        if (low >= 0xdc00 && low <= 0xdfff) {
          if (units + 2 > kMaxClipboardUnits) break;
          append_utf16le(out, c);
          append_utf16le(out, low);
          units += 2;
          ++i;
          continue;
        }
      }
      append_utf16le(out, 0xfffd);
      ++units;
    } else if (c >= 0xdc00 && c <= 0xdfff) {
      append_utf16le(out, 0xfffd);
      ++units;
    } else {
      append_utf16le(out, c);
      ++units;
    }
  }
  return out;
}

inline std::vector<uint8_t> sanitize_clipboard_utf16(std::u16string_view text) {
  return sanitize_clipboard_utf16(reinterpret_cast<const uint16_t*>(text.data()), text.size());
}

inline std::vector<uint8_t> sanitize_clipboard_utf16(const wchar_t* data, size_t max_units) {
  static_assert(sizeof(wchar_t) == sizeof(uint16_t), "wchar_t must be 16-bit");
  return sanitize_clipboard_utf16(reinterpret_cast<const uint16_t*>(data), max_units);
}

// Normalizes bare LF (0x000A) to CRLF (0x000D 0x000A) for Win32 CF_UNICODETEXT.
// Already-CRLF Windows text is returned unchanged.
inline std::vector<uint8_t> normalize_clipboard_crlf_utf16(std::span<const uint8_t> b) {
  if (b.empty() || b.size() % 2) return {};
  auto unit = [&](size_t i) { return uint16_t(b[i]) | (uint16_t(b[i + 1]) << 8); };
  std::vector<uint8_t> out;
  out.reserve(b.size());
  uint16_t prev = 0;
  for (size_t i = 0; i < b.size(); i += 2) {
    const uint16_t c = unit(i);
    if (c == 0x000a && prev != 0x000d) append_utf16le(out, 0x000d);
    append_utf16le(out, c);
    prev = c;
  }
  return out;
}
}
