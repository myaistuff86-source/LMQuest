// F1 > Enhancements > Silly: Luigi options. All visual only and off by default (retail look).
//
// Head size, body size, wobbly head, paper Luigi: S3D models (.mdl) keep one world matrix per
// joint at S3DModel +0x14 (0x30 bytes, 3x4). Every path that animates a model (calcJoints
// fn_800589B0, the actor loop fn_800613C8, fn_800689BC) recomputes them from the .key and then
// calls fn_80058850, which builds the skinning (envelope) matrices from them. Hooking
// fn_80058850 changes the joints of Luigi's models right before that, so the skin, the rigid
// face parts (bound to the head joint), the per-pass view/normal matrices (calcView
// fn_80059710, also for the shadow maps) and everything attached to his joints (Poltergust,
// flashlight, Game Boy Horror) follow, and frame interpolation records and blends the changed
// matrices like any animation. Head = the joint subtree from the neck joint up (luige.mdl:
// joint 51 and its children 52..58: head, nose, mustache, hat), found per model from the joints
// the hat material's vertices are bound to; scaled (and wobbled) about the neck joint. Body =
// every joint, about joint 0 (between his feet). Paper = the body transform flattened along his
// facing axis (joint 0's model-space +Z) to 6 %: normal from the front and back, a sheet when he
// turns sideways. Wobble = a damped spring per model instance, stepped once per game frame and
// driven by the acceleration of the neck joint; its offset tilts the head away from the motion
// and stretches it a little along its own axis.
//
// Clothes / Poltergust colours: every Luigi model shares the same textures (CMPR): the cap
// (128x128, green with the white "L"), one texture for the shirt and overalls (128x128 in the
// game's models, 128x256 in the opening/file-select ones: green shirt between the blue straps),
// and the shoes (64x64 brown); the Poltergust body has its own red textures (vbody, the ending's
// db_sojiki). They are recognised by content (64-bit FNV-1a of the texels, identical on the USA
// and PAL discs) when the game initialises a texture object (GXInitTexObj), and Aurora is handed
// a recoloured host copy instead: per CMPR block each endpoint colour that belongs to the piece
// (hue range + saturation: green = shirt/hat, blue = overalls, brown = shoes, red = Poltergust) gets
// the picked colour at the endpoint's brightness relative to the piece's mean brightness, so the
// shading stays and white (the "L", the stitching) or grey parts are untouched. Aurora caches
// textures by content, so a new colour is a new texture and the old one simply goes unused.
#include "recomp/silly.h"

#include "port/settings.h"
#include "recomp/frame.h"
#include "recomp/guest_util.h"
#include "recomp/hle.h"
#include "recomp/menu.h"
#include "recomp/model_viewer.h"
#include "recomp/unused2.h"
#include "recomp/version.h"

#include <imgui.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef __ANDROID__
namespace recomp {
bool questInScene();  // enhanced_lighting.cpp
bool questMainCamera();
}
bool questFirstNow();  // quest_xr.cpp
bool questHand(int left, const float feet[3], float at[3], float forward[3], float up[3]);
void questArm(bool follows);
bool questPulling();
bool questStands();  // quest_xr.cpp
bool questMirrorNow();
bool questLefty();
int questFace(float& x, float& z);
#endif

