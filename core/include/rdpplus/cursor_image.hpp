#pragma once
#include <algorithm>
#include <cstdint>
#include <deque>
#include <vector>
#include "rdpplus/protocol.hpp"

namespace rdpplus {
// Cursor image chunk payload (little endian):
//   id(4) width(2) height(2) hot_x(2) hot_y(2) scale_q10(2) chunk(2) chunks(2) data...
// `chunks == 0` with zero size selects an image the client already holds.
// Pixels are BGRA with premultiplied alpha, at most 64x64. `scale_q10` is the
// size of one image pixel in video pixels, times 1024.
inline constexpr size_t cursor_header_size = 18;
inline constexpr size_t cursor_chunk_data = max_payload - cursor_header_size;
inline constexpr int cursor_max_side = 64;
inline constexpr size_t cursor_cache_size = 64;

struct CursorImage {
  uint32_t id = 0;
  int width = 0, height = 0, hot_x = 0, hot_y = 0, scale_q10 = 1024;
  std::vector<uint8_t> bgra;
};

inline bool valid_cursor_image(const CursorImage& image) {
  return image.id && image.width >= 1 && image.height >= 1 && image.width <= cursor_max_side &&
         image.height <= cursor_max_side && image.hot_x >= 0 && image.hot_y >= 0 &&
         image.hot_x < image.width && image.hot_y < image.height && image.scale_q10 >= 64 &&
         image.scale_q10 <= 8192 && image.bgra.size() == size_t(image.width) * image.height * 4;
}

inline std::vector<std::vector<uint8_t>> cursor_image_payloads(const CursorImage& image) {
  if (!valid_cursor_image(image)) return {};
  const size_t chunks = (image.bgra.size() + cursor_chunk_data - 1) / cursor_chunk_data;
  std::vector<std::vector<uint8_t>> out;
  for (size_t i = 0; i < chunks; ++i) {
    std::vector<uint8_t> p;
    put(p, image.id, 4); put(p, image.width, 2); put(p, image.height, 2); put(p, image.hot_x, 2);
    put(p, image.hot_y, 2); put(p, image.scale_q10, 2); put(p, i, 2); put(p, chunks, 2);
    const size_t begin = i * cursor_chunk_data, end = std::min(image.bgra.size(), begin + cursor_chunk_data);
    p.insert(p.end(), image.bgra.begin() + begin, image.bgra.begin() + end);
    out.push_back(std::move(p));
  }
  return out;
}

inline std::vector<uint8_t> cursor_select_payload(uint32_t id) {
  std::vector<uint8_t> p; put(p, id, 4); put(p, 0, 14); return p;
}

// Mirrors the client's bounded cache: both evict the oldest of 64 images, and the
// reliable ordered channel keeps the two sides in the same order.
class CursorCacheMirror {
 public:
  bool contains(uint32_t id) const { for (auto v : ids_) if (v == id) return true; return false; }
  void insert(uint32_t id) { if (contains(id)) return; ids_.push_back(id); if (ids_.size() > cursor_cache_size) ids_.pop_front(); }
  void clear() { ids_.clear(); }
 private:
  std::deque<uint32_t> ids_;
};

// FNV-1a over geometry and pixels; never zero.
inline uint32_t cursor_id(const CursorImage& image) {
  uint32_t h = 2166136261u;
  auto mix = [&](uint32_t v) { for (int i = 0; i < 4; ++i) { h = (h ^ uint8_t(v >> (8 * i))) * 16777619u; } };
  mix(uint32_t(image.width)); mix(uint32_t(image.height)); mix(uint32_t(image.hot_x)); mix(uint32_t(image.hot_y));
  for (auto b : image.bgra) h = (h ^ b) * 16777619u;
  return h ? h : 1;
}
}
