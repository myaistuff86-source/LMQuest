// The VR options menu's pictures (quest_xr.cpp shows them): plain RGBA drawing with one of the headset's own fonts.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>
#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#include "quest_ttf.h"

namespace questmenu {
struct Picture {
    int w = 0, h = 0;
    std::vector<uint8_t> px;  // RGBA, sRGB, straight alpha, the top row first
    Picture(int w_, int h_) : w(w_), h(h_), px(size_t(w_) * size_t(h_) * 4) {}
    void dot(int x, int y, uint32_t rgb, float a) {
        if (x < 0 || y < 0 || x >= w || y >= h || a <= 0) return;
        uint8_t* p = &px[(size_t(y) * size_t(w) + size_t(x)) * 4];
        const float was = p[3] / 255.0f, all = a + was * (1 - a);
        for (int i = 0; i < 3; i++) p[i] = uint8_t(std::lround((((rgb >> (16 - 8 * i)) & 255) * a + p[i] * was * (1 - a)) / all));
        p[3] = uint8_t(std::lround(all * 255));
    }
    void box(float x0, float y0, float x1, float y1, float r, uint32_t rgb, float a) {
        for (int y = int(y0); y < int(y1); y++)
            for (int x = int(x0); x < int(x1); x++) {
                const float dx = std::max({x0 + r - x - 0.5f, x + 0.5f - (x1 - r), 0.0f}), dy = std::max({y0 + r - y - 0.5f, y + 0.5f - (y1 - r), 0.0f});
                dot(x, y, rgb, a * std::clamp(r + 0.5f - std::sqrt(dx * dx + dy * dy), 0.0f, 1.0f));
            }
    }
};
struct Font {
    std::vector<uint8_t> file;
    stbtt_fontinfo info{};
    bool good = false;
    bool load(const char* path) {
        FILE* f = std::fopen(path, "rb");
        if (!f) return false;
        std::fseek(f, 0, SEEK_END);
        const long n = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        file.resize(size_t(std::max(n, 0L)));
        const bool all = n > 1000 && std::fread(file.data(), 1, file.size(), f) == file.size();
        std::fclose(f);
        const int at = all ? stbtt_GetFontOffsetForIndex(file.data(), 0) : -1;
        return good = at >= 0 && stbtt_InitFont(&info, file.data(), at) != 0;
    }
    // Draws from x (or centred on it, or up to it) with the line's baseline at y; returns the width.
    enum Align { Left, Centre, Right };
    float text(Picture* to, const std::string& s, float x, float y, float size, uint32_t rgb, float a = 1, Align align = Left) const {
        if (!good) return 0;
        const float k = stbtt_ScaleForPixelHeight(&info, size);
        float width = 0;
        for (size_t i = 0; i < s.size(); i++) {
            int adv = 0, lsb = 0;
            stbtt_GetCodepointHMetrics(&info, uint8_t(s[i]), &adv, &lsb);
            width += k * float(adv + (i + 1 < s.size() ? stbtt_GetCodepointKernAdvance(&info, uint8_t(s[i]), uint8_t(s[i + 1])) : 0));
        }
        if (!to) return width;
        float at = align == Left ? x : align == Centre ? x - width / 2 : x - width;
        for (size_t i = 0; i < s.size(); i++) {
            int w = 0, h = 0, ox = 0, oy = 0, adv = 0, lsb = 0;
            const float part = at - std::floor(at);
            if (unsigned char* g = stbtt_GetCodepointBitmapSubpixel(&info, k, k, part, 0, uint8_t(s[i]), &w, &h, &ox, &oy)) {
                for (int gy = 0; gy < h; gy++)
                    for (int gx = 0; gx < w; gx++) to->dot(int(std::floor(at)) + ox + gx, int(y) + oy + gy, rgb, a * g[gy * w + gx] / 255.0f);
                stbtt_FreeBitmap(g, nullptr);
            }
            stbtt_GetCodepointHMetrics(&info, uint8_t(s[i]), &adv, &lsb);
            at += k * float(adv + (i + 1 < s.size() ? stbtt_GetCodepointKernAdvance(&info, uint8_t(s[i]), uint8_t(s[i + 1])) : 0));
        }
        return width;
    }
};
struct Row {
    std::string name, value;  // no value: something to press
    std::string help;
    bool usable = true;
};
constexpr int kMenuW = 1024, kMenuH = 1356, kCardW = 768, kCardH = 96;

// As much of it as fits into `wide`, with dots for the rest.
inline std::string fit(const Font& font, const std::string& s, float size, float wide) {
    if (font.text(nullptr, s, 0, 0, size, 0) <= wide) return s;
    std::string part = s;
    while (!part.empty() && font.text(nullptr, part + "...", 0, 0, size, 0) > wide) part.pop_back();
    return part + "...";
}
constexpr const char* kMenuFoot = "Stick: choose and change     A: press     B: close";
inline Picture drawMenu(const Font& font, const std::vector<Row>& rows, int chosen, const char* title = "VR options", int high = kMenuH,
                        const std::vector<std::string>& notes = {}, const char* under = kMenuFoot) {
    Picture p(kMenuW, high);
    p.box(0, 0, kMenuW, float(high), 36, 0x14201A, 0.96f);
    font.text(&p, title, 48, 84, 60, 0x8CF09A);
    const float top = 122, step = 61;
    for (size_t i = 0; i < rows.size(); i++) {
        const float y = top + step * float(i);
        const bool on = int(i) == chosen;
        if (on) p.box(28, y, kMenuW - 28, y + step - 5, 14, 0x2F6B3F, 1);
        const uint32_t rgb = !rows[i].usable ? 0x6D7A71 : on ? 0xFFFFFF : 0xD5E2D8;
        const std::string name = fit(font, rows[i].name, 38, rows[i].value.empty() ? 900.0f : 540.0f);
        const float left = kMenuW - 52 - 52 - 40 - font.text(&p, name, 52, y + 40, 38, rgb);
        if (!rows[i].value.empty()) {
            const std::string value = fit(font, rows[i].value, 38, left - 70);
            font.text(&p, on ? "<  " + value + "  >" : value, kMenuW - 52, y + 40, 38, rgb, 1, Font::Right);
        }
    }
    const float foot = top + step * float(rows.size()) + 18;
    if (chosen >= 0 && chosen < int(rows.size())) {  // on two lines if it must
        const std::string& s = rows[size_t(chosen)].help;
        size_t cut = s.size();
        while (cut != s.npos && cut && font.text(nullptr, s.substr(0, cut), 0, 0, 31, 0) > kMenuW - 60) cut = s.rfind(' ', cut - 1);
        if (cut == s.npos || !cut) cut = s.size();
        font.text(&p, fit(font, s.substr(0, cut), 31, kMenuW - 60), kMenuW / 2.0f, foot + 30, 31, 0xF2E6A8, 1, Font::Centre);
        if (cut < s.size()) font.text(&p, fit(font, s.substr(cut + 1), 31, kMenuW - 60), kMenuW / 2.0f, foot + 66, 31, 0xF2E6A8, 1, Font::Centre);
    }
    for (size_t i = 0; i < notes.size(); i++)
        font.text(&p, fit(font, notes[i], 30, kMenuW - 60), kMenuW / 2.0f, foot + (rows.empty() ? 40.0f : 124.0f) + 40 * float(i), 30, 0xC3D0C6, 1, Font::Centre);
    font.text(&p, under, kMenuW / 2.0f, float(high) - 26, 30, 0x9FB3A5, 1, Font::Centre);
    return p;
}
inline Picture drawCard(const Font& font, const std::string& s) {
    Picture p(kCardW, kCardH);
    p.box(0, 0, kCardW, kCardH, 30, 0x14201A, 0.92f);
    font.text(&p, s, kCardW / 2.0f, 62, 44, 0x8CF09A, 1, Font::Centre);
    return p;
}
// A plain handheld for the Game Boy Horror's picture: its screen's middle lies kBoyDrop (of the width) above the middle.
constexpr float kBoyDrop = 0.13f;
inline Picture drawHandheld() {
    Picture p(620, 560);
    p.box(0, 0, 620, 560, 46, 0x6A5C86, 1);
    p.box(10, 10, 610, 550, 40, 0x7D6E9C, 1);
    p.box(36, 52, 584, 350, 22, 0x1B1822, 1);  // around the screen
    p.box(82, 428, 182, 462, 8, 0x2A2533, 1);  // the cross
    p.box(115, 395, 149, 495, 8, 0x2A2533, 1);
    p.box(430, 436, 486, 492, 28, 0xB04A6A, 1);
    p.box(510, 398, 566, 454, 28, 0xB04A6A, 1);
    p.box(244, 486, 298, 502, 8, 0x4B4160, 1);
    p.box(322, 486, 376, 502, 8, 0x4B4160, 1);
    return p;
}
// Black with a soft hole: its clear part is a quarter of the picture's half.
constexpr int kTunnel = 1024;
constexpr float kTunnelHole = 0.25f;
inline Picture drawTunnel() {
    Picture p(kTunnel, kTunnel);
    for (int y = 0; y < kTunnel; y++)
        for (int x = 0; x < kTunnel; x++) {
            const float dx = (x + 0.5f) / (kTunnel / 2) - 1, dy = (y + 0.5f) / (kTunnel / 2) - 1;
            const float t = std::clamp((std::sqrt(dx * dx + dy * dy) - kTunnelHole) / (kTunnelHole * 0.45f), 0.0f, 1.0f);
            p.px[(size_t(y) * kTunnel + size_t(x)) * 4 + 3] = uint8_t(std::lround(255 * t * t * (3 - 2 * t)));
        }
    return p;
}
// A hit: red over the whole view, thin in the middle and thicker to the edges. `strength`: 1 to 0.
constexpr int kHit = 96;
inline Picture drawHit(float strength) {
    Picture p(kHit, kHit);
    for (int y = 0; y < kHit; y++)
        for (int x = 0; x < kHit; x++) {
            const float dx = (x + 0.5f) / (kHit / 2) - 1, dy = (y + 0.5f) / (kHit / 2) - 1;
            const float t = std::clamp((std::sqrt(dx * dx + dy * dy) - 0.08f) / 0.4f, 0.0f, 1.0f);
            uint8_t* px = &p.px[(size_t(y) * kHit + size_t(x)) * 4];
            px[0] = 215, px[1] = 16, px[2] = 12;
            px[3] = uint8_t(std::lround(255 * std::clamp(strength, 0.0f, 1.0f) * (0.17f + 0.30f * t * t * (3 - 2 * t))));
        }
    return p;
}
}  // namespace questmenu
