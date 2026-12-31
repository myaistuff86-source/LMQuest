// The Quest's controllers in a flat window: Android gets a pointer (the trigger is a click, the stick
// scrolls) and B as "back", not a gamepad. Until the VR version reads the controllers itself, these become
// GameCube buttons here. The log lists what the system really sends (the first events of each kind).
#include "quest_xr.h"
namespace recomp {
bool questTalking();  // tags.cpp
}

#include <SDL3/SDL_events.h>
#include <atomic>
#include <chrono>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <jni.h>

#include <dolphin/pad.h>

namespace {
using Clock = std::chrono::steady_clock;
long long nowMs() { return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count(); }

struct Button {
    u16 bit;
    std::atomic<bool> down{false};
    std::atomic<long long> since{-100000};
    explicit Button(u16 b) : bit(b) {}
    void set(bool d) {
        if (d && !down) since = nowMs();
        down = d;
    }
    bool on() const { return down || nowMs() - since < 100; }  // a quick click still lasts a few frames
};
Button sStart{PAD_BUTTON_START}, sA{PAD_BUTTON_A}, sB{PAD_BUTTON_B}, sX{PAD_BUTTON_X}, sY{PAD_BUTTON_Y}, sZ{PAD_TRIGGER_Z};
Button* const kAll[] = {&sStart, &sA, &sB, &sX, &sY, &sZ};
std::atomic<float> sScrollX{0}, sScrollY{0};
std::atomic<long long> sScrollAt{-100000};
std::atomic<int> sLines{0};

void click(float x, bool down) {
    if (!down) {
        sStart.set(false);
        sA.set(false);
    } else {
        (x < 0.5f ? sStart : sA).set(true);
    }
}

bool SDLCALL watch(void*, SDL_Event* e) {
    switch (e->type) {
    case SDL_EVENT_FINGER_DOWN:
    case SDL_EVENT_FINGER_UP:
    case SDL_EVENT_FINGER_CANCELED:
        if (sLines++ < 60) std::printf("[input] SDL touch %x at %.2f,%.2f\n", e->type, e->tfinger.x, e->tfinger.y);
        click(e->tfinger.x, e->type == SDL_EVENT_FINGER_DOWN);
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP: {
        if (e->button.which == SDL_TOUCH_MOUSEID) break;
        int w = 1280, h = 0;
        if (SDL_Window* win = SDL_GetWindowFromID(e->button.windowID)) SDL_GetWindowSize(win, &w, &h);
        if (sLines++ < 60) std::printf("[input] SDL mouse button %d %s at %.0f of %d\n", e->button.button, e->button.down ? "down" : "up", e->button.x, w);
        click(e->button.x / float(w > 0 ? w : 1280), e->button.down);
        break;
    }
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        if (sLines++ < 60) std::printf("[input] SDL gamepad button %d\n", e->gbutton.button);
        break;
    default: break;
    }
    return true;
}
}  // namespace

void questInputStart() { SDL_AddEventWatch(watch, nullptr); }

// hle_pad.cpp: on top of what the port read for player 1.
void questPad(PADStatus& st) {
    if (questXrOn()) {
        QuestPad q;
        if (!questXrPad(q)) return;
        st = PADStatus{};
        st.err = PAD_ERR_NONE;
        const auto axes = [](float x, float y, s8& outX, s8& outY) {
            const float n = std::sqrt(x * x + y * y);
            if (n < 0.15f) return;
            const float k = std::min((n - 0.15f) / 0.8f, 1.0f) / n * 100.0f;  // the game clamps to its own octagon
            outX = s8(std::lround(x * k));
            outY = s8(std::lround(y * k));
        };
        if (!recomp::questTalking()) questWalk(q.moveX, q.moveY);
        axes(q.moveX, q.moveY, st.stickX, st.stickY);
        axes(q.aimX, q.aimY, st.substickX, st.substickY);
        if (float up; questTilt(up)) {  // the C stick holds the nozzle up or down: 40 degrees at its end
            const float a = std::fabs(up) < 0.07f ? 0.0f : std::min(std::fabs(up) / 0.7f, 1.0f);
            st.substickY = s8(std::lround(std::copysign(a > 0 ? 16.0f + 84.0f * a : 0.0f, -up)));
        }
        const auto trigger = [](float v) { return u8(std::lround(std::clamp((v - 0.05f) / 0.9f, 0.0f, 1.0f) * 255.0f)); };
        st.triggerLeft = trigger(q.l);
        st.triggerRight = trigger(q.r);
        if (q.l > 0.9f) st.button |= PAD_TRIGGER_L;
        if (q.r > 0.9f) st.button |= PAD_TRIGGER_R;
        if (q.a) st.button |= PAD_BUTTON_A, st.analogA = 255;
        if (q.b) st.button |= PAD_BUTTON_B, st.analogB = 255;
        if (q.x) st.button |= PAD_BUTTON_X;
        if (q.y) st.button |= PAD_BUTTON_Y;
        if (q.z) st.button |= PAD_TRIGGER_Z;
        if (q.start) st.button |= PAD_BUTTON_START;
        return;
    }
    u16 bits = 0;
    for (const Button* b : kAll)
        if (b->on()) bits |= b->bit;
    float x = 0, y = 0;
    if (nowMs() - sScrollAt < 150) x = sScrollX, y = sScrollY;
    if (!bits && x == 0 && y == 0) return;
    if (st.err != PAD_ERR_NONE) st = PADStatus{};
    st.button |= bits;
    const auto stick = [](float v) { return s8(v > 0.1f ? 80 : v < -0.1f ? -80 : 0); };
    if (x != 0 || y != 0) {
        st.stickX = stick(x);
        st.stickY = stick(y);
    }
}

extern "C" JNIEXPORT void JNICALL Java_com_luigiquest_LuigiActivity_nativeKey(JNIEnv*, jclass, jint code, jint source, jboolean down) {
    if (sLines++ < 60) std::printf("[input] key %d %s (source %x)\n", code, down ? "down" : "up", source);
    switch (code) {
    case 4: case 97: sB.set(down); break;                 // BACK, BUTTON_B
    case 96: case 23: case 66: sA.set(down); break;       // BUTTON_A, DPAD_CENTER, ENTER
    case 99: sX.set(down); break;
    case 100: sY.set(down); break;
    case 108: case 82: sStart.set(down); break;           // BUTTON_START, MENU
    case 102: case 103: sZ.set(down); break;              // L1, R1
    default: break;
    }
}

extern "C" JNIEXPORT void JNICALL Java_com_luigiquest_LuigiActivity_nativeMotion(JNIEnv*, jclass, jint action, jint source, jfloat x, jfloat y) {
    if (sLines++ < 60) std::printf("[input] motion %d (source %x) %.2f,%.2f\n", action, source, x, y);
    if (action == 8) {  // ACTION_SCROLL
        sScrollX = x;  // Android: +1 right, and +1 up
        sScrollY = y;
        sScrollAt = nowMs();
    }
}
