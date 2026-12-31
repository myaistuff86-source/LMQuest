// The headset layer: the game on a giant screen (OpenXR) and the Touch controllers as the GameCube pad.
// The way the picture gets here is WakerQuest's (android/xr/wq_xr.cpp, MIT, Trastorillo): Aurora draws each
// frame into one of three AHardwareBuffers and hands it over with a fence; this thread, with its own GLES
// context, copies the newest finished one into an OpenXR swapchain shown as a quad.
#include "quest_xr.h"
#include "recomp/quest_text.h"
#include "quest_art.h"
#include "quest_menu.h"
#include "recomp/texture_packs.h"

#include <aurora/xr.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <SDL3/SDL.h>
#include <SDL3/SDL_system.h>
#include <android/hardware_buffer.h>
#include <jni.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#define XR_USE_PLATFORM_ANDROID
#define XR_USE_GRAPHICS_API_OPENGL_ES
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

namespace {
constexpr float kScreenDistance = 4.0f, kRefreshHz = 90.0f;  // 90 Hz: 3 per game frame
constexpr float kFastHz = 120.0f;  // the title and the save screens run at 60: 2 each (at 90 it was 1, 2, 1, 2: a stutter)

// What the player can change with the left grip held (right stick: depth and size).
struct Choices {
    float width = 5.2f;   // the screen, metres
    float depth = 1.0f;   // 3D: 0 flat, 1 as deep as it would really be, up to 1.6
    bool invert = false;  // the aiming stick's up and down
    bool first = false;   // first person
    bool smooth = false;  // turning: 0 by steps
    int step = 30, speed = 90;  // degrees; a second
    int tunnel = 0;       // vignette: off, light, medium, strong
    bool standing = false;
    int lift = 0;         // centimetres
    bool hand = true;     // the right hand aims
    bool nearWall = true;
    int beam = 2;  // the flashlight's beam in the air: 0 off, 1 faint, 2 normal, 3 dusty
    int lamp = 0;  // the flashlight goes off: 0 while B is held, 1 B switches it, 2 while the right grip is held, 3 the grip switches it
    bool story = false;  // the scenes of the story: from Luigi's place instead of on the big screen
    int cut = 1;   // 3D in first person's cutscenes: 0 flat, 1 soft, 2 full
    int shake = 2;  // vibration: off, light, normal, strong
    int hit = 1;   // first person, after a hit: 0 the hands blink (the game's own sign), 1 a red flash, 2 both
    bool steady = true;  // the hands have a picture of their own
    bool safe = false;  // cheats
    int vacuum = 1, ghosts = 1;  // times as strong; a part as healthy
    int place = 0, tried = 0;
    int hidden = 0;  // (not kept)
    bool lefty = false;  // the vacuum in the left hand, the Game Boy in the right one
    int sharp = 0;       // 0 by itself, 1 the sharpest to 4
    int textSize = 100, textAway = 1;  // percent; 0 near, 1 normal, 2 far
    bool hearts = false;  // on the Game Boy in the hand
} sChoice;
std::string sChoiceFile;
std::atomic<float> sFocus{800.0f};
std::atomic<bool> sFirst{false}, sHandAims{true}, sNearWall{true};
std::atomic<int> sBeam{2}, sHitLook{0};
std::atomic<bool> sLefty{false}, sHearts{false}, sStoryInside{false};
std::atomic<int> sSharp{0}, sTextSize{100}, sTextAway{1};
std::atomic<uint64_t> sHitAt{0};  // Luigi was last hurt
std::atomic<uint64_t> sHoldsAt{0}, sRingsAt{0};  // the vacuum last held a ghost; the professor began to call
std::atomic<int> sShake{2};
// The last hit for Feel.java: its number, kind (QuestHitKind), row of the vest (0 top), angle + 360 (0: no direction).
std::atomic<uint64_t> sHit{0};
std::atomic<float> sHitSide{0}, sHitHard{0};  // -1 left to 1 right
std::atomic<bool> sSafe{false}, sSucks{false};
std::atomic<int> sPower{1}, sWeak{1}, sGoTo{-1}, sHidden{0};
std::atomic<bool> sWantsMirror{false};
std::atomic<uint64_t> sMirroredAt{0};  // the game last turned its picture round
std::atomic<bool> sVacuum{false}, sArm{false};
std::atomic<uint64_t> sBoyAt{0};     // the Game Boy Horror's map or view was last drawn
std::mutex sTextMutex;               // the window with text last drawn: parts of the picture from its left and top
struct { float box[4]{}; uint64_t since = 0, at = 0; } sText;
struct { float box[4]{}; uint64_t at = 0; } sCall;  // the professor's picture last drawn, NDC: left, right, bottom, top (sTextMutex)
std::atomic<uint64_t> sBoyPress{0};  // its button was last pressed in play
std::atomic<bool> sBoyUp{false};     // it is large in the player's hand
std::mutex sArtMutex;
questart::Art sArt;
bool sArtNew = false;
float sHandPart = 1;  // how much of the hands' picture is used, eased
std::atomic<uint64_t> sAliveAt{0};
std::atomic<float> sPace{0.0f};  // how fast Luigi moves, metres a game frame

// First person: the game's world at its real size around the player, whose head is Luigi's. Stage space is OpenXR's
// LOCAL space (metres); 100 game units are a metre.
constexpr XrDuration kHouseAhead = 40000000;  // the picture reaches the eyes about this much later than the next one
constexpr float kHouseNear = 0.04f, kHouseFar = 600.0f, kUnit = 0.01f;  // metres
constexpr float kEyesUp = 168.0f;  // Luigi's, over his feet
struct M4 {
    float m[4][4];
};
M4 mul(const M4& a, const M4& b) {
    M4 r{};
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++)
            for (int k = 0; k < 4; k++) r.m[i][j] += a.m[i][k] * b.m[k][j];
    return r;
}
struct Tag {  // travels with the frame: what it was drawn for
    uint32_t house;
    XrPosef pose[2];
    XrFovf fov[2];
    float turn;
    uint32_t turns;
    uint64_t placed;  // when, ns
    uint8_t spare[8];
    uint8_t box[2][4];  // where the hands and the display can be (AURORA_XR_TAG_BOX)
};
static_assert(sizeof(Tag) == 128 && offsetof(Tag, box) == AURORA_XR_TAG_BOX);
struct House {  // sHouseMutex
    bool eyesValid = false, realign = true;
    XrPosef eyes[2];
    XrFovf fov[2];
    XrVector3f anchor{};  // where Luigi's eyes are in the player's space
    float turn = 0;       // from the player's directions to the game's
    uint32_t turns = 0;   // counts the turns that are not smooth
    float rate = 0;       // of a smooth one, radians a second
    bool standing = false, floorValid = false;
    float floor = 0, lift = 0;
    bool mirror = false;  // the world is turned round, left for right (asGame)
    bool handValid = false;
    XrVector3f hand{0, 0, -1};  // where the right hand points
    XrPosef handPose{{0, 0, 0, 1}, {}};
    bool leftValid = false;
    XrPosef leftPose{{0, 0, 0, 1}, {}};
    XrVector3f eased{};         // from where Luigi stands to where the view has him
    bool soft = false;          // back from a menu or a cutscene: realign if he is elsewhere now
} sHouse;
House sHandHouse;           // as it was when Luigi's update began in this game frame: his hands are placed by it (sHouseMutex)
struct { XrPosef right{{0, 0, 0, 1}, {}}, left{{0, 0, 0, 1}, {}}; } sHandsWere[4];  // the last ones, newest first (sHouseMutex)
std::atomic<float> sLead{0.05f};  // seconds from placing a frame to the middle of the time it is shown
std::mutex sHouseMutex, sSceneMutex;
QuestScene sScene{};
bool sSceneNew = false;
std::atomic<bool> sHouseOn{false};  // frames are drawn in first person
std::atomic<bool> sWalking{false};

void say(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void say(const char* fmt, ...) {
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    std::printf("[xr] %s\n", b);
}

struct Imported {
    AHardwareBuffer* buffer;
    EGLImageKHR image;
    GLuint texture;
};

XrInstance sInstance = XR_NULL_HANDLE;
XrSystemId sSystem = XR_NULL_SYSTEM_ID;
XrSession sSession = XR_NULL_HANDLE;
XrSpace sSpace = XR_NULL_HANDLE, sHeadSpace = XR_NULL_HANDLE;
float sHz = kRefreshHz;   // the display's rate now (headset thread)
bool sFastThere = false;  // it can do kFastHz
PFN_xrRequestDisplayRefreshRateFB pRequestRate = nullptr;
bool sHasRefresh = false, sHasPerf = false, sHasSettings = false, sHasTouchPlus = false, sSrgb = false;
bool sTurning = false;  // smoothly, now
bool sRunning = false, sFocused = false, sOver = false;
JavaVM* sVm = nullptr;

EGLDisplay sDisplay = EGL_NO_DISPLAY;
EGLConfig sConfig = nullptr;
EGLContext sContext = EGL_NO_CONTEXT;
PFNEGLCREATEIMAGEKHRPROC pCreateImage;
PFNEGLDESTROYIMAGEKHRPROC pDestroyImage;
PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC pClientBuffer;
PFNEGLCREATESYNCKHRPROC pCreateSync;
PFNEGLDESTROYSYNCKHRPROC pDestroySync;
PFNEGLWAITSYNCKHRPROC pWaitSync;
PFNEGLCLIENTWAITSYNCKHRPROC pClientWaitSync;
PFNGLEGLIMAGETARGETTEXTURE2DOESPROC pImageTexture;
GLuint sProgram = 0;
GLint sLinear = -1, sTall = -1;
std::vector<Imported> sImported;

// The newest picture of the screen (cutscenes, menus, the map) and of the room in first person, each with its own
// swapchain: while the Game Boy Horror is up the last one of the room stays around the player.
struct Pictures {
    XrSwapchain chain = XR_NULL_HANDLE;
    std::vector<XrSwapchainImageOpenGLESKHR> images;
    std::vector<GLuint> fbos;
    uint32_t w = 0, h = 0;
    bool have = false, sideBySide = false;
    bool tall = false, hands = false;  // two pictures high: above the eyes' (the room), below the hands' alone
    Tag tag{};
} sPictures[2];
int sKind = 0;  // of the newest picture: 1 a room
bool sHavePicture = false, sHeld = false, sStereo = false;
AuroraXrFrame sHeldFrame{};
EGLSyncKHR sReading = EGL_NO_SYNC_KHR;
uint32_t sShown = 0, sLastSerial = 0, sSkipped = 0;
struct {
    bool on = false;
    int kind = 0;
    Pictures to;  // where it goes
    Tag tag{};
    bool stereo = false, sideBySide = false, tall = false, hands = false;
} sComing;
uint32_t sLate = 0;  // pictures the graphics chip had not copied at once

XrActionSet sSet = XR_NULL_HANDLE;
XrPath sHands[2];
XrAction aPoint = XR_NULL_HANDLE, aPointL = XR_NULL_HANDLE;
XrSpace sPointSpace = XR_NULL_HANDLE, sLeftSpace = XR_NULL_HANDLE, sFloorSpace = XR_NULL_HANDLE;
XrAction aMove, aAim, aA, aB, aX, aY, aStart, aL3, aTrigL, aTrigR, aRumble, aGripL, aGripR, aR3;

std::mutex sPadMutex;
QuestPad sPad{};
std::atomic<bool> sPadLive{false}, sRumbleOn{false}, sStarted{false};

bool ok(XrResult r, const char* what) {
    if (XR_SUCCEEDED(r)) return true;
    char name[XR_MAX_RESULT_STRING_SIZE] = "";
    if (sInstance) xrResultToString(sInstance, r, name);
    say("%s failed: %d %s", what, int(r), name);
    return false;
}
template <typename T>
bool xrProc(const char* name, T& out) {
    return XR_SUCCEEDED(xrGetInstanceProcAddr(sInstance, name, reinterpret_cast<PFN_xrVoidFunction*>(&out))) && out;
}
XrPath path(const char* p) {
    XrPath out = XR_NULL_PATH;
    xrStringToPath(sInstance, p, &out);
    return out;
}

bool initInstance() {
    PFN_xrInitializeLoaderKHR initLoader = nullptr;
    if (!xrProc("xrInitializeLoaderKHR", initLoader)) {
        say("no OpenXR loader");
        return false;
    }
    auto* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    auto local = static_cast<jobject>(SDL_GetAndroidActivity());
    if (!env || !local) return false;
    env->GetJavaVM(&sVm);
    const jobject activity = env->NewGlobalRef(local);
    env->DeleteLocalRef(local);
    XrLoaderInitInfoAndroidKHR li{XR_TYPE_LOADER_INIT_INFO_ANDROID_KHR};
    li.applicationVM = sVm;
    li.applicationContext = activity;
    if (!ok(initLoader(reinterpret_cast<const XrLoaderInitInfoBaseHeaderKHR*>(&li)), "xrInitializeLoaderKHR")) return false;

    uint32_t n = 0;
    if (!ok(xrEnumerateInstanceExtensionProperties(nullptr, 0, &n, nullptr), "listing the extensions")) return false;
    std::vector<XrExtensionProperties> have(n, {XR_TYPE_EXTENSION_PROPERTIES});
    if (!ok(xrEnumerateInstanceExtensionProperties(nullptr, n, &n, have.data()), "listing the extensions")) return false;
    std::vector<const char*> use;
    const auto want = [&](const char* name) {
        for (const auto& e : have)
            if (!std::strcmp(e.extensionName, name)) {
                use.push_back(name);
                return true;
            }
        return false;
    };
    if (!want(XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME) || !want(XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME)) {
        say("the headset's OpenXR lacks OpenGL ES");
        return false;
    }
    sHasRefresh = want(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);
    sHasPerf = want(XR_EXT_PERFORMANCE_SETTINGS_EXTENSION_NAME);
    sHasSettings = want(XR_FB_COMPOSITION_LAYER_SETTINGS_EXTENSION_NAME);
    sHasTouchPlus = want(XR_META_TOUCH_CONTROLLER_PLUS_EXTENSION_NAME);
    XrInstanceCreateInfoAndroidKHR ai{XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR};
    ai.applicationVM = sVm;
    ai.applicationActivity = activity;
    XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
    ci.next = &ai;
    std::strcpy(ci.applicationInfo.applicationName, "LMQuest");
    ci.applicationInfo.applicationVersion = 1;
    std::strcpy(ci.applicationInfo.engineName, "Aurora");
    ci.applicationInfo.apiVersion = XR_API_VERSION_1_0;
    ci.enabledExtensionCount = uint32_t(use.size());
    ci.enabledExtensionNames = use.data();
    if (!ok(xrCreateInstance(&ci, &sInstance), "xrCreateInstance")) return false;
    XrSystemGetInfo sg{XR_TYPE_SYSTEM_GET_INFO};
    sg.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    if (!ok(xrGetSystem(sInstance, &sg, &sSystem), "xrGetSystem")) return false;
    say("headset found");
    return true;
}

template <typename T>
bool glProc(T& out, const char* name) {
    out = reinterpret_cast<T>(eglGetProcAddress(name));
    if (!out) say("missing %s", name);
    return out != nullptr;
}

GLuint compile(GLenum type, const char* src) {
    const GLuint sh = glCreateShader(type);
    glShaderSource(sh, 1, &src, nullptr);
    glCompileShader(sh);
    GLint done = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &done);
    if (!done) {
        char log[400] = "";
        glGetShaderInfoLog(sh, sizeof(log), nullptr, log);
        say("copy shader: %s", log);
    }
    return sh;
}

