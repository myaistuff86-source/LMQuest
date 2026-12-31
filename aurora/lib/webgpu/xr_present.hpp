#pragma once
#include <aurora/xr.h>


// XR presentation (WakerQuest patch 0023, include/aurora/xr.h): the present pass's target when an XR
// layer has enabled it. Android only; elsewhere active() is always false.

#include <webgpu/webgpu_cpp.h>

#include <cstdint>

namespace aurora::webgpu::xr_present {

// Set by gpu.cpp when the device was created with the features the buffers need.
extern bool g_supported;

// Whether this frame goes to the XR buffers (enabled, supported, and the copy pipeline's format
// is the buffers' RGBA8Unorm).
bool active() noexcept;
// The headset is off (aurora_xr_present_hold): the application is paused.
bool held() noexcept;
// On the render worker: a target of the given size to draw the frame into, or a null view (the
// frame then goes to the surface as usual). Each begin() is followed by end() after the submit.
wgpu::TextureView begin(uint32_t width, uint32_t height) noexcept;
// On the render worker, after the queue submit: publishes the frame to the XR layer.
void end(bool sideBySide = false, bool stereo = false, const unsigned char* tag = nullptr, bool tall = false,
         bool hands = false, bool whole = false) noexcept;
bool layer_wanted() noexcept; // aurora_xr_set_layer
bool layer_rests() noexcept;  // aurora_xr_rest_layer
// Stereoscopic 3D settings (aurora_xr_set_stereo): wanted only while active().
bool stereo_wanted() noexcept;
float stereo_a() noexcept;
float stereo_b() noexcept;
float stereo_limit() noexcept;
const AuroraXrScene* scene() noexcept;
// Drops the buffers (device shutdown).
void shutdown() noexcept;

} // namespace aurora::webgpu::xr_present
