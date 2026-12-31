#pragma once

// Stereoscopic 3D for the XR presentation (WakerQuest patches 0024, 0025, include/aurora/xr.h).
//
// A stereo frame is encoded twice. The left eye is the frame as it is recorded (each pass encoded as
// it is sealed); at the end of the frame the EFB (the present source) is copied aside and every op
// of the frame packet is encoded again for the right eye. EFB copies and whatever samples the screen
// are thus redone with the right eye's picture. In both, the scene's perspective draws over the
// whole EFB carry the eye's shift in their immediates (DrawImmediateData::_pad, read by the GX
// vertex shader); everything else is drawn as recorded. All of this runs on the render worker.

#include <webgpu/webgpu_cpp.h>

#include <cstdint>


namespace aurora::webgpu {
struct TextureWithSampler;
}

namespace aurora::gfx::detail {
struct FramePacket;
struct RenderPass;
} // namespace aurora::gfx::detail

namespace aurora::gfx::stereo {

// In a draw's immediate current_pnmtx: drawn alike for both eyes (GX_AURORA_SET_MONO).
constexpr uint32_t MonoBit = 0x40000;
// Bits 19 and 20: what the draw belongs to (GX_AURORA_SET_PHASE): the main scene, the head-up display.
constexpr uint32_t SceneBit = 0x80000, HudBit = 0x100000;
// Bit 21 in a placed frame (which has no limit): the display's part that is held in the hand; of the scene, the
// player's own hands.
constexpr uint32_t HeldBit = 0x200000;
// Bit 22 in a placed frame: of the scene, drawn into the hands' picture.
constexpr uint32_t LayerBit = 0x400000;
// Bits 21..31 while a draw is shifted: the most the shift may be, as a share of clip.w (0.125 / 2048 each).
uint32_t limit_bits() noexcept;

// Render worker, at the start of a frame's encoding: whether its left eye is shifted.
void begin_frame(uint32_t placedWord) noexcept; // placedWord: Placed::word + 1, 0 for a frame that is not placed
// This frame's draws are encoded per eye (its left eye is shifted).
bool frame_active() noexcept;

// The dollhouse (AuroraXrScene). Host thread: begin_placed once a frame's recording has begun, whether it is one of
// these (its draws find the eyes' matrices in the storage buffer); latch_placed when it is recorded. Render worker:
// write_placed before the staging buffer is unmapped.
struct Placed {
  uint8_t* block = nullptr; // in the mapped staging buffer
  uint32_t word = 0;        // the first eye's place in the storage buffer, in words
  unsigned char camera[256] = {};
};
bool begin_placed() noexcept;
Placed latch_placed() noexcept;
bool recording_placed() noexcept; // while recording
bool recording_mirrored() noexcept; // its world is turned round, left for right: so are the sides of its triangles
uint32_t recorded_word() noexcept;
void write_placed(const Placed& placed) noexcept;
const unsigned char* placed_tag() noexcept; // the frame being presented; null: not one of these
// The right eye's replay is being encoded (passes skip their readbacks and GPU timing).
bool replaying() noexcept;

// render_pass: a pass begins, and its viewport is set; the draws that follow carry draw_word().
void begin_pass(const detail::RenderPass& pass) noexcept;
void set_viewport(float width, float height) noexcept;
void end_pass() noexcept;
// The value for DrawImmediateData::_pad: the eye's shift and the focus (two snorm16), 0 for none.
uint32_t draw_word(uint32_t currentPnMtx) noexcept;
// The hands' picture: in a placed frame the player's hands and the head-up display are left out of the room's picture and
// drawn into one of their own, which the headset shows over it without turning it along with the room. Drawn over black
// and over white: what of the ground shines through is its alpha.
bool drawn_now(uint32_t currentPnMtx, bool textured) noexcept; // whether the draw belongs to the picture being encoded
bool layer_wanted() noexcept;                                  // this frame has one (and something in it)
bool efb_pass() noexcept;
void begin_layer(bool on) noexcept;
struct LayerTargets {
  wgpu::TextureView color, resolve, depth, other; // other: the second target, when the scene has one
};
LayerTargets layer_targets(int eye, int ground, const detail::RenderPass& pass);
void drop_layer() noexcept;  // it can not be drawn: everything stays in the room's picture from now on
void note_layer() noexcept;  // both eyes' are encoded
bool layer_whole() noexcept; // the game fades: its colour lies over all of it, not only around the hands
bool layer_ready() noexcept; // the presented frame has one
void draw_layer(const wgpu::RenderPassEncoder& pass, int eye);
// When the left eye's work went to the GPU (steady clock, ns; 0: it was not sent on its own).
int64_t left_submit_ns() noexcept;
void set_left_submit_ns(int64_t ns) noexcept;

// Game thread (or the GX FIFO worker), before gfx::end_frame: whether this frame may be shown in
// stereo (nothing is drawn over it that has to be in both eyes alike, such as ImGui).
void request(bool stereo) noexcept;
bool take_request() noexcept;

// Render worker, in the end of a frame (encoding.cpp): copies the left eye's picture aside and
// encodes the frame again for the right eye. Afterwards presented() is true until the next frame.
void encode_right_eye(wgpu::CommandEncoder& cmd, detail::FramePacket& frame);
void set_presented(bool stereo) noexcept;
bool presented() noexcept;
// The left eye's picture of the last stereo frame (the present source's size and format).
const webgpu::TextureWithSampler& left_eye() noexcept;

// The eye being encoded, for the replay (encoding.cpp).
void set_eye(int eye) noexcept;
void copy_left_eye(wgpu::CommandEncoder& cmd);
void note_reused(uint32_t passes) noexcept; // for the log
void shutdown() noexcept;

} // namespace aurora::gfx::stereo
