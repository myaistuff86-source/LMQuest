// Room portal culling fix (docs/RENDERING.md, "Rooms vanishing behind doorways").
//
// The game draws the room Luigi is in plus every room seen through a doorway ("portal").
// fn_8001333C computes a portal's screen rectangle: it transforms the doorway's four corners
// (fn_80018238) by the camera's projection*view matrix, divides by w and takes the bounding
// box, intersected with the parent room's rectangle. An empty result means the room behind
// the portal is not drawn this frame.
//
// It never clips against the near plane. When the camera is close to a doorway and some of
// its corners are behind the camera (w < 0), dividing by a negative w mirrors those corners
// to the opposite side of the screen, the box lands off screen and the whole room behind the
// doorway disappears (e.g. the upper foyer during the cutscene when Luigi first enters).
// The game only rejects the case where all four corners are behind.
//
// This wrapper runs the original and, only when the doorway straddles the near plane, replaces
// the rectangle with the box of the doorway quad clipped to the near plane (z >= -w in GX clip
// space), mapped to the screen and intersected with the parent the same way.
#include "port/settings.h"
#include "recomp/guest_util.h"
#include "recomp/hle.h"
#include "recomp/version.h"
#include "recomp/widescreen.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <iterator>
#include <string>

#ifdef __ANDROID__
float questCullMargin();  // quest_xr.cpp
#endif

