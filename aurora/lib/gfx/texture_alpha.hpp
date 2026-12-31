#pragma once
// LMQuest: some texture packs lost what is see-through in the game's own pictures (glows, sparks, shadows): a faint or
// solid box then shows around them. A replacement is held against the original, and only where it covers what the
// original leaves clear is it cut back. Plain functions on RGBA8 pixels, without the graphics library.
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

namespace aurora::gfx::texalpha {
struct Source {                 // the game's own picture: how solid each point is
  uint32_t w = 0, h = 0;
  bool grey = false;            // I4/I8: the colour is the same number
  std::vector<uint8_t> a, most; // most: the largest of the point and its neighbours
};

// False: nothing in it is see-through.
inline bool measure(const uint8_t* rgba, uint32_t w, uint32_t h, bool grey, Source& out) {
  const size_t n = size_t(w) * h;
  size_t clear = 0;
  for (size_t i = 0; i < n; i++) clear += rgba[i * 4 + 3] < 200;
  if (n == 0 || clear * 50 < n) return false;
  out.w = w, out.h = h, out.grey = grey;
  out.a.resize(n), out.most.resize(n);
  for (size_t i = 0; i < n; i++) out.a[i] = rgba[i * 4 + 3];
  for (uint32_t y = 0; y < h; y++)
    for (uint32_t x = 0; x < w; x++) {
      uint8_t m = 0;
      for (int dy = -1; dy <= 1; dy++)
        for (int dx = -1; dx <= 1; dx++) m = std::max(m, out.a[size_t((y + dy + h) % h) * w + (x + dx + w) % w]);
      out.most[size_t(y) * w + x] = m;
    }
  return true;
}

inline float at(const std::vector<uint8_t>& v, const Source& s, float u, float t) {
  const float x = std::clamp(u * s.w - 0.5f, 0.0f, float(s.w - 1)), y = std::clamp(t * s.h - 0.5f, 0.0f, float(s.h - 1));
  const uint32_t x0 = uint32_t(x), y0 = uint32_t(y), x1 = std::min(x0 + 1, s.w - 1), y1 = std::min(y0 + 1, s.h - 1);
  const float fx = x - x0, fy = y - y0;
  const auto p = [&](uint32_t px, uint32_t py) { return float(v[size_t(py) * s.w + px]); };
  return (p(x0, y0) * (1 - fx) + p(x1, y0) * fx) * (1 - fy) + (p(x0, y1) * (1 - fx) + p(x1, y1) * fx) * fy;
}

enum class Fault { None, Haze, Solid };
// Haze: a little of it where the original has nothing. Solid: far more covered than in the original.
inline Fault judge(const Source& s, const uint8_t* px, uint32_t w, uint32_t h) {
  size_t haze = 0, solid = 0;
  for (uint32_t y = 0; y < h; y++)
    for (uint32_t x = 0; x < w; x++) {
      const uint8_t* p = px + (size_t(y) * w + x) * 4;
      const int v = s.grey ? std::max({p[0], p[1], p[2], p[3]}) : p[3];
      const float most = at(s.most, s, (x + 0.5f) / w, (y + 0.5f) / h);
      solid += v > most + 48;
      haze += most < 0.5f && v > 2;
    }
  const size_t n = size_t(w) * h;
  return solid * 25 > n ? Fault::Solid : haze * 50 > n ? Fault::Haze : Fault::None;
}

inline void repair(const Source& s, Fault f, uint8_t* px, uint32_t w, uint32_t h) {
  if (f == Fault::None) return;
  for (uint32_t y = 0; y < h; y++)
    for (uint32_t x = 0; x < w; x++) {
      uint8_t* p = px + (size_t(y) * w + x) * 4;
      const auto cap = uint8_t(at(f == Fault::Solid ? s.a : s.most, s, (x + 0.5f) / w, (y + 0.5f) / h) + 0.5f);
      for (int c = s.grey ? 0 : 3; c < 4; c++) p[c] = std::min(p[c], cap);
    }
}

// BC1 (kind 1) and BC3 (kind 3) to RGBA8.
inline void unpackBlocks(int kind, const uint8_t* in, uint32_t w, uint32_t h, uint8_t* out) {
  for (uint32_t by = 0; by < (h + 3) / 4; by++)
    for (uint32_t bx = 0; bx < (w + 3) / 4; bx++) {
      uint8_t al[8]{};
      uint64_t ai = 0;
      if (kind == 3) {
        al[0] = in[0], al[1] = in[1];
        for (int i = 2; i < 8; i++)
          al[i] = al[0] > al[1] ? uint8_t(((8 - i) * al[0] + (i - 1) * al[1]) / 7)
                                : i < 6 ? uint8_t(((6 - i) * al[0] + (i - 1) * al[1]) / 5) : i == 6 ? 0 : 255;
        for (int i = 0; i < 6; i++) ai |= uint64_t(in[2 + i]) << (8 * i);
        in += 8;
      }
      const uint32_t c0 = in[0] | in[1] << 8, c1 = in[2] | in[3] << 8;
      const uint32_t idx = uint32_t(in[4]) | uint32_t(in[5]) << 8 | uint32_t(in[6]) << 16 | uint32_t(in[7]) << 24;
      in += 8;
      uint8_t c[4][4];
      const auto open = [](uint32_t v, uint8_t* o) {
        const uint32_t r = v >> 11, g = v >> 5 & 63, b = v & 31;
        o[0] = uint8_t(r << 3 | r >> 2), o[1] = uint8_t(g << 2 | g >> 4), o[2] = uint8_t(b << 3 | b >> 2), o[3] = 255;
      };
      open(c0, c[0]), open(c1, c[1]);
      const bool four = kind == 3 || c0 > c1;
      for (int i = 0; i < 3; i++) {
        c[2][i] = four ? uint8_t((2 * c[0][i] + c[1][i]) / 3) : uint8_t((c[0][i] + c[1][i]) / 2);
        c[3][i] = four ? uint8_t((c[0][i] + 2 * c[1][i]) / 3) : 0;
      }
      c[2][3] = 255, c[3][3] = four ? 255 : 0;
      for (uint32_t y = 0; y < 4; y++)
        for (uint32_t x = 0; x < 4; x++) {
          const uint32_t i = y * 4 + x;
          if (by * 4 + y >= h || bx * 4 + x >= w) continue;
          uint8_t* o = out + (size_t(by * 4 + y) * w + bx * 4 + x) * 4;
          std::memcpy(o, c[idx >> (2 * i) & 3], 4);
          if (kind == 3) o[3] = al[ai >> (3 * i) & 7];
        }
    }
}
} // namespace aurora::gfx::texalpha
