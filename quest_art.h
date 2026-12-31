// The display's own picture of the Game Boy Horror, read from the running game's memory: GameCube texture to RGBA.
#pragma once
#include <cstdint>
#include <cstddef>
#include <vector>

namespace questart {
struct Art {
    int w = 0, h = 0;
    std::vector<uint8_t> px;          // RGBA, the top row first
    float hole[4] = {0, 0, 1, 1};     // its screen: left, top, right, bottom, parts of its size
    float part = 1, offX = 0, offY = 0;  // its width in the display's whole Game Boy, and its middle from that one's, in those widths
};
// k times as large, between the points by Catmull-Rom curves (colours times alpha, so that clear edges stay clean).
inline void enlarge(const std::vector<uint8_t>& in, int w, int h, int k, std::vector<uint8_t>& out) {
    out.assign(size_t(w * k) * size_t(h * k) * 4, 0);
    const auto weights = [](float t, float* c) {
        c[0] = ((-t + 2) * t - 1) * t / 2, c[1] = ((3 * t - 5) * t * t + 2) / 2, c[2] = ((-3 * t + 4) * t + 1) * t / 2, c[3] = (t - 1) * t * t / 2;
    };
    const auto kept = [](int v, int n) { return v < 0 ? 0 : v >= n ? n - 1 : v; };
    for (int y = 0; y < h * k; y++)
        for (int x = 0; x < w * k; x++) {
            const float fx = (float(x) + 0.5f) / float(k) + 1.5f, fy = (float(y) + 0.5f) / float(k) + 1.5f;  // (+2: never below zero)
            const int ix = int(fx) - 2, iy = int(fy) - 2;
            float cx[4], cy[4], sum[4] = {};
            weights(fx - float(ix + 2), cx);
            weights(fy - float(iy + 2), cy);
            for (int j = 0; j < 4; j++)
                for (int i = 0; i < 4; i++) {
                    const uint8_t* p = &in[(size_t(kept(iy + j - 1, h)) * size_t(w) + size_t(kept(ix + i - 1, w))) * 4];
                    const float f = cx[i] * cy[j], a = float(p[3]) / 255;
                    for (int c = 0; c < 3; c++) sum[c] += f * a * float(p[c]);
                    sum[3] += f * a;
                }
            uint8_t* to = &out[(size_t(y) * size_t(w * k) + size_t(x)) * 4];
            const auto byte = [](float v) { return uint8_t(v < 0 ? 0 : v > 255 ? 255 : v + 0.5f); };
            if (sum[3] > 0.004f)
                for (int c = 0; c < 3; c++) to[c] = byte(sum[c] / sum[3]);
            to[3] = byte(sum[3] * 255);
        }
}
// palette: big-endian entries, format 0 IA8, 1 RGB565, 2 RGB5A3.
inline bool decode(int fmt, int w, int h, const uint8_t* src, size_t bytes, const uint8_t* pal, int palFmt, int palN, std::vector<uint8_t>& out) {
    if (w <= 0 || h <= 0 || w > 1024 || h > 1024) return false;
    out.assign(size_t(w) * size_t(h) * 4, 0);
    const auto put = [&](int x, int y, int r, int g, int b, int a) {
        if (x >= w || y >= h) return;
        uint8_t* p = &out[(size_t(y) * size_t(w) + size_t(x)) * 4];
        p[0] = uint8_t(r), p[1] = uint8_t(g), p[2] = uint8_t(b), p[3] = uint8_t(a);
    };
    const auto x5 = [](int v) { return (v << 3) | (v >> 2); };
    const auto x6 = [](int v) { return (v << 2) | (v >> 4); };
    const auto c565 = [&](int v, int* c) { c[0] = x5(v >> 11 & 31), c[1] = x6(v >> 5 & 63), c[2] = x5(v & 31), c[3] = 255; };
    const auto c5a3 = [&](int v, int* c) {
        if (v & 0x8000) c[0] = x5(v >> 10 & 31), c[1] = x5(v >> 5 & 31), c[2] = x5(v & 31), c[3] = 255;
        else c[0] = (v >> 8 & 15) * 17, c[1] = (v >> 4 & 15) * 17, c[2] = (v & 15) * 17, c[3] = (v >> 12 & 7) * 255 / 7;
    };
    const auto be = [](const uint8_t* p) { return int(p[0]) << 8 | p[1]; };
    const auto entry = [&](int i, int* c) {
        if (i >= palN) {
            c[0] = c[1] = c[2] = c[3] = 0;
            return;
        }
        const int v = be(pal + 2 * i);
        if (palFmt == 0) c[0] = c[1] = c[2] = v & 255, c[3] = v >> 8;
        else if (palFmt == 1) c565(v, c);
        else c5a3(v, c);
    };
    int bw, bh, bb;  // a block: its size and bytes
    switch (fmt) {
    case 4: case 5: case 3: bw = 4, bh = 4, bb = 32; break;
    case 6: bw = 4, bh = 4, bb = 64; break;
    case 8: bw = 8, bh = 8, bb = 32; break;
    case 9: bw = 8, bh = 4, bb = 32; break;
    case 14: bw = 8, bh = 8, bb = 32; break;
    default: return false;
    }
    if ((fmt == 8 || fmt == 9) && (!pal || palN <= 0)) return false;
    if (size_t((w + bw - 1) / bw) * size_t((h + bh - 1) / bh) * size_t(bb) > bytes) return false;
    const uint8_t* s = src;
    for (int by = 0; by < h; by += bh)
        for (int bx = 0; bx < w; bx += bw, s += bb) {
            int c[4];
            if (fmt == 14) {
                for (int k = 0; k < 4; k++) {
                    const uint8_t* q = s + 8 * k;
                    const int a = be(q), b = be(q + 2);
                    int t[4][4];
                    c565(a, t[0]), c565(b, t[1]);
                    for (int i = 0; i < 3; i++) {
                        t[2][i] = a > b ? (2 * t[0][i] + t[1][i]) / 3 : (t[0][i] + t[1][i]) / 2;
                        t[3][i] = a > b ? (t[0][i] + 2 * t[1][i]) / 3 : (t[0][i] + t[1][i]) / 2;
                    }
                    t[2][3] = 255, t[3][3] = a > b ? 255 : 0;
                    for (int y = 0; y < 4; y++)
                        for (int x = 0; x < 4; x++) {
                            const int* v = t[q[4 + y] >> (6 - 2 * x) & 3];
                            put(bx + (k & 1) * 4 + x, by + (k >> 1) * 4 + y, v[0], v[1], v[2], v[3]);
                        }
                }
                continue;
            }
            for (int y = 0; y < bh; y++)
                for (int x = 0; x < bw; x++) {
                    const int i = y * bw + x;
                    if (fmt == 6) c[3] = s[2 * i], c[0] = s[2 * i + 1], c[1] = s[32 + 2 * i], c[2] = s[33 + 2 * i];
                    else if (fmt == 4) c565(be(s + 2 * i), c);
                    else if (fmt == 5) c5a3(be(s + 2 * i), c);
                    else if (fmt == 3) c[3] = s[2 * i], c[0] = c[1] = c[2] = s[2 * i + 1];
                    else if (fmt == 9) entry(s[i], c);
                    else entry(i & 1 ? s[i / 2] & 15 : s[i / 2] >> 4, c);
                    put(bx + x, by + y, c[0], c[1], c[2], c[3]);
                }
        }
    return true;
}
}  // namespace questart