namespace recomp::silly {
namespace {

// ---- settings and test aids ------------------------------------------------------------------

float envFloat(const char* n, float def) {
    const char* v = std::getenv(n);
    return v && *v ? float(std::atof(v)) : def;
}
bool envColor(const char* n, unsigned& out) {
    const char* v = std::getenv(n);
    if (!v || !*v) return false;
    char* end = nullptr;
    const unsigned long x = std::strtoul(v, &end, 16);
    if (end == v) return false;
    out = unsigned(x & 0xFFFFFF);
    return true;
}

struct Outfit {
    const char* name;
    unsigned rgb[4];  // hat, shirt, overalls, shoes; 0xFF000000 = original
};
constexpr unsigned kOrig = 0xFF000000u;
constexpr Outfit kOutfits[] = {
    {"Classic", {kOrig, kOrig, kOrig, kOrig}},
    {"Mario", {0xE01818, 0xE01818, 0x2848C8, 0x6A3A1E}},
    {"Wario", {0xF0D020, 0xF0D020, 0x7A2CA0, 0x2E8B30}},
    {"Waluigi", {0x6A2C9A, 0x6A2C9A, 0x24243C, 0xE07A10}},
    {"Fire Luigi", {0xF4F4F4, 0xF4F4F4, 0x3CA03C, 0x6A3A1E}},
};

// Test aids (CLAUDE.md): LM_HEAD_SCALE=<f>, LM_BODY_SCALE=<f>, LM_WOBBLE=<strength>, LM_PAPER=1,
// LM_HAT_COLOR / LM_SHIRT_COLOR / LM_OVERALLS_COLOR / LM_SHOES_COLOR / LM_POLTERGUST_COLOR=RRGGBB,
// LM_OUTFIT=mario|wario|waluigi|fire. Applied to the settings once (not saved unless the menu saves).
void applyEnvOnce() {
    static std::once_flag sOnce;
    std::call_once(sOnce, [] {
        auto& s = port::settings().sillyLuigi;
        s.headScale = std::clamp(envFloat("LM_HEAD_SCALE", s.headScale), 0.25f, 3.0f);
        s.bodyScale = std::clamp(envFloat("LM_BODY_SCALE", s.bodyScale), 0.25f, 3.0f);
        if (const char* w = std::getenv("LM_WOBBLE"); w && *w) {
            s.wobble = std::atof(w) > 0.0f;
            if (s.wobble) s.wobbleStrength = std::clamp(float(std::atof(w)), 0.25f, 3.0f);
        }
        if (const char* p = std::getenv("LM_PAPER"); p && *p) s.paper = *p != '0';
        if (const char* o = std::getenv("LM_OUTFIT"); o && *o) {
            auto prefix = [](const char* name, const char* p) {
                for (; *p; p++, name++)
                    if (!*name || (*name | 0x20) != (*p | 0x20)) return false;
                return true;
            };
            for (const Outfit& f : kOutfits)
                if (prefix(f.name, o))
                    for (int i = 0; i < 4; i++) {
                        s.colorOn[i] = f.rgb[i] != kOrig;
                        if (f.rgb[i] != kOrig) s.colorRgb[i] = f.rgb[i];
                    }
        }
        const char* names[port::kSillyPieceCount] = {"LM_HAT_COLOR", "LM_SHIRT_COLOR", "LM_OVERALLS_COLOR",
                                                     "LM_SHOES_COLOR", "LM_POLTERGUST_COLOR"};
        for (int i = 0; i < port::kSillyPieceCount; i++)
            if (envColor(names[i], s.colorRgb[i])) s.colorOn[i] = true;
    });
}

const port::SillyLuigiSettings& cfg() {
    applyEnvOnce();
    return port::settings().sillyLuigi;
}

u64 fnv(const u8* p, u32 n) {
    u64 h = 0xCBF29CE484222325ull;
    for (u32 i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001B3ull;
    return h;
}

bool inGuest(u32 a) { return a >= 0x80000000u && a < 0x83FF0000u; }

// ---- known textures ----------------------------------------------------------------------------

enum class Role { Hat, ShirtOveralls, Shoes, Poltergust };
struct KnownTex {
    u64 hash;
    u8 mdlFmt;  // .mdl format code: 7 RGB565, 10 CMPR
    u16 w, h;
    Role role;
};
// FNV-1a of the texel bytes; same on the USA and PAL discs.
constexpr KnownTex kKnown[] = {
    {0xDD6D1F66D5A8C4F6ull, 10, 128, 128, Role::Hat},            // luige tex 6 (every Luigi model)
    {0x6C8A7672154D01D8ull, 10, 128, 128, Role::ShirtOveralls},  // luige tex 3 (game, cutscene, ending)
    {0x50DD8326A2453F6Dull, 10, 128, 256, Role::ShirtOveralls},  // opening / file select Luigi
    {0xE2C7092E77C81AADull, 10, 64, 64, Role::Shoes},            // luige tex 0
    {0x234BB0F052809EBCull, 10, 64, 64, Role::Poltergust},       // vbody
    {0x01C5DBC059DB3561ull, 10, 128, 128, Role::Poltergust},     // vbody
    {0x7FE0316AD8B080DEull, 7, 16, 16, Role::Poltergust},        // vbody (resident archive)
    {0xF72720A9044CFF17ull, 10, 16, 16, Role::Poltergust},       // db_sojiki (ending)
    {0xA76F3A0BB267C0D7ull, 7, 32, 32, Role::Poltergust},        // db_sojiki
    {0x202271F7B3929D77ull, 10, 32, 64, Role::Poltergust},       // db_sojiki
};
constexpr u64 kHatHash = 0xDD6D1F66D5A8C4F6ull;

u32 texBytes(u8 mdlFmt, u32 w, u32 h) {
    if (mdlFmt == 10) return ((w + 7) / 8) * ((h + 7) / 8) * 32;
    if (mdlFmt == 7) return ((w + 3) / 4) * ((h + 3) / 4) * 32;
    return 0;
}

// ---- matrices ----------------------------------------------------------------------------------

struct M34 {
    float m[3][4];
};
struct V3 {
    float x, y, z;
};
V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V3 operator*(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
float len(V3 a) { return std::sqrt(dot(a, a)); }

M34 ident() {
    M34 r{};
    r.m[0][0] = r.m[1][1] = r.m[2][2] = 1.0f;
    return r;
}
M34 mul(const M34& a, const M34& b) {
    M34 r{};
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 4; j++) {
            float v = a.m[i][0] * b.m[0][j] + a.m[i][1] * b.m[1][j] + a.m[i][2] * b.m[2][j];
            if (j == 3) v += a.m[i][3];
            r.m[i][j] = v;
        }
    return r;
}
V3 trans(const M34& a) { return {a.m[0][3], a.m[1][3], a.m[2][3]}; }
// Linear part L applied about point p: T(p) * L * T(-p).
M34 about(const M34& lin, V3 p) {
    M34 r = lin;
    const float q[3] = {p.x, p.y, p.z};
    for (int i = 0; i < 3; i++) r.m[i][3] = q[i] - (lin.m[i][0] * q[0] + lin.m[i][1] * q[1] + lin.m[i][2] * q[2]);
    return r;
}
M34 scaleAlong(V3 u, float s) {  // I + (s - 1) u u^T, u unit
    M34 r = ident();
    const float v[3] = {u.x, u.y, u.z};
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) r.m[i][j] += (s - 1.0f) * v[i] * v[j];
    return r;
}
M34 rotation(V3 axis, float angle) {  // axis unit
    const float c = std::cos(angle), s = std::sin(angle), t = 1.0f - c;
    const float x = axis.x, y = axis.y, z = axis.z;
    M34 r{};
    r.m[0][0] = t * x * x + c, r.m[0][1] = t * x * y - s * z, r.m[0][2] = t * x * z + s * y;
    r.m[1][0] = t * x * y + s * z, r.m[1][1] = t * y * y + c, r.m[1][2] = t * y * z - s * x;
    r.m[2][0] = t * x * z - s * y, r.m[2][1] = t * y * z + s * x, r.m[2][2] = t * z * z + c;
    return r;
}
M34 readM(u32 a) {
    M34 r;
    for (int i = 0; i < 12; i++) r.m[i / 4][i % 4] = gu::rdf(a + 4 * i);
    return r;
}
void writeM(u32 a, const M34& r) {
    for (int i = 0; i < 12; i++) gu::wrf(a + 4 * i, r.m[i / 4][i % 4]);
}

M34 inverse(const M34& a) {
    M34 r{};
    const auto& m = a.m;
    const float d = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                    m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
    const float k = std::fabs(d) > 1e-12f ? 1.0f / d : 0.0f;
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) {
            const int a0 = (j + 1) % 3, a1 = (j + 2) % 3, b0 = (i + 1) % 3, b1 = (i + 2) % 3;
            r.m[i][j] = (m[a0][b0] * m[a1][b1] - m[a0][b1] * m[a1][b0]) * k;
        }
    for (int i = 0; i < 3; i++) r.m[i][3] = -(r.m[i][0] * m[0][3] + r.m[i][1] * m[1][3] + r.m[i][2] * m[2][3]);
    return r;
}
// ---- Luigi models -----------------------------------------------------------------------------

struct ModelInfo {
    u32 fp[5]{};
    bool luigi = false;
    bool equipment = false;  // Poltergust body/nozzle, flashlight, Game Boy Horror
    u32 nj = 0;
    int pivot = -1;   // neck joint: root of the head subtree
    int hatRef = -1;  // a joint inside the hat (head axis for the wobble)
    std::vector<u8> head;
    std::vector<int> parent;
    struct Arm {  // from the bind pose: 0 the right one (-x), 1 the left
        int high = -1, low = -1, hand = -1;
        M34 bind{};           // the hand's
        V3 fingers{}, back{}; // which way they are there, model space
    } arm[2];
};
std::unordered_map<u32, ModelInfo> sModels;

bool isHatTexture(u32 hdr) {
    if (!inGuest(hdr) || rd8(hdr) != 10 || rd16(hdr + 2) != 128 || rd16(hdr + 4) != 128) return false;
    return fnv(static_cast<const u8*>(hostp(hdr + 0x20)), 128 * 128 / 2) == kHatHash;
}

V3 bindPos(u32 invBind) {
    // Joint position in the bind pose: -R^-1 t of the inverse bind matrix [R | t].
    M34 a = readM(invBind);
    const float (&m)[3][4] = a.m;
    const float det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                      m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
    if (std::fabs(det) < 1e-12f) return {0, 0, 0};
    float inv[3][3];
    inv[0][0] = (m[1][1] * m[2][2] - m[1][2] * m[2][1]) / det;
    inv[0][1] = (m[0][2] * m[2][1] - m[0][1] * m[2][2]) / det;
    inv[0][2] = (m[0][1] * m[1][2] - m[0][2] * m[1][1]) / det;
    inv[1][0] = (m[1][2] * m[2][0] - m[1][0] * m[2][2]) / det;
    inv[1][1] = (m[0][0] * m[2][2] - m[0][2] * m[2][0]) / det;
    inv[1][2] = (m[0][2] * m[1][0] - m[0][0] * m[1][2]) / det;
    inv[2][0] = (m[1][0] * m[2][1] - m[1][1] * m[2][0]) / det;
    inv[2][1] = (m[0][1] * m[2][0] - m[0][0] * m[2][1]) / det;
    inv[2][2] = (m[0][0] * m[1][1] - m[0][1] * m[1][0]) / det;
    V3 r;
    float* o = &r.x;
    for (int i = 0; i < 3; i++) o[i] = -(inv[i][0] * m[0][3] + inv[i][1] * m[1][3] + inv[i][2] * m[2][3]);
    return r;
}

void analyze(u32 mdl, ModelInfo& mi) {
    if (rd32(mdl) != 0x04B40000u || !(rd32(mdl + 0x48) & 0x80000000u)) return;  // relocated .mdl only
    const u32 nj = rd16(mdl + 8), nenv = rd16(mdl + 0xC);
    const u32 nodes = rd32(mdl + 0x30), packets = rd32(mdl + 0x34), invBind = rd32(mdl + 0x38);
    const u32 envIdx = rd32(mdl + 0x40), envCnt = rd32(mdl + 0x44), texTable = rd32(mdl + 0x60);
    const u32 mats = rd32(mdl + 0x68), samps = rd32(mdl + 0x6C), shapes = rd32(mdl + 0x70), draws = rd32(mdl + 0x74);
    if (nj == 0 || nj > 512 || !inGuest(nodes) || !inGuest(invBind) || !inGuest(texTable)) return;
    const bool mario = unused2::isMarioModel(mdl);
    // Luigi's equipment (separate models placed at his back/hands every frame without his scale):
    // recognised by one of their first two textures.
    static constexpr u64 kEquipment[] = {
        0xF72720A9044CFF17ull,  // vbody (Poltergust body, game archive)
        0x234BB0F052809EBCull,  // vbody (E3 model, /model/vbody.szp)
        0xA79FE99763FA2CAAull,  // vhead (nozzle)
        0xCAB78D8155BD4C00ull,  // wplight (flashlight)
        0x2FF2E4CE2C6D3ECAull,  // gameboy (Game Boy Horror)
    };
    for (u32 t = 0, n = std::min<u32>(2, rd16(mdl + 0x20)); t < n && !mario; t++) {
        const u32 hdr = rd32(texTable + 4 * t);
        if (!inGuest(hdr)) continue;
        const u32 bytes = texBytes(rd8(hdr), rd16(hdr + 2), rd16(hdr + 4));
        if (!bytes || bytes > 0x4000) continue;
        const u64 h = fnv(static_cast<const u8*>(hostp(hdr + 0x20)), bytes);
        for (u64 e : kEquipment)
            if (h == e) {
                mi.equipment = true;
                mi.nj = nj;
                return;
            }
    }
    int hatTex = -1;
    for (u32 t = 0, n = rd16(mdl + 0x20); t < n && hatTex < 0; t++)
        if (isHatTexture(rd32(texTable + 4 * t))) hatTex = int(t);
    if (hatTex < 0 && !mario) return;
    mi.luigi = true;
    mi.nj = nj;

    // Joint hierarchy from the node graph: +2 first child, +4 next sibling (relative node counts).
    std::vector<int> parent(nj, -1);
    {
        std::vector<std::pair<int, int>> stack{{0, -1}};
        u32 guard = 0;
        while (!stack.empty() && guard++ < nj * 4) {
            auto [i, par] = stack.back();
            stack.pop_back();
            if (i < 0 || u32(i) >= nj) continue;
            const u32 n = nodes + 0x10 * u32(i);
            const u32 j = rd16(n);
            if (j >= nj) continue;
            parent[j] = par;
            const s16 child = s16(rd16(n + 2)), next = s16(rd16(n + 4));
            if (next) stack.push_back({i + next, par});
            if (child) stack.push_back({i + child, int(j)});
        }
    }

    mi.parent = parent;

    // Joints of the hat: the vertices of the draws whose material samples the hat texture.
    std::vector<int> hat;
    if (hatTex < 0) {
        if (nj == 65) hat = {56, 57, 58};  // Play-as-Mario copy: Luigi's skeleton
    } else if (inGuest(mats) && inGuest(samps) && inGuest(shapes) && inGuest(draws) && inGuest(packets)) {
        std::vector<u32> envFirst(nenv + 1, 0);
        for (u32 e = 0; e < nenv; e++) envFirst[e + 1] = envFirst[e] + rd8(envCnt + e);
        std::vector<u8> mark(nj, 0);
        for (u32 d = 0, nd = rd16(mdl + 0x2A); d < nd; d++) {
            const u32 mat = rd16(draws + 4 * d), shape = rd16(draws + 4 * d + 2);
            const u32 ma = mats + 0x120 * mat;
            if (rd8(ma + 7) == 0 || rd16(samps + 8 * rd16(ma + 0x22)) != u32(hatTex)) continue;
            const u32 sa = shapes + 8 * shape;
            for (u32 p = 0, np = rd16(sa + 4); p < np; p++) {
                const u32 pa = packets + 0x20 * (rd16(sa + 6) + p);
                for (u32 k = 0, nm = std::min<u32>(10, rd16(pa + 0xA)); k < nm; k++) {
                    const u32 v = rd16(pa + 0xC + 2 * k);
                    if (v < nj) mark[v] = 1;
                    else if (v - nj < nenv)
                        for (u32 q = envFirst[v - nj]; q < envFirst[v - nj + 1]; q++) {
                            const u32 j = rd16(envIdx + 2 * q);
                            if (j < nj) mark[j] = 1;
                        }
                }
            }
        }
        for (u32 j = 0; j < nj; j++)
            if (mark[j]) hat.push_back(int(j));
    }
    if (hat.empty()) return;
    // Lowest common ancestor of the hat joints.
    auto chain = [&](int j) {
        std::vector<int> c;
        for (int g = 0; j >= 0 && g < int(nj); g++, j = parent[j]) c.push_back(j);
        return c;
    };
    std::vector<int> lcaChain = chain(hat[0]);
    for (int h : hat) {
        const std::vector<int> c = chain(h);
        while (!lcaChain.empty() && std::find(c.begin(), c.end(), lcaChain.front()) == c.end()) lcaChain.erase(lcaChain.begin());
    }
    if (lcaChain.empty()) return;
    const int lca = lcaChain.front();
    mi.hatRef = lca;
    // Neck: walking up from the hat, the first joint clearly above its parent and well below the hat
    // (luige: 51 at y 148 above 50 at 135.8, the shoulders' height; the opening's 122-joint rig: 88;
    // the file-select scene's smaller, seated 124-joint Luigi: 92). Relative to his height in the
    // bind pose, as the models differ in size.
    // (The file-select Luigi's cap is bound to the neck joint itself, so "below the hat" is measured
    // from the cap's highest joint.)
    float lcaY = -1e30f;
    for (int h : hat) lcaY = std::max(lcaY, bindPos(invBind + 0x30 * u32(h)).y);
    const float height = std::max(lcaY - bindPos(invBind).y, 1.0f);
    for (int j = lca; j >= 0 && parent[j] >= 0; j = parent[j]) {
        const float y = bindPos(invBind + 0x30 * u32(j)).y, py = bindPos(invBind + 0x30 * u32(parent[j])).y;
        if (y - py > 0.025f * height && y < lcaY - 0.12f * height) {
            mi.pivot = j;
            break;
        }
    }
    if (mi.pivot < 0) return;
    mi.head.assign(nj, 0);
    for (u32 j = 0; j < nj; j++)
        for (int a = int(j), g = 0; a >= 0 && g < int(nj); a = parent[a], g++)
            if (a == mi.pivot) {
                mi.head[j] = 1;
                break;
            }
    // Arms: from the joint furthest out on each side up to the body's middle; of the bones on the way the two that are both
    // long are the upper arm and the forearm.
    std::vector<V3> at(nj);
    for (u32 j = 0; j < nj; j++) at[j] = bindPos(invBind + 0x30 * j);
    for (int side = 0; side < 2; side++) {
        const float out = side ? 1.0f : -1.0f;
        int tip = -1;
        for (u32 j = 0; j < nj; j++)
            if (!mi.head[j] && at[j].y > at[0].y + 0.25f * height && (tip < 0 || at[j].x * out > at[size_t(tip)].x * out)) tip = int(j);
        std::vector<int> way;
        for (int j = tip, g = 0; j > 0 && g < 64; j = parent[size_t(j)], g++) way.insert(way.begin(), j);
        float best = 0.05f * height;
        for (size_t n = 0; n + 2 < way.size(); n++) {
            const V3 a = at[size_t(way[n])], b = at[size_t(way[n + 1])], c = at[size_t(way[n + 2])];
            if (a.x * out < 0.02f * height) continue;
            const float both = std::min(len(b - a), len(c - b));
            if (both > best) best = both, mi.arm[side].high = way[n], mi.arm[side].low = way[n + 1], mi.arm[side].hand = way[n + 2];
        }
        auto& arm = mi.arm[side];
        if (arm.hand < 0) continue;
        V3 sum{0, 0, 0};
        int count = 0;
        for (u32 j = 0; j < nj; j++)
            for (int a = parent[j], g = 0; a >= 0 && g < 64; a = parent[size_t(a)], g++)
                if (a == arm.hand) {
                    sum = sum + at[j];
                    count++;
                    break;
                }
        const V3 wrist = at[size_t(arm.hand)];
        V3 f = count ? sum * (1.0f / float(count)) - wrist : wrist - at[size_t(arm.low)];
        if (len(f) < 0.5f) f = wrist - at[size_t(arm.low)];
        f = f * (1.0f / std::max(len(f), 1e-4f));
        V3 b = std::fabs(f.y) < 0.8f ? V3{0, 1, 0} : V3{out, 0, 0};  // arms out: the back is up; arms down: outwards
        b = b - f * dot(b, f);
        arm.fingers = f;
        arm.back = b * (1.0f / std::max(len(b), 1e-4f));
        arm.bind = inverse(readM(invBind + 0x30 * u32(arm.hand)));
    }
    static int told = 0;
    if (nj == 65 && told++ < 1) {
        std::string line;
        for (u32 j = 0; j < nj; j++) {
            char b[64];
            std::snprintf(b, sizeof b, " %u<%d(%.0f,%.0f,%.0f)", j, parent[j], at[j].x, at[j].y, at[j].z);
            line += b;
            if (j % 8 == 7 || j + 1 == nj) log("[xr] skeleton%s", line.c_str()), line.clear();
        }
        for (int side = 0; side < 2; side++)
            log("[xr] %s arm: joints %d %d %d", side ? "left" : "right", mi.arm[side].high, mi.arm[side].low, mi.arm[side].hand);
    }
}

const ModelInfo& modelInfo(u32 mdl) {
    const u32 fp[5] = {rd32(mdl), rd32(mdl + 8), rd32(mdl + 0x30), rd32(mdl + 0x60), unused2::isMarioModel(mdl)};
    auto it = sModels.find(mdl);
    if (it != sModels.end() && !std::memcmp(it->second.fp, fp, sizeof fp)) return it->second;
    if (sModels.size() > 512) sModels.clear();
    ModelInfo& mi = sModels[mdl];
    mi = ModelInfo{};
    std::memcpy(mi.fp, fp, sizeof fp);
    analyze(mdl, mi);
    if (mi.luigi) {
        static int sLogged = 0;
        if (sLogged++ < 24) log("[silly] Luigi model %08X: %u joints, neck joint %d, %zu head joints", mdl, mi.nj, mi.pivot,
                                size_t(std::count(mi.head.begin(), mi.head.end(), u8(1))));
    }
    return mi;
}

// Per Luigi model instance (S3DModel): the wobble spring.
struct ObjState {
    u32 mdl = 0;
    u32 frame = ~0u;
    bool init = false;
    V3 prev{}, prev2{}, off{}, vel{};
};
std::unordered_map<u32, ObjState> sObjs;

V3 sFacing{0, 0, 1};  // the gameplay Luigi's facing axis (last frame)

// Body size and paper flattening (along `facing`, unit) as a linear map.
M34 bodyLinear(const V3* facing) {
    const auto& s = cfg();
    M34 lin = ident();
    if (s.paper && facing) lin = scaleAlong(*facing, 0.06f);
    if (s.bodyScale != 1.0f)
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++) lin.m[i][j] *= s.bodyScale;
    return lin;
}