namespace recomp {
namespace {

struct Clip {
    double x, y, z, w;
};

s16 rdS16(u32 a) { return s16(rd16(a)); }
void wrRect(u32 out, const s16 r[4]) {
    for (int i = 0; i < 4; i++) wr16(out + 2 * i, u16(r[i]));
}

void nearPlaneFix(Ctx& c, u32 portal, u32 out, u32 parent);

// Widescreen / field of view (docs/ENHANCEMENTS.md, "Portal rooms in widescreen"): rooms are
// drawn Hor+ (the projection's x row scaled by ws::factor(), both rows by the FOV ratio), but
// the portal rectangles come from the camera's unmodified projection*view matrix. Each room is
// drawn with GXSetScissor(rect) (fn_8001798C), and the GX HLE passes perspective scissors to
// Aurora unchanged (stretched to the window). A doorway's rectangle was therefore wider and
// shifted outwards relative to where the doorway is drawn: the part of the room behind it
// between the two was cut off and the clear colour showed through (the black slab in the
// gallery, map 6), and rooms visible only in the widened sides were culled (the rectangle was
// clamped to the 4:3 screen). Scaling the same rows of the matrix while the game computes the
// rectangle puts it in the drawn (Hor+) frame, which the stretched scissor matches exactly.
struct HorPlusScope {
    u32 mtx = 0;
    u32 saved[8] = {};
    explicit HorPlusScope(u32 m) {
        if (!ws::adjusting()) return;
        // The game camera (lbl_803A3820): full-screen viewport, as fn_80008D58's hook checks.
        const u32 cam = VA(0x803A3820);
        const u32 vpX = rd32(cam + VOFF(0x1EC, 0x1F8)), vpW = rd32(cam + VOFF(0x1F4, 0x200));
        if ((vpX != 0 || vpW < 640) && !ws::splitHalf(float(vpX), float(vpW))) return;  // or a 2-player half
        const float fovY = gu::rdf(cam + 0x90) * 3.14159265f / 180.0f;
        const float r = fovY > 0.0f ? ws::fovRatio(1.0f / std::tan(fovY * 0.5f)) : 1.0f;
        const float sx = ws::factor() * r;
        if (sx == 1.0f && r == 1.0f) return;
        mtx = m;
        for (int j = 0; j < 8; j++) {
            saved[j] = rd32(m + 4 * j);
            gu::wrf(m + 4 * j, std::bit_cast<float>(saved[j]) * (j < 4 ? sx : r));
        }
    }
    ~HorPlusScope() {
        for (int j = 0; mtx && j < 8; j++) wr32(mtx + 4 * j, saved[j]);
    }
};

}  // namespace

#ifdef __ANDROID__
// LMQuest's first person looks anywhere, so a room behind an open doorway is drawn whether or not
// the game's camera sees the doorway (the gallery over the foyer vanished whenever it left that view). Only the first
// time in each walk through the rooms: after that the game's own result, with which its walk ends.
namespace {
u32 sPortals[64], sPortalCount = 0, sWalks = 0, sWalkKey[3];
float sDoors[24][3], sLastDoors[24][3];
int sDoorCount = 0, sLastDoorCount = 0;
bool wholeRoom(Ctx& c, u32 portal, u32 out, u32 parent, u32 sp) {
    if (questCullMargin() <= 1.0f) return false;
    if (sPortalCount && sWalkKey[0] == portal && sWalkKey[1] == parent && sWalkKey[2] == sp && sWalks < 8) {
        sPortalCount = 0;  // the walk starts again (another view)
        sWalks++;
    }
    for (u32 i = 0; i < sPortalCount; i++)
        if (sPortals[i] == portal) return false;
    if (sPortalCount >= std::size(sPortals)) return false;
    if (!sPortalCount) sWalkKey[0] = portal, sWalkKey[1] = parent, sWalkKey[2] = sp;
    sPortals[sPortalCount++] = portal;
    if (s8(gu::call(c, GU_SYM("fn_8001B278"), {rd32(portal + 4)})) != 0) return false;  // its door is shut
    if (sDoorCount < int(std::size(sDoors))) {
        static const u32 corners = hleAlloc(4 * 12);
        gu::call(c, GU_SYM("fn_80018238"), {portal, corners});
        float* m = sDoors[sDoorCount++];
        m[0] = m[1] = m[2] = 0;
        for (int i = 0; i < 12; i++) m[i % 3] += gu::rdf(corners + 4 * i) / 4;
    }
    s16 screen[4];
    for (int i = 0; i < 4; i++) screen[i] = rdS16(VA(0x803A3C98) + 2 * i);
    wrRect(out, screen);
    return true;
}
}  // namespace
void questPortalsDone() {  // once a frame
    if (sDoorCount) std::copy(&sDoors[0][0], &sDoors[0][0] + 3 * sDoorCount, &sLastDoors[0][0]);
    sLastDoorCount = sDoorCount;
    sPortalCount = sWalks = 0;
    sDoorCount = 0;
}
// Right before the main view is drawn: the list of rooms to draw (0x14 bytes each: +0 how far faded in, 255 whole; +4 the
// model), completed. The game leaves out what its own camera does not see, its doorways lead one way only (the foyer shows the
// landing above its stairs, never the other way round), and on the way from one part to the next both fade through black.
// In first person every loaded room that is joined to Luigi's by open doorways, in either direction, is there as a whole.
static u32 sRoomsLeft = 0;
void questRooms(Ctx& c) {
    if (questCullMargin() <= 1.0f || !ver::usa()) return;  // (raw addresses)
    constexpr u32 kList = 0x803A4470u, kCount = 0x804D81F0u, kMost = 16;
    const auto guest = [](u32 a) { return a >= 0x80000000u && a < 0x817F0000u; };
    const u32 rooms = rd32(0x804D8170u), portals = rd32(0x804D8174u), objects = rd32(0x804D8178u), count = rd8(0x804D817Cu), models = rd32(0x804D818Cu);
    const u32 here = rd32(0x803A3CA0u + 0xC) >> 24;
    u32 n = rd32(kCount);
    if (!guest(rooms) || !guest(portals) || !guest(objects) || !guest(models) || here >= count || n == 0 || n > kMost) return;
    const u32 before = n;
    wr8(0x804D0050u, 0xFF);  // the fade from one part to the next: over
    // Whole, and each only once.
    u32 kept = 0;
    for (u32 i = 0; i < n; i++) {
        const u32 from = kList + 0x14 * i, to = kList + 0x14 * kept, model = rd32(from + 4);
        bool twice = false;
        for (u32 k = 0; k < kept; k++) twice = twice || rd32(kList + 0x14 * k + 4) == model;
        if (twice) continue;
        if (to != from)
            for (u32 b = 0; b < 0x14; b += 4) wr32(to + b, rd32(from + b));
        wr8(to, 0xFF);
        kept++;
    }
    n = kept;
    wr32(kCount, n);
    const auto modelOf = [&](u32 room) -> u32 {  // as fn_800130BC looks it up; 0: not loaded
        const u32 id = rd32(objects + room * 0x14C + 0x10) & 0xFF, loaded = rd8(0x804D8198u);
        for (u32 i = 0; i < loaded && i < 78; i++)
            if (rd32(0x803A3F30u + 4 * i) == id) return models + i * 0x7C;
        return 0;
    };
    const auto listed = [&](u32 model) {
        for (u32 i = 0; i < n; i++)
            if (rd32(kList + 0x14 * i + 4) == model) return true;
        return false;
    };
    static const u32 rect = hleAlloc(8);
    u32 queue[12], total = 0;
    const auto known = [&](u32 room) { return std::find(queue, queue + total, room) != queue + total; };
    std::string added;
    queue[total++] = here;
    sDoorCount = 0;
    for (u32 q = 0; q < total; q++)
        for (u32 room = 0; room < count; room++) {
            const u32 list = rd32(rooms + room * 0x30 + 0x28);
            if (list < 0x80000000u || list >= 0x817F0000u) continue;
            for (u32 i = 0; i < 32; i++) {
                const s16 no = rdS16(list + 2 * i);
                if (no < 0) break;
                const u32 portal = portals + u32(no) * 0x1C, from = rd8(portal + 0x1A), to = rd8(portal + 0x1B);
                if (from != room || !(rd8(portal) & 1) || rd8(portal + 1) == 3 || (from != queue[q] && to != queue[q])) continue;
                const u32 other = from == queue[q] ? to : from;
                if (other >= count) continue;
                const u32 model = modelOf(other);
                if (!model) continue;
                // A door that begins to open: the game draws the room behind it, but the door still counts as shut. The wall
                // round it must be out already, or its black back fills the doorway.
                const bool shut = s8(gu::call(c, GU_SYM("fn_8001B278"), {rd32(portal + 4)})) != 0;
                if (shut && !listed(model)) continue;
                if (sDoorCount < int(std::size(sDoors))) {
                    static const u32 corners = hleAlloc(4 * 12);
                    gu::call(c, GU_SYM("fn_80018238"), {portal, corners});
                    float m[3] = {};
                    for (int k = 0; k < 12; k++) m[k % 3] += gu::rdf(corners + 4 * k) / 4;
                    bool noted = false;  // (seen from its other side already)
                    for (int k = 0; k < sDoorCount; k++) noted = noted || std::equal(m, m + 3, sDoors[k]);
                    if (!noted) std::copy(m, m + 3, sDoors[sDoorCount++]);
                }
                if (shut || known(other) || total >= std::size(queue)) continue;  // (two rooms can share more than one doorway)
                queue[total++] = other;
                if (listed(model) || n >= kMost - 1) continue;
                s16 screen[4];
                for (int k = 0; k < 4; k++) screen[k] = rdS16(0x803A3C98u + 2 * u32(k));
                const u32 object = objects + other * 0x14C;
                wrRect(rect, screen);
                gu::call(c, GU_SYM("fn_800130BC"), {rd32(object + 0x10), 0xFF, rect});  // as the game's walk adds a room ...
                wrRect(rect, screen);
                gu::call(c, GU_SYM("fn_8001CB9C"), {1, object, rect, 0xFF});  // ... and what stands in it
                n = rd32(kCount);
                added += " " + std::to_string(other);
            }
        }
    sRoomsLeft = n;
    static u64 was = ~0ull;
    static int said = 0;
    if (const u64 now = u64(here) << 32 | before << 16 | n << 8 | total; now != was && said < 60) {
        was = now, said++;
        log("[xr] rooms: Luigi's %u, the game drew %u, now %u; joined to it %u; added:%s", here, before, n, total - 1, added.empty() ? " none" : added.c_str());
    }
}
void questRoomsAgain(Ctx& c) {  // the rooms are being drawn: is it still the completed list?
    if (ver::usa() && rd32(0x804D81F0u) != sRoomsLeft) questRooms(c);
}
int questDoorways(const float (*&middles)[3]) {
    middles = sLastDoors;
    return sLastDoorCount;
}
#endif

// fn_8001333C(portal, out rect, parent rect): rects are s16 {x0, y0, x1, y1}.
HLE(fn_8001333C) {
    const u32 portal = c.r[3], out = c.r[4], parent = c.r[5];
#ifdef __ANDROID__
    const u32 sp = c.r[1];
#endif
    HorPlusScope horPlus(VA(0x803A3C98) + 0x258);
    callOriginal(c, "fn_8001333C");
#ifdef __ANDROID__
    if (const u32 result = c.r[3]; wholeRoom(c, portal, out, parent, sp)) {
        c.r[3] = result;
        return;
    }
#endif
    nearPlaneFix(c, portal, out, parent);
}

namespace {
void nearPlaneFix(Ctx& c, u32 portal, u32 out, u32 parent) {
    // LM_PORTAL_FIX=0/1 overrides the setting (A/B testing).
    static const char* env = std::getenv("LM_PORTAL_FIX");
    if (env ? env[0] == '0' : !port::settings().enhancements.portalClipFix) return;

    // A closed portal (door shut) stays empty: the game checks this first (fn_8001B278).
    if (s8(gu::call(c, GU_SYM("fn_8001B278"), {rd32(portal + 4)})) != 0) return;

    static const u32 corners = hleAlloc(4 * 12);
    gu::call(c, GU_SYM("fn_80018238"), {portal, corners});

    // Camera state the original uses: the screen rectangle {x0, y0, x1, y1} at +0 and the
    // projection*view matrix at +0x258 of the same block (fn_80014228 builds it).
    const u32 cam = VA(0x803A3C98);
    const u32 mtx = cam + 0x258;
    Clip v[4];
    int behind = 0;
    for (int i = 0; i < 4; i++) {
        const double p[3] = {gu::rdf(corners + 12 * i), gu::rdf(corners + 12 * i + 4), gu::rdf(corners + 12 * i + 8)};
        double o[4];
        for (int r = 0; r < 4; r++) {
            const u32 row = mtx + 16 * r;
            o[r] = gu::rdf(row) * p[0] + gu::rdf(row + 4) * p[1] + gu::rdf(row + 8) * p[2] + gu::rdf(row + 12);
        }
        v[i] = {o[0], o[1], o[2], o[3]};
        if (o[2] + o[3] < 0.0) behind++;
    }
    // Entirely in front: the original's result is right. Entirely behind: nothing to see.
    if (behind == 0 || behind == 4) return;

    // Box of the quad clipped by z + w >= 0: the corners in front plus where every corner pair
    // crosses the plane (pairs, not just edges, so the corner order doesn't matter; the extra
    // points lie inside the clipped quad, so the box is the same).
    const double sx0 = rdS16(cam), sy0 = rdS16(cam + 2), sx1 = rdS16(cam + 4), sy1 = rdS16(cam + 6);
    double minX = 1e30, minY = 1e30, maxX = -1e30, maxY = -1e30;
    auto add = [&](const Clip& p) {
        const double w = std::max(p.w, 1e-6);
        const double x = sx0 + (sx1 - sx0) * 0.5 * (p.x / w + 1.0);
        const double y = sy0 + (sy1 - sy0) * 0.5 * (1.0 - p.y / w);
        minX = std::min(minX, x), maxX = std::max(maxX, x);
        minY = std::min(minY, y), maxY = std::max(maxY, y);
    };
    for (int i = 0; i < 4; i++) {
        const double di = v[i].z + v[i].w;
        if (di >= 0.0) add(v[i]);
        for (int j = i + 1; j < 4; j++) {
            const double dj = v[j].z + v[j].w;
            if ((di < 0.0) == (dj < 0.0)) continue;
            const double t = di / (di - dj);
            add({v[i].x + (v[j].x - v[i].x) * t, v[i].y + (v[j].y - v[i].y) * t, v[i].z + (v[j].z - v[i].z) * t,
                 v[i].w + (v[j].w - v[i].w) * t});
        }
    }

    // Same margins as the game (one pixel each side), then intersect with the parent.
    const auto clampS16 = [](double d) { return s16(std::clamp(std::floor(d), -30000.0, 30000.0)); };
    s16 r[4] = {clampS16(minX - 1), clampS16(minY - 1), clampS16(maxX + 1), clampS16(maxY + 1)};
    const s16 px0 = rdS16(parent), py0 = rdS16(parent + 2), px1 = rdS16(parent + 4), py1 = rdS16(parent + 6);
    const s16 empty[4] = {0, 0, 0, 0};
    if (r[0] > px1 || r[1] > py1 || r[2] < px0 || r[3] < py0) return wrRect(out, empty);
    r[0] = std::max(r[0], px0), r[1] = std::max(r[1], py0);
    r[2] = std::min(r[2], px1), r[3] = std::min(r[3], py1);
    if (r[0] >= r[2] || r[1] >= r[3]) return wrRect(out, empty);
    wrRect(out, r);
}
}  // namespace

}  // namespace recomp
