// First person: the flashlight's beam in dusty air. A soft shaft (a row of faint round clouds along it, each facing the
// player) and specks of dust that hang in the room, slowly drift, and light up while the beam is on them. Everything has its
// place in the game's world, so both eyes see it there. Units: the game's, 100 a metre.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace questbeam {
struct V {
    float x, y, z;
};
inline V operator+(V a, V b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline V operator-(V a, V b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline V operator*(V a, float s) { return {a.x * s, a.y * s, a.z * s}; }
inline float dot(V a, V b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline float len(V a) { return std::sqrt(dot(a, a)); }
inline V cross(V a, V b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
inline V unit(V a) { return a * (1 / std::max(len(a), 1e-6f)); }
struct Corner {
    V at;
    uint8_t alpha;
    float s, t;
};
struct Beam {
    V lens, way;        // where it leaves the flashlight, and its direction (length 1)
    float spread;       // half its angle, radians
    float strength;     // 0..1
    V eye;              // the player's head
    float time;         // seconds
};
constexpr int kClouds = 20, kMostSpecks = 420, kSide = 64;
constexpr float kCell = 24, kReach = 400;

inline float smooth(float a, float b, float v) {
    v = std::clamp((v - a) / (b - a), 0.0f, 1.0f);
    return v * v * (3 - 2 * v);
}
inline uint32_t hash(int x, int y, int z) {
    uint32_t h = uint32_t(x) * 0x8DA6B343u ^ uint32_t(y) * 0xD8163841u ^ uint32_t(z) * 0xCB1AB31Fu;
    h ^= h >> 15, h *= 0x2C1B3C6Du, h ^= h >> 12, h *= 0x297A2D39u, h ^= h >> 15;
    return h;
}
inline float part(uint32_t h, int k) { return float((h >> (6 * k)) & 63) / 64.0f; }  // k: 0..4
// A square of half size `r` at `at` that faces `eye`, its corners turned by `spin`.
inline void square(std::vector<Corner>& out, V at, V eye, float r, float spin, float alpha) {
    const int a = int(std::lround(std::clamp(alpha, 0.0f, 1.0f) * 255));
    if (a <= 0) return;
    const V n = unit(eye - at), side = unit(cross(std::fabs(n.y) < 0.95f ? V{0, 1, 0} : V{1, 0, 0}, n)), up = cross(n, side);
    const float c = std::cos(spin) * r, s = std::sin(spin) * r;
    const V u = side * c + up * s, v = up * c - side * s;
    out.push_back({at - u - v, uint8_t(a), 0, 0});
    out.push_back({at + u - v, uint8_t(a), 1, 0});
    out.push_back({at + u + v, uint8_t(a), 1, 1});
    out.push_back({at - u + v, uint8_t(a), 0, 1});
}
inline void shaft(const Beam& b, std::vector<Corner>& out) {
    const float wide = std::tan(b.spread);
    float d = 6;
    for (int i = 0; i < kClouds; i++, d *= 1.25f) {
        const V at = b.lens + b.way * d;
        const float r = 5 + d * wide * 1.45f;
        // Thinner with the distance; none where the player's head is in it.
        const float a = 0.24f / std::sqrt(r) * std::exp(-d / 420) * smooth(0.6f, 1.6f, len(at - b.eye) / r) * b.strength;
        square(out, at, b.eye, r, float(i) * 2.4f + b.time * (i & 1 ? 0.05f : -0.04f), a);
    }
}
// One speck a cell, in most of them: where it hangs, slowly moving.
inline bool speckAt(int x, int y, int z, float t, V& at) {
    const uint32_t h = hash(x, y, z);
    if (part(h, 0) > 0.8f) return false;
    const float p1 = part(h, 1) * 6.28f, p2 = part(h, 2) * 6.28f, p3 = part(h, 3) * 6.28f;
    at = {(float(x) + part(h, 1)) * kCell + 9 * std::sin(t * 0.21f + p2), (float(y) + part(h, 2)) * kCell + 7 * std::sin(t * 0.16f + p3),
          (float(z) + part(h, 3)) * kCell + 9 * std::sin(t * 0.18f + p1)};
    return true;
}
// Longer along the way it flies.
inline void streak(std::vector<Corner>& out, V at, V eye, float r, V flown, float alpha) {
    const float l = len(flown) / 2;
    if (l < r) return square(out, at, eye, r, 0, alpha);
    const int a = int(std::lround(std::clamp(alpha, 0.0f, 1.0f) * 255));
    if (a <= 0) return;
    const V along = unit(flown), across = cross(along, unit(eye - at));
    if (len(across) < 0.1f) return square(out, at, eye, r, 0, alpha);
    const V u = along * (l + r), v = unit(across) * r;
    out.push_back({at - u - v, uint8_t(a), 0, 0});
    out.push_back({at + u - v, uint8_t(a), 1, 0});
    out.push_back({at + u + v, uint8_t(a), 1, 1});
    out.push_back({at - u + v, uint8_t(a), 0, 1});
}
struct Pull {  // the vacuum: its end, and where that points
    bool on = false;
    V end{0, 0, 0}, way{0, 0, 1};
};
constexpr float kPullReach = 270, kPullWide = 0.5f;
constexpr size_t kMostMoved = 700;
// The specks the vacuum has got hold of: they fly to its end and are gone; later others hang where they came from. Let go,
// they slow down and drift home.
struct Dust {
    struct Moved {
        int x, y, z;
        V at, speed;
        float wait, seen;  // seconds until another one takes its place; how far that has appeared
    };
    std::unordered_map<uint64_t, Moved> moved;
    float force = 0;  // 0..1: the vacuum runs
    unsigned eaten = 0;
    static uint64_t key(int x, int y, int z) { return uint64_t(uint32_t(x) & 0x1FFFFF) << 42 | uint64_t(uint32_t(y) & 0x1FFFFF) << 21 | (uint32_t(z) & 0x1FFFFF); }
    static bool reached(const Pull& p, V at) {
        const V d = at - p.end;
        const float a = dot(d, p.way);
        return a > -12 && a < kPullReach && len(d - p.way * a) < std::max(a, 0.0f) * kPullWide + 16;
    }
    void step(const Pull& p, float time, float dt) {
        force = std::clamp(force + (p.on ? dt * 5 : -dt * 3), 0.0f, 1.0f);
        if (p.on) {
            const V end = p.end + p.way * kPullReach;
            const float r = kPullReach * kPullWide + 16;
            const auto lo = [&](float a, float b) { return int(std::floor(std::min(a - 16, b - r) / kCell)); };
            const auto hi = [&](float a, float b) { return int(std::floor(std::max(a + 16, b + r) / kCell)); };
            for (int x = lo(p.end.x, end.x); x <= hi(p.end.x, end.x); x++)
                for (int y = lo(p.end.y, end.y); y <= hi(p.end.y, end.y); y++)
                    for (int z = lo(p.end.z, end.z); z <= hi(p.end.z, end.z) && moved.size() < kMostMoved; z++) {
                        V at;
                        if (!speckAt(x, y, z, time, at) || !reached(p, at)) continue;
                        moved.try_emplace(key(x, y, z), Moved{x, y, z, at, {0, 0, 0}, 0, 1});
                    }
        }
        for (auto it = moved.begin(); it != moved.end();) {
            Moved& m = it->second;
            V home{};
            speckAt(m.x, m.y, m.z, time, home);
            if (m.wait > 0) {
                m.wait -= dt;
                m.at = home, m.speed = {0, 0, 0}, m.seen = 0;
                ++it;
                continue;
            }
            m.seen = std::min(m.seen + dt * 0.8f, 1.0f);
            if (p.on && reached(p, m.at)) {
                const V to = p.end - m.at;
                const float far = len(to), fast = 130 + 30000 / (far + 45);
                const V dir = unit(to), swirl = cross(p.way, dir);  // they come in turning
                const V want = dir * fast + swirl * (fast * 0.45f);
                m.speed = m.speed + (want - m.speed) * std::min(dt * 7, 1.0f);
                if (far < std::max(10.0f, len(m.speed) * dt * 1.2f)) {
                    m.wait = 0.8f + 2.5f * part(hash(m.z, m.x, m.y), 1);
                    eaten++;
                    ++it;
                    continue;
                }
            } else {
                m.speed = m.speed * std::exp(-dt * 2.5f);
                m.at = m.at + (home - m.at) * (1 - std::exp(-dt * 0.7f));
                if (len(home - m.at) < 4 && len(m.speed) < 4 && m.seen >= 1) {
                    it = moved.erase(it);
                    continue;
                }
            }
            m.at = m.at + m.speed * dt;
            ++it;
        }
    }
};
inline float beamOn(const Beam& b, V at) {  // how much of the light falls there
    const float wide = std::tan(b.spread), along = dot(at - b.lens, b.way);
    if (b.strength <= 0 || along < 4 || along > kReach) return 0;
    const float off = len(at - b.lens - b.way * along) / (along * wide + 3);
    return b.strength * (1 - smooth(0.55f, 1.1f, off)) * std::exp(-along / 230) * (1 - smooth(kReach * 0.7f, kReach, along));
}
// `most`: what the menu has chosen. Specks at the vacuum show without the light, too.
inline void flying(const Beam& b, const Dust& dust, const Pull& p, float most, std::vector<Corner>& out) {
    for (const auto& [k, m] : dust.moved) {
        if (m.wait > 0) continue;
        const float away = len(m.at - b.eye), near = 0.5f * most * dust.force * std::exp(-len(m.at - p.end) / 130) * smooth(5, 60, len(m.speed));
        const uint32_t h = hash(m.x, m.y, m.z);
        float a = 1.3f * std::max(beamOn(b, m.at), near) * m.seen * smooth(18, 40, away), size = 0.4f + 0.55f * part(h, 4);
        if (const float least = away * 0.0016f; size < least) a *= size * size / (least * least), size = least;
        if (a < 0.03f) continue;
        streak(out, m.at, b.eye, size, m.speed * 0.022f, a);
    }
}
inline void specks(const Beam& b, const Dust& dust, std::vector<Corner>& out) {
    const float wide = std::tan(b.spread);
    const V end = b.lens + b.way * kReach;
    const float r = kReach * wide + 12;
    const auto lo = [&](float p, float q) { return int(std::floor((std::min(p - 12, q - r)) / kCell)); };
    const auto hi = [&](float p, float q) { return int(std::floor((std::max(p + 12, q + r)) / kCell)); };
    int count = 0;
    for (int x = lo(b.lens.x, end.x); x <= hi(b.lens.x, end.x); x++)
        for (int y = lo(b.lens.y, end.y); y <= hi(b.lens.y, end.y); y++)
            for (int z = lo(b.lens.z, end.z); z <= hi(b.lens.z, end.z); z++) {
                // Far from the shaft: nothing of this cell can be lit.
                const V mid{(x + 0.5f) * kCell, (y + 0.5f) * kCell, (z + 0.5f) * kCell};
                const float am = dot(mid - b.lens, b.way);
                if (am < -kCell || am > kReach + kCell || len(mid - b.lens - b.way * am) > std::max(am, 0.0f) * wide + 1.5f * kCell) continue;
                V at;
                if (!speckAt(x, y, z, b.time, at) || (!dust.moved.empty() && dust.moved.count(Dust::key(x, y, z)))) continue;
                const float lit = beamOn(b, at), t = b.time;
                if (lit <= 0) continue;
                const uint32_t h = hash(x, y, z);
                const float away = len(at - b.eye);
                float a = 1.3f * lit * (0.65f + 0.35f * std::sin(t * 1.3f + part(h, 1) * 18.8f)) * smooth(18, 40, away);
                float size = 0.4f + 0.55f * part(h, 4);
                if (const float least = away * 0.0016f; size < least) a *= size * size / (least * least), size = least;  // not under a point
                if (a < 0.03f) continue;
                square(out, at, b.eye, size, 0, a);
                if (++count >= kMostSpecks) return;
            }
}
// The clouds' texture (I8, the console's 8x4 blocks): round and soft, a little uneven, which also hides the colour's steps.
inline void cloud(uint8_t* out) {
    const auto noise = [](float x, float y, int seed) {
        const int ix = int(std::floor(x)), iy = int(std::floor(y));
        const float fx = smooth(0, 1, x - float(ix)), fy = smooth(0, 1, y - float(iy));
        const auto v = [&](int i, int j) { return part(hash(ix + i, iy + j, seed), 1); };
        return (v(0, 0) * (1 - fx) + v(1, 0) * fx) * (1 - fy) + (v(0, 1) * (1 - fx) + v(1, 1) * fx) * fy;
    };
    for (int y = 0; y < kSide; y++)
        for (int x = 0; x < kSide; x++) {
            const float u = (float(x) + 0.5f) / kSide * 2 - 1, v = (float(y) + 0.5f) / kSide * 2 - 1, r = std::sqrt(u * u + v * v);
            const float round = std::exp(-3.2f * r * r) * (1 - smooth(0.75f, 0.98f, r));
            const float haze = 0.62f + 0.3f * noise(u * 3 + 9, v * 3 + 9, 1) + 0.18f * noise(u * 7 + 9, v * 7 + 9, 2) + 0.12f * (part(hash(x, y, 3), 2) - 0.5f);
            out[(y / 4) * (kSide / 8) * 32 + (x / 8) * 32 + (y % 4) * 8 + x % 8] = uint8_t(std::lround(std::clamp(round * haze, 0.0f, 1.0f) * 255));
        }
}
// A speck's: a small round dot.
inline void dotted(uint8_t* out) {
    for (int y = 0; y < kSide; y++)
        for (int x = 0; x < kSide; x++) {
            const float u = (float(x) + 0.5f) / kSide * 2 - 1, v = (float(y) + 0.5f) / kSide * 2 - 1;
            out[(y / 4) * (kSide / 8) * 32 + (x / 8) * 32 + (y % 4) * 8 + x % 8] = uint8_t(std::lround(255 * (1 - smooth(0.25f, 0.95f, std::sqrt(u * u + v * v)))));
        }
}
}  // namespace questbeam