// Equipment follows Luigi's joints by place and turn but keeps its own size: scaled (and flattened)
// about its own root, the point where it is held.
void scaleEquipment(u32 joints, u32 nj) {
    const auto& s = cfg();
    if (s.bodyScale == 1.0f && !s.paper) return;
    const M34 b = about(bodyLinear(&sFacing), trans(readM(joints)));
    for (u32 j = 0; j < nj; j++) writeM(joints + 0x30 * j, mul(b, readM(joints + 0x30 * j)));
}

// LMQuest's first person looks out of his head: it (cap, face and mustache) shrinks to nothing in the neck.
#ifdef __ANDROID__
bool sPerView = false;
#endif
float headScale() {
#ifdef __ANDROID__
    if (questFirstNow() && !sPerView) return 0.001f;  // until the first-person view has been told from the others
#endif
    return cfg().headScale;
}

bool jointModsActive() {
    const auto& s = cfg();
    return headScale() != 1.0f || s.bodyScale != 1.0f || s.wobble || s.paper;
}

void modifyJoints(u32 obj) {
    const u32 mdl = rd32(obj + 4), joints = rd32(obj + 0x14);
    if (!inGuest(mdl) || !inGuest(joints)) return;
    const ModelInfo& mi = modelInfo(mdl);
    if (mi.equipment) {
        scaleEquipment(joints, mi.nj);
        return;
    }
    if (!mi.luigi) return;
    const auto& s = cfg();
    if (sObjs.size() > 256) sObjs.clear();
    ObjState& st = sObjs[obj];
    if (st.mdl != mdl) st = ObjState{}, st.mdl = mdl;
    const u32 nj = mi.nj;
    const int pivot = mi.pivot;
    std::vector<M34> m(nj);
    for (u32 j = 0; j < nj; j++) m[j] = readM(joints + 0x30 * j);

    // Head: size, wobble.
    M34 head = ident();
    bool headOn = false;
    if (pivot >= 0) {
        const V3 p = trans(m[pivot]);
        V3 axis = trans(m[mi.hatRef]) - p;
        const float axisLen = len(axis);
        axis = axisLen > 1e-3f ? axis * (1.0f / axisLen) : V3{0, 1, 0};
        M34 lin = ident();
        if (headScale() != 1.0f) {
            for (int i = 0; i < 3; i++) lin.m[i][i] = headScale();
            headOn = true;
        }
        if (s.wobble) {
            const u32 frame = frame::guestFrames();
            if (!st.init || len(p - st.prev) > 120.0f) {
                st.init = true;
                st.prev = st.prev2 = p;
                st.off = st.vel = {0, 0, 0};
                st.frame = frame;
            } else if (frame != st.frame) {
                // One spring step per game frame (frames skipped while paused or fast-forwarded
                // count as one): lag behind the neck's acceleration, pulled back and damped.
                st.frame = frame;
                const V3 acc = p - st.prev * 2.0f + st.prev2;
                st.prev2 = st.prev;
                st.prev = p;
                const float k = 0.16f, damp = 0.14f;
                st.vel = st.vel - st.off * k - st.vel * damp - acc * 1.6f;
                st.off = st.off + st.vel;
                const float l = len(st.off);
                if (l > 80.0f) st.off = st.off * (80.0f / l);
            }
            const float str = s.wobbleStrength;
            const V3 side = st.off - axis * dot(st.off, axis);
            const float sideLen = len(side);
            M34 w = ident();
            const float stretch = 1.0f + std::clamp(dot(st.off, axis) * 0.012f * str, -0.3f, 0.3f);
            w = scaleAlong(axis, stretch);
            if (sideLen > 1e-3f) {
                const float angle = std::min(sideLen * 0.022f * str, 0.75f);
                V3 rotAxis = cross(axis, side * (1.0f / sideLen));
                const float rl = len(rotAxis);
                if (rl > 1e-4f) w = mul(rotation(rotAxis * (1.0f / rl), angle), w);
            }
            lin = mul(w, lin);
            headOn = true;
        }
        head = about(lin, p);
    }

    // Body: size about joint 0 (his feet), paper flattening along his facing axis.
    M34 body = ident();
    bool bodyOn = false;
    if (s.bodyScale != 1.0f || s.paper) {
        V3 f{m[0].m[0][2], m[0].m[1][2], m[0].m[2][2]};
        const float l = len(f);
        if (l > 1e-4f) {
            f = f * (1.0f / l);
            if (nj == 65) sFacing = f;  // the gameplay Luigi: his equipment flattens along it
        }
        body = about(bodyLinear(l > 1e-4f ? &f : nullptr), trans(m[0]));
        bodyOn = true;
    }
    if (!headOn && !bodyOn) return;
    const M34 bodyHead = mul(body, head);
    for (u32 j = 0; j < nj; j++) {
        const bool inHead = headOn && pivot >= 0 && mi.head[j];
        if (!inHead && !bodyOn) continue;
        writeM(joints + 0x30 * j, mul(inHead ? bodyHead : body, m[j]));
    }
}

// ---- recolouring -------------------------------------------------------------------------------

struct Rgb {
    float r, g, b;
};
float luma(Rgb c) { return 0.299f * c.r + 0.587f * c.g + 0.114f * c.b; }
Rgb from565(u16 v) {
    const int r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
    return {float((r << 3) | (r >> 2)), float((g << 2) | (g >> 4)), float((b << 3) | (b >> 2))};
}
u16 to565(Rgb c) {
    auto q = [](float v, int bits) {
        const int maxv = (1 << bits) - 1;
        return std::clamp(int(std::lround(v / 255.0f * float(maxv))), 0, maxv);
    };
    return u16(q(c.r, 5) << 11 | q(c.g, 6) << 5 | q(c.b, 5));
}

// Which piece a colour belongs to in a texture of `role`, or -1.
int classify(Rgb c, Role role) {
    const float mx = std::max({c.r, c.g, c.b}), mn = std::min({c.r, c.g, c.b});
    if (mx < 12.0f) return -1;
    const float sat = (mx - mn) / mx;
    float hue = 0.0f;
    if (mx > mn) {
        if (mx == c.r) hue = 60.0f * std::fmod((c.g - c.b) / (mx - mn), 6.0f);
        else if (mx == c.g) hue = 60.0f * ((c.b - c.r) / (mx - mn) + 2.0f);
        else hue = 60.0f * ((c.r - c.g) / (mx - mn) + 4.0f);
        if (hue < 0) hue += 360.0f;
    }
    const bool green = hue >= 55.0f && hue <= 170.0f && sat > 0.3f;
    switch (role) {
    case Role::Hat: return green ? port::kSillyHat : -1;
    case Role::ShirtOveralls:
        if (green) return port::kSillyShirt;
        if (hue >= 180.0f && hue <= 275.0f && sat > 0.12f) return port::kSillyOveralls;
        return -1;
    case Role::Shoes: return (hue >= 340.0f || hue <= 58.0f) && sat > 0.25f ? port::kSillyShoes : -1;
    case Role::Poltergust: return (hue >= 330.0f || hue <= 28.0f) && sat > 0.4f ? port::kSillyPoltergust : -1;
    }
    return -1;
}

// `c` re-tinted to `target` at its brightness relative to the piece's mean brightness `ref`.
Rgb recolor(Rgb c, unsigned target, float ref) {
    Rgb t{float((target >> 16) & 0xFF), float((target >> 8) & 0xFF), float(target & 0xFF)};
    const float tl = luma(t);
    if (tl < 28.0f) t = {t.r + 28.0f - tl, t.g + 28.0f - tl, t.b + 28.0f - tl};  // black still shows shading
    const float f = luma(c) / std::max(ref, 1.0f);
    Rgb n{t.r * f, t.g * f, t.b * f};
    const float mx = std::max({n.r, n.g, n.b});
    if (mx > 255.0f) {
        // Too bright for the hue: towards white at the same brightness.
        const float y = std::min(luma(n), 255.0f);
        const float k = (mx - 255.0f) / std::max(mx - y, 1e-3f);
        n = {n.r + (y - n.r) * k, n.g + (y - n.g) * k, n.b + (y - n.b) * k};
    }
    return {std::clamp(n.r, 0.0f, 255.0f), std::clamp(n.g, 0.0f, 255.0f), std::clamp(n.b, 0.0f, 255.0f)};
}