bool initGl() {
    sDisplay = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (sDisplay == EGL_NO_DISPLAY || !eglInitialize(sDisplay, nullptr, nullptr)) return false;
    const EGLint ca[] = {EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_SURFACE_TYPE,
                         EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT_KHR, EGL_NONE};
    EGLint n = 0;
    if (!eglChooseConfig(sDisplay, ca, &sConfig, 1, &n) || n < 1) return false;
    const char* exts = eglQueryString(sDisplay, EGL_EXTENSIONS);
    const EGLint high[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_CONTEXT_PRIORITY_LEVEL_IMG, EGL_CONTEXT_PRIORITY_HIGH_IMG, EGL_NONE};
    const EGLint plain[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    if (exts && std::strstr(exts, "EGL_IMG_context_priority")) sContext = eglCreateContext(sDisplay, sConfig, EGL_NO_CONTEXT, high);
    if (sContext == EGL_NO_CONTEXT) sContext = eglCreateContext(sDisplay, sConfig, EGL_NO_CONTEXT, plain);
    const EGLint pb[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
    const EGLSurface surface = eglCreatePbufferSurface(sDisplay, sConfig, pb);
    if (sContext == EGL_NO_CONTEXT || surface == EGL_NO_SURFACE || !eglMakeCurrent(sDisplay, surface, surface, sContext)) {
        say("no GLES context (0x%x)", eglGetError());
        return false;
    }
    if (!glProc(pCreateImage, "eglCreateImageKHR") || !glProc(pDestroyImage, "eglDestroyImageKHR") ||
        !glProc(pClientBuffer, "eglGetNativeClientBufferANDROID") || !glProc(pCreateSync, "eglCreateSyncKHR") ||
        !glProc(pDestroySync, "eglDestroySyncKHR") || !glProc(pWaitSync, "eglWaitSyncKHR") ||
        !glProc(pClientWaitSync, "eglClientWaitSyncKHR") || !glProc(pImageTexture, "glEGLImageTargetTexture2DOES"))
        return false;
    // Aurora's row 0 is the top of the picture and its colours are sRGB-encoded; an sRGB swapchain encodes
    // what is written, so they are decoded first.
    const GLuint v = compile(GL_VERTEX_SHADER, R"(#version 300 es
out vec2 v_uv;
void main() {
    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    v_uv = vec2(p.x, 1.0 - p.y);
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)");
    const GLuint f = compile(GL_FRAGMENT_SHADER, R"(#version 300 es
precision highp float;
uniform sampler2D u_tex;
uniform int u_linear;
uniform int u_tall;
in vec2 v_uv;
out vec4 o_color;
void main() {
    vec4 t = texture(u_tex, v_uv);
    bool hands = u_tall != 0 && v_uv.y > 0.5;  // the hands' picture: colours times alpha
    float a = hands ? t.a : 1.0;
    vec3 c = a > 0.0 ? min(t.rgb / a, 1.0) : t.rgb;
    if (u_linear != 0) c = mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(vec3(0.04045), c));
    o_color = vec4(a > 0.0 ? c * a : c, a);
}
)");
    sProgram = glCreateProgram();
    glAttachShader(sProgram, v);
    glAttachShader(sProgram, f);
    glLinkProgram(sProgram);
    GLint linked = 0;
    glGetProgramiv(sProgram, GL_LINK_STATUS, &linked);
    if (!linked) return false;
    glUseProgram(sProgram);
    glUniform1i(glGetUniformLocation(sProgram, "u_tex"), 0);
    sLinear = glGetUniformLocation(sProgram, "u_linear");
    sTall = glGetUniformLocation(sProgram, "u_tall");
    return true;
}

bool initSession() {
    PFN_xrGetOpenGLESGraphicsRequirementsKHR getReqs = nullptr;
    XrGraphicsRequirementsOpenGLESKHR reqs{XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_ES_KHR};
    if (!xrProc("xrGetOpenGLESGraphicsRequirementsKHR", getReqs) || !ok(getReqs(sInstance, sSystem, &reqs), "graphics requirements"))
        return false;
    XrGraphicsBindingOpenGLESAndroidKHR gb{XR_TYPE_GRAPHICS_BINDING_OPENGL_ES_ANDROID_KHR};
    gb.display = sDisplay;
    gb.config = sConfig;
    gb.context = sContext;
    XrSessionCreateInfo ci{XR_TYPE_SESSION_CREATE_INFO};
    ci.next = &gb;
    ci.systemId = sSystem;
    if (!ok(xrCreateSession(sInstance, &ci, &sSession), "xrCreateSession")) return false;
    XrReferenceSpaceCreateInfo rs{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    rs.poseInReferenceSpace.orientation.w = 1.0f;
    if (!ok(xrCreateReferenceSpace(sSession, &rs, &sSpace), "xrCreateReferenceSpace")) return false;
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    if (!ok(xrCreateReferenceSpace(sSession, &rs, &sHeadSpace), "head space")) sHeadSpace = XR_NULL_HANDLE;
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_STAGE;
    if (!ok(xrCreateReferenceSpace(sSession, &rs, &sFloorSpace), "floor space")) sFloorSpace = XR_NULL_HANDLE;
    uint32_t n = 0;
    xrEnumerateSwapchainFormats(sSession, 0, &n, nullptr);
    std::vector<int64_t> f(n);
    xrEnumerateSwapchainFormats(sSession, n, &n, f.data());
    sSrgb = std::find(f.begin(), f.end(), int64_t(GL_SRGB8_ALPHA8)) != f.end();
    return true;
}

bool makeAction(XrAction& out, const char* name, XrActionType type, bool both = false) {
    XrActionCreateInfo ci{XR_TYPE_ACTION_CREATE_INFO};
    std::strcpy(ci.actionName, name);
    std::strcpy(ci.localizedActionName, name);
    ci.actionType = type;
    if (both) {
        ci.countSubactionPaths = 2;
        ci.subactionPaths = sHands;
    }
    return ok(xrCreateAction(sSet, &ci, &out), name);
}

bool initActions() {
    XrActionSetCreateInfo si{XR_TYPE_ACTION_SET_CREATE_INFO};
    std::strcpy(si.actionSetName, "gamecube");
    std::strcpy(si.localizedActionSetName, "GameCube controller");
    if (!ok(xrCreateActionSet(sInstance, &si, &sSet), "xrCreateActionSet")) return false;
    sHands[0] = path("/user/hand/left");
    sHands[1] = path("/user/hand/right");
    const auto B = XR_ACTION_TYPE_BOOLEAN_INPUT;
    const auto F = XR_ACTION_TYPE_FLOAT_INPUT;
    const auto V = XR_ACTION_TYPE_VECTOR2F_INPUT;
    if (!makeAction(aMove, "move", V) || !makeAction(aAim, "aim", V) || !makeAction(aA, "a", B) || !makeAction(aB, "b", B) ||
        !makeAction(aX, "x", B) || !makeAction(aY, "y", B) || !makeAction(aStart, "start", B) || !makeAction(aL3, "items", B) ||
        !makeAction(aGripL, "adjust", F) || !makeAction(aGripR, "light", F) || !makeAction(aR3, "invert", B) || !makeAction(aTrigL, "blow", F) || !makeAction(aTrigR, "vacuum", F) ||
        !makeAction(aPoint, "point", XR_ACTION_TYPE_POSE_INPUT) || !makeAction(aPointL, "point_left", XR_ACTION_TYPE_POSE_INPUT) || !makeAction(aRumble, "rumble", XR_ACTION_TYPE_VIBRATION_OUTPUT, true))
        return false;
    const std::vector<XrActionSuggestedBinding> binds = {
        {aMove, path("/user/hand/left/input/thumbstick")},     {aAim, path("/user/hand/right/input/thumbstick")},
        {aA, path("/user/hand/right/input/a/click")},          {aB, path("/user/hand/right/input/b/click")},
        {aX, path("/user/hand/left/input/x/click")},           {aY, path("/user/hand/left/input/y/click")},
        {aStart, path("/user/hand/left/input/menu/click")},    {aL3, path("/user/hand/left/input/thumbstick/click")},
        {aTrigL, path("/user/hand/left/input/trigger/value")}, {aTrigR, path("/user/hand/right/input/trigger/value")},
        {aGripL, path("/user/hand/left/input/squeeze/value")}, {aGripR, path("/user/hand/right/input/squeeze/value")}, {aR3, path("/user/hand/right/input/thumbstick/click")},
        {aPoint, path("/user/hand/right/input/aim/pose")},     {aPointL, path("/user/hand/left/input/aim/pose")},
        {aRumble, path("/user/hand/left/output/haptic")},      {aRumble, path("/user/hand/right/output/haptic")},
    };
    int accepted = 0;
    for (const char* profile : {"/interaction_profiles/oculus/touch_controller", "/interaction_profiles/meta/touch_controller_plus"}) {
        if (!sHasTouchPlus && std::strstr(profile, "plus")) continue;
        XrInteractionProfileSuggestedBinding sb{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
        sb.interactionProfile = path(profile);
        sb.countSuggestedBindings = uint32_t(binds.size());
        sb.suggestedBindings = binds.data();
        if (ok(xrSuggestInteractionProfileBindings(sInstance, &sb), profile)) accepted++;
    }
    XrActionSpaceCreateInfo ps{XR_TYPE_ACTION_SPACE_CREATE_INFO};
    ps.action = aPoint;
    ps.poseInActionSpace.orientation.w = 1.0f;
    if (!ok(xrCreateActionSpace(sSession, &ps, &sPointSpace), "xrCreateActionSpace")) sPointSpace = XR_NULL_HANDLE;
    ps.action = aPointL;
    if (!ok(xrCreateActionSpace(sSession, &ps, &sLeftSpace), "left hand")) sLeftSpace = XR_NULL_HANDLE;
    XrSessionActionSetsAttachInfo at{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
    at.countActionSets = 1;
    at.actionSets = &sSet;
    return accepted > 0 && ok(xrAttachSessionActionSets(sSession, &at), "xrAttachSessionActionSets");
}

void sessionBegun() {
    if (sHasRefresh) {
        PFN_xrEnumerateDisplayRefreshRatesFB list = nullptr;
        sFastThere = false;
        sHz = kRefreshHz;
        uint32_t n = 0;
        if (xrProc("xrEnumerateDisplayRefreshRatesFB", list) && xrProc("xrRequestDisplayRefreshRateFB", pRequestRate) &&
            XR_SUCCEEDED(list(sSession, 0, &n, nullptr)) && n) {
            std::vector<float> r(n);
            list(sSession, n, &n, r.data());
            for (float hz : r) {
                if (std::fabs(hz - kRefreshHz) < 0.5f && ok(pRequestRate(sSession, hz), "refresh rate")) say("display at %.0f Hz", hz);
                if (std::fabs(hz - kFastHz) < 0.5f) sFastThere = true;
            }
        }
    }
    if (sHasPerf) {
        PFN_xrPerfSettingsSetPerformanceLevelEXT level = nullptr;
        if (xrProc("xrPerfSettingsSetPerformanceLevelEXT", level)) {
            ok(level(sSession, XR_PERF_SETTINGS_DOMAIN_CPU_EXT, XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT), "CPU level");
            ok(level(sSession, XR_PERF_SETTINGS_DOMAIN_GPU_EXT, XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT), "GPU level");
        }
    }
}

// The game loop waits for a window event while it is paused: give it one.
void wakeGame() {
    SDL_Event e{};
    e.type = SDL_EVENT_USER;
    SDL_PushEvent(&e);
}

void endGame() {
    sOver = true;
    sRunning = false;
    sPadLive = false;
    aurora_xr_present_hold(false);
    SDL_Event e{};
    e.type = SDL_EVENT_QUIT;
    SDL_PushEvent(&e);
    std::thread([] {
        sleep(3);  // the normal way out writes the caches; not for ever
        _exit(0);
    }).detach();
}

void pollEvents() {
    XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
    while (xrPollEvent(sInstance, &ev) == XR_SUCCESS) {
        if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
            const auto state = reinterpret_cast<const XrEventDataSessionStateChanged&>(ev).state;
            say("session state %d", int(state));
            sFocused = state == XR_SESSION_STATE_FOCUSED;
            if (state == XR_SESSION_STATE_READY) {
                XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
                bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                sRunning = ok(xrBeginSession(sSession, &bi), "xrBeginSession");
                if (sRunning) {
                    sessionBegun();
                    aurora_xr_present_enable(true);
                    aurora_xr_present_hold(false);
                    wakeGame();
                    say("the game goes to the headset (supported: %s)", aurora_xr_present_supported() ? "yes" : "no, or not known yet");
                }
            } else if (state == XR_SESSION_STATE_STOPPING) {
                // The headset was taken off, or a system screen took over: the game waits.
                aurora_xr_present_hold(true);
                sRunning = false;
                xrEndSession(sSession);
                wakeGame();
                say("paused");
            } else if (state == XR_SESSION_STATE_EXITING || state == XR_SESSION_STATE_LOSS_PENDING) {
                say("closing");
                endGame();
            }
        } else if (ev.type == XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING) {
            std::lock_guard lk(sHouseMutex);
            sHouse.realign = true;  // the player held the Meta button: in front again
        } else if (ev.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
            endGame();
        }
        ev = {XR_TYPE_EVENT_DATA_BUFFER};
    }
}

bool button(XrAction a) {
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = a;
    XrActionStateBoolean st{XR_TYPE_ACTION_STATE_BOOLEAN};
    return XR_SUCCEEDED(xrGetActionStateBoolean(sSession, &gi, &st)) && st.isActive && st.currentState;
}
float amount(XrAction a) {
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = a;
    XrActionStateFloat st{XR_TYPE_ACTION_STATE_FLOAT};
    return XR_SUCCEEDED(xrGetActionStateFloat(sSession, &gi, &st)) && st.isActive ? st.currentState : 0.0f;
}
XrVector2f stick(XrAction a) {
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.action = a;
    XrActionStateVector2f st{XR_TYPE_ACTION_STATE_VECTOR2F};
    if (XR_SUCCEEDED(xrGetActionStateVector2f(sSession, &gi, &st)) && st.isActive) return st.currentState;
    return {0.0f, 0.0f};
}

void applyChoices() {
    sFirst = sChoice.first;
    sHitLook = sChoice.hit;
    sShake = sChoice.shake;
    sHandAims = sChoice.hand;
    sNearWall = sChoice.nearWall;
    sBeam = sChoice.beam;
    sLefty = sChoice.lefty;
    recomp::questtext::gLefty = sChoice.lefty;
    sSharp = sChoice.sharp;
    sHearts = sChoice.hearts;
    sStoryInside = sChoice.story;
    sTextSize = sChoice.textSize;
    sTextAway = sChoice.textAway;
    sSafe = sChoice.safe;
    sPower = sChoice.vacuum;
    sWeak = sChoice.ghosts;
    sHidden = sChoice.hidden;
    std::lock_guard lk(sHouseMutex);
    sHouse.standing = sChoice.standing;
    sHouse.lift = float(sChoice.lift) / 100;
}
void sayChoices() {
    say("first person %s; turning %s, %d degrees, %d a second; vignette %d; %s, %+d cm; aim: %s; near wall %s", sChoice.first ? "on" : "off",
        sChoice.smooth ? "smooth" : "in steps", sChoice.step, sChoice.speed, sChoice.tunnel, sChoice.standing ? "standing" : "seated",
        sChoice.lift, sChoice.hand ? "hand" : "stick", sChoice.nearWall ? "shown" : "hidden");
    say("vacuum in the %s hand; sharpness %d; text %d%%, distance %d", sChoice.lefty ? "left" : "right", sChoice.sharp, sChoice.textSize, sChoice.textAway);
    if (sChoice.safe || sChoice.vacuum > 1 || sChoice.ghosts > 1)
        say("cheats: %s, vacuum x%d, ghosts' health 1/%d", sChoice.safe ? "invulnerable" : "can be hurt", sChoice.vacuum, sChoice.ghosts);
}
void loadChoices() {
    if (const char* ext = std::getenv("LQ_EXTERNAL")) sChoiceFile = std::string(ext) + "/luigiquest.ini";
    if (FILE* f = std::fopen(sChoiceFile.c_str(), "r")) {
        char line[80];
        while (std::fgets(line, sizeof(line), f)) {
            std::sscanf(line, "screen_width=%f", &sChoice.width);
            std::sscanf(line, "depth_3d=%f", &sChoice.depth);
            int v = 0;
            if (std::sscanf(line, "invert_aim=%d", &v) == 1) sChoice.invert = v != 0;
            if (std::sscanf(line, "first_person=%d", &v) == 1) sChoice.first = v != 0;
            if (std::sscanf(line, "smooth_turning=%d", &v) == 1) sChoice.smooth = v != 0;
            if (std::sscanf(line, "turn_step=%d", &v) == 1) sChoice.step = std::clamp(v, 15, 90);
            if (std::sscanf(line, "turn_speed=%d", &v) == 1) sChoice.speed = std::clamp(v, 30, 240);
            if (std::sscanf(line, "vignette=%d", &v) == 1) sChoice.tunnel = std::clamp(v, 0, 3);
            if (std::sscanf(line, "standing=%d", &v) == 1) sChoice.standing = v != 0;
            if (std::sscanf(line, "height_cm=%d", &v) == 1) sChoice.lift = std::clamp(v, -60, 60);
            if (std::sscanf(line, "hand_aims=%d", &v) == 1) sChoice.hand = v != 0;
            if (std::sscanf(line, "near_wall=%d", &v) == 1) sChoice.nearWall = v != 0;
            if (std::sscanf(line, "cutscene_3d=%d", &v) == 1) sChoice.cut = std::clamp(v, 0, 2);
            if (std::sscanf(line, "vibration=%d", &v) == 1) sChoice.shake = std::clamp(v, 0, 3);
            if (std::sscanf(line, "hit_look=%d", &v) == 1) sChoice.hit = std::clamp(v, 0, 2);
            if (std::sscanf(line, "steady_hands=%d", &v) == 1) sChoice.steady = v != 0;
            if (std::sscanf(line, "light_beam=%d", &v) == 1) sChoice.beam = std::clamp(v, 0, 3);
            if (std::sscanf(line, "left_handed=%d", &v) == 1) sChoice.lefty = v != 0;
            if (std::sscanf(line, "sharpness=%d", &v) == 1) sChoice.sharp = std::clamp(v, 0, 4);
            if (std::sscanf(line, "text_size=%d", &v) == 1) sChoice.textSize = std::clamp(v, 70, 150);
            if (std::sscanf(line, "text_distance=%d", &v) == 1) sChoice.textAway = std::clamp(v, 0, 2);
            if (std::sscanf(line, "hearts_in_hand=%d", &v) == 1) sChoice.hearts = v != 0;
            if (std::sscanf(line, "flashlight_button=%d", &v) == 1) sChoice.lamp = std::clamp(v, 0, 3);
            if (std::sscanf(line, "story_first_person=%d", &v) == 1) sChoice.story = v != 0;
            if (std::sscanf(line, "cheat_invulnerable=%d", &v) == 1) sChoice.safe = v != 0;
            if (std::sscanf(line, "cheat_vacuum=%d", &v) == 1) sChoice.vacuum = std::clamp(v, 1, 4);
            if (std::sscanf(line, "cheat_weak_ghosts=%d", &v) == 1) sChoice.ghosts = std::clamp(v, 1, 4);
        }
        std::fclose(f);
    }
    if (!(sChoice.width >= 2.5f && sChoice.width <= 9.0f)) sChoice.width = 5.2f;
    if (!(sChoice.depth >= 0.0f && sChoice.depth <= 1.6f)) sChoice.depth = 1.0f;
    applyChoices();
    sayChoices();
    say("screen %.1f m wide, 3D depth %.2f, aim %s", sChoice.width, sChoice.depth, sChoice.invert ? "inverted" : "normal");
}
void saveChoices() {
    if (FILE* f = std::fopen(sChoiceFile.c_str(), "w")) {
        std::fprintf(f, "screen_width=%.2f\ndepth_3d=%.2f\ninvert_aim=%d\n", sChoice.width, sChoice.depth, sChoice.invert ? 1 : 0);
        std::fprintf(f, "first_person=%d\nsmooth_turning=%d\nturn_step=%d\nturn_speed=%d\nvignette=%d\nstanding=%d\nheight_cm=%d\nhand_aims=%d\nnear_wall=%d\nlight_beam=%d\ncutscene_3d=%d\nsteady_hands=%d\ncheat_invulnerable=%d\ncheat_vacuum=%d\ncheat_weak_ghosts=%d\n",
                     sChoice.first ? 1 : 0, sChoice.smooth ? 1 : 0, sChoice.step, sChoice.speed, sChoice.tunnel, sChoice.standing ? 1 : 0, sChoice.lift,
                     sChoice.hand ? 1 : 0, sChoice.nearWall ? 1 : 0, sChoice.beam, sChoice.cut, sChoice.steady ? 1 : 0, sChoice.safe ? 1 : 0, sChoice.vacuum, sChoice.ghosts);
        std::fprintf(f, "hit_look=%d\nvibration=%d\n", sChoice.hit, sChoice.shake);
        std::fprintf(f, "left_handed=%d\nsharpness=%d\ntext_size=%d\ntext_distance=%d\nhearts_in_hand=%d\n", sChoice.lefty ? 1 : 0, sChoice.sharp, sChoice.textSize,
                     sChoice.textAway, sChoice.hearts ? 1 : 0);
        std::fprintf(f, "flashlight_button=%d\nstory_first_person=%d\n", sChoice.lamp, sChoice.story ? 1 : 0);
        std::fclose(f);
    }
    sayChoices();
    say("saved: screen %.1f m wide, 3D depth %.2f, aim %s", sChoice.width, sChoice.depth, sChoice.invert ? "inverted" : "normal");
}

// The 3D's strength: what is infinitely far lies as far apart on the screen as the eyes are (63 mm) at depth 1;
// what the game camera looks at lies on the screen itself.
XrVector3f turn(const XrQuaternionf& q, XrVector3f v) {
    const XrVector3f t{2 * (q.y * v.z - q.z * v.y), 2 * (q.z * v.x - q.x * v.z), 2 * (q.x * v.y - q.y * v.x)};
    return {v.x + q.w * t.x + q.y * t.z - q.z * t.y, v.y + q.w * t.y + q.z * t.x - q.x * t.z, v.z + q.w * t.z + q.x * t.y - q.y * t.x};
}
float dot(XrVector3f a, XrVector3f b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

XrVector3f add(XrVector3f a, XrVector3f b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
XrVector3f sub(XrVector3f a, XrVector3f b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
XrVector3f times(XrVector3f a, float s) { return {a.x * s, a.y * s, a.z * s}; }
XrVector3f cross(XrVector3f a, XrVector3f b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
XrVector3f unit(XrVector3f a) { return times(a, 1.0f / std::max(std::sqrt(dot(a, a)), 1e-6f)); }

// Headset thread, every refresh: where the eyes will be when the frame being drawn is seen.
void updateHouse(XrTime when) {
    XrViewState vs{XR_TYPE_VIEW_STATE};
    XrView v[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    li.displayTime = when + kHouseAhead;
    li.space = sSpace;
    uint32_t n = 0;
    constexpr XrViewStateFlags kBoth = XR_VIEW_STATE_POSITION_VALID_BIT | XR_VIEW_STATE_ORIENTATION_VALID_BIT;
    const bool good = XR_SUCCEEDED(xrLocateViews(sSession, &li, &vs, 2, &n, v)) && n == 2 && (vs.viewStateFlags & kBoth) == kBoth;
    XrSpaceLocation at{XR_TYPE_SPACE_LOCATION}, ground{XR_TYPE_SPACE_LOCATION};
    // The hand with the vacuum and the one with the Game Boy: `hand` and `left` from here on, whichever they are.
    const XrSpace vacuum = sLefty ? sLeftSpace : sPointSpace, other = sLefty ? sPointSpace : sLeftSpace;
    const bool pointed = vacuum && XR_SUCCEEDED(xrLocateSpace(vacuum, sSpace, li.displayTime, &at)) &&
                         (at.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT);
    XrSpaceLocation left{XR_TYPE_SPACE_LOCATION};
    constexpr XrSpaceLocationFlags kPose = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
    const bool lefty = other && XR_SUCCEEDED(xrLocateSpace(other, sSpace, li.displayTime, &left)) && (left.locationFlags & kPose) == kPose;
    const bool floored = sFloorSpace && XR_SUCCEEDED(xrLocateSpace(sFloorSpace, sSpace, li.displayTime, &ground)) &&
                         (ground.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT);
    std::lock_guard lk(sHouseMutex);
    sHouse.handValid = pointed;
    sHouse.handValid = pointed && (at.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT);
    if (pointed) sHouse.hand = turn(at.pose.orientation, {0, 0, -1});
    if (sHouse.handValid) sHouse.handPose = at.pose;
    sHouse.leftValid = lefty;
    if (lefty) sHouse.leftPose = left.pose;
    sHouse.floorValid = floored;
    if (floored) sHouse.floor = ground.pose.position.y;
    sHouse.eyesValid = good;
    if (!good) return;
    sHouse.eyes[0] = v[0].pose;
    sHouse.eyes[1] = v[1].pose;
    sHouse.fov[0] = v[0].fov;
    sHouse.fov[1] = v[1].fov;
}

float headYaw(const House& h) {  // the player's own directions: 0 = -z, more to the left
    XrVector3f f = turn(h.eyes[0].orientation, {0, 0, -1});
    if (std::hypot(f.x, f.z) < 0.25f) f = times(turn(h.eyes[0].orientation, {0, 1, 0}), f.y < 0 ? 1.0f : -1.0f);  // straight down or up
    return std::atan2(-f.x, -f.z);
}
XrVector3f headAt(const House& h) { return times(add(h.eyes[0].position, h.eyes[1].position), 0.5f); }
// A mirrored mansion (the European Hidden Mansion). To the game the player is his own mirror image, in the game's world as it
// is; what he sees of it goes back through the same mirror (x = 0 of his space), so that the world is mirrored and he is not.
// `turn`, `anchor` and `rate` are always the image's, the poses always his own: whatever puts them together takes them from here.
XrVector3f flipped(XrVector3f v) { return {-v.x, v.y, v.z}; }
XrPosef flipped(const XrPosef& p) { return {{p.orientation.x, -p.orientation.y, -p.orientation.z, p.orientation.w}, flipped(p.position)}; }
House asGame(const House& own) {
    House h = own;
    if (!own.mirror) return h;
    for (auto& e : h.eyes) e = flipped(e);
    h.hand = flipped(h.hand);
    h.handPose = flipped(h.handPose);
    h.leftPose = flipped(h.leftPose);
    return h;
}
XrVector3f aboutUp(XrVector3f v, float angle) {
    const float c = std::cos(angle), s = std::sin(angle);
    return {c * v.x + s * v.z, v.y, -s * v.x + c * v.z};
}
// A picture held in a hand: over the controller, leaning back 35 degrees.
constexpr float kBoyWide = 0.18f, kBoyOver = 0.05f;  // the Game Boy Horror in play
XrPosef heldPose(const XrPosef& hand, float over) {
    const XrQuaternionf q = hand.orientation;
    const float s = std::sin(-0.3f), c = std::cos(-0.3f);
    const XrQuaternionf t{c * q.x + s * q.w, c * q.y + s * q.z, c * q.z - s * q.y, c * q.w - s * q.x};
    return {t, add(hand.position, add(turn(q, {0, 0.05f, 0}), turn(t, {0, over, 0})))};
}
// Turns the player in the game's world where he stands (sHouseMutex).
void turnHouse(House& h, float angle) {
    const XrVector3f at = headAt(asGame(h));
    h.turn += angle;
    h.anchor = sub(at, aboutUp(sub(at, h.anchor), -angle));
}
void turnPlayer(float angle) { turnHouse(sHouse, sHouse.mirror ? -angle : angle); }
// The picture was drawn before the last bit of a smooth turn: how far to turn it on (sHouseMutex).
bool turnedSince(const Tag& tag, float& angle, XrVector3f& at) {
    angle = (sHouse.turn - tag.turn) * (sHouse.mirror ? -1.0f : 1.0f);
    at = headAt(sHouse);
    return sHouse.eyesValid && tag.turns == sHouse.turns && std::fabs(angle) > 1e-5f && std::fabs(angle) < 0.6f;
}
XrPosef turnedPose(const XrPosef& p, float angle, XrVector3f at) {  // the world turns the other way about the head
    const float s = std::sin(-angle / 2), c = std::cos(-angle / 2);
    const XrQuaternionf q = p.orientation;
    return {{c * q.x + s * q.z, c * q.y + s * q.w, c * q.z - s * q.x, c * q.w - s * q.y}, add(at, aboutUp(sub(p.position, at), -angle))};
}

bool houseWanted() {
    std::lock_guard a(sSceneMutex);
    std::lock_guard b(sHouseMutex);
    const bool on = sFirst && sScene.play && sHouse.eyesValid;
    static int off = 100;
    if (const bool mirror = sWantsMirror; mirror != sHouse.mirror) {
        sHouse.mirror = mirror;
        sHouse.realign = true;
        say("the world of first person is %s", mirror ? "mirrored" : "the right way round");
    }
    if (on != sHouseOn) say("first person frames %s", on ? "begin" : "end");
    if (on && off > 10) sHouse.soft = true;  // after a cutscene, a menu or the map
    off = on ? 0 : off + 1;
    sHouseOn = on;
    return on;
}
void houseLatch(unsigned char camera[256]) {
    static_assert(sizeof(QuestScene) <= 256);
    std::lock_guard lk(sSceneMutex);
    if (!sSceneNew) sScene.play = false;  // nothing of the game's world in this frame (the map, a menu)
    sSceneNew = false;
    {
        std::lock_guard hl(sHouseMutex);
        sScene.mirror = sHouse.mirror;
    }
    std::memcpy(camera, &sScene, sizeof(sScene));
    sScene.boy[0] = sScene.boy[1] = 0;
}

// Render worker, just before the frame goes to the graphics chip: the eyes' matrices.
// The shape of the Game Boy in the hand (sArtMutex): its screen, parts of its size; its height by its width; and where it is
// in the display's whole one. At first the drawn one's, then the game's own (questBoyArt).
struct BoyShape { float hole[4] = {0.09f, 0.1f, 0.91f, 0.62f}, ratio = 560.0f / 620, part = 1, offX = 0, offY = 0; } sBoyShape;
struct BoyAt {
    XrPosef body;
    float wide, high, screenWide, screenHigh;
    XrVector3f screen, top;  // the middle of its screen and of its upper edge
};
BoyAt boyAt(XrPosef at, float grown) {
    BoyShape s;
    {
        std::lock_guard lk(sArtMutex);
        s = sBoyShape;
    }
    const float t = grown * grown * (3 - 2 * grown);
    const float small = kBoyWide * s.part, large = 0.26f / std::max(s.hole[2] - s.hole[0], 0.3f), wide = small + (large - small) * t, high = wide * s.ratio;
    at.position = add(at.position, turn(at.orientation, {kBoyWide * s.offX * (1 - t), kBoyWide * s.offY * (1 - t), 0}));
    const XrVector3f screen{((s.hole[0] + s.hole[2]) / 2 - 0.5f) * wide, (0.5f - (s.hole[1] + s.hole[3]) / 2) * high, 0};
    return {at, wide, high, wide * (s.hole[2] - s.hole[0]), high * (s.hole[3] - s.hole[1]), add(at.position, turn(at.orientation, screen)),
            add(at.position, turn(at.orientation, {0, high / 2, 0}))};
}
// The professor calls: he is on the screen of the large Game Boy, which lies behind the hands' picture (sHouseMutex).
struct CallAt { uint64_t placed = 0; XrPosef hand{}; float grown = 0; } sCalls[8];

void housePlace(const unsigned char* camera, AuroraXrPlace* out) {
    QuestScene s;
    std::memcpy(&s, camera, sizeof(s));
    if (!s.play) return;
    static XrVector3f feet{};
    static float panelYaw = 0, panelPitch = 0;
    House h;
    {
        std::lock_guard lk(sHouseMutex);
        if (!sHouse.eyesValid) return;
        const XrVector3f now{s.feet[0], s.feet[1], s.feet[2]}, moved = sub(now, feet);
        const bool jump = dot(moved, moved) > 500.0f * 500.0f;
        if (sHouse.soft && dot(moved, moved) > 80.0f * 80.0f) sHouse.realign = true;  // look where Luigi looks
        sHouse.soft = false;
        if (sHouse.realign || jump) {
            sHouse.realign = false;
            sHouse.turn = std::atan2(-s.face[0], -s.face[1]) - headYaw(asGame(sHouse));
            sHouse.anchor = headAt(asGame(sHouse));
            if (sHouse.standing && sHouse.floorValid) sHouse.anchor.y = sHouse.floor + kEyesUp * kUnit;  // the player's own height
            sHouse.turns++;
            feet = now;
            panelYaw = headYaw(sHouse);
        }
        sPace = std::hypot(moved.x, moved.z) * kUnit;
        // On a leash: the player may lean and duck, but his eyes stay with Luigi's body; walking brings them back over it.
        {
            const XrVector3f off = sub(headAt(asGame(sHouse)), sHouse.anchor);
            const float far = std::hypot(off.x, off.z), slack = sWalking ? far * 0.95f : 0.4f;
            if (far > std::min(slack, 0.4f) && far > 0.01f) {
                const float pull = (far - std::min(slack, 0.4f)) / far;
                sHouse.anchor.x += off.x * pull;
                sHouse.anchor.z += off.z * pull;
            }
            if (!sHouse.standing) sHouse.anchor.y += off.y > 0.3f ? (off.y - 0.3f) * 0.1f : off.y < -1.0f ? (off.y + 1.0f) * 0.1f : 0.0f;
        }
        // Steady: not Luigi's head but where he stands, eased, so that steps, stairs and tugs do not shake the view.
        feet = {feet.x + (now.x - feet.x) * 0.6f, feet.y + (now.y - feet.y) * 0.25f, feet.z + (now.z - feet.z) * 0.6f};
        sHouse.eased = sub(feet, now);
        h = sHouse;
        // Turning: drawn for the middle of the time it will be shown, so that little is left to turn afterwards.
        if (h.rate != 0) turnHouse(h, h.rate * sLead);
        h.anchor.y -= h.lift;  // higher: the world lies lower
    }

    // World to stage: p' = anchor + unit * Ry(-turn) * (p - eyes).
    const float cs = std::cos(-h.turn) * kUnit, sn = std::sin(-h.turn) * kUnit;
    const XrVector3f eyes{feet.x, feet.y + kEyesUp, feet.z};
    const M4 stage{{{cs, 0, sn, h.anchor.x - (cs * eyes.x + sn * eyes.z)},
                    {0, kUnit, 0, h.anchor.y - kUnit * eyes.y},
                    {-sn, 0, cs, h.anchor.z - (-sn * eyes.x + cs * eyes.z)},
                    {0, 0, 0, 1}}};
    // The game camera's space to the world: the inverse of its view matrix.
    M4 world{};
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) world.m[i][j] = s.view[j][i];
        world.m[i][3] = -(s.view[0][i] * s.view[0][3] + s.view[1][i] * s.view[1][3] + s.view[2][i] * s.view[2][3]);
    }
    world.m[3][3] = 1;
    const auto seen = [&s](M4 m) {  // through the mirror, to his own space
        if (s.mirror)
            for (float& v : m.m[0]) v = -v;
        return m;
    };
    const M4 fromCamera = seen(mul(stage, world));
    // The player's own hands: from where the game has them back to where they were in his space, whatever has turned since.
    M4 ownFromCamera = fromCamera;
    if (s.own[0] != 0) {
        const float c = std::cos(-s.own[1]) * kUnit, n = std::sin(-s.own[1]) * kUnit;
        const XrVector3f e{s.own[2], s.own[3], s.own[4]};
        const M4 back{{{c, 0, n, s.own[5] - (c * e.x + n * e.z)}, {0, kUnit, 0, s.own[6] - kUnit * e.y}, {-n, 0, c, s.own[7] - (-n * e.x + c * e.z)}, {0, 0, 0, 1}}};
        ownFromCamera = seen(mul(back, world));
    }

    // The head-up display: a panel ahead that comes along when the player looks elsewhere.
    static bool follow = false;
    const XrVector3f f = turn(h.eyes[0].orientation, {0, 0, -1});
    const float offYaw = std::remainder(headYaw(h) - panelYaw, 6.2831853f);
    const float offPitch = std::clamp(std::asin(std::clamp(f.y, -1.0f, 1.0f)), -0.8f, 0.6f) - panelPitch;
    follow = std::max(std::fabs(offYaw), std::fabs(offPitch)) > (follow ? 0.03f : 0.3f);
    if (follow) panelYaw += offYaw * 0.14f, panelPitch += offPitch * 0.14f;
    static const float kTextAway[] = {1.2f, 1.7f, 2.6f};
    const float kPanelAway = kTextAway[std::clamp(sTextAway.load(), 0, 2)];
    const float kPanelW = 1.6f / 1.7f * kPanelAway * float(sTextSize) / 100, kPanelH = kPanelW * 9 / 16;  // as large to the eye at any distance
    const XrVector3f right{std::cos(panelYaw), 0, -std::sin(panelYaw)};
    const XrVector3f ahead{-std::sin(panelYaw) * std::cos(panelPitch), std::sin(panelPitch), -std::cos(panelYaw) * std::cos(panelPitch)};
    const XrVector3f upward = cross(right, ahead);
    const XrVector3f panel = add(headAt(h), times(ahead, kPanelAway));

    // The Game Boy Horror of the display lies in the left hand: a panel of its own, so large and so placed that the part of
    // the picture where it is drawn comes to the hand.
    XrVector3f heldRight = times(right, kPanelW / 2), heldUp = times(upward, kPanelH / 2), held = panel;
    static float box[4] = {0.45f, 0.95f, -0.95f, -0.35f};
    if (s.boy[1] - s.boy[0] > 0.1f && s.boy[1] - s.boy[0] < 1.0f && s.boy[3] > s.boy[2])
        for (int i = 0; i < 4; i++) box[i] += (s.boy[i] - box[i]) * 0.25f;
    if (h.leftValid) {
        const float half = kBoyWide / std::max(box[1] - box[0], 0.1f);  // of the whole picture
        const XrPosef in = heldPose(h.leftPose, kBoyOver);
        heldRight = times(turn(in.orientation, {1, 0, 0}), half);
        heldUp = times(turn(in.orientation, {0, 1, 0}), half * 9 / 16);
        held = sub(in.position, add(times(heldRight, (box[0] + box[1]) / 2), times(heldUp, (box[2] + box[3]) / 2)));
        // It is being opened: the large one takes its place, and the last picture of the room must not keep it.
        if (SDL_GetTicks() < sBoyPress + 500) heldRight = heldUp = {0, 0, 0}, held = add(headAt(h), times(ahead, -5.0f));
        static int said = 0;
        if (said < 3 && s.boy[1] > s.boy[0]) said++, say("the display's Game Boy: %.2f to %.2f, %.2f to %.2f", s.boy[0], s.boy[1], s.boy[2], s.boy[3]);
    }

    // What the hands' picture can show, as balls: the hands with what they hold, as they are now and as they were when the
    // game placed them, the display's Game Boy and its panel. Nothing else of it has to be painted.
    struct Ball { XrVector3f at; float r; };
    std::vector<Ball> balls;
    bool known = s.own[0] != 0 && sHandAims && sArm;
    {
        std::lock_guard lk(sHouseMutex);
        known = known && sHouse.handValid && sHouse.leftValid && sHandHouse.handValid && sHandHouse.leftValid;
        // The frame being drawn was begun one or two of these ago: all of them, so that the quickest swing is inside.
        for (const auto& w : sHandsWere) {
            const XrVector3f a = turn(w.right.orientation, {0, 0, -1}), b = turn(w.left.orientation, {0, 0, -1});
            for (float d = -0.35f; d < 1.15f; d += 0.12f) balls.push_back({add(w.right.position, times(a, d)), 0.2f});
            for (float d = -0.35f; d < 0.25f; d += 0.12f) balls.push_back({add(w.left.position, times(b, d)), 0.2f});
        }
    }
    for (int i = 0; i < 4; i++) {
        const float x = i & 1 ? 1.03f : -1.03f, y = i & 2 ? 1.03f : -1.03f;
        balls.push_back({add(panel, add(times(right, x * kPanelW / 2), times(upward, y * kPanelH / 2))), 0});
        if (h.leftValid) balls.push_back({add(held, add(times(heldRight, box[i & 1]), times(heldUp, box[2 + (i >> 1)]))), 0.05f});
    }

    // The professor calls: his picture on the large Game Boy's screen, what he says over it.
    static float call = 0;  // how far it has come up
    XrVector3f panelRight = times(right, kPanelW / 2), panelUp = times(upward, kPanelH / 2), panelAt = panel;
    CallAt calling{};
    {
        const uint64_t now = SDL_GetTicks();
        float his[4], text[4];
        uint64_t hisAt, textAt;
        {
            std::lock_guard lk(sTextMutex);
            std::memcpy(his, sCall.box, sizeof(his));
            std::memcpy(text, sText.box, sizeof(text));
            hisAt = sCall.at, textAt = sText.at;
        }
        const bool on = hisAt && now < hisAt + 150 && h.leftValid && his[1] - his[0] > 0.02f;
        call = std::clamp(call + (on ? 0.12f : -0.12f), 0.0f, 1.0f);
        if (!h.leftValid || !hisAt || his[1] - his[0] <= 0.02f) call = 0;
        if (call > 0) {
            const float t = call * call * (3 - 2 * call);
            calling.hand = heldPose(h.leftPose, kBoyOver);
            calling.grown = call;
            const BoyAt b = boyAt(calling.hand, call);
            const auto mix = [t](XrVector3f from, XrVector3f to) { return add(from, times(sub(to, from), t)); };
            const float half = b.screenWide / (his[1] - his[0]);  // of the whole picture, so that he fills the screen
            const XrVector3f r = times(turn(calling.hand.orientation, {1, 0, 0}), half), u = times(turn(calling.hand.orientation, {0, 1, 0}), half * 9 / 16);
            held = mix(held, sub(b.screen, add(times(r, (his[0] + his[1]) / 2), times(u, (his[2] + his[3]) / 2))));
            heldRight = mix(heldRight, r);
            heldUp = mix(heldUp, u);
            if (textAt == 0) text[0] = 0.16f, text[1] = 0.04f, text[2] = 0.72f, text[3] = 0.29f;
            const float kWhole = 0.68f * float(sTextSize) / 100;  // as in textQuad
            const float high = (text[3] - text[1]) * kWhole * 9 / 16;
            const XrVector3f place = add(b.top, {0, 0.03f + high / 2, 0}), to = sub(headAt(h), place);
            const float n = std::sqrt(std::max(dot(to, to), 1e-4f)), flat = std::max(std::hypot(to.x, to.z), 0.02f);
            const XrVector3f pr{to.z / flat, 0, -to.x / flat}, pu = cross(times(to, 1 / n), pr);
            const XrVector3f wr = times(pr, kWhole / 2), wu = times(pu, kWhole * 9 / 32);
            panelAt = mix(panelAt, sub(place, add(times(wr, text[0] + text[2] - 1), times(wu, 1 - text[1] - text[3]))));
            panelRight = mix(panelRight, wr);
            panelUp = mix(panelUp, wu);
            for (int i = 0; i < 4; i++) {
                const float x = i & 1 ? 1.03f : -1.03f, y = i & 2 ? 1.03f : -1.03f;
                balls.push_back({add(panelAt, add(times(panelRight, x), times(panelUp, y))), 0});
                balls.push_back({add(b.body.position, turn(b.body.orientation, {x * b.wide / 2, y * b.high / 2, 0})), 0.05f});
            }
        }
    }

    Tag tag{};
    tag.house = 1;
    tag.turn = h.turn;
    tag.turns = h.turns;
    tag.placed = SDL_GetTicksNS();
    if (call > 0) {
        calling.placed = tag.placed;
        static unsigned at = 0;
        std::lock_guard lk(sHouseMutex);
        sCalls[at++ % 8] = calling;
    }
    for (int eye = 0; eye < 2; eye++) {
        // The eye's own view, a little wider for how far the head turns until it is seen.
        const XrVector3f e = h.eyes[eye].position;
        const XrQuaternionf& q = h.eyes[eye].orientation;
        const XrVector3f axes[3] = {turn(q, {1, 0, 0}), turn(q, {0, 1, 0}), turn(q, {0, 0, 1})};
        constexpr float kMargin = 0.07f;
        // While turning, more at the sides: the picture is turned on a little until the next one is there.
        const float l = std::tan(h.fov[eye].angleLeft), r = std::tan(h.fov[eye].angleRight), wider = std::min(std::fabs(h.rate), 4.0f) * 0.024f;
        const float lo[2] = {l - kMargin - wider * (1 + l * l), std::tan(h.fov[eye].angleDown) - kMargin};
        const float hi[2] = {r + kMargin + wider * (1 + r * r), std::tan(h.fov[eye].angleUp) + kMargin};
        const float mid[2] = {(lo[0] + hi[0]) / 2, (lo[1] + hi[1]) / 2}, half[2] = {(hi[0] - lo[0]) / 2, (hi[1] - lo[1]) / 2};
        M4 toEye{};
        for (int i = 0; i < 3; i++) {
            toEye.m[i][0] = axes[i].x;
            toEye.m[i][1] = axes[i].y;
            toEye.m[i][2] = axes[i].z;
            toEye.m[i][3] = -dot(axes[i], e);
        }
        toEye.m[3][3] = 1;
        const M4 all = mul(toEye, fromCamera), own = mul(toEye, ownFromCamera);
        AuroraXrEye& o = out->eyes[eye];
        o.valid = 1.0f;
        const XrVector3f col[3] = {panelRight, panelUp, sub(panelAt, e)};
        for (int j = 0; j < 4; j++) o.world[2][j] = -all.m[2][j], o.own[2][j] = -own.m[2][j];
        const XrVector3f inHand[3] = {heldRight, heldUp, sub(held, e)};
        for (int j = 0; j < 3; j++) o.panel[2][j] = -dot(col[j], axes[2]), o.held[2][j] = -dot(inHand[j], axes[2]);
        for (int i = 0; i < 2; i++) {
            for (int j = 0; j < 4; j++) o.world[i][j] = (all.m[i][j] + mid[i] * all.m[2][j]) / half[i], o.own[i][j] = (own.m[i][j] + mid[i] * own.m[2][j]) / half[i];
            for (int j = 0; j < 3; j++) {
                o.panel[i][j] = (dot(col[j], axes[i]) + mid[i] * dot(col[j], axes[2])) / half[i];
                o.held[i][j] = (dot(inHand[j], axes[i]) + mid[i] * dot(inHand[j], axes[2])) / half[i];
            }
        }
        o.depth[0] = -kHouseNear / (kHouseFar - kHouseNear);  // 1 near, 0 far
        o.depth[1] = kHouseNear * kHouseFar / (kHouseFar - kHouseNear);
        float from[2] = {1, 1}, to[2] = {-1, -1};
        for (const Ball& b : balls) {
            const XrVector3f p = sub(b.at, e);
            const float away = -dot(axes[2], p);
            if (away < -b.r) continue;  // behind him
            for (const float d : {std::max(away - b.r, 0.08f), std::max(away + b.r, 0.08f)})
                for (int i = 0; i < 2; i++) {
                    from[i] = std::min(from[i], ((dot(axes[i], p) - b.r) / d - mid[i]) / half[i]);
                    to[i] = std::max(to[i], ((dot(axes[i], p) + b.r) / d - mid[i]) / half[i]);
                }
        }
        if (known) {
            const auto part = [](float v, bool up) { return uint8_t(std::clamp(up ? std::ceil(v * 255) : std::floor(v * 255), 0.0f, 255.0f)); };
            tag.box[eye][0] = part(from[0] / 2 + 0.49f, false);
            tag.box[eye][1] = part(0.49f - to[1] / 2, false);
            tag.box[eye][2] = part(to[0] / 2 + 0.51f, true);
            tag.box[eye][3] = part(0.51f - from[1] / 2, true);
        }
        tag.pose[eye] = h.eyes[eye];
        tag.fov[eye] = {std::atan(lo[0]), std::atan(hi[0]), std::atan(hi[1]), std::atan(lo[1])};
    }
    std::memcpy(out->tag, &tag, sizeof(tag));
}

void updateStereo(XrTime when) {
    static float focus = 800.0f;
    const float want = std::clamp(sFocus.load(), 120.0f, 4000.0f);
    focus = want > 1.6f * focus || want < focus / 1.6f ? want : focus + (want - focus) * 0.05f;  // a cut, or a move
    updateHouse(when);
    const float a = 0.063f / sChoice.width * sChoice.depth;
    // In play the camera stands far back (about 1450 units; 400 to 1000 in the cutscenes), so a room's depth is a
    // small part of the distance and looks flat: more eye distance there. The far limit stays what it was.
    const float gain = std::clamp(focus / 600.0f, 1.0f, 2.4f);
    // The European Hidden Mansion turns the finished picture round, left for right: what is behind the screen would come out
    // of it, unless each eye gets what the other one sees.
    const uint64_t mirrored = sMirroredAt;
    const float side = mirrored && SDL_GetTicks() < mirrored + 120 ? -1.0f : 1.0f;
    aurora_xr_set_layer(sFirst && sChoice.steady);
    if (sFirst && sChoice.cut < 2) {  // first person: the pictures on the screen are the short scenes (doors, talks), whose
        // camera stands close: less eye distance, and nearly everything behind the screen, where eyes rest.
        const float soft = sChoice.cut ? a * 0.45f : 0.0f;
        aurora_xr_set_stereo(true, side * soft, side * -soft * focus * 0.55f, soft);
        return;
    }
    aurora_xr_set_stereo(true, side * a * gain, side * -a * gain * focus, a);  // on even at depth 0: the picture's size then never changes
}

float feelStrength() {
    static const float k[] = {0, 0.5f, 1, 1.5f};
    return k[std::clamp(sShake.load(), 0, 3)];
}

void tick() {
    XrHapticActionInfo hi{XR_TYPE_HAPTIC_ACTION_INFO};
    hi.action = aRumble;
    hi.subactionPath = sHands[1];
    XrHapticVibration v{XR_TYPE_HAPTIC_VIBRATION};
    v.amplitude = std::min(0.6f * feelStrength(), 1.0f);
    if (v.amplitude <= 0) return;
    v.duration = 120000000;
    v.frequency = XR_FREQUENCY_UNSPECIFIED;
    xrApplyHapticFeedback(sSession, &hi, reinterpret_cast<const XrHapticBaseHeader*>(&v));
}

// The VR options: in the game's pause (X there), or left grip and X at any time. While it is open the game gets no input.
struct Menu {
    bool open = false, paused = false, redraw = false, waitUp = false;
    int row = 0;
    bool cheats = false;  // its second page
    int page = 0;         // which of the options (kPages)
    XrPosef pose{};      // where it was opened
    XrPosef cardPose{};
    bool feel = false, sure = false;  // the haptics page; the way to the start screen was pressed once
} sMenu;
// The start screen, before the game runs.
struct Start {
    std::mutex m;
    bool on = false, over = false, redraw = false;
    QuestStartPage page;
    int row = 0;
    std::vector<QuestStartEvent> done;
} sStart;
std::atomic<bool> sStartOn{false};
const XrPosef kStartPose{{0, 0, 0, 1}, {0, -0.05f, -1.35f}};
// What Feel.java found: bHaptics gear, and in a word how the Player app is.
struct Gear {
    int place, battery;
    bool on;
    std::string name;
};
std::mutex sGearMutex;
std::vector<Gear> sGear;
std::string sGearState = "Looking...";
std::atomic<bool> sGearNew{false};
std::atomic<uint64_t> sTryGear{0};  // its number << 8 | which place, 255 all
std::atomic<uint64_t> sBuzzAt{0};   // the controllers' own test
constexpr int kGearRows = 9;
void feelHit(int kind, int angle, int row) {
    static std::atomic<uint64_t> count{0};
    const bool from = angle >= -360 && angle <= 360;
    static const float hard[kHitKinds] = {0.8f, 0.9f, 1, 0.45f, 0.6f, 0.4f, 0.6f, 0.9f, 0.7f};
    sHitSide = from ? std::sin(float(angle) * 0.01745329f) : 0.0f;
    sHitHard = hard[std::clamp(kind, 0, kHitKinds - 1)];
    sHit = ++count << 24 | uint64_t(kind) << 16 | uint64_t(std::clamp(row, 0, 3)) << 12 | uint64_t(from ? angle + 360 : 0);
    sHitAt = SDL_GetTicks();
}
// What there is to feel now (Feel.java has the bits).
enum : int { kFeelHit = 1, kFeelAfter = 2, kFeelAir = 4, kFeelGhost = 8, kFeelRumble = 16, kFeelRing = 32 };  // (64: the vacuum is in the left hand)
int feels() {
    if (!sFocused || !sShake) return 0;
    const uint64_t now = SDL_GetTicks();
    const auto since = [now](uint64_t at) { return at && now >= at ? now - at : at ? 0 : ~0ull; };
    int f = 0;
    if (since(sHoldsAt) < 200) f |= kFeelGhost;
    if (since(sHitAt) < 200) f |= kFeelHit;
    else if (since(sHitAt) < 420) f |= kFeelAfter;
    if (sMenu.open) return f;  // (only the tries of its rows)
    if (sRumbleOn) f |= kFeelRumble;
    if (sSucks && since(sAliveAt) < 300) f |= kFeelAir;
    if (const uint64_t r = since(sRingsAt); r < 1500 && r % 500 < 280) f |= kFeelRing;
    return f;
}
enum MenuRow { kView, kTurning, kTurnBy, kTunnelRow, kPosition, kHeight, kAim, kBeam, kCut, kHitLook, kSteady, kNearWall, kTextures, kShake, kLook, kCheats, kToStart, kClose,
               kHandRow, kFlip, kSharpRow, kTextSizeRow, kTextAwayRow, kHeartsRow, kToMoving, kToHands, kToPicture, kToMain, kLampRow, kStoryRow };
// The options' pages: the first, and those it leads to.
const std::vector<MenuRow> kPages[] = {
    {kView, kToMoving, kToHands, kToPicture, kShake, kLook, kCheats, kToStart, kClose},
    {kTurning, kTurnBy, kTunnelRow, kPosition, kHeight, kStoryRow, kCut, kToMain},
    {kHandRow, kAim, kFlip, kLampRow, kSteady, kToMain},
    {kSharpRow, kTextSizeRow, kTextAwayRow, kHeartsRow, kTextures, kBeam, kHitLook, kNearWall, kToMain},
};
const char* const kPageNames[] = {"VR options", "Moving and comfort", "Hands and controls", "Picture and text"};
int rowOf(MenuRow r) {  // on the first page
    return int(std::find(kPages[0].begin(), kPages[0].end(), r) - kPages[0].begin());
}
enum CheatRow { kSafe, kPower, kWeak, kHidden, kGo, kBack };
struct Try {
    const char* name;
    int kind, angle, row;  // angle -999: none
};
const Try kTries[] = {{"Punch, front", kHitPunch, 0, 1}, {"Punch, right", kHitPunch, 90, 1}, {"Punch, behind", kHitPunch, 180, 1}, {"Punch, left", kHitPunch, -90, 1},
                      {"Big ghost, front", kHitBig, 0, 1}, {"Bite, front right", kHitBite, 45, 3}, {"Bite, behind", kHitBite, 180, 3}, {"Grab, behind", kHitGrab, 180, 1},
                      {"Fire", kHitFire, 0, 1}, {"Ice", kHitIce, 0, 1}, {"Water, left", kHitWater, -90, 1}, {"Shock", kHitShock, 0, 1}, {"All over", kHitAll, -999, 1}};
constexpr int kTryCount = int(std::size(kTries));
struct Place {
    const char* name;
    int map, point;
};
const Place kPlaces[] = {{"Foyer", 2, 6}, {"Graveyard, outside", 2, 2}, {"Nursery", 2, 1}, {"Sealed Room", 2, 7}, {"3rd floor hallway", 2, 8},
                         {"Clockwork Room", 2, 4}, {"3rd floor balcony", 2, 5}, {"Roof", 2, 3}, {"Secret Altar", 2, 9}, {"E. Gadd's lab", 1, 0},
                         {"Training room", 3, 0}, {"Portrait gallery", 6, 0}, {"Boss: Chauncey", 10, 0}, {"Boss: Bogmire", 13, 0},
                         {"Boss: Boolossus", 11, 0}, {"Boss: King Boo", 9, 0}};
constexpr int kPlaceCount = int(std::size(kPlaces));

const char* const kShakes[] = {"Off", "Light", "Normal", "Strong"};
const char* gearPlace(int place) {
    static const char* const names[] = {"Vest", "Left arm", "Right arm", "Head", "Left hand", "Right hand", "Left foot", "Right foot", "Left glove", "Right glove"};
    return place >= 0 && place < int(std::size(names)) ? names[place] : place == 200 ? "Head (Tactal)" : place == 201 ? "Vest, front" : place == 202 ? "Vest, back" : "Gear";
}
// The haptics page: strength, controllers, the hits, then a row for each piece of gear (or one that says why there is none), all, back.
enum FeelRow { kStrength, kHandsTry, kTry, kGearFirst };
std::vector<questmenu::Row> feelRows() {
    std::vector<questmenu::Row> rows = {
        {"Vibration", kShakes[sChoice.shake], "How strong everything is: controllers and bHaptics gear"},
        {"Test the controllers", "", "Press A: both controllers buzz"},
        {"Try a hit", kTries[sChoice.tried].name, "Left and right choose, A: feel it (gear and controllers)"},
    };
    std::lock_guard lk(sGearMutex);
    for (const Gear& g : sGear) {
        if (rows.size() >= size_t(kGearFirst + kGearRows)) break;
        rows.push_back({gearPlace(g.place), !g.on ? "Not connected" : g.battery > 0 ? "Connected, " + std::to_string(g.battery) + "%" : "Connected",
                        g.on ? (g.name.empty() ? "" : g.name + ". ") + "Press A to test it" : "Turn it on and connect it in the bHaptics Player app"});
    }
    if (sGear.empty()) rows.push_back({"bHaptics", sGearState, sGearState == "Not in this build" ? "This version works with the controllers only" : "Connect the gear in the bHaptics Player app on the headset"});
    rows.push_back({"Test all bHaptics gear", "", "Press A: everything that is connected, for two seconds", !sGear.empty()});
    rows.push_back({"Back", "", ""});
    return rows;
}
std::vector<questmenu::Row> menuRows() {
    if (sMenu.feel) return feelRows();
    if (sMenu.cheats) {
        static const char* const power[] = {"", "Normal", "Double", "Triple", "4 times"};
        static const char* const hidden[] = {"As in the game", "USA", "European"};
        static const char* const weak[] = {"", "Normal", "Half", "A third", "A quarter"};
        return {
            {"Invulnerable", sChoice.safe ? "On" : "Off", "Ghosts and traps take no health from Luigi"},
            {"Vacuum power", power[sChoice.vacuum], "How fast ghosts lose health while you pull them in"},
            {"Ghost health", weak[sChoice.ghosts], "Counts for ghosts that appear from now on"},
            {"Hidden Mansion", hidden[sChoice.hidden], "To try it without a finished game: choose, then Go to. Don't save the game after"},
            {"Go to", kPlaces[sChoice.place].name, "Left and right choose, A goes. Don't save the game after"},
            {"Back", "", "To the VR options"},
        };
    }
    static const char* const tunnel[] = {"Off", "Light", "Medium", "Strong"};
    static const char* const cut[] = {"Flat", "Soft", "Full"};
    static const char* const hit[] = {"Hands blink", "Red flash", "Both"};
    static const char* const dust[] = {"Off", "Faint", "Normal", "Very dusty"};
    char by[40], lift[24];
    if (sChoice.smooth) std::snprintf(by, sizeof(by), "%d degrees a second", sChoice.speed);
    else std::snprintf(by, sizeof(by), "%d degrees", sChoice.step);
    std::snprintf(lift, sizeof(lift), sChoice.lift ? "%+d cm" : "Normal", sChoice.lift);
    const bool f = sChoice.first;
    static const char* const lamp[] = {"Hold B", "Press B", "Hold right grip", "Press right grip"};
    static const char* const sharp[] = {"Auto", "Highest", "High", "Medium", "Low"};
    static const char* const away[] = {"Near", "Normal", "Far"};
    const std::vector<questmenu::Row> all = {  // in MenuRow's order
        {"View", f ? "1st person" : "3D screen", "Through Luigi's eyes, or the big screen"},
        {"Turning", sChoice.smooth ? "Smooth" : "Snap", "Right stick, left and right. Snap is easier on the stomach", f},
        {sChoice.smooth ? "Turning speed" : "Snap angle", by, "How far or how fast the right stick turns you", f},
        {"Vignette while moving", tunnel[sChoice.tunnel], "Darkens the edges of your view while you move or turn", f},
        {"Playing position", sChoice.standing ? "Standing" : "Seated", sChoice.standing ? "Your real height above your floor" : "Luigi's height, however you sit", f},
        {"Height", lift, "Moves your eyes up or down", f},
        {"Aim with", sChoice.hand ? sChoice.lefty ? "Left hand" : "Right hand" : "Right stick", "What points the flashlight and the vacuum", f},
        {"Dust in the flashlight", dust[sChoice.beam], "The light's beam in the air, and the dust that floats in it", f},
        {"3D in cutscenes", cut[sChoice.cut], "Doors and talks. Softer is easier on the eyes", f},
        {"When you get hit", hit[sChoice.hit], "How you see that something hurt Luigi", f},
        {"Steady hands", sChoice.steady ? "On" : "Off", "Off: a little faster, but they stutter as you turn", f},
        {"Wall nearest the camera", sChoice.nearWall ? "Shown" : "Hidden", "The wall the TV game leaves out. Hide it if black gets in the way", f},
        {"Texture pack", !recomp::texpacks::loadedAny() ? "None" : recomp::texpacks::on() ? "On" : "Off", "Changes within a few seconds. The start screen chooses which",
         recomp::texpacks::loadedAny()},
        {"Haptics", kShakes[sChoice.shake], "Press A: vibration, and tests for bHaptics gear"},
        {"Look where Luigi looks", "", "Press A to face his way and reset your height", f},
        {"Cheats", "", "For testing: invulnerable, vacuum power, going to other rooms"},
        {"Back to the start screen", sMenu.sure ? "Press A again" : "", "Discs, textures, mods. What you have not saved in the game is lost"},
        {"Close", "", "Back to the game"},
        {"Vacuum and flashlight", sChoice.lefty ? "Left hand" : "Right hand", "The Game Boy goes to the other hand, and the two triggers change places"},
        {"Up and down on the stick", sChoice.invert ? "Flipped" : "Normal", "When the right stick aims the flashlight and the vacuum", !f || !sChoice.hand},
        {"Sharpness", sharp[sChoice.sharp], sChoice.sharp ? "Yours stays as it is. If the picture stutters, choose a lower one or Auto" : "Auto: as sharp as it can be without stuttering"},
        {"Text size", std::to_string(sChoice.textSize) + "%", "Messages, hearts and the rest of the display. The big screen: left grip and right stick", f},
        {"Text distance", away[sChoice.textAway], "How far away the messages float in front of you", f},
        {"Hearts and Boos", sChoice.hearts ? "On the Game Boy" : "In front of you", "Your health and the Boo counter: left of the Game Boy in your hand, or always in view", f},
        {"Moving and comfort", "", "Turning, vignette, seated or standing, height"},
        {"Hands and controls", "", "Left-handed, aiming, up and down"},
        {"Picture and text", "", "Sharpness, text size, hearts, textures, dust"},
        {"Back", "", "To the first page"},
        {"Flashlight off", lamp[sChoice.lamp], "Hold it, or press once for off and once more for on"},
        {"Story scenes", sChoice.story ? "1st person" : "Big screen", "The game's cutscenes. In 1st person you may stand beside Luigi", f},
    };
    std::vector<questmenu::Row> rows;
    for (const MenuRow r : kPages[sMenu.page]) rows.push_back(all[size_t(r)]);
    return rows;
}
// The app starts again, with the start screen.
void toStart() {
    say("back to the start screen");
    saveChoices();
    questAskStart();
    auto* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    auto activity = static_cast<jobject>(SDL_GetAndroidActivity());
    if (!env || !activity) return;
    const jclass c = env->GetObjectClass(activity);
    const jmethodID again = env->GetMethodID(c, "startAgain", "()V");
    if (again) env->CallVoidMethod(activity, again);
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(c);
    env->DeleteLocalRef(activity);
}
XrPosef ahead(float away, float down) {  // upright, in front of the player
    std::lock_guard lk(sHouseMutex);
    const float yaw = headYaw(sHouse);
    const XrVector3f at = headAt(sHouse);
    return {{0, std::sin(yaw / 2), 0, std::cos(yaw / 2)}, {at.x - std::sin(yaw) * away, at.y - down, at.z - std::cos(yaw) * away}};
}
void changeRow(int row, int by, bool pressed) {
    const auto next = [&](std::initializer_list<int> all, int now) {
        const std::vector<int> v(all);
        int i = 0;
        for (int k = 0; k < int(v.size()); k++)
            if (std::abs(v[size_t(k)] - now) < std::abs(v[size_t(i)] - now)) i = k;
        i += by;
        if (pressed) i = (i + int(v.size())) % int(v.size());
        return v[size_t(std::clamp(i, 0, int(v.size()) - 1))];
    };
    const auto realign = [] {
        std::lock_guard lk(sHouseMutex);
        sHouse.realign = true;
    };
    if (sMenu.feel) {
        const int last = int(feelRows().size()) - 1;
        const auto test = [](int place) { sTryGear = ((sTryGear >> 8) + 1) << 8 | uint64_t(place & 255); };
        if (row == kStrength) sChoice.shake = next({0, 1, 2, 3}, sChoice.shake), sBuzzAt = SDL_GetTicks();
        else if (row == kTry && !pressed) sChoice.tried = (sChoice.tried + by + kTryCount) % kTryCount;
        else if (!pressed) return;
        else if (row == kHandsTry) sBuzzAt = SDL_GetTicks();
        else if (row == kTry) feelHit(kTries[sChoice.tried].kind, kTries[sChoice.tried].angle, kTries[sChoice.tried].row);
        else if (row == last) {
            sMenu.feel = false, sMenu.row = rowOf(kShake);
            if (sStartOn) sMenu.open = false;
        } else if (row == last - 1) test(255);
        else {
            std::lock_guard lk(sGearMutex);
            if (const size_t i = size_t(row - kGearFirst); i < sGear.size()) test(sGear[i].place);
        }
        applyChoices();
        return;
    }
    if (sMenu.cheats) {
        switch (row) {
        case kSafe: sChoice.safe = !sChoice.safe; break;
        case kPower: sChoice.vacuum = next({1, 2, 3, 4}, sChoice.vacuum); break;
        case kWeak: sChoice.ghosts = next({1, 2, 3, 4}, sChoice.ghosts); break;
        case kHidden: sChoice.hidden = next({0, 1, 2}, sChoice.hidden); break;
        case kGo:
            if (!pressed) sChoice.place = (sChoice.place + by + kPlaceCount) % kPlaceCount;
            else {
                sGoTo = sChoice.place;
                say("going to: %s", kPlaces[sChoice.place].name);
                sMenu.open = false;
            }
            break;
        case kBack:
            if (pressed) sMenu.cheats = false, sMenu.row = rowOf(kCheats);
            break;
        default: break;
        }
        applyChoices();
        return;
    }
    if (row < 0 || row >= int(kPages[sMenu.page].size())) return;
    const auto toPage = [&](int page) {
        if (!pressed) return;
        const int was = sMenu.page;
        sMenu.page = page, sMenu.row = page ? 0 : rowOf(was == 1 ? kToMoving : was == 2 ? kToHands : kToPicture);
        const auto rows = menuRows();
        while (!rows[size_t(sMenu.row)].usable) sMenu.row++;  // (Back always is)
    };
    switch (kPages[sMenu.page][size_t(row)]) {
    case kHandRow: sChoice.lefty = !sChoice.lefty; break;
    case kFlip: sChoice.invert = !sChoice.invert; break;
    case kSharpRow: sChoice.sharp = next({0, 1, 2, 3, 4}, sChoice.sharp); break;
    case kTextSizeRow: sChoice.textSize = next({70, 85, 100, 115, 130, 150}, sChoice.textSize); break;
    case kTextAwayRow: sChoice.textAway = next({0, 1, 2}, sChoice.textAway); break;
    case kHeartsRow: sChoice.hearts = !sChoice.hearts; break;
    case kLampRow: sChoice.lamp = next({0, 1, 2, 3}, sChoice.lamp); break;
    case kStoryRow: sChoice.story = !sChoice.story; break;
    case kToMoving: toPage(1); break;
    case kToHands: toPage(2); break;
    case kToPicture: toPage(3); break;
    case kToMain: toPage(0); break;
    case kView: sChoice.first = !sChoice.first; realign(); break;
    case kTurning: sChoice.smooth = !sChoice.smooth; break;
    case kTurnBy:
        if (sChoice.smooth) sChoice.speed = next({45, 60, 90, 120, 150, 180}, sChoice.speed);
        else sChoice.step = next({15, 30, 45, 60, 90}, sChoice.step);
        break;
    case kTunnelRow: sChoice.tunnel = next({0, 1, 2, 3}, sChoice.tunnel); break;
    case kPosition: sChoice.standing = !sChoice.standing; realign(); break;
    case kHeight: sChoice.lift = std::clamp(sChoice.lift + 5 * by, -60, 60); break;
    case kAim: sChoice.hand = !sChoice.hand; break;
    case kBeam: sChoice.beam = next({0, 1, 2, 3}, sChoice.beam); break;
    case kCut: sChoice.cut = next({0, 1, 2}, sChoice.cut); break;
    case kHitLook: sChoice.hit = next({0, 1, 2}, sChoice.hit); break;
    case kSteady: sChoice.steady = !sChoice.steady; break;
    case kNearWall: sChoice.nearWall = !sChoice.nearWall; break;
    case kTextures: recomp::texpacks::setOn(!recomp::texpacks::on()); break;
    case kShake:
        if (pressed) sMenu.feel = true, sMenu.row = kGearFirst;
        else sChoice.shake = next({0, 1, 2, 3}, sChoice.shake), sBuzzAt = SDL_GetTicks();  // felt at once
        break;
    case kToStart:
        if (!pressed) break;
        if (!sMenu.sure) sMenu.sure = true;
        else toStart();
        break;
    case kLook: if (pressed) realign(); break;
    case kCheats: if (pressed) sMenu.cheats = true, sMenu.row = 0; break;
    case kClose: if (pressed) sMenu.open = false; break;
    default: break;
    }
    applyChoices();
}
// The start screen's rows: moved here, changed by quest_setup.cpp.
void updateStart(XrVector2f s, bool a, bool b) {
    static bool stickDown = false;
    const float most = std::max(std::fabs(s.x), std::fabs(s.y));
    int by = 0, move = 0;
    if (most < 0.35f) stickDown = false;
    else if (most > 0.65f && !stickDown) {
        stickDown = true;
        if (std::fabs(s.y) > std::fabs(s.x)) move = s.y > 0 ? -1 : 1;
        else by = s.x > 0 ? 1 : -1;
    }
    if (!move && !by && !a && !b) return;
    std::lock_guard lk(sStart.m);
    const auto& rows = sStart.page.rows;
    const int n = int(rows.size());
    if (sStart.over || !n) return;
    tick();
    if (move) {
        for (int i = 0; i < n; i++) {
            sStart.row = (sStart.row + move + n) % n;
            if (rows[size_t(sStart.row)].usable) break;
        }
        sStart.redraw = true;
        return;
    }
    const int row = std::clamp(sStart.row, 0, n - 1);
    if (!b && !rows[size_t(row)].usable) return;
    if (!b && rows[size_t(row)].opens == 1) {
        if (!a) return;
        sMenu.open = sMenu.feel = sMenu.redraw = true;
        sMenu.cheats = false;
        sMenu.row = kGearFirst;
        sMenu.pose = kStartPose;
        return;
    }
    sStart.done.push_back({row, by, a, b});
}
// True while the game must not see the controllers.
bool updateMenu(XrVector2f m, XrVector2f c) {
    static bool xDown = false, aDown = false, bDown = false, startDown = false, stickDown = false;
    static uint64_t startAt = 0;
    const uint64_t alive = sAliveAt, now = std::max<uint64_t>(SDL_GetTicks(), alive);
    const bool x = button(aX), a = button(aA), b = button(aB), start = button(aStart);
    const bool xNow = x && !xDown, aNow = a && !aDown, bNow = b && !bDown, startNow = start && !startDown;
    xDown = x, aDown = a, bDown = b, startDown = start;
    if (sStartOn && !sMenu.open) {
        if (sMenu.waitUp) sMenu.waitUp = x || a || b || start;
        else updateStart(std::hypot(m.x, m.y) > std::hypot(c.x, c.y) ? m : c, aNow, bNow);
        return true;
    }
    // Paused: Start was pressed in play and Luigi has stood still in time since.
    if (startNow && !sMenu.open && now - alive < 200) startAt = now;
    if (startAt && !sMenu.paused && now - alive > 300) {
        sMenu.paused = true;
        sMenu.cardPose = ahead(1.5f, 0.62f);
    }
    if (startAt && now - alive < 100 && now - startAt > (sMenu.paused ? 0 : 1500)) startAt = 0, sMenu.paused = false;

    if (sMenu.waitUp) {  // the buttons that closed it are let go first
        if (x || a || b || start) return true;
        sMenu.waitUp = false;
    }
    if (!sMenu.open) {
        if (xNow && (sMenu.paused || amount(aGripL) > 0.5f)) {
            sMenu.open = sMenu.redraw = true;
            sMenu.row = 0;
            sMenu.cheats = sMenu.feel = sMenu.sure = false;
            sMenu.page = 0;
            sMenu.pose = ahead(1.15f, 0.08f);
            stickDown = true;
            tick();
            return true;
        }
        return sMenu.paused && x;
    }
    const XrVector2f s = std::hypot(m.x, m.y) > std::hypot(c.x, c.y) ? m : c;
    const float most = std::max(std::fabs(s.x), std::fabs(s.y));
    int by = 0, move = 0;
    if (most < 0.35f) stickDown = false;
    else if (most > 0.65f && !stickDown) {
        stickDown = true;
        if (std::fabs(s.y) > std::fabs(s.x)) move = s.y > 0 ? -1 : 1;
        else by = s.x > 0 ? 1 : -1;
    }
    const auto rows = menuRows();
    if (move) {
        do sMenu.row = (sMenu.row + move + int(rows.size())) % int(rows.size());
        while (!rows[size_t(sMenu.row)].usable);
        sMenu.sure = false;
    }
    if (sMenu.row >= int(rows.size())) sMenu.row = int(rows.size()) - 1;  // (gear can go away)
    if (sGearNew.exchange(false) && sMenu.feel) sMenu.redraw = true;
    if (by || aNow) changeRow(sMenu.row, by ? by : 1, aNow);
    if (bNow && sMenu.page && !sMenu.cheats && !sMenu.feel) {  // back to the first page
        changeRow(int(kPages[sMenu.page].size()) - 1, 1, true);
        sMenu.redraw = true;
        tick();
    } else if (bNow || xNow || startNow) sMenu.open = false;
    if (move || by || aNow) sMenu.redraw = true, tick();
    if (!sMenu.open) {
        sMenu.waitUp = true;
        saveChoices();
    }
    return true;
}

// Left grip held: the right stick, A and B are not the game's. True while it is held.
bool adjust(XrVector2f c) {
    static bool held = false, changed = false;
    const bool now = amount(aGripL) > (held ? 0.35f : 0.65f);
    if (now) {
        // A: the screen or first person. B: first person: look where Luigi looks, from where the head is now.
        static bool aDown = true, bDown = true;
        if (!held) aDown = bDown = true;  // pressed before the grip: not meant for this
        const bool aNow = button(aA), bNow = button(aB);
        if ((aNow && !aDown) || (bNow && !bDown)) {
            if (aNow && !aDown) sChoice.first = !sChoice.first;
            applyChoices();
            {
                std::lock_guard lk(sHouseMutex);
                sHouse.realign = true;
            }
            changed = true;
            tick();
        }
        aDown = aNow;
        bDown = bNow;
        if (sChoice.first) {
        } else if (std::fabs(c.y) > 0.35f && std::fabs(c.y) > std::fabs(c.x)) {
            sChoice.depth = std::clamp(sChoice.depth + c.y * 0.6f / sHz, 0.0f, 1.6f);
            changed = true;
        } else if (std::fabs(c.x) > 0.35f) {
            sChoice.width = std::clamp(sChoice.width + c.x * 2.0f / sHz, 2.5f, 9.0f);
            changed = true;
        }
    } else if (held && changed) {
        saveChoices();
        changed = false;
    }
    held = now;
    return now;
}

void updatePad(float dt) {  // dt: seconds of the display's time since the last call
    QuestPad p{};
    if (sFocused) {
        const XrActiveActionSet as{sSet, XR_NULL_PATH};
        XrActionsSyncInfo sy{XR_TYPE_ACTIONS_SYNC_INFO};
        sy.countActiveActionSets = 1;
        sy.activeActionSets = &as;
        if (XR_SUCCEEDED(xrSyncActions(sSession, &sy))) {
            const XrVector2f m = stick(aMove);
            XrVector2f c = stick(aAim);
            // A or B still down from the grip's use stays away from the game until it is let go.
            static bool swallow = false;
            const bool grip = !sMenu.open && !sStartOn && adjust(c), anyAB = button(aA) || button(aB);
            swallow = grip || (swallow && anyAB);
            if (grip) c = {0.0f, 0.0f};
            else if (sChoice.invert && SDL_GetTicks() - sAliveAt < 300) c.y = -c.y;  // aiming only, not in the game's menus
            const bool menu = updateMenu(m, stick(aAim));
            // First person: the right stick's sides turn the player, by steps or smoothly.
            static bool turned = false;
            float rate = 0;
            if (sHouseOn && !grip && !menu) {
                if (sChoice.smooth) {
                    if (std::fabs(c.x) > 0.2f) {
                        const float push = std::copysign((std::fabs(c.x) - 0.2f) / 0.8f, c.x);
                        rate = -push * float(sChoice.speed) * 0.01745329f;
                    }
                } else if (!turned && std::fabs(c.x) > 0.65f && std::fabs(c.x) > std::fabs(c.y)) {
                    turned = true;
                    std::lock_guard lk(sHouseMutex);
                    turnPlayer((c.x > 0 ? -0.01745329f : 0.01745329f) * float(sChoice.step));
                    sHouse.turns++;
                }
                c.x = 0.0f;
            }
            {
                std::lock_guard lk(sHouseMutex);
                if (sHouse.mirror) rate = -rate;
                sHouse.rate += (rate - sHouse.rate) * std::min(dt / 0.05f, 1.0f);  // starts and stops softly
                if (rate == 0 && std::fabs(sHouse.rate) < 0.03f) sHouse.rate = 0;
                if (!sHouseOn) sHouse.rate = 0;
                if (sHouse.rate != 0) turnHouse(sHouse, sHouse.rate * dt);
                sTurning = sHouse.rate != 0;
            }
            if (std::fabs(stick(aAim).x) < 0.35f) turned = false;
            p = {m.x, m.y, c.x, c.y, amount(sLefty ? aTrigR : aTrigL), amount(sLefty ? aTrigL : aTrigR), !swallow && button(aA), !swallow && button(aB), button(aX), button(aY), !grip && button(aR3), button(aStart)};
            // The Game Boy Horror: its buttons in play; large in the hand, that hand works it: X is A, Y is B, and the stick
            // with the grip held is the other stick.
            static bool pressed = true, letGo = false;
            const bool xy = button(aX) || button(aY), up = sBoyUp;
            if (sHouseOn && !menu && !up && xy && !pressed && (p.x || p.y)) sBoyPress = SDL_GetTicks();
            pressed = xy;
            // From its opening until the player is back in the room; a button still down then would open it again.
            static bool boy = false, spent = false;
            boy = up || (boy && !sHouseOn && sFirst);
            spent = xy && (boy || spent);
            if (!boy) {
                letGo = false;
                if (spent) p.x = p.y = false;
            } else {
                letGo = letGo || !xy;
                p.x = p.y = false;
                if (letGo && button(aX)) p.a = true;
                if (letGo && button(aY)) p.b = true;
                if (grip) p.aimX = p.moveX, p.aimY = p.moveY, p.moveX = p.moveY = 0;
            }
            {  // the flashlight's button: the game has it off while B is held
                static bool off = false, down = true;
                const bool now = sChoice.lamp > 1 ? amount(aGripR) > (down ? 0.35f : 0.65f) : p.b;
                const uint64_t t = SDL_GetTicks(), alive = sAliveAt;
                const bool his = t < alive + 300;  // Luigi is the player's, not a menu's or a scene's
                bool talks;
                {
                    std::lock_guard lk(sTextMutex);
                    talks = sText.at && t < sText.at + 200;  // (B goes on, there)
                }
                const bool plays = his && !menu && !boy && !swallow && !talks;
                if (!his || !(sChoice.lamp & 1)) off = false;
                else if (plays && now && !down) off = !off, tick();
                down = now;
                if (plays && sChoice.lamp == 1) p.b = off;
                else if (plays && sChoice.lamp == 2) p.b = p.b || now;
                else if (plays && sChoice.lamp == 3) p.b = p.b || off;
            }
            if (menu) p = {};
        }
    }
    {
        std::lock_guard lk(sPadMutex);
        sPad = p;
    }
    sVacuum = p.r > 0.3f || p.l > 0.3f;
    sSucks = p.r > 0.3f;
    sPadLive = true;
    static bool said = false;
    if (!said && (p.a || p.b || p.x || p.y || p.z || p.start || p.l > 0.5f || p.r > 0.5f)) {
        said = true;
        say("controller buttons arrive");
    }
    // The controllers: the left, the right.
    static float gives[2] = {};
    static uint64_t since = 0;
    const int f = feels();
    float want[2] = {};
    const auto atLeast = [&](float left, float right) { want[0] = std::max(want[0], left), want[1] = std::max(want[1], right); };
    if (f & (kFeelHit | kFeelAfter)) {  // more on the side it came from
        const float hard = sHitHard * (f & kFeelHit ? 1.0f : 0.35f), side = sHitSide;
        atLeast(hard * (0.6f - 0.4f * side), hard * (0.6f + 0.4f * side));
    }
    if (f & kFeelRumble) atLeast(0.4f, 0.5f);
    const auto mine = [&](float other, float vacuum) { sLefty ? atLeast(vacuum, other) : atLeast(other, vacuum); };
    if (f & kFeelGhost) mine(0.15f, 0.45f);
    if (f & kFeelAir) mine(0, 0.08f);
    if (f & kFeelRing) mine(0.5f, 0);
    const uint64_t now = SDL_GetTicks(), buzz = sBuzzAt;
    if (buzz && now < buzz + 350) atLeast(0.65f, 0.65f);
    const bool again = now - since > 120;
    for (int i = 0; i < 2; i++) {
        want[i] = std::min(want[i] * feelStrength(), 1.0f);
        if (std::fabs(want[i] - gives[i]) < 0.02f && !(again && want[i] > 0)) continue;
        XrHapticActionInfo hi{XR_TYPE_HAPTIC_ACTION_INFO};
        hi.action = aRumble;
        hi.subactionPath = sHands[i];
        gives[i] = want[i];
        if (want[i] <= 0) {
            xrStopHapticFeedback(sSession, &hi);
            continue;
        }
        XrHapticVibration v{XR_TYPE_HAPTIC_VIBRATION};
        v.amplitude = want[i];
        v.duration = 200000000;  // renewed before its end
        v.frequency = XR_FREQUENCY_UNSPECIFIED;
        xrApplyHapticFeedback(sSession, &hi, reinterpret_cast<const XrHapticBaseHeader*>(&v));
        static bool said = false;
        if (!said && !sMenu.open) said = true, say("the controllers vibrate (%d)", f);
    }
    if (again) since = now;
}

GLuint textureFor(AHardwareBuffer* buffer) {
    for (const Imported& c : sImported)
        if (c.buffer == buffer) return c.texture;
    const EGLint attr[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
    const EGLClientBuffer client = pClientBuffer(buffer);
    Imported c{buffer, client ? pCreateImage(sDisplay, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, client, attr) : EGL_NO_IMAGE_KHR, 0};
    if (c.image == EGL_NO_IMAGE_KHR) {
        say("a picture buffer could not be used (0x%x)", eglGetError());
        return 0;
    }
    AHardwareBuffer_acquire(buffer);
    glGenTextures(1, &c.texture);
    glBindTexture(GL_TEXTURE_2D, c.texture);
    pImageTexture(GL_TEXTURE_2D, GLeglImageOES(c.image));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    while (sImported.size() >= 6) {
        const Imported old = sImported.front();
        glDeleteTextures(1, &old.texture);
        pDestroyImage(sDisplay, old.image);
        AHardwareBuffer_release(old.buffer);
        sImported.erase(sImported.begin());
    }
    sImported.push_back(c);
    return c.texture;
}

bool ensureSwapchain(Pictures& p, uint32_t w, uint32_t h) {
    if (p.chain && w == p.w && h == p.h) return true;
    if (p.chain) {
        glDeleteFramebuffers(GLsizei(p.fbos.size()), p.fbos.data());
        xrDestroySwapchain(p.chain);
        p.chain = XR_NULL_HANDLE;
        p.have = false;
    }
    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    ci.format = sSrgb ? GL_SRGB8_ALPHA8 : GL_RGBA8;
    ci.sampleCount = ci.faceCount = ci.arraySize = ci.mipCount = 1;
    ci.width = w;
    ci.height = h;
    if (!ok(xrCreateSwapchain(sSession, &ci, &p.chain), "xrCreateSwapchain")) return false;
    uint32_t n = 0;
    xrEnumerateSwapchainImages(p.chain, 0, &n, nullptr);
    p.images.assign(n, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
    xrEnumerateSwapchainImages(p.chain, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(p.images.data()));
    p.fbos.assign(n, 0);
    glGenFramebuffers(GLsizei(n), p.fbos.data());
    for (uint32_t i = 0; i < n; i++) {
        glBindFramebuffer(GL_FRAMEBUFFER, p.fbos[i]);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, p.images[i].image, 0);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    p.w = w;
    p.h = h;
    say("screen picture %ux%u", w, h);
    return true;
}

// The copy is done: from now on this is the picture. (Released earlier, the headset would wait for the graphics chip, busy
// with the game's next frame, and could not even turn the one before in the meantime.)
void arrived() {
    if (!sComing.on) return;
    sComing.on = false;
    XrSwapchainImageReleaseInfo re{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    xrReleaseSwapchainImage(sComing.to.chain, &re);
    Pictures& to = sPictures[sComing.kind];
    if (to.chain && to.chain != sComing.to.chain) {  // of another size
        glDeleteFramebuffers(GLsizei(to.fbos.size()), to.fbos.data());
        xrDestroySwapchain(to.chain);
    }
    to = sComing.to;
    to.have = true;
    to.sideBySide = sComing.sideBySide;
    to.tag = sComing.tag;
    to.tall = sComing.tall;
    to.hands = sComing.hands;
    if (sComing.stereo != sStereo) say("picture: %s", sComing.stereo ? "3D" : "flat");
    sKind = sComing.kind;
    sStereo = sComing.stereo;
    sHavePicture = true;
    if (to.tag.house) {  // it stays for three refreshes; their middle
        const float lead = float(double(SDL_GetTicksNS() - to.tag.placed) * 1e-9) + 1 / sHz;
        if (lead > 0 && lead < 0.3f) sLead = sLead + (std::clamp(lead, 0.015f, 0.13f) - sLead) * 0.1f;
    }
    if (++sShown == 1 || sShown % 900 == 0) say("picture %u shown (%u skipped, %u came late); %.0f ms from placing it to its middle; hands' part %.0f%%", sShown, sSkipped, sLate, sLead * 1000, sHandPart * 100);
}
// Never waits for the game's GPU work: a frame that is still being drawn is shown at a later refresh.
// The part of the hands' picture that is used, in OpenGL's points of a picture with both eyes' over their room's.
XrRect2Di handRect(const Tag& tag, int eye, int32_t w, int32_t h, int32_t more = 0) {
    const uint8_t* b = tag.box[eye];
    if (b[2] <= b[0] || b[3] <= b[1]) return {{eye * w, 0}, {w, h}};
    const int32_t x0 = std::max(b[0] * w / 255 - more, 0), x1 = std::min(b[2] * w / 255 + more, w);
    const int32_t y0 = std::max(h - b[3] * h / 255 - more, 0), y1 = std::min(h - b[1] * h / 255 + more, h);
    return {{eye * w + x0, y0}, {std::max(x1 - x0, 1), std::max(y1 - y0, 1)}};
}
bool copyNewest() {
    if (sReading != EGL_NO_SYNC_KHR) {
        if (pClientWaitSync(sDisplay, sReading, EGL_SYNC_FLUSH_COMMANDS_BIT_KHR, 0) == EGL_TIMEOUT_EXPIRED_KHR) return sHavePicture;
        pDestroySync(sDisplay, sReading);
        sReading = EGL_NO_SYNC_KHR;
        aurora_xr_present_done();
        arrived();
    }
    if (!sHeld) {
        if (!aurora_xr_present_take(&sHeldFrame)) return sHavePicture;
        AHardwareBuffer_acquire(sHeldFrame.buffer);
        sHeld = true;
    }
    if (sHeldFrame.syncFd >= 0) {
        pollfd p{sHeldFrame.syncFd, POLLIN, 0};
        if (poll(&p, 1, 0) == 0) return sHavePicture;
    }
    const AuroraXrFrame f = sHeldFrame;
    sHeld = false;
    if (sLastSerial && f.serial > sLastSerial + 1) sSkipped += f.serial - sLastSerial - 1;
    sLastSerial = f.serial;
    if (f.syncFd >= 0) {
        const EGLint attr[] = {EGL_SYNC_NATIVE_FENCE_FD_ANDROID, f.syncFd, EGL_NONE};
        const EGLSyncKHR fence = pCreateSync(sDisplay, EGL_SYNC_NATIVE_FENCE_ANDROID, attr);
        if (fence != EGL_NO_SYNC_KHR) {  // EGL owns the file now
            pWaitSync(sDisplay, fence, 0);
            pDestroySync(sDisplay, fence);
        } else {
            close(f.syncFd);
        }
    }
    const GLuint tex = textureFor(f.buffer);
    Tag tag;
    std::memcpy(&tag, f.tag, sizeof(tag));
    const int kind = tag.house ? 1 : 0;
    Pictures to = sPictures[kind];
    if (to.w != f.width || to.h != f.height) to = Pictures{};  // a new one next to it; it is shown until this one is there
    if (tex && ensureSwapchain(to, f.width, f.height)) {
        uint32_t i = 0;
        XrSwapchainImageAcquireInfo ac{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        XrSwapchainImageWaitInfo wa{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        wa.timeout = XR_INFINITE_DURATION;
        if (ok(xrAcquireSwapchainImage(to.chain, &ac, &i), "xrAcquireSwapchainImage")) {
            const bool ready = ok(xrWaitSwapchainImage(to.chain, &wa), "xrWaitSwapchainImage");
            if (ready) {
                glBindFramebuffer(GL_FRAMEBUFFER, to.fbos[i]);
                glViewport(0, 0, GLsizei(to.w), GLsizei(to.h));
                glDisable(GL_BLEND);
                glDisable(GL_DEPTH_TEST);
                glDisable(GL_CULL_FACE);
                glUseProgram(sProgram);
                glUniform1i(sLinear, sSrgb ? 1 : 0);
                glUniform1i(sTall, f.tall ? 1 : 0);
                glActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, tex);
                if (f.tall && !f.hands) {  // nothing in the lower half
                    glEnable(GL_SCISSOR_TEST);
                    glScissor(0, GLint(to.h / 2), GLsizei(to.w), GLsizei(to.h - to.h / 2));
                }
                if (f.tall && f.hands) {  // the room, then of the hands' picture only what is used
                    if (f.whole) std::memset(tag.box, 0, sizeof(tag.box));
                    glEnable(GL_SCISSOR_TEST);
                    for (int eye = 0; eye < 2; eye++) {
                        const XrRect2Di r = handRect(tag, eye, int32_t(to.w / 2), int32_t(to.h / 2), 3);
                        glScissor(r.offset.x, r.offset.y, r.extent.width, r.extent.height);
                        glDrawArrays(GL_TRIANGLES, 0, 3);
                    }
                    glScissor(0, GLint(to.h / 2), GLsizei(to.w), GLsizei(to.h - to.h / 2));
                }
                glDrawArrays(GL_TRIANGLES, 0, 3);
                glDisable(GL_SCISSOR_TEST);
                glBindFramebuffer(GL_FRAMEBUFFER, 0);
                sComing.on = true;
                sComing.kind = kind;
                sComing.to = to;
                sComing.tag = tag;
                sComing.stereo = f.stereo;
                sComing.sideBySide = f.sideBySide;
                sComing.tall = f.tall;
                sComing.hands = f.hands;
            }
        }
    }
    sReading = pCreateSync(sDisplay, EGL_SYNC_FENCE_KHR, nullptr);
    glFlush();
    AHardwareBuffer_release(f.buffer);
    if (sReading == EGL_NO_SYNC_KHR) {
        glFinish();
        aurora_xr_present_done();
        arrived();
    } else if (pClientWaitSync(sDisplay, sReading, EGL_SYNC_FLUSH_COMMANDS_BIT_KHR, 2500000) != EGL_TIMEOUT_EXPIRED_KHR) {  // mostly at once
        pDestroySync(sDisplay, sReading);
        sReading = EGL_NO_SYNC_KHR;
        aurora_xr_present_done();
        arrived();
    } else {
        sLate++;
    }
    return sHavePicture;
}

// A still picture of its own on a quad (the menu, its card, the vignette).
struct Panel {
    XrSwapchain chain = XR_NULL_HANDLE;
    std::vector<XrSwapchainImageOpenGLESKHR> images;
    int w = 0, h = 0;
    bool failed = false, ready = false;
    bool show(const questmenu::Picture& p) {
        if (failed) return false;
        if (!chain) {
            XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
            ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
            ci.format = sSrgb ? GL_SRGB8_ALPHA8 : GL_RGBA8;
            ci.sampleCount = ci.faceCount = ci.arraySize = ci.mipCount = 1;
            ci.width = uint32_t(w = p.w);
            ci.height = uint32_t(h = p.h);
            uint32_t n = 0;
            if (!ok(xrCreateSwapchain(sSession, &ci, &chain), "panel")) {
                chain = XR_NULL_HANDLE;
                failed = true;
                return false;
            }
            xrEnumerateSwapchainImages(chain, 0, &n, nullptr);
            images.assign(n, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
            xrEnumerateSwapchainImages(chain, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data()));
        }
        uint32_t i = 0;
        XrSwapchainImageAcquireInfo ac{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        XrSwapchainImageWaitInfo wa{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        wa.timeout = XR_INFINITE_DURATION;
        if (!ok(xrAcquireSwapchainImage(chain, &ac, &i), "panel image")) return false;
        const bool can = ok(xrWaitSwapchainImage(chain, &wa), "panel wait");
        if (can) {
            std::vector<uint8_t> up(p.px.size());  // OpenGL's first row is the bottom one
            const size_t row = size_t(p.w) * 4;
            for (int y = 0; y < p.h; y++) std::memcpy(&up[size_t(y) * row], &p.px[size_t(p.h - 1 - y) * row], row);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, images[i].image);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, p.w, p.h, GL_RGBA, GL_UNSIGNED_BYTE, up.data());
            glBindTexture(GL_TEXTURE_2D, 0);
        }
        XrSwapchainImageReleaseInfo re{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        xrReleaseSwapchainImage(chain, &re);
        return ready = ready || can;
    }
    XrCompositionLayerQuad quad(XrSpace space, const XrPosef& pose, float width) const {
        XrCompositionLayerQuad q{XR_TYPE_COMPOSITION_LAYER_QUAD};
        q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT | XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
        q.space = space;
        q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        q.subImage.swapchain = chain;
        q.subImage.imageRect = {{0, 0}, {w, h}};
        q.pose = pose;
        q.size = {width, width * float(h) / float(w)};
        return q;
    }
};

const questmenu::Font& menuFont() {
    static questmenu::Font font;
    static bool tried = false;
    if (!tried) {
        tried = true;
        for (const char* p : {"/system/fonts/Roboto-Regular.ttf", "/system/fonts/RobotoStatic-Regular.ttf", "/system/fonts/DroidSans.ttf",
                              "/system/fonts/NotoSans-Regular.ttf", "/system/fonts/SourceSansPro-Regular.ttf"})
            if (font.load(p)) {
                say("menu font %s", p);
                break;
            }
        if (!font.good) say("no font for the VR options");
    }
    return font;
}

// The vignette, the menu and its card over the game's picture; returns how many layers it added.
uint32_t addPanels(const XrCompositionLayerBaseHeader** layers, bool first) {
    static Panel tunnel, menu, card, hit;
    static XrCompositionLayerQuad quads[6];
    uint32_t n = 0;
    const auto put = [&](const XrCompositionLayerQuad& q) {
        quads[n] = q;
        layers[n] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quads[n]);
        n++;
    };
    // The clear part closes to so many degrees from the middle while the player moves without moving himself.
    static const float kDegrees[] = {70, 47, 38, 29};
    static float now = 70;
    const bool moves = first && (sTurning || sWalking || sPace > 0.05f) && !sMenu.open;
    const float want = moves ? kDegrees[sChoice.tunnel] : 70.0f;
    now += (want - now) * (want < now ? 0.09f : 0.05f);
    if (first && sChoice.tunnel && now < 66 && sHeadSpace && (tunnel.ready || tunnel.show(questmenu::drawTunnel()))) {
        constexpr float kAway = 2.0f;
        put(tunnel.quad(sHeadSpace, {{0, 0, 0, 1}, {0, 0, -kAway}}, 2 * kAway * std::tan(now * 0.01745329f) / questmenu::kTunnelHole));
    }
    // A hit: red that fades within 0.6 s. The next one waits for its end, so that it never flickers.
    static uint64_t red = 0;
    const uint64_t ms = SDL_GetTicks(), hurt = sHitAt;
    if (first && sHitLook > 0 && hurt > red && ms > red + 700 && ms < hurt + 150) red = ms;
    if (first && red && ms < red + 600 && !sMenu.open && sHeadSpace) {
        const float left = 1.0f - float(ms - red) / 600.0f;
        if (hit.show(questmenu::drawHit(left * left))) put(hit.quad(sHeadSpace, {{0, 0, 0, 1}, {0, 0, -2.0f}}, 8.6f));
    }
    static Panel start;
    if (sStartOn && !sMenu.open) {
        std::lock_guard lk(sStart.m);
        if (sStart.redraw || !start.ready) {
            std::vector<questmenu::Row> rows;
            for (const auto& r : sStart.page.rows) rows.push_back({r.name, r.value, r.help, r.usable});
            start.show(questmenu::drawMenu(menuFont(), rows, sStart.row, sStart.page.title.c_str(), 1390, sStart.page.notes, sStart.page.foot.c_str()));
            sStart.redraw = false;
        }
        if (start.ready) put(start.quad(sSpace, kStartPose, 1.0f));
    } else if (sMenu.open) {
        if (sMenu.redraw || !menu.ready) {
            menu.show(questmenu::drawMenu(menuFont(), menuRows(), sMenu.row, sMenu.feel ? "Haptics" : sMenu.cheats ? "Cheats" : kPageNames[sMenu.page], questmenu::kMenuH, {}, sMenu.page && !sMenu.feel && !sMenu.cheats ? "Stick: choose and change     A: press     B: back" : questmenu::kMenuFoot));
            sMenu.redraw = false;
        }
        if (menu.ready) put(menu.quad(sSpace, sMenu.pose, 0.92f));
    } else if (sMenu.paused) {
        if (card.ready || card.show(questmenu::drawCard(menuFont(), "VR options: press X"))) put(card.quad(sSpace, sMenu.cardPose, 0.55f));
    }
    return n;
}

// The Game Boy Horror large in the hand: the same as the display's one there in play, grown out of it. `grown`: 0 to 1.
// Gives its layer, and where its screen is.
XrVector3f sBoyTop{};  // the middle of its upper edge
uint32_t addBoy(const XrCompositionLayerBaseHeader** layers, float grown, XrPosef& screen, float& width, const XrPosef* where = nullptr, bool frame = false) {  // frame: without its screen
    static Panel body, around;
    static XrCompositionLayerQuad quad, over;
    static questart::Art art;
    static bool drawn = false;
    {
        std::lock_guard lk(sArtMutex);
        if (sArtNew) {
            if (body.chain) xrDestroySwapchain(body.chain);
            if (around.chain) xrDestroySwapchain(around.chain);
            body = around = Panel{};
            art = sArt;
            sArtNew = drawn = false;
        }
    }
    if (!drawn) {
        drawn = true;
        questmenu::Picture p = questmenu::drawHandheld();
        if (art.w > 0) {
            const int k = std::clamp(960 / std::max(art.w, art.h), 1, 6);  // it is a small picture: smoothly enlarged
            p = questmenu::Picture(art.w * k, art.h * k);
            questart::enlarge(art.px, art.w, art.h, k, p.px);
            const float w = float(p.w), h = float(p.h);
            p.box(art.hole[0] * w, art.hole[1] * h, art.hole[2] * w, art.hole[3] * h, 2.0f * float(k), 0x0B0D0B, 1);
        } else {
            art.hole[0] = 0.09f, art.hole[1] = 0.1f, art.hole[2] = 0.91f, art.hole[3] = 0.62f;
        }
        body.show(p);
        for (int y = int(art.hole[1] * float(p.h)); y < int(art.hole[3] * float(p.h)); y++)
            for (int x = int(art.hole[0] * float(p.w)); x < int(art.hole[2] * float(p.w)); x++) p.px[(size_t(y) * size_t(p.w) + size_t(x)) * 4 + 3] = 0;
        around.show(p);
    }
    if (!body.ready || (frame && !around.ready)) return 0;
    XrPosef at = ahead(0.6f, 0.12f);
    {
        std::lock_guard lk(sHouseMutex);
        if (sHouse.leftValid) at = heldPose(sHouse.leftPose, kBoyOver);
    }
    if (where) at = *where;
    const BoyAt b = boyAt(at, grown);
    sBoyTop = b.top;
    XrCompositionLayerQuad& q = frame ? over : quad;
    q = (frame ? around : body).quad(sSpace, b.body, b.wide);
    layers[0] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&q);
    width = b.screenWide;
    screen = {b.body.orientation, add(b.screen, turn(b.body.orientation, {0, 0, 0.003f}))};
    return 1;
}

// The screen of the Game Boy the game draws around its map and view: 416x312 from 112,84 of 640x480 (fn_8002AC8C), with the
// 4:3 picture in the middle of the wide one; without a narrow edge that the drawn frame covers. Left, top, right, bottom.
constexpr float kBoyEdge = 6;
constexpr float kBoyScreen[4] = {0.5f + (112 + kBoyEdge - 320) * 0.75f / 640, (84 + kBoyEdge * 0.75f) / 480, 0.5f + (528 - kBoyEdge - 320) * 0.75f / 640,
                                 (396 - kBoyEdge * 0.75f) / 480};

// While the Game Boy is up, a window with text of the game's picture `all` (its middle would lie on the held screen, the rest
// be cut off): over the Game Boy, upright, turned to the player.
bool textQuad(XrCompositionLayerQuad& quad, const XrSwapchainSubImage& all) {
    float box[4];
    uint64_t since, at;
    {
        std::lock_guard lk(sTextMutex);
        std::memcpy(box, sText.box, sizeof(box));
        since = sText.since, at = sText.at;
    }
    const uint64_t now = std::max(uint64_t(SDL_GetTicks()), at);
    if (!at || now - at > 90 || now - since < 50) return false;  // (the picture is that much older)
    const float w = float(all.imageRect.extent.width), h = float(all.imageRect.extent.height), wide = box[2] - box[0], high = box[3] - box[1];
    XrRect2Di r = all.imageRect;
    r.offset.x += int32_t(box[0] * w);
    r.offset.y += int32_t((1 - box[3]) * h);  // OpenGL's first row is the bottom one
    r.extent = {int32_t(wide * w), int32_t(high * h)};
    if (r.extent.width < 8 || r.extent.height < 8) return false;
    static uint64_t said = 0;
    if (said != since && now - since > 600) {
        said = since;
        say("text over the Game Boy: %.2f to %.2f, %.2f to %.2f", box[0], box[2], box[1], box[3]);
    }
    const float kWhole = 0.68f * float(sTextSize) / 100;  // metres the whole picture would be wide: a window of text 0.38
    quad.size = {wide * kWhole, high * kWhole * 9 / 16};
    const XrVector3f place = add(sBoyTop, {0, 0.03f + quad.size.height / 2, 0});
    XrVector3f eyes;
    {
        std::lock_guard lk(sHouseMutex);
        eyes = headAt(sHouse);
    }
    const float x = eyes.x - place.x, y = eyes.y - place.y, z = eyes.z - place.z;
    const float yaw = std::atan2(x, z) / 2, pitch = -std::atan2(y, std::max(std::hypot(x, z), 0.05f)) / 2;
    const float sy = std::sin(yaw), cy = std::cos(yaw), sp = std::sin(pitch), cp = std::cos(pitch);
    quad.space = sSpace;
    quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    quad.subImage = all;
    quad.subImage.imageRect = r;
    quad.pose = {{cy * sp, sy * cp, -sy * sp, cy * cp}, place};
    return true;
}

// Each picture of the game has to stay for the same number of refreshes, or things move in jerks. In play that is 30 a second
// and 90 Hz; on the screens where the game runs at 60 the display goes to 120.
void matchRate() {
    static uint64_t from = 0;
    static uint32_t first = 0, shown = 0;
    static int fast = 0, slow = 0, stays = 0, counts[4] = {};
    if (sShown != shown) {  // for the log: how long the last picture stayed
        if (stays > 0 && sKind == 0) counts[std::min(stays, 4) - 1]++;
        shown = sShown, stays = 0;
    }
    stays++;
    const uint64_t now = SDL_GetTicksNS();
    const double passed = double(now - from) * 1e-9;
    const bool room = sHavePicture && sKind == 1;
    if (passed >= 0.5) {
        const double fps = passed < 1.0 && sLastSerial >= first ? double(sLastSerial - first) / passed : 0;
        from = now, first = sLastSerial;
        fast = !room && fps > 52 && fps < 68 ? fast + 1 : 0;
        slow = fps < 45 ? slow + 1 : 0;
    }
    if (room) fast = 0;
    const bool up = sHz < 100 && sFastThere && fast >= 2, down = sHz > 100 && (room || slow >= 4);
    if (!up && !down) return;
    const float hz = up ? kFastHz : kRefreshHz;
    if (!ok(pRequestRate(sSession, hz), "refresh rate")) {
        sFastThere = false;
        return;
    }
    say("display at %.0f Hz (the game's pictures stayed for 1, 2, 3, more refreshes: %d, %d, %d, %d times; %u skipped so far)", hz, counts[0], counts[1], counts[2], counts[3], sSkipped);
    std::fill(counts, counts + 4, 0);
    sHz = hz;
    fast = slow = stays = 0;
}

void runFrame() {
    XrFrameWaitInfo wi{XR_TYPE_FRAME_WAIT_INFO};
    XrFrameState fs{XR_TYPE_FRAME_STATE};
    if (!ok(xrWaitFrame(sSession, &wi, &fs), "xrWaitFrame")) {
        usleep(10000);
        return;
    }
    XrFrameBeginInfo bi{XR_TYPE_FRAME_BEGIN_INFO};
    if (!ok(xrBeginFrame(sSession, &bi), "xrBeginFrame")) return;
    static XrTime before = 0;
    const float passed = before ? float(double(fs.predictedDisplayTime - before) * 1e-9) : 1 / sHz;
    before = fs.predictedDisplayTime;
    updatePad(std::clamp(passed, 0.0f, 0.1f));
    updateStereo(fs.predictedDisplayTime);
    XrCompositionLayerQuad quads[2] = {{XR_TYPE_COMPOSITION_LAYER_QUAD}, {XR_TYPE_COMPOSITION_LAYER_QUAD}}, text{XR_TYPE_COMPOSITION_LAYER_QUAD};
    XrCompositionLayerProjection room{XR_TYPE_COMPOSITION_LAYER_PROJECTION}, hands{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerProjectionView handViews[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
    XrCompositionLayerProjectionView views[2] = {{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW}};
    const XrCompositionLayerBaseHeader* layers[12];
    uint32_t count = 0;
    bool inRoom = false;
    const auto part = [](const Pictures& p, int eye, bool below = false) {
        const int32_t w = p.sideBySide ? int32_t(p.w / 2) : int32_t(p.w);
        XrSwapchainSubImage sub{};
        sub.swapchain = p.chain;
        const int32_t high = p.tall ? int32_t(p.h / 2) : int32_t(p.h);
        sub.imageRect = {{eye * w, p.tall && !below ? high : 0}, {w, high}};  // OpenGL's first row is the bottom one
        return sub;
    };
    const auto showRoom = [&](const Pictures& p, bool still) {  // drawn for these eyes; the compositor corrects the head's turn since
        float angle = 0;
        XrVector3f at{};
        bool turned = false;
        if (!still) {
            std::lock_guard lk(sHouseMutex);
            turned = turnedSince(p.tag, angle, at);
        }
        for (int eye = 0; eye < 2; eye++) {
            views[eye].pose = turned ? turnedPose(p.tag.pose[eye], angle, at) : p.tag.pose[eye];
            views[eye].fov = p.tag.fov[eye];
            views[eye].subImage = part(p, eye);
        }
        room.space = sSpace;
        room.viewCount = 2;
        room.views = views;
        layers[count++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&room);
        // The hands and the display are the player's: they stay where he has them while the room turns.
        if (still || !p.hands) return;
        // The Game Boy with the professor on it, where it was when this picture was placed: once behind the hands' picture, which
        // has him, and its frame once more before it, so that the hands do not lie on it.
        CallAt c{};
        XrPosef boyAtNow{};
        float boyWide = 0;
        {
            {
                std::lock_guard lk(sHouseMutex);
                for (const CallAt& one : sCalls)
                    if (one.placed && one.placed == p.tag.placed) c = one;
            }
            if (c.placed) count += addBoy(layers + count, c.grown, boyAtNow, boyWide, &c.hand);
        }
        for (int eye = 0; eye < 2; eye++) {
            handViews[eye].pose = p.tag.pose[eye];
            // Only where they are: the headset lays this over the room 90 times a second.
            handViews[eye].subImage = part(p, eye, true);
            const int32_t w = handViews[eye].subImage.imageRect.extent.width, h = handViews[eye].subImage.imageRect.extent.height;
            const XrRect2Di r = handRect(p.tag, eye, w, h);
            handViews[eye].subImage.imageRect = r;
            const XrFovf& f = p.tag.fov[eye];
            const float l = std::tan(f.angleLeft), d = std::tan(f.angleDown), wide = std::tan(f.angleRight) - l, high = std::tan(f.angleUp) - d;
            const float x = float(r.offset.x - eye * w) / float(w), y = float(r.offset.y) / float(h);
            handViews[eye].fov = {std::atan(l + wide * x), std::atan(l + wide * (x + float(r.extent.width) / float(w))),
                                  std::atan(d + high * (y + float(r.extent.height) / float(h))), std::atan(d + high * y)};
            sHandPart = sHandPart * 0.995f + 0.005f * float(r.extent.width) * float(r.extent.height) / (float(w) * float(h));
        }
        hands.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        hands.space = sSpace;
        hands.viewCount = 2;
        hands.views = handViews;
        layers[count++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&hands);
        if (c.placed) count += addBoy(layers + count, c.grown, boyAtNow, boyWide, &c.hand, true);
    };
    static float grown = 0;
    if (fs.shouldRender && copyNewest() && sPictures[sKind].have) {
        if (sStartOn) {
            std::lock_guard lk(sStart.m);
            if (sStart.over) sStartOn = false;
        }
        const Pictures& p = sPictures[sKind];
        const uint64_t drawnAt = sBoyAt, pressAt = sBoyPress, now = std::max({uint64_t(SDL_GetTicks()), drawnAt, pressAt});
        // It is open, or on the way there or back: the game fades in between.
        const bool open = sKind == 0 && sFirst && sPictures[1].have && !sMenu.open &&
                          ((drawnAt && now - drawnAt < 1200) || (pressAt && now - pressAt < 1000));
        sBoyUp = open;
        grown = std::clamp(grown + (open ? 1.0f : -1.0f) / (0.3f * sHz), 0.0f, 1.0f);
        XrPosef screen{};
        float screenWide = 0;
        if (sKind == 1) {
            showRoom(p, false);
            inRoom = true;
            grown = 0;
            if (pressAt && now - pressAt < 620) count += addBoy(layers + count, 0, screen, screenWide);
        } else {
            XrPosef pose{{0, 0, 0, 1}, {0.0f, 0.0f, -kScreenDistance}};
            float width = sChoice.width;
            float aspect = float(p.tall ? p.h / 2 : p.h) / float(p.sideBySide ? p.w / 2 : p.w);
            if (aspect > 0.8f) aspect = 2208.0f / 4128.0f;  // first person's square pictures: the screens in them are wide ones
            bool crop = false;
            if (open) {  // in the hand, the room around it as it was
                showRoom(sPictures[1], true);
                if (addBoy(layers + count, grown, screen, screenWide)) count++, pose = screen, width = screenWide, aspect = 0.75f, crop = true;
            }
            for (int eye = 0; eye < 2; eye++) {
                XrCompositionLayerQuad& quad = quads[eye];
                quad.space = sSpace;
                quad.eyeVisibility = sStereo ? (eye ? XR_EYE_VISIBILITY_RIGHT : XR_EYE_VISIBILITY_LEFT) : XR_EYE_VISIBILITY_BOTH;
                quad.subImage = part(p, sStereo ? eye : 0);
                if (crop) {  // the game draws a Game Boy around its map: only what is on that one's screen (kBoyScreen)
                    XrRect2Di& r = quad.subImage.imageRect;
                    const float w = float(r.extent.width), h = float(r.extent.height);
                    r.offset.x += int32_t(kBoyScreen[0] * w);
                    r.offset.y += int32_t((1 - kBoyScreen[3]) * h);  // OpenGL's first row is the bottom one
                    r.extent = {int32_t((kBoyScreen[2] - kBoyScreen[0]) * w), int32_t((kBoyScreen[3] - kBoyScreen[1]) * h)};
                }
                quad.pose = pose;
                quad.size = {width, width * aspect};
                layers[count++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad);
                if (!sStereo) break;
            }
            if (crop && textQuad(text, part(p, 0))) layers[count++] = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&text);
        }
    }
    if (count || (sStartOn && fs.shouldRender)) count += addPanels(layers + count, inRoom);
    XrCompositionLayerSettingsFB sharper{XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB};
    sharper.layerFlags = XR_COMPOSITION_LAYER_SETTINGS_NORMAL_SHARPENING_BIT_FB;
    if (sHasSettings) {
        room.next = &sharper;
    }
    XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
    ei.displayTime = fs.predictedDisplayTime;
    ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    ei.layerCount = count;
    ei.layers = layers;
    ok(xrEndFrame(sSession, &ei), "xrEndFrame");
    matchRate();
}

void threadMain() {
    JNIEnv* env = nullptr;
    if (sVm) sVm->AttachCurrentThread(&env, nullptr);
    if (!initGl() || !initSession() || !initActions()) {
        say("the headset part could not start");
        aurora_xr_present_enable(false);
        return;
    }
    say("ready, waiting for the headset");
    while (!sOver) {
        pollEvents();
        if (sRunning) runFrame();
        else usleep(10000);
    }
    if (sVm) sVm->DetachCurrentThread();
}
}  // namespace

bool questXrStart() {
    if (const char* e = std::getenv("LQ_XR"); e && *e == '0') return false;
    if (!initInstance()) {
        say("no headset: the game stays in its window");
        return false;
    }
    // Android also lists the Touch controllers as a gamepad that sends nothing useful in VR.
    SDL_SetHint(SDL_HINT_JOYSTICK_BLACKLIST_DEVICES, "0x2833/0x0160,0x2833/0x13A0");
    loadChoices();
    static const AuroraXrScene kScene{houseWanted, houseLatch, housePlace, [] {
        std::lock_guard lk(sHouseMutex);
        return sHouse.mirror;
    }};
    aurora_xr_set_scene(&kScene);
    sStarted = true;
    std::thread(threadMain).detach();
    return true;
}
bool questXrOn() { return sStarted; }
void questStart(const QuestStartPage& page, int row) {
    std::lock_guard lk(sStart.m);
    sStart.page = page;
    sStart.row = std::clamp(row, 0, std::max(int(page.rows.size()) - 1, 0));
    for (size_t i = 0; i < page.rows.size() && !page.rows[size_t(sStart.row)].usable; i++) sStart.row = (sStart.row + 1) % int(page.rows.size());
    sStart.redraw = sStart.on = true;
    sStart.done.clear();
    sStartOn = true;
}
bool questStartNext(QuestStartEvent& e) {
    std::lock_guard lk(sStart.m);
    if (sStart.done.empty()) return false;
    e = sStart.done.front();
    sStart.done.erase(sStart.done.begin());
    return true;
}
void questStartOver() {
    QuestStartPage p;
    p.title = "LMQuest";
    p.notes = {"Starting Luigi's Mansion...", "The first time after an update this can take a minute or more"};
    p.foot = "";
    questStart(p, 0);
    std::lock_guard lk(sStart.m);
    sStart.over = true;
}
bool questXrPad(QuestPad& out) {
    if (!sPadLive) return false;
    std::lock_guard lk(sPadMutex);
    out = sPad;
    return true;
}
float questCullMargin() { return sHouseOn ? 6.0f : 1.0f; }  // the whole room, wherever the game's camera looks
bool questFirstMode() { return sFirst; }
bool questFirstNow() { return sHouseOn; }
bool questMirrorNow() {
    if (!sHouseOn) return false;
    std::lock_guard lk(sHouseMutex);
    return sHouse.mirror;
}
void questWalk(float& x, float& y) {
    sWalking = x * x + y * y > 0.15f * 0.15f;
    if (!sHouseOn || !sWalking) return;
    std::lock_guard a(sSceneMutex);
    std::lock_guard b(sHouseMutex);
    if (sHouse.mirror) x = -x;
    const float yaw = headYaw(asGame(sHouse)) + sHouse.turn;  // the player's, in the game's world
    // The way he wants to go there, then seen from the game's camera, which the stick means.
    const float wx = x * std::cos(yaw) - y * std::sin(yaw), wz = -x * std::sin(yaw) - y * std::cos(yaw);
    float rx = sScene.view[0][0], rz = sScene.view[0][2];  // the camera's right
    const float n = std::hypot(rx, rz);
    if (n < 0.1f) return;
    rx /= n;
    rz /= n;
    x = wx * rx + wz * rz;
    y = wx * rz - wz * rx;  // ahead = up x right
}
int questFace(float& x, float& z) {
    if (!sHouseOn) return 0;
    std::lock_guard lk(sHouseMutex);
    if (sHouse.realign) return 0;
    const bool hand = sHandAims && sHouse.handValid && std::hypot(sHouse.hand.x, sHouse.hand.z) > 0.2f;
    if (sWalking && !hand) return 0;
    const House h = asGame(sHouse);
    const float yaw = (hand ? std::atan2(-h.hand.x, -h.hand.z) : headYaw(h)) + h.turn;
    x = -std::sin(yaw);
    z = -std::cos(yaw);
    return sWalking && !sVacuum ? 2 : 1;
}
bool questTilt(float& up) {
    if (!sHouseOn || !sHandAims || sArm) return false;
    std::lock_guard lk(sHouseMutex);
    if (!sHouse.handValid) return false;
    up = std::asin(std::clamp(sHouse.hand.y, -1.0f, 1.0f));
    return true;
}
bool questHand(int left, const float feet[3], float at[3], float forward[3], float up[3]) {
    if (!sHouseOn || (!left && !sHandAims)) return false;
    std::lock_guard lk(sHouseMutex);
    const House now = asGame(sHandHouse);
    if (!(left ? now.leftValid : now.handValid) || sHouse.realign || now.realign) return false;
    const XrPosef& hand = left ? now.leftPose : now.handPose;
    // Stage to world, the other way round than housePlace.
    const XrVector3f from = sub(hand.position, {now.anchor.x, now.anchor.y - now.lift, now.anchor.z});
    const XrVector3f p = times(aboutUp(from, now.turn), 1 / kUnit);
    const XrVector3f f = aboutUp(turn(hand.orientation, {0, 0, -1}), now.turn), u = aboutUp(turn(hand.orientation, {0, 1, 0}), now.turn);
    at[0] = feet[0] + now.eased.x + p.x;
    at[1] = feet[1] + now.eased.y + kEyesUp + p.y;
    at[2] = feet[2] + now.eased.z + p.z;
    forward[0] = f.x, forward[1] = f.y, forward[2] = f.z;
    up[0] = u.x, up[1] = u.y, up[2] = u.z;
    return true;
}
bool questEyes(const float feet[3], float at[3]) {
    if (!sHouseOn) return false;
    std::lock_guard lk(sHouseMutex);
    const House now = asGame(sHandHouse);
    if (!now.eyesValid || sHouse.realign || now.realign) return false;
    const XrVector3f from = sub(headAt(now), {now.anchor.x, now.anchor.y - now.lift, now.anchor.z});  // as for the hands
    const XrVector3f p = times(aboutUp(from, now.turn), 1 / kUnit);
    at[0] = feet[0] + now.eased.x + p.x;
    at[1] = feet[1] + now.eased.y + kEyesUp + p.y;
    at[2] = feet[2] + now.eased.z + p.z;
    return true;
}
float questBeam() {
    static const float kStrength[] = {0, 0.5f, 1.0f, 1.9f};
    return kStrength[std::clamp(sBeam.load(), 0, 3)];
}
bool questSucking() { return sSucks; }
QuestCheats questCheats() { return {sSafe, float(sPower), 1.0f / float(std::max(sWeak.load(), 1))}; }
int questSharp() { return sSharp; }
bool questHeartsHeld() { return sHearts; }
bool questStoryInside() { return sStoryInside; }
bool questLefty() { return sLefty; }
bool questGoTo(int& map, int& point) {
    const int i = sGoTo.exchange(-1);
    if (i < 0 || i >= kPlaceCount) return false;
    map = kPlaces[i].map;
    point = kPlaces[i].point;
    return true;
}
int questHidden() { return sHidden; }
void questHouseMirror(bool on) { sWantsMirror = on; }
void questMirrored() { sMirroredAt = SDL_GetTicks(); }
bool questPulling() { return sVacuum; }
void questBoyBox(const float box[4]) {  // game thread
    std::lock_guard lk(sSceneMutex);
    for (int i = 0; i < 4; i++) sScene.boy[i] = box[i];
}
void questBoyArt(const questart::Art& art) {
    std::lock_guard lk(sArtMutex);
    sArt = art;
    sArtNew = true;
    std::memcpy(sBoyShape.hole, art.hole, sizeof(art.hole));
    sBoyShape.ratio = float(art.h) / float(std::max(art.w, 1));
    sBoyShape.part = art.part, sBoyShape.offX = art.offX, sBoyShape.offY = art.offY;
}
void questArm(bool follows) { sArm = follows; }
const char* questHitName(int kind) {
    static const char* const names[kHitKinds] = {"all over", "a punch", "a big blow", "a bite", "fire", "ice", "water", "a shock", "a grab"};
    return names[std::clamp(kind, 0, kHitKinds - 1)];
}
int questHit(int kind, const float* from, const float feet[3], const float front[2]) {
    int angle = -999, row = 1;
    if (from) {
        float yaw = std::atan2(-front[0], -front[1]);  // the big screen: as Luigi stands
        bool mirror = false;
        if (sHouseOn) {
            std::lock_guard lk(sHouseMutex);
            mirror = sHouse.mirror;
            yaw = headYaw(asGame(sHouse)) + sHouse.turn;  // as the player does
        } else if (const uint64_t m = sMirroredAt; m && SDL_GetTicks() < m + 120) {
            mirror = true;
        }
        const float x = from[0] - feet[0], z = from[2] - feet[2];
        const float ahead = -x * std::sin(yaw) - z * std::cos(yaw), right = x * std::cos(yaw) - z * std::sin(yaw);
        if (std::hypot(x, z) > 1) angle = int(std::lround(std::atan2(right, ahead) * 57.29578f));
        if (mirror && angle != -999) angle = -angle;  // as he sees it
        row = std::clamp(int(std::lround((130.0f - (from[1] - feet[1])) / 25.0f)), 0, 3);  // the chest: 130 to 55 above the floor
    }
    feelHit(kind, angle, row);
    return angle;
}
void questHolds() { sHoldsAt = SDL_GetTicks(); }
bool questHandsBlink() { return sHitLook != 1; }
bool questCalling() {
    std::lock_guard lk(sTextMutex);
    return sCall.at && SDL_GetTicks() < sCall.at + 150;
}
bool questStands() { return questCalling() || SDL_GetTicks() > sAliveAt + 350; }
void questCallBox(const float box[4]) {
    std::lock_guard lk(sTextMutex);
    if (SDL_GetTicks() > sCall.at + 1000) sRingsAt = SDL_GetTicks(), say("the professor calls: his picture %.2f to %.2f, %.2f to %.2f", box[0], box[1], box[2], box[3]);
    sCall.at = SDL_GetTicks();
    std::memcpy(sCall.box, box, sizeof(sCall.box));
}
void questTextWindow(const float box[4]) {
    const uint64_t now = SDL_GetTicks();
    const float to[4] = {box[0] / 2 + 0.5f, 0.5f - box[3] / 2, box[1] / 2 + 0.5f, 0.5f - box[2] / 2};
    std::lock_guard lk(sTextMutex);
    if (now - sText.at > 200) sText.since = now;
    sText.at = now;
    for (int i = 0; i < 4; i++) sText.box[i] = std::clamp(to[i], 0.0f, 1.0f);
}
void questBoy() {
    const uint64_t now = SDL_GetTicks();
    static bool said = false;
    if (!said) said = true, say("the Game Boy Horror is up");
    sBoyAt = now;
}
void questAlive() {
    sAliveAt = SDL_GetTicks();
    std::lock_guard lk(sHouseMutex);
    for (int i = 3; i > 0; i--) sHandsWere[i] = sHandsWere[i - 1];
    sHandsWere[0] = {sHouse.handPose, sHouse.leftPose};
    sHandHouse = sHouse;
}
bool questNearWall() { return sNearWall; }
void questScene(const QuestScene& scene) {
    std::lock_guard lk(sSceneMutex);
    float boy[4];
    std::memcpy(boy, sScene.boy, sizeof(boy));  // of the frame before, until this one's display is drawn
    sScene = scene;
    std::memcpy(sScene.boy, boy, sizeof(boy));
    {
        std::lock_guard hl(sHouseMutex);
        const House& h = sHandHouse;  // as questHand has it
        const float own[8] = {h.eyesValid && !h.realign && !sHouse.realign ? 1.0f : 0.0f, h.turn, scene.feet[0] + h.eased.x, scene.feet[1] + h.eased.y + kEyesUp,
                              scene.feet[2] + h.eased.z, h.anchor.x, h.anchor.y - h.lift, h.anchor.z};
        std::memcpy(sScene.own, own, sizeof(own));
    }
    sSceneNew = true;
}
void questRumble(bool on) { sRumbleOn = on; }
void questCamera(float distance) {
    if (distance > 1.0f && distance < 1e6f) sFocus = distance;
}

// Feel.java
extern "C" JNIEXPORT jint JNICALL Java_com_luigiquest_Feel_nativeFeel(JNIEnv*, jclass) {
    const int f = feels();
    return sFocused ? f | (sLefty ? 64 : 0) | int(feelStrength() * 100) << 8 : 0;
}
extern "C" JNIEXPORT jlong JNICALL Java_com_luigiquest_Feel_nativeTry(JNIEnv*, jclass) { return jlong(sTryGear.load()); }
// `state`: how the Player app is; `gear`: a line for each piece: place, battery, 1 connected, name, with tabs between.
extern "C" JNIEXPORT void JNICALL Java_com_luigiquest_Feel_nativeGear(JNIEnv* env, jclass, jstring state, jstring gear) {
    const auto text = [env](jstring s) {
        std::string t;
        if (const char* c = s ? env->GetStringUTFChars(s, nullptr) : nullptr) t = c, env->ReleaseStringUTFChars(s, c);
        return t;
    };
    const std::string all = text(gear);
    std::vector<Gear> now;
    for (size_t at = 0; at < all.size();) {
        const size_t end = std::min(all.find('\n', at), all.size());
        const std::string line = all.substr(at, end - at);
        at = end + 1;
        Gear g{};
        int on = 0, name = 0;
        if (std::sscanf(line.c_str(), "%d\t%d\t%d\t%n", &g.place, &g.battery, &on, &name) < 3) continue;
        g.on = on != 0;
        if (name) g.name = line.substr(size_t(name));
        now.push_back(g);
    }
    std::lock_guard lk(sGearMutex);
    sGear = std::move(now);
    sGearState = text(state);
    sGearNew = true;
}
extern "C" JNIEXPORT jlong JNICALL Java_com_luigiquest_Feel_nativeHit(JNIEnv*, jclass) { return jlong(sHit.load()); }
extern "C" JNIEXPORT void JNICALL Java_com_luigiquest_Feel_nativeSay(JNIEnv* env, jclass, jstring text) {
    if (const char* s = text ? env->GetStringUTFChars(text, nullptr) : nullptr) {
        say("%s", s);
        env->ReleaseStringUTFChars(text, s);
    }
}