std::vector<u8> recolorTexture(const u8* src, const KnownTex& k, const port::SillyLuigiSettings& s) {
    const u32 n = texBytes(k.mdlFmt, k.w, k.h);
    std::vector<u8> out(src, src + n);
    auto be16 = [](const u8* p) { return u16(p[0] << 8 | p[1]); };
    auto put16 = [](u8* p, u16 v) { p[0] = u8(v >> 8), p[1] = u8(v); };
    // Mean brightness of each piece's colours (CMPR: block endpoints).
    float sum[port::kSillyPieceCount] = {}, cnt[port::kSillyPieceCount] = {};
    const u32 step = k.mdlFmt == 10 ? 8 : 2;
    for (u32 o = 0; o < n; o += step)
        for (u32 e = 0; e < (k.mdlFmt == 10 ? 2u : 1u); e++) {
            const Rgb c = from565(be16(src + o + 2 * e));
            const int p = classify(c, k.role);
            if (p >= 0) sum[p] += luma(c), cnt[p] += 1.0f;
        }
    float ref[port::kSillyPieceCount];
    for (int p = 0; p < port::kSillyPieceCount; p++) ref[p] = cnt[p] > 0 ? sum[p] / cnt[p] : 128.0f;
    auto apply = [&](u16 v) -> u16 {
        const Rgb c = from565(v);
        const int p = classify(c, k.role);
        if (p < 0 || !s.colorOn[p]) return v;
        return to565(recolor(c, s.colorRgb[p], ref[p]));
    };
    if (k.mdlFmt == 7) {
        for (u32 o = 0; o < n; o += 2) put16(&out[o], apply(be16(src + o)));
        return out;
    }
    for (u32 o = 0; o < n; o += 8) {
        const u16 c0 = be16(src + o), c1 = be16(src + o + 2);
        u16 n0 = apply(c0), n1 = apply(c1);
        u32 idx = u32(src[o + 4]) << 24 | u32(src[o + 5]) << 16 | u32(src[o + 6]) << 8 | src[o + 7];
        if (c0 > c1) {
            // Four-colour block: keep c0 > c1 (swapping the endpoints swaps index pairs 0/1, 2/3).
            if (n0 < n1) std::swap(n0, n1), idx ^= 0x55555555u;
            if (n0 == n1) {
                if (n0 < 0xFFFF) n0++;
                else n1--;
            }
        } else if (n0 > n1) {
            // Three colours + transparent: keep c0 <= c1 (indices 0 and 1 swap, 2 and 3 stay).
            std::swap(n0, n1);
            u32 r = 0;
            for (int i = 0; i < 16; i++) {
                u32 v = (idx >> (2 * i)) & 3;
                if (v < 2) v ^= 1;
                r |= v << (2 * i);
            }
            idx = r;
        }
        put16(&out[o], n0);
        put16(&out[o + 2], n1);
        out[o + 4] = u8(idx >> 24), out[o + 5] = u8(idx >> 16), out[o + 6] = u8(idx >> 8), out[o + 7] = u8(idx);
    }
    return out;
}

struct TexEntry {
    u32 sig[4];
    int known;  // index in kKnown, -1 = not one of them
};
std::unordered_map<u32, TexEntry> sTexAt;
struct Recolored {
    std::vector<u8> data;
    u32 lastFrame;
};
std::map<std::pair<int, u64>, Recolored> sRecolored;

bool colorsActive() {
    const auto& s = cfg();
    for (bool on : s.colorOn)
        if (on) return true;
    return false;
}

}  // namespace

// Joints of Luigi's models, before the skinning matrices are built from them (see the top).
namespace {
// Registered at static init (any order: function-local), read on the guest thread only.
std::vector<JointScaler>& scalers() {
    static std::vector<JointScaler> sList;
    return sList;
}

// Per model instance: a hash of all its joint matrices as we left them. Equal at the next
// fn_80058850 = the joints were not recomputed since (a second skinning pass without new
// animation, e.g. the model viewer's bind pose): changing them again would apply every change
// twice. (All joints: a head-only change leaves joints 0 and the last one as they were.)
struct Stamp {
    u32 mdl = 0;
    u64 hash = 0;
};
std::unordered_map<u32, Stamp> sStamps;
u64 jointHash(u32 joints, u32 nj) {
    const u8* p = static_cast<const u8*>(hostp(joints));
    u64 h = 0xCBF29CE484222325ull;
    for (u32 i = 0; i < 0x30 * nj; i += 8) {
        u64 w;
        std::memcpy(&w, p + i, 8);
        h = (h ^ w) * 0x100000001B3ull;
        h ^= h >> 29;
    }
    return h;
}
}  // namespace

void addJointScaler(JointScaler fn) {
    if (fn) scalers().push_back(fn);
}

#ifdef __ANDROID__
namespace {
struct {
    u32 obj = 0;
    bool hidden = false;
    std::vector<std::pair<u32, M34>> joints;  // the head's, as they were
} sBare;
bool sBareBusy = false;
constexpr float kHandSize = 0.7f;  // Luigi's gloves are twice a hand's size
}  // namespace
// ---- the hand that holds the nozzle follows the player's ----
namespace {
V3 apply(const M34& a, V3 p) {
    return {a.m[0][0] * p.x + a.m[0][1] * p.y + a.m[0][2] * p.z + a.m[0][3], a.m[1][0] * p.x + a.m[1][1] * p.y + a.m[1][2] * p.z + a.m[1][3],
            a.m[2][0] * p.x + a.m[2][1] * p.y + a.m[2][2] * p.z + a.m[2][3]};
}
V3 unit(V3 a) { return a * (1.0f / std::max(len(a), 1e-6f)); }
M34 fromTo(V3 a, V3 b) {  // the shortest turn from one direction to the other
    a = unit(a), b = unit(b);
    V3 axis = cross(a, b);
    const float s = len(axis), c = dot(a, b);
    if (s < 1e-5f) {
        if (c > 0) return ident();
        axis = std::fabs(a.y) < 0.9f ? cross(a, V3{0, 1, 0}) : cross(a, V3{1, 0, 0});
    }
    return rotation(unit(axis), std::atan2(s, c));
}
M34 moved(M34 turn, V3 from, V3 to) {  // turned about `from`, which goes to `to`
    turn = about(turn, from);
    turn.m[0][3] += to.x - from.x, turn.m[1][3] += to.y - from.y, turn.m[2][3] += to.z - from.z;
    return turn;
}
bool below(const ModelInfo& mi, int j, int top) {
    for (int g = 0; j >= 0 && g < 256; g++, j = mi.parent[size_t(j)])
        if (j == top) return true;
    return false;
}
// Vacuuming, both his hands are on the nozzle, and the animation decides how it lies in them. So both move as one with the
// player's right hand, and how the nozzle then really points (his status +0x80C, +0x9C) tells how it lies without that.
struct Pull {
    bool on = false;
    M34 turn = ident();  // the last frame's, in his model
    V3 axes[3]{};        // and his axes then
    V3 lies{0, 0, 1};    // the nozzle's direction in the animation alone
    int count = 0;
} sPull;
V3 turned(const M34& a, V3 v) { return {a.m[0][0] * v.x + a.m[0][1] * v.y + a.m[0][2] * v.z, a.m[1][0] * v.x + a.m[1][1] * v.y + a.m[1][2] * v.z,
                                        a.m[2][0] * v.x + a.m[2][1] * v.y + a.m[2][2] * v.z}; }
V3 turnedBack(const M34& a, V3 v) { return {a.m[0][0] * v.x + a.m[1][0] * v.y + a.m[2][0] * v.z, a.m[0][1] * v.x + a.m[1][1] * v.y + a.m[2][1] * v.z,
                                            a.m[0][2] * v.x + a.m[1][2] * v.y + a.m[2][2] * v.z}; }
void learnNozzle(V3 points) {  // a world direction, from the last frame's arms
    if (!sPull.on || !(len(points) > 0.5f && len(points) < 2.0f)) return;
    const V3 v = unit(turnedBack(sPull.turn, V3{dot(sPull.axes[0], points), dot(sPull.axes[1], points), dot(sPull.axes[2], points)}));
    sPull.lies = sPull.count++ ? unit(sPull.lies + (v - sPull.lies) * 0.35f) : v;
}
M34 pointNozzle(const M34& turn, V3 ahead) {  // the turn that brings it to the player's direction
    if (!sPull.count) return turn;
    const V3 is = unit(turned(turn, sPull.lies));
    const V3 axis = cross(is, ahead);
    const float by = std::atan2(len(axis), dot(is, ahead));
    if (len(axis) < 1e-4f || by > 2.0f) return turn;  // (it lies backwards: not in his hands)
    return mul(rotation(unit(axis), std::min(by, 1.4f)), turn);
}
// The flashlight (the nozzle actor as type 7) is fixed to his right hand's joint, or in some animations to one of its own
// that lies where the animated hand would be. It is kept in the hand here, and the hand is held so that it points where the
// player's does, whatever the animation does with the arm. It lies across the hand, between the fingers (the joint's +x) and
// the thumb; its later joints, which carry the mesh, tell the angle.
constexpr u32 kTorch = 7;
// Where it always comes to rest. Some of his animations (a fright, a blow) hold it otherwise for a while: not learned.
const V3 kTorchFront{0.633f, 0.12f, 0.765f};
struct Torch {
    u32 mdl = 0;
    V3 front = kTorchFront;  // where it points, in the hand joint's space
    M34 grip = ident();     // how it lies there
    V3 axis{0, 1, 0};       // the mesh's long side, in the space of the joint that carries it
    int count = 0;          // how often that was seen
    int odd = 0;            // how often otherwise
    M34 hand = ident();     // the hand joint in the world, as last set, without its size
    u32 frame = 0;          // and when
    bool still = false;
} sTorch;
// The vacuum's nozzle in the training room, where Luigi has no flashlight: with the trigger let go the game puts it on his back
// and the hand was empty. It stays in the hand there, as it lay in it when it last pulled.
struct {
    M34 grip{{{0.388f, -0.445f, -0.585f, 13.64f}, {-0.325f, 0.330f, -0.532f, 1.86f}, {0.731f, 0.433f, -0.265f, 0.12f}}};  // in the hand joint's space, with its slimmer shape; as seen in play
    int count = 1;
} sRest;
bool nozzleRests(u32 held) {
    return rd32(VA(0x804D80C8)) == 3 && inGuest(held) && rd32(held + 0x3C) != kTorch && !questPulling() && sRest.count > 0 && frame::guestFrames() - sTorch.frame <= 2;
}
// In a mirrored mansion the game's Luigi is the player's mirror image, but his right hand still has to be the player's right one,
// as the game hangs all he holds on that joint: his arms cross. Nobody is to see that. For the mirrors and shadows there is a second
// pair of arms, as in a house that is the right way round, and all of him is turned round, left for right, with what he holds.
struct {
    u32 obj = 0;
    std::vector<M34> m;     // the arms' joints, in his model
    std::vector<bool> has;
    M34 body = ident();     // his place, facing where the player does
    M34 hand = ident();     // of the first pair: the right hand's joint in the world
} sGlass;
// The gloves are turned round about what they hold: in a mirrored mansion, which makes left ones of the right ones, and for a
// left-handed player, whose left hand has Luigi's right one. Both at once: they are right as they are.
bool glovesTurned() { return questMirrorNow() != questLefty(); }
std::unordered_map<u32, bool> sTurned;  // S3D model: was its last view turned round?
M34 turnOnly(const M34& a) {  // without place and size
    M34 r{};
    for (int j = 0; j < 3; j++) {
        const V3 v = unit(V3{a.m[0][j], a.m[1][j], a.m[2][j]});
        r.m[0][j] = v.x, r.m[1][j] = v.y, r.m[2][j] = v.z;
    }
    return r;
}
bool longSide(const std::vector<V3>& at, V3& axis) {  // the longest side's direction, towards the wider end
    if (at.size() < 8) return false;
    V3 mid{0, 0, 0};
    for (const V3& p : at) mid = mid + p;
    mid = mid * (1.0f / float(at.size()));
    float c[3][3]{};
    for (const V3& p : at) {
        const V3 d = p - mid;
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++) c[i][j] += (&d.x)[i] * (&d.x)[j];
    }
    int most = 0;
    for (int i = 1; i < 3; i++)
        if (c[i][i] > c[most][most]) most = i;
    V3 v{0, 0, 0}, plain{0, 0, 0};
    (&v.x)[most] = (&plain.x)[most] = 1;
    for (int k = 0; k < 60; k++) {
        const V3 w{c[0][0] * v.x + c[0][1] * v.y + c[0][2] * v.z, c[1][0] * v.x + c[1][1] * v.y + c[1][2] * v.z, c[2][0] * v.x + c[2][1] * v.y + c[2][2] * v.z};
        if (len(w) < 1e-9f) return false;
        v = unit(w);
    }
    if (dot(v, plain) < 0) v = v * -1.0f;
    if (dot(v, plain) > 0.93f) v = plain;  // models lie along their axes; a handle or switch bends this a little
    float lo = 1e30f, hi = -1e30f, wide[2]{};
    for (const V3& p : at) lo = std::min(lo, dot(p, v)), hi = std::max(hi, dot(p, v));
    for (const V3& p : at) {
        const V3 d = p - mid;
        const float a = dot(p, v), r = len(d - v * dot(d, v));
        if (a < lo + (hi - lo) * 0.3f) wide[0] = std::max(wide[0], r);
        if (a > hi - (hi - lo) * 0.3f) wide[1] = std::max(wide[1], r);
    }
    axis = wide[1] >= wide[0] ? v : v * -1.0f;
    return true;
}
// Where the mesh points in the hand joint's space (rel: how its first joint lies there): with the fingers, not to the arm.
V3 torchFront(u32 joints, u32 nj, const M34& rel, int joint = 1) {
    if (u32(joint) >= nj) return sTorch.front;
    const M34 first = turnOnly(readM(joints)), at = turnOnly(readM(joints + 0x30 * u32(joint)));
    const V3 v = unit(turned(turnOnly(rel), turnedBack(first, turned(at, sTorch.axis))));
    return dot(v, V3{0.82f, -0.08f, 0.56f}) < 0 ? v * -1.0f : v;
}
void knowTorch(u32 mdl, u32 joints, u32 nj, const M34& rel) {  // rel: how its first joint lies in the hand's
    if (sTorch.mdl == mdl) return;
    sTorch.mdl = mdl;
    if (rd32(mdl) != 0x04B40000u) return;
    const u32 from = rd32(mdl + 0x48), to = rd32(mdl + 0x4C);
    if (!inGuest(from) || !inGuest(to) || to <= from) return;
    const u32 room = (to - from) / 12, count = rd16(mdl + 0x10);  // (padded to 32 bytes)
    const u32 n = std::min(count <= room && count + 3 > room ? count : room, 4096u);
    std::vector<V3> at;
    V3 lo{1e9f, 1e9f, 1e9f}, hi = lo * -1.0f;
    for (u32 i = 0; i < n; i++) {
        const V3 p{gu::rdf(from + 12 * i), gu::rdf(from + 12 * i + 4), gu::rdf(from + 12 * i + 8)};
        if (!(std::fabs(p.x) + std::fabs(p.y) + std::fabs(p.z) < 1000.0f)) continue;
        at.push_back(p);
        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
    }
    V3 axis;
    const bool known = longSide(at, axis);
    log("[xr] flashlight: %u joints, %zu of %u points, %.0f %.0f %.0f to %.0f %.0f %.0f", nj, at.size(), n, lo.x, lo.y, lo.z, hi.x, hi.y, hi.z);
    if (known) sTorch.axis = axis;
    for (u32 j = 0; j < std::min(nj, 8u); j++) {
        const V3 v = torchFront(joints, nj, rel, int(j));
        log("[xr] flashlight: its joint %u has it along %.2f %.2f %.2f", j, v.x, v.y, v.z);
    }
}
// The hand's turn that brings `front` (the hand joint's space) ahead, its back outwards.
M34 holdHand(V3 front, V3 back, V3 ahead, V3 outwards, const M34& now) {
    V3 side = back - front * dot(back, front);
    if (len(side) < 0.2f) side = cross(front, std::fabs(front.x) < 0.7f ? V3{1, 0, 0} : V3{0, 1, 0});
    side = unit(side);
    const V3 from[3] = {front, side, cross(front, side)}, into[3] = {ahead, outwards, cross(ahead, outwards)};
    M34 way{};
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            for (int k = 0; k < 3; k++) way.m[i][j] += (&into[k].x)[i] * (&from[k].x)[j];
    M34 is = now;
    for (int i = 0; i < 3; i++) is.m[i][3] = 0;
    return mul(way, inverse(is));
}
void moveArm(Ctx&, u32 obj, u32 mdl, u32 joints, u32 nj) {
    const u32 luigi = rd32(VA(0x803D48A0));
    if (inGuest(luigi) && rd32(luigi + 4) == obj) sGlass.obj = 0;
    if (!questFirstNow() || !inGuest(luigi) || rd32(luigi + 4) != obj) return;
    const ModelInfo& mi = modelInfo(mdl);
    if (!mi.luigi || mi.parent.size() != nj) return;
    const float feet[3] = {gu::rdf(luigi + 0x44), gu::rdf(luigi + 0x48), gu::rdf(luigi + 0x4C)};
    M34 body = readM(luigi + 8), toModel = inverse(body);
    V3 b[3] = {unit({body.m[0][0], body.m[1][0], body.m[2][0]}), unit({body.m[0][1], body.m[1][1], body.m[2][1]}),
                     unit({body.m[0][2], body.m[1][2], body.m[2][2]})};
    const auto inModel = [&](V3 v) { return V3{dot(b[0], v), dot(b[1], v), dot(b[2], v)}; };
    const bool pulling = questPulling();
    M34 both = ident();
    bool bothOn = false;
    if (!pulling) sPull.on = false;  // (how it lies is kept for the next time)
    else if (const u32 dir = rd32(luigi + 0x80C + 0x9C); inGuest(dir)) learnNozzle({gu::rdf(dir), gu::rdf(dir + 4), gu::rdf(dir + 8)});
    const bool glass = questMirrorNow() && mi.arm[0].hand >= 0;
    std::vector<M34> before;
    if (glass) {
        for (u32 j = 0; j < nj; j++) before.push_back(readM(joints + 0x30 * j));
        sGlass.obj = obj, sGlass.m = before, sGlass.has.assign(nj, false), sGlass.body = body;
    }
    for (int pass = 0; pass < (glass ? 4 : 2); pass++) {
        const int side = pass & 1;
        const bool second = pass > 1;
        if (pass == 2) {  // from here on for the mirrors
            bothOn = false;
            sGlass.hand = mul(body, readM(joints + 0x30 * u32(mi.arm[0].hand)));
            if (float x, z; questFace(x, z)) {
                const float by = std::remainder(std::atan2(x, z) - std::atan2(body.m[0][2], body.m[2][2]), 6.2831853f);
                body = mul(about(rotation({0, 1, 0}, by), trans(body)), body);
                toModel = inverse(body);
                for (int k = 0; k < 3; k++) b[k] = unit({body.m[0][k], body.m[1][k], body.m[2][k]});
                sGlass.body = body;
            }
        }
        const auto flip = [&](V3 v) { return second ? V3{-v.x, v.y, v.z} : v; };
        const auto& arm = mi.arm[side];
        float at[3], to[3], up[3];
        if (arm.hand < 0) continue;
        if (!questHand(side, feet, at, to, up) && !(side == 1 && bothOn)) continue;
        const V3 ahead = flip(inModel(unit({to[0], to[1], to[2]})));
        const V3 across = unit(cross(ahead, flip(inModel({up[0], up[1], up[2]})))), above = cross(across, ahead);  // across: the controller's right
        std::vector<M34> m(nj);
        for (u32 j = 0; j < nj; j++) m[j] = second ? before[j] : readM(joints + 0x30 * j);
        M34 turn{};
        if (side == 0) {
            // The right hand holds the light or the nozzle, undisturbed straight ahead: his own directions become the hand's.
            const V3 h[3] = {across * -1.0f, above, ahead};
            for (int i = 0; i < 3; i++) turn.m[i][0] = (&h[0].x)[i], turn.m[i][1] = (&h[1].x)[i], turn.m[i][2] = (&h[2].x)[i];
            if (pulling) {
                turn = pointNozzle(turn, ahead);
                if (!second) {
                    sPull.turn = turn;
                    for (int i = 0; i < 3; i++) sPull.axes[i] = b[i];
                    sPull.on = true;
                }
            } else {
                const u32 held = rd32(luigi + 0x7A4), type = inGuest(held) ? rd32(held + 0x3C) : 0;
                const M34 now = m[size_t(arm.hand)];
                const V3 fingers = turnedBack(arm.bind, arm.fingers), back = turnedBack(arm.bind, arm.back);  // the hand joint's own
                if (type == kTorch) {
                    turn = holdHand(sTorch.front, back, ahead, across, now);
                } else if (const V3 off = inGuest(held) ? V3{gu::rdf(held + 0x44) - at[0], gu::rdf(held + 0x48) - at[1], gu::rdf(held + 0x4C) - at[2]} : V3{999, 0, 0};
                           type != kTorch && (len(off) < 50.0f || nozzleRests(held))) {
                    turn = pointNozzle(turn, ahead);  // the nozzle is still in it
                } else {
                    turn = holdHand(fingers, back, ahead, across, now);  // empty, as the left one
                }
            }
        } else if (bothOn) {
            turn = both;
            for (int i = 0; i < 3; i++) turn.m[i][3] = 0;
        } else {
            // The left one is the player's own: fingers ahead, the back of the hand outwards, the thumb up.
            const V3 from[3] = {arm.fingers, arm.back, cross(arm.fingers, arm.back)}, into[3] = {ahead, across * -1.0f, cross(ahead, across * -1.0f)};
            M34 way{};
            for (int i = 0; i < 3; i++)
                for (int j = 0; j < 3; j++)
                    for (int k = 0; k < 3; k++) way.m[i][j] += (&into[k].x)[i] * (&from[k].x)[j];
            M34 now = m[size_t(arm.hand)], bind = arm.bind;
            for (int i = 0; i < 3; i++) now.m[i][3] = bind.m[i][3] = 0;
            turn = mul(mul(way, bind), inverse(now));
        }
        const V3 wrist = trans(m[size_t(arm.hand)]);
        const V3 goal = side == 1 && bothOn ? apply(both, wrist) : flip(apply(toModel, V3{at[0] - to[0] * 8, at[1] - to[1] * 8, at[2] - to[2] * 8}));  // the wrist, behind the controller
        const V3 elbow = trans(m[size_t(arm.low)]), shoulder = trans(m[size_t(arm.high)]);
        const float l1 = len(elbow - shoulder), l2 = len(wrist - elbow), reach = std::max(len(goal - shoulder), 1.0f);
        const V3 dir = (goal - shoulder) * (1.0f / reach);
        V3 bent;
        if (reach >= (l1 + l2) * 0.999f) {
            bent = shoulder + dir * (reach * l1 / (l1 + l2));  // longer than his arm: it stretches
        } else {
            const float along = std::clamp((l1 * l1 - l2 * l2 + reach * reach) / (2 * reach), -l1, l1);
            V3 aside = V3{side ? 0.35f : -0.35f, -1.0f, -0.35f};  // elbows hang down, a little out and back
            aside = aside - dir * dot(aside, dir);
            if (len(aside) < 0.05f) aside = cross(dir, V3{1, 0, 0});
            bent = shoulder + dir * along + unit(aside) * std::sqrt(std::max(l1 * l1 - along * along, 0.0f));
        }
        const M34 forHand = moved(turn, wrist, goal), forLow = moved(fromTo(wrist - elbow, goal - bent), elbow, bent),
                  forHigh = about(fromTo(elbow - shoulder, bent - shoulder), shoulder);
        if (side == 0 && pulling) both = forHand, bothOn = true;
        for (u32 j = 0; j < nj; j++) {
            const M34* use = below(mi, int(j), arm.hand) ? &forHand : below(mi, int(j), arm.low) ? &forLow : below(mi, int(j), arm.high) ? &forHigh : nullptr;
            if (use && second) sGlass.m[j] = mul(*use, m[j]), sGlass.has[j] = true;
            else if (use) writeM(joints + 0x30 * j, mul(*use, m[j]));
        }
        if (side == 0 && !second) {
            const M34 last = sTorch.hand, whole = mul(body, mul(forHand, m[size_t(arm.hand)]));
            sTorch.hand = turnOnly(whole);
            for (int i = 0; i < 3; i++) sTorch.hand.m[i][3] = whole.m[i][3];
            sTorch.frame = frame::guestFrames();
            float same = 0;
            for (int i = 0; i < 3; i++)
                for (int j = 0; j < 3; j++) same += last.m[i][j] * sTorch.hand.m[i][j];
            sTorch.still = same > 1 + 2 * 0.9994f && len(trans(last) - trans(whole)) < 1.5f;  // its place is this frame's either way
            questArm(true);
        }
    }
    // For the log: how the nozzle really points once the arm is moved.
    static u32 calls = 0;
    static int said = 0;
    const u32 nozzle = rd32(luigi + 0x7A4), from = rd32(luigi + 0x80C + 0x98), dir = rd32(luigi + 0x80C + 0x9C);
    if (float at[3], to[3], up[3]; pulling && calls++ % 90 == 45 && said < 16 && inGuest(nozzle) && inGuest(from) && inGuest(dir) && questHand(0, feet, at, to, up)) {
        said++;
        log("[xr] vacuum: the hand %.0f %.0f %.0f points %.2f %.2f %.2f; the nozzle, type %u, at %.0f %.0f %.0f, its end %.0f %.0f %.0f points %.2f %.2f %.2f; in his hands %.2f %.2f %.2f",
            at[0], at[1], at[2], to[0], to[1], to[2], rd32(nozzle + 0x3C), gu::rdf(nozzle + 0x44), gu::rdf(nozzle + 0x48), gu::rdf(nozzle + 0x4C), gu::rdf(from),
            gu::rdf(from + 4), gu::rdf(from + 8), gu::rdf(dir), gu::rdf(dir + 4), gu::rdf(dir + 8), sPull.lies.x, sPull.lies.y, sPull.lies.z);
    }
}
[[maybe_unused]] const bool sArmIn = (addJointScaler(moveArm), true);
}  // namespace
// Vacuuming, the nozzle is as much slimmer as the hands are smaller, but as long: things go in at its end.
bool slimmer(u32 luigi, M34& slim) {
    const u32 from = rd32(luigi + 0x80C + 0x98), dir = rd32(luigi + 0x80C + 0x9C);
    if (!inGuest(from) || !inGuest(dir)) return false;
    const V3 end{gu::rdf(from), gu::rdf(from + 4), gu::rdf(from + 8)}, d{gu::rdf(dir), gu::rdf(dir + 4), gu::rdf(dir + 8)};
    const float l = len(d);
    if (!(l > 0.5f && l < 2.0f)) return false;
    const V3 a = d * (1 / l);
    M34 lin = ident();
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) lin.m[i][j] = (i == j ? kHandSize : 0.0f) + (1 - kHandSize) * (&a.x)[i] * (&a.x)[j];
    slim = about(lin, end);
    return true;
}
M34 mirroredAt(V3 at, V3 n) {  // through the plane there
    M34 lin = ident();
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) lin.m[i][j] -= 2 * (&n.x)[i] * (&n.x)[j];
    return about(lin, at);
}
// Is this view of something the player's own? A mirror's picture has a camera of its own. (Is he made ready inside the drawing
// of the scene? Only then a call from outside it is known to be for another picture.)
bool sMadeInside = false;
bool playersView(u32 actorPlace, u32 mv) {
    const M34 want = mul(readM(VA(0x803A3820) + VOFF(0x18C, 0x198)), readM(actorPlace)), is = readM(mv);
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 4; j++)
            if (!(std::fabs(want.m[i][j] - is.m[i][j]) < (j < 3 ? 0.004f : 2.0f))) return false;
    const bool in = questInScene();
    return in ? questMainCamera() : !sMadeInside;
}
bool glassReady(u32 luigi) {
    return questMirrorNow() && sPerView && sGlass.obj && sGlass.obj == rd32(luigi + 4) && !sGlass.has.empty();
}
M34 glassTurn() {  // his model's left for its right, in the world
    M34 side = ident();
    side.m[0][0] = -1;
    return mul(sGlass.body, mul(side, inverse(sGlass.body)));
}
M34 smaller(V3 at) {
    M34 lin = ident();
    for (int i = 0; i < 3; i++) lin.m[i][i] = kHandSize;
    return about(lin, at);
}
bool nozzleHeld(u32 held, V3 hand) {
    return len(V3{gu::rdf(held + 0x44), gu::rdf(held + 0x48), gu::rdf(held + 0x4C)} - hand) < 60.0f;
}
bool questTorchView(u32 obj, u32 mv, float out[12]) {
    if (viewer::isOpen() || !questFirstNow() || !inGuest(obj) || !inGuest(mv)) return false;
    const u32 luigi = rd32(VA(0x803D48A0)), held = inGuest(luigi) ? rd32(luigi + 0x7A4) : 0;
    sTurned.erase(obj);
    const auto give = [&](const M34& now) {
        for (int i = 0; i < 12; i++) out[i] = now.m[i / 4][i % 4];
        return true;
    };
    // The tank on his back, in a mirrored mansion's mirrors: it goes with him.
    if (const u32 tank = inGuest(luigi) ? rd32(luigi + 0x7A8) : 0; inGuest(tank) && rd32(tank + 4) == obj) {
        static int by = -1;
        for (int k = 0; k < 2 && by < 0; k++)
            if (playersView((k ? luigi : tank) + 8, mv)) by = k, log("[xr] the tank is placed by %s", k ? "Luigi's matrix" : "its own");
        if (by < 0 || !glassReady(luigi) || playersView((by ? luigi : tank) + 8, mv)) return false;
        const M34 place = readM((by ? luigi : tank) + 8);
        return give(mul(readM(mv), mul(inverse(place), mul(mul(sGlass.body, inverse(readM(luigi + 8))), place))));
    }
    if (!inGuest(held) || rd32(held + 4) != obj) return false;
    const ModelInfo& his = modelInfo(rd32(rd32(luigi + 4) + 4));
    const int wrist = his.arm[0].hand;
    const bool ready = glassReady(luigi) && wrist >= 0 && size_t(wrist) < sGlass.m.size() && sGlass.has[size_t(wrist)];
    const float feet[3] = {gu::rdf(luigi + 0x44), gu::rdf(luigi + 0x48), gu::rdf(luigi + 0x4C)};
    float at[3] = {0, 0, 0}, to[3], up[3];
    const bool tracked = questHand(0, feet, at, to, up);
    if (rd32(held + 0x3C) != kTorch) {
        M34 slim;
        if (ready && !playersView(held + 8, mv)) {  // in his hand there, too
            if (!tracked || !nozzleHeld(held, {at[0], at[1], at[2]})) return false;
            const M34 place = readM(held + 8), there = mul(glassTurn(), mul(mul(sGlass.body, sGlass.m[size_t(wrist)]), inverse(sGlass.hand)));
            sTurned[obj] = true;
            return give(mul(readM(mv), mul(inverse(place), mul(there, place))));
        }
        if (tracked && nozzleRests(held) && playersView(held + 8, mv))
            return give(mul(readM(mv), mul(inverse(readM(held + 8)), mul(sTorch.hand, sRest.grip))));
        if (!tracked || !questPulling() || !nozzleHeld(held, {at[0], at[1], at[2]}) || !slimmer(luigi, slim)) return false;
        const M34 place = readM(held + 8), now = mul(readM(mv), mul(inverse(place), mul(slim, place)));
        if (sTorch.still && frame::guestFrames() - sTorch.frame <= 2) {
            const M34 rel = mul(inverse(sTorch.hand), mul(slim, place));
            // Really in it? With a script in charge the trigger does nothing, and it hangs on his back.
            const u32 dir = rd32(luigi + 0x80C + 0x9C);
            const bool points = inGuest(dir) && gu::rdf(dir) * to[0] + gu::rdf(dir + 4) * to[1] + gu::rdf(dir + 8) * to[2] > 0.95f;
            const V3 off = V3{gu::rdf(held + 0x44), gu::rdf(held + 0x48), gu::rdf(held + 0x4C)} - trans(sTorch.hand);
            const bool good = points && len(off) < 20.0f;
            if (good) for (int i = 0; i < 3; i++)
                for (int j = 0; j < 4; j++) sRest.grip.m[i][j] = sRest.count ? sRest.grip.m[i][j] + (rel.m[i][j] - sRest.grip.m[i][j]) * 0.2f : rel.m[i][j];
            if (good && ++sRest.count == 30) {
                const auto& g = sRest.grip.m;
                log("[xr] the nozzle in the hand: %.3f %.3f %.3f %.2f / %.3f %.3f %.3f %.2f / %.3f %.3f %.3f %.2f", g[0][0], g[0][1], g[0][2], g[0][3], g[1][0], g[1][1], g[1][2],
                    g[1][3], g[2][0], g[2][1], g[2][2], g[2][3]);
            }
        }
        for (int i = 0; i < 12; i++) out[i] = now.m[i / 4][i % 4];
        return true;
    }
    const u32 mdl = rd32(obj + 4), joints = rd32(obj + 0x14);
    if (!inGuest(mdl) || !inGuest(joints)) return false;
    // Its place in the world: the actor's own matrix, or Luigi's; told apart in the main view.
    static int by = -1, tries = 0;
    const M34 view = readM(mv);
    if (by < 0) {
        const M34 cam = readM(VA(0x803A3820) + VOFF(0x18C, 0x198));
        for (int k = 0; k < 2 && by < 0; k++) {
            const M34 want = mul(cam, readM((k ? luigi : held) + 8));
            bool is = true;
            for (int i = 0; i < 3; i++)
                for (int j = 0; j < 4; j++) is = is && std::fabs(want.m[i][j] - view.m[i][j]) < (j < 3 ? 0.004f : 2.0f);
            if (is) by = k, log("[xr] the flashlight is placed by %s", k ? "Luigi's matrix" : "its own");
        }
        if (by < 0) {
            if (++tries == 300) log("[xr] the flashlight's place is not understood");
            return false;
        }
    }
    if (questPulling() || frame::guestFrames() - sTorch.frame > 2) return false;  // (the hand is not the player's now)
    const M34 place = readM((by ? luigi : held) + 8), whole = mul(place, readM(joints));
    M34 is = turnOnly(whole);
    for (int i = 0; i < 3; i++) is.m[i][3] = whole.m[i][3];
    const M34 rel = mul(inverse(sTorch.hand), is);
    const bool inHand = len(trans(rel)) < 30.0f && rel.m[1][1] > 0.98f;  // fixed to its joint
    if (inHand && sTorch.still && sTorch.count < 200) {
        knowTorch(mdl, joints, std::min<u32>(rd16(mdl + 8), 64), rel);
        const V3 f = torchFront(joints, rd16(mdl + 8), rel);
        const bool usual = dot(f, kTorchFront) > 0.985f;  // 10 degrees
        if (usual || (!sTorch.count && ++sTorch.odd > 300)) {
            if (usual) sTorch.front = unit(sTorch.front + (f - sTorch.front) * 0.2f);
            if (!sTorch.count) sTorch.grip = rel;
            else if (usual) for (int i = 0; i < 3; i++) sTorch.grip.m[i][3] += (rel.m[i][3] - sTorch.grip.m[i][3]) * 0.1f;
            sTorch.count++;
        }
    }
    static u32 calls = 0;
    static int said = 0;
    static bool was = true;
    if ((calls++ % 200 == 60 || inHand != was) && said < 24) {
        said++;
        const V3 f = turned(sTorch.hand, sTorch.front), p = trans(whole), h = trans(sTorch.hand);
        log("[xr] flashlight: the hand joint %.0f %.0f %.0f, points %.2f %.2f %.2f; the game has it at %.0f %.0f %.0f, %s; its place in the hand %.1f %.1f %.1f, front %.2f %.2f %.2f", h.x, h.y, h.z,
            f.x, f.y, f.z, p.x, p.y, p.z, inHand ? "in the hand" : "elsewhere", sTorch.grip.m[0][3], sTorch.grip.m[1][3], sTorch.grip.m[2][3], sTorch.front.x, sTorch.front.y, sTorch.front.z);
    }
    was = inHand;
    if (!sTorch.count) return false;
    // In the hand, and what little is left between it and the player's direction taken out.
    const bool other = ready && !playersView((by ? luigi : held) + 8, mv);
    M34 hand = sTorch.hand;
    if (other) {
        const M34 w = mul(sGlass.body, sGlass.m[size_t(wrist)]);
        hand = turnOnly(w);
        for (int i = 0; i < 3; i++) hand.m[i][3] = w.m[i][3];
    }
    const M34 held1 = mul(hand, sTorch.grip);
    const V3 f = torchFront(joints, rd16(mdl + 8), sTorch.grip);
    M34 rest = ident();
    if (dot(f, sTorch.front) > 0.5f) rest = about(fromTo(turned(hand, f), turned(hand, sTorch.front)), trans(held1));
    M34 small = tracked ? smaller({at[0], at[1], at[2]}) : smaller(trans(sTorch.hand));  // with the hand
    if (other) small = glassTurn(), sTurned[obj] = true;
    else if (tracked && glovesTurned()) {  // turned round with the hand (questBeforeView)
        small = mul(mirroredAt({at[0], at[1], at[2]}, unit(cross(unit(V3{to[0], to[1], to[2]}), V3{up[0], up[1], up[2]}))), small);
        sTurned[obj] = true;
    }
    const M34 now = mul(view, mul(inverse(place), mul(small, mul(mul(mul(rest, held1), inverse(is)), place))));
    for (int i = 0; i < 12; i++) out[i] = now.m[i / 4][i % 4];
    return true;
}
bool questBeforeView(Ctx& c, u32 obj, u32 mv, float out[12], bool& moved) {
    moved = false;
    if (viewer::isOpen() || !inGuest(obj) || !inGuest(mv)) return false;
    const u32 mdl = rd32(obj + 4), joints = rd32(obj + 0x14);
    if (!inGuest(mdl) || !inGuest(joints)) return false;
    const u32 luigi = rd32(VA(0x803D48A0));
    if (!inGuest(luigi) || rd32(luigi + 4) != obj) return false;  // the player's
    const ModelInfo& mi = modelInfo(mdl);
    if (!mi.luigi || mi.pivot < 0) return false;
    bool own = false;
    if (questFirstNow()) {  // the game camera's view x the actor's matrix (+8)
        const M34 want = mul(readM(VA(0x803A3820) + VOFF(0x18C, 0x198)), readM(luigi + 8)), is = readM(mv);
        own = true;
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 4; j++) own = own && std::fabs(want.m[i][j] - is.m[i][j]) < (j < 3 ? 0.004f : 2.0f);
    }
    // A mirror's picture has a camera of its own, and all of him. (Is he made ready inside the drawing of the scene? Only
    // then a call from outside it is known to be for another picture.)
    if (own) {
        static bool said = false;
        bool& inside = sMadeInside;
        const bool in = questInScene(), main = questMainCamera();
        if (in && main) inside = true;
        else if (in || inside) {
            own = false;
            if (!said) said = true, log("[xr] a mirror's picture (%s the scene): all of him", in ? "in" : "outside");
        }
        static u32 calls = 0;
        if (++calls == 600) log("[xr] his body is made ready %s the scene", inside ? "in" : "before");
    }
    if (!sPerView) {
        if (own) sPerView = true, log("[xr] the first-person view is known: his body stays in mirrors and shadows");
        return false;
    }
    if (sBare.obj != obj) sBare.obj = obj, sBare.hidden = false;
    sTurned[obj] = own && glovesTurned();
    const bool other = !own && glassReady(luigi) && sGlass.has.size() == mi.nj;
    if (!own && !other && !sBare.hidden) return false;
    if (own) {
        const M34 body = readM(luigi + 8), toModel = inverse(body);
        const float feet[3] = {gu::rdf(luigi + 0x44), gu::rdf(luigi + 0x48), gu::rdf(luigi + 0x4C)};
        const auto nothingAt = [](V3 p) {  // (not quite nothing: the normals want an inverse)
            M34 r{};
            for (int i = 0; i < 3; i++) r.m[i][i] = 1e-6f;
            r.m[0][3] = p.x, r.m[1][3] = p.y, r.m[2][3] = p.z;
            return r;
        };
        // Each hand smaller about the player's own; its arm ends in the wrist, all else in the neck: nothing is left to see.
        M34 hand[2], slim;
        V3 wrist[2];
        const bool slims = questPulling() && slimmer(luigi, slim);
        for (int side = 0; side < 2; side++) {
            const int h = mi.arm[side].hand;
            if (h < 0) return false;
            const V3 was = trans(readM(joints + 0x30 * u32(h)));
            float at[3], to[3], up[3];
            const bool known = questHand(side, feet, at, to, up);
            V3 mid = known && !(side == 1 && slims) ? V3{at[0], at[1], at[2]} : apply(body, was);
            M34 world = smaller(mid);
            if (slims) {  // both are on the nozzle, and go with its surface
                const V3 on = apply(slim, mid);
                for (int i = 0; i < 3; i++) world.m[i][3] += (&on.x)[i] - (&mid.x)[i];
            }
            // A mirrored mansion makes left gloves of the right ones: turned round once more, about what they hold, they are right.
            if (glovesTurned()) {
                V3 on = mid, along = known ? unit(V3{to[0], to[1], to[2]}) : V3{0, 0, 1}, above = known ? V3{up[0], up[1], up[2]} : V3{0, 1, 0};
                if (slims) {
                    const u32 end = rd32(luigi + 0x80C + 0x98), dir = rd32(luigi + 0x80C + 0x9C);
                    on = {gu::rdf(end), gu::rdf(end + 4), gu::rdf(end + 8)}, along = unit(V3{gu::rdf(dir), gu::rdf(dir + 4), gu::rdf(dir + 8)});
                    if (float a[3], t[3], u[3]; questHand(0, feet, a, t, u)) above = {u[0], u[1], u[2]};
                }
                world = mul(mirroredAt(on, unit(cross(along, above))), world);
            }
            hand[side] = mul(toModel, mul(world, body));
            wrist[side] = apply(hand[side], was);
        }
        const M34 gone = nothingAt(trans(readM(joints + 0x30 * u32(mi.pivot))));
        const M34 arm[2] = {nothingAt(wrist[0]), nothingAt(wrist[1])};
        sBare.joints.clear();
        for (u32 j = 0; j < mi.nj; j++) {
            const u32 at = joints + 0x30 * j;
            sBare.joints.emplace_back(at, readM(at));
            const M34& m = sBare.joints.back().second;
            int side = below(mi, int(j), mi.arm[0].high) ? 0 : below(mi, int(j), mi.arm[1].high) ? 1 : -1;
            if (side < 0) writeM(at, gone);
            else if (below(mi, int(j), mi.arm[side].hand)) writeM(at, mul(hand[side], m));
            else writeM(at, arm[side]);
        }
    }
    if (other) {
        sBare.joints.clear();
        for (u32 j = 0; j < mi.nj; j++)
            if (sGlass.has[j]) {
                const u32 at = joints + 0x30 * j;
                sBare.joints.emplace_back(at, readM(at));
                writeM(at, sGlass.m[j]);
            }
        const M34 is = readM(luigi + 8), now = mul(readM(mv), mul(inverse(is), mul(glassTurn(), sGlass.body)));
        for (int i = 0; i < 12; i++) out[i] = now.m[i / 4][i % 4];
        moved = sTurned[obj] = true;
        static u32 calls = 0;
        if (calls++ % 150 == 0 && calls < 3000) {
            const auto deg = [](const M34& a) { return std::atan2(a.m[0][2], a.m[2][2]) * 57.29578f; };
            const V3 l = trans(is), g = trans(sGlass.hand);
            const float feet[3] = {gu::rdf(luigi + 0x44), gu::rdf(luigi + 0x48), gu::rdf(luigi + 0x4C)};
            float r[3]{}, f[3]{}, t[3], u[3];
            questHand(0, feet, r, t, u), questHand(1, feet, f, t, u);
            const V3 h = mi.arm[0].hand >= 0 ? trans(mul(glassTurn(), mul(sGlass.body, sGlass.m[size_t(mi.arm[0].hand)]))) : l;
            log("[xr] in the mirror: he faces %.0f, the player %.0f; he is at %.0f %.0f, the player's right hand %.0f %.0f, left %.0f %.0f; his there %.0f %.0f, the game's %.0f %.0f",
                deg(is), deg(sGlass.body), l.x, l.z, r[0], r[2], f[0], f[2], h.x, h.z, g.x, g.z);
        }
    }
    const Ctx saved = c;
    c.r[3] = obj;
    sBareBusy = true;
    callOriginal(c, "fn_80058850");  // the skin follows the joints
    sBareBusy = false;
    c = saved;
    sBare.hidden = own || other;
    return own || other;
}
// Drawn: the joints go back at once, as the game hangs things on them and looks things up there.
void questAfterView(u32 obj) {
    for (const auto& [at, m] : sBare.joints) writeM(at, m);
    sBare.joints.clear();
}
bool questTurned(u32 obj) {
    const auto it = sTurned.find(obj);
    return it != sTurned.end() && it->second;
}
void questNormals(u32 obj) {
    const u32 mdl = rd32(obj + 4), nrm = rd32(obj + 0x1C);
    if (!inGuest(mdl) || !inGuest(nrm)) return;
    const u32 n = std::min<u32>(u32(rd16(mdl + 8)) + rd16(mdl + 0xC), 1024);
    for (u32 m = 0; m < n; m++)
        for (int r = 0; r < 3; r++)
            for (int k = 0; k < 3; k++) {
                const u32 a = nrm + m * 0x30 + 4 * u32(r * 4 + k);
                gu::wrf(a, gu::rdf(a) * kHandSize);
            }
}
}  // namespace recomp::silly
namespace recomp {
// For the log: the vacuum in E. Gadd's lab and the training room, where no flashlight takes its place.
static void noteNozzle(u32 luigi, u32 held, const float at[3], const char* how) {
    static u32 calls = 0;
    static int said = 0;
    const u32 map = rd32(VA(0x804D80C8));
    if ((map != 1 && map != 3) || calls++ % 45 != 0 || said++ >= 30) return;
    log("[xr] map %u: the nozzle, type %u, at %.0f %.0f %.0f, the hand %.0f %.0f %.0f, Luigi %.0f %.0f %.0f, flags %08X: %s", map, rd32(held + 0x3C), gu::rdf(held + 0x44), gu::rdf(held + 0x48),
        gu::rdf(held + 0x4C), at[0], at[1], at[2], gu::rdf(luigi + 0x44), gu::rdf(luigi + 0x48), gu::rdf(luigi + 0x4C), rd32(luigi + 0x40), how);
}
// Are the player's hands not to be seen? While Luigi stands still for a script or a call they would hang in the air. In the
// training room the professor is on the Game Boy all the time and Luigi plays on: there they go with the player.
bool questHandsGone() {
    using namespace silly;
    if (rd32(VA(0x804D80C8)) != 3) return questStands();
    const bool gone = frame::guestFrames() - sTorch.frame > 2;
    static int said = 0;
    static bool was = true;
    if (gone != was && said++ < 12) log("[xr] the training room: the hands %s", gone ? "are gone" : "are there");
    was = gone;
    return gone;
}
bool questNozzleAway() {  // on his back, not in the player's hand
    using namespace silly;
    const u32 luigi = rd32(VA(0x803D48A0)), held = inGuest(luigi) ? rd32(luigi + 0x7A4) : 0;
    if (!inGuest(held)) return false;
    if (rd32(held + 0x3C) == kTorch || questPulling()) {
        const float none[3] = {};
        noteNozzle(luigi, held, none, questPulling() ? "pulling" : "the flashlight");
        return false;
    }
    if (nozzleRests(held)) return false;
    const float feet[3] = {gu::rdf(luigi + 0x44), gu::rdf(luigi + 0x48), gu::rdf(luigi + 0x4C)};
    float at[3], to[3], up[3];
    const bool tracked = questHand(0, feet, at, to, up), away = tracked && !nozzleHeld(held, {at[0], at[1], at[2]});
    if (tracked && away) noteNozzle(luigi, held, at, "not shown, on his back");
    return away;
}
}  // namespace recomp
namespace recomp::silly {
#endif

HLE(fn_80058850) {
#ifdef __ANDROID__
    if (!sBareBusy && c.r[3] == sBare.obj) {  // the animation's new joints, or the same again
        if (sBare.hidden && !sBare.joints.empty()) {
            const M34 now = readM(sBare.joints[0].first);
            const float size = std::fabs(now.m[0][0]) + std::fabs(now.m[0][1]) + std::fabs(now.m[0][2]);
            if (size < 0.01f)
                for (const auto& [at, m] : sBare.joints) writeM(at, m);
        }
        sBare.hidden = false;
    }
#endif
    const bool luigiMods = jointModsActive();
    if ((luigiMods || !scalers().empty()) && !viewer::isOpen()) {
        const u32 obj = c.r[3];
        const u32 mdl = inGuest(obj) ? rd32(obj + 4) : 0, joints = inGuest(obj) ? rd32(obj + 0x14) : 0;
        const u32 nj = inGuest(mdl) ? rd16(mdl + 8) : 0;
        if (inGuest(mdl) && inGuest(joints) && nj > 0 && nj <= 512) {
            if (sStamps.size() > 1024) sStamps.clear();
            Stamp& st = sStamps[obj];
            if (st.mdl != mdl || jointHash(joints, nj) != st.hash) {
                if (luigiMods) modifyJoints(obj);
                for (JointScaler fn : scalers()) fn(c, obj, mdl, joints, nj);
                st.mdl = mdl;
                st.hash = jointHash(joints, nj);
            }
        }
    }
    callOriginal(c, "fn_80058850");
}

const void* texOverride(u32 image, u32 width, u32 height, u32 gxFormat) {
    if (!colorsActive() || viewer::isOpen()) return nullptr;
    u8 mdlFmt;
    if (gxFormat == 0xE) mdlFmt = 10;       // GX_TF_CMPR
    else if (gxFormat == 0x4) mdlFmt = 7;   // GX_TF_RGB565
    else return nullptr;
    bool sizeMatch = false;
    for (const KnownTex& k : kKnown) sizeMatch |= k.mdlFmt == mdlFmt && k.w == width && k.h == height;
    if (!sizeMatch || !inGuest(image)) return nullptr;
    const u32 bytes = texBytes(mdlFmt, width, height);
    const u8* src = static_cast<const u8*>(hostp(image));
    u32 sig[4];
    for (int i = 0; i < 4; i++) std::memcpy(&sig[i], src + (bytes / 4) * u32(i) + (bytes / 8), 4);
    auto it = sTexAt.find(image);
    if (it == sTexAt.end() || std::memcmp(it->second.sig, sig, sizeof sig)) {
        if (sTexAt.size() > 4096) sTexAt.clear();
        const u64 h = fnv(src, bytes);
        int known = -1;
        for (int i = 0; i < int(std::size(kKnown)); i++)
            if (kKnown[i].hash == h && kKnown[i].mdlFmt == mdlFmt && kKnown[i].w == width && kKnown[i].h == height) known = i;
        TexEntry e;
        std::memcpy(e.sig, sig, sizeof sig);
        e.known = known;
        it = sTexAt.insert_or_assign(image, e).first;
    }
    const int known = it->second.known;
    if (known < 0) return nullptr;
    const auto& s = cfg();
    // Key: the colours of the pieces this texture can hold.
    u64 key = 0;
    for (int p = 0; p < port::kSillyPieceCount; p++) {
        const bool on = s.colorOn[p];
        key = key * 0x1000193ull ^ (on ? (u64(s.colorRgb[p]) | 1ull << 24) : 0ull) ^ u64(p) << 40;
    }
    const u32 frame = frame::guestFrames();
    auto r = sRecolored.find({known, key});
    if (r == sRecolored.end()) {
        // Drop copies unused for a while (Aurora has long finished with them: it hashes the texels
        // when the frame is recorded, and a replayed frame is at most a few frames old).
        if (sRecolored.size() > 48)
            for (auto i = sRecolored.begin(); i != sRecolored.end();)
                i = frame - i->second.lastFrame > 600 ? sRecolored.erase(i) : std::next(i);
        r = sRecolored.emplace(std::make_pair(known, key), Recolored{recolorTexture(src, kKnown[known], s), frame}).first;
        static int sLogged = 0;
        if (sLogged++ < 16) log("[silly] recoloured texture %08X (%ux%u, known %d)", image, width, height, known);
    }
    r->second.lastFrame = frame;
    return r->second.data.data();
}

// ---- menu --------------------------------------------------------------------------------------

namespace {
void tip(const char* t) { ImGui::SetItemTooltip("%s", t); }

struct Preset {
    const char* name;
    unsigned rgb;
};
constexpr Preset kClothPresets[] = {
    {"Luigi green", 0x3CA03C}, {"Mario red", 0xE01818}, {"Wario yellow", 0xF0D020}, {"Waluigi purple", 0x6A2C9A},
    {"Overalls blue", 0x2848C8}, {"White", 0xF4F4F4}, {"Black", 0x202020}, {"Pink", 0xF070B0},
    {"Orange", 0xF08020}, {"Brown", 0x6A3A1E}, {"Gold", 0xD4AF37},
};
constexpr Preset kPoltergustPresets[] = {
    {"Gold", 0xD4AF37}, {"Chrome", 0xC8CCD4}, {"Luigi green", 0x3CA03C}, {"Blue", 0x2050D0},
    {"Purple", 0x7A3CC0}, {"Black", 0x303030}, {"Pink", 0xF070B0}, {"Mario red", 0xE01818},
};

bool pieceRow(const char* label, int piece, const Preset* presets, int presetCount, const char* tooltip) {
    auto& s = port::settings().sillyLuigi;
    bool save = false;
    ImGui::PushID(label);
    save |= menu::Checkbox(label, &s.colorOn[piece]);
    tip(tooltip);
    ImGui::SameLine(ImGui::GetFontSize() * 9.0f);
    ImGui::BeginDisabled(!s.colorOn[piece]);
    float col[3] = {float((s.colorRgb[piece] >> 16) & 0xFF) / 255.0f, float((s.colorRgb[piece] >> 8) & 0xFF) / 255.0f,
                    float(s.colorRgb[piece] & 0xFF) / 255.0f};
    if (ImGui::ColorEdit3("##color", col, ImGuiColorEditFlags_NoInputs)) {
        s.colorRgb[piece] = unsigned(std::lround(col[0] * 255.0f)) << 16 | unsigned(std::lround(col[1] * 255.0f)) << 8 |
                            unsigned(std::lround(col[2] * 255.0f));
    }
    if (ImGui::IsItemDeactivatedAfterEdit()) save = true;
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 9.0f);
    if (ImGui::BeginCombo("##preset", "Preset")) {
        for (int i = 0; i < presetCount; i++)
            if (ImGui::Selectable(presets[i].name)) {
                s.colorRgb[piece] = presets[i].rgb;
                save = true;
            }
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();
    ImGui::PopID();
    return save;
}
}  // namespace

void drawLuigiOptions() {
    applyEnvOnce();
    auto& s = port::settings().sillyLuigi;
    bool save = false;
    ImGui::SeparatorText("Luigi");
    menu::SliderFloat("Head size", &s.headScale, 0.25f, 3.0f, "%.2fx");
    save |= ImGui::IsItemDeactivatedAfterEdit();
    tip("Scales Luigi's head (with his cap, face and mustache) about his neck, in gameplay\n"
        "and cutscenes. His body, the camera and the game are unchanged. 1.00x = original.");
    menu::SliderFloat("Body size", &s.bodyScale, 0.25f, 3.0f, "%.2fx");
    save |= ImGui::IsItemDeactivatedAfterEdit();
    tip("Tiny or giant Luigi: his whole model (and what he carries) scaled about his feet.\n"
        "Visual only: the camera, collision and hit boxes stay the original size.\n"
        "1.00x = original.");
    save |= menu::Checkbox("Wobbly head", &s.wobble);
    tip("Luigi's head sits on a spring: it lags, tilts and bounces when he starts, stops,\n"
        "turns or gets thrown around. Standing still it settles.");
    ImGui::BeginDisabled(!s.wobble);
    ImGui::Indent();
    menu::SliderFloat("Wobble strength", &s.wobbleStrength, 0.25f, 3.0f, "%.2f");
    save |= ImGui::IsItemDeactivatedAfterEdit();
    tip("How far the head swings.");
    ImGui::Unindent();
    ImGui::EndDisabled();
    save |= menu::Checkbox("Paper Luigi", &s.paper);
    tip("Paper Mario style: Luigi is flattened to a sheet along the direction he faces.\n"
        "From the front or back he looks normal; when he turns sideways he is paper thin.");
    if (s.headScale != 1.0f || s.bodyScale != 1.0f) {
        if (menu::SmallButton("Original sizes")) s.headScale = s.bodyScale = 1.0f, save = true;
    }

    ImGui::SeparatorText("Luigi's clothes");
    ImGui::TextUnformatted("Outfit:");
    for (const Outfit& o : kOutfits) {
        ImGui::SameLine();
        if (menu::SmallButton(o.name)) {
            for (int i = 0; i < 4; i++) {
                s.colorOn[i] = o.rgb[i] != kOrig;
                if (o.rgb[i] != kOrig) s.colorRgb[i] = o.rgb[i];
            }
            save = true;
        }
    }
    tip("Sets all four pieces at once (Classic = Luigi's own colours).");
    save |= pieceRow("Cap", port::kSillyHat, kClothPresets, int(std::size(kClothPresets)),
                     "Recolours Luigi's green cap. The white \"L\" emblem stays. The shading is kept:\n"
                     "the picked colour is the cap's average, lighter and darker where it was.");
    save |= pieceRow("Shirt", port::kSillyShirt, kClothPresets, int(std::size(kClothPresets)),
                     "Recolours the green shirt and sleeves (shading kept).");
    save |= pieceRow("Overalls", port::kSillyOveralls, kClothPresets, int(std::size(kClothPresets)),
                     "Recolours the blue overalls (shading kept). The yellow buttons stay.");
    save |= pieceRow("Shoes", port::kSillyShoes, kClothPresets, int(std::size(kClothPresets)),
                     "Recolours the brown shoes (shading kept).");
    ImGui::SeparatorText("Poltergust 3000");
    save |= pieceRow("Poltergust", port::kSillyPoltergust, kPoltergustPresets, int(std::size(kPoltergustPresets)),
                     "Recolours the red tank of the Poltergust 3000 (shading kept). The nozzle,\n"
                     "hose and metal parts stay.");
    if (save) port::saveSettings();
}

}  // namespace recomp::silly
