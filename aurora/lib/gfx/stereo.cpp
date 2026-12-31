#include "stereo.hpp"

#include "frame_packet.hpp"
#include "recording.hpp"
#include "../internal.hpp"
#include "../webgpu/gpu.hpp"
#include "../webgpu/xr_present.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>

namespace aurora::gfx::stereo {
namespace {
Module Log("aurora::3d");

// Render worker state
int g_eye = 0;               // 0 mono, -1 left, +1 right
bool g_frameActive = false;  // this frame's left eye was shifted
bool g_replaying = false;
bool g_presented = false;
uint32_t g_limitBits = 0;
uint32_t g_placedWord = 0; // this frame: the eyes' matrices + 1; 0: not placed
bool g_tagValid = false;
AuroraXrPlace g_place{};
bool g_recordedMirror = false;
Placed g_recorded; // host thread writes it before and after recording; the FIFO thread reads it in between
constexpr uint32_t EyeWords = sizeof(AuroraXrEye) / 4;
static_assert(sizeof(AuroraXrEye) == 45 * 4);
float g_a = 0.f, g_b = 0.f;  // clip.x += eye * (a * w + b), latched per frame
int64_t g_leftSubmitNs = 0;
uint32_t g_reused = 0;
uint32_t g_shifted = 0, g_frames = 0;  // for the log
bool g_efbPass = false;
float g_passWidth = 0.f, g_passHeight = 0.f;
uint32_t g_word = 0;
webgpu::TextureWithSampler g_left;

bool g_layer = false;       // this frame has a picture of its own for the hands
bool g_noLayer = false;
bool g_layerPass = false;   // it is being encoded
bool g_layerFade = false;   // a plain colour was drawn over all of it
uint32_t g_fadeRun = 0;     // frames in a row with one
bool g_layerHud = false;    // the display was drawn in it
bool g_layerReady = false;
uint32_t g_layerDraws = 0;
struct {
  uint32_t width = 0, height = 0, samples = 0;
  wgpu::TextureFormat color{}, depth{}, other{};
  wgpu::TextureView view[2][2], multi, depthView, otherView; // by eye and ground
  wgpu::RenderPipeline pipeline;
  wgpu::Sampler sampler;
} g_hands;

std::atomic_bool g_request{false};

int16_t snorm16(float v) { return static_cast<int16_t>(std::lround(std::clamp(v, -1.f, 1.f) * 32767.f)); }

// unpack2x16snorm in the shader: x = the eye's a (the low 16 bits); y = sign(b) * sqrt(|b| / 512), so that
// large and small offsets both keep their precision.
uint32_t make_word(int eye) {
  const float a = static_cast<float>(eye) * g_a;
  const float b = static_cast<float>(eye) * g_b;
  const float y = std::copysign(std::sqrt(std::min(std::fabs(b), 512.f) / 512.f), b);
  const uint32_t word =
      static_cast<uint16_t>(snorm16(a)) | (static_cast<uint32_t>(static_cast<uint16_t>(snorm16(y))) << 16);
  return word != 0 ? word : 1u; // a non-zero word for "shift by nothing"
}
} // namespace

bool begin_placed() noexcept {
  g_recorded = {};
  const auto* scene = webgpu::xr_present::scene();
  if (scene == nullptr || !webgpu::xr_present::stereo_wanted() || !scene->wanted()) {
    return false;
  }
  static const AuroraXrEye none[2] = {};
  const auto range = push_storage(reinterpret_cast<const uint8_t*>(none), sizeof(none));
  if (range.size == 0) {
    return false;
  }
  g_recorded.block = storage_at(range);
  g_recorded.word = range.offset / 4;
  g_recordedMirror = scene->mirrored != nullptr && scene->mirrored();
  return true;
}
uint32_t recorded_word() noexcept { return g_recorded.word; }
bool recording_placed() noexcept { return g_recorded.block != nullptr; }
bool recording_mirrored() noexcept { return g_recorded.block != nullptr && g_recordedMirror; }
Placed latch_placed() noexcept {
  Placed placed = g_recorded;
  if (placed.block != nullptr) {
    webgpu::xr_present::scene()->latch(placed.camera);
  }
  g_recorded = {};
  return placed;
}
void write_placed(const Placed& placed) noexcept {
  g_tagValid = placed.block != nullptr;
  if (g_tagValid) {
    g_place = {};
    webgpu::xr_present::scene()->place(placed.camera, &g_place);
    std::memcpy(placed.block, g_place.eyes, sizeof(g_place.eyes));
  }
}
const unsigned char* placed_tag() noexcept { return g_tagValid ? g_place.tag : nullptr; }

void begin_frame(uint32_t placedWord) noexcept {
  g_placedWord = placedWord;
  g_frameActive = webgpu::xr_present::stereo_wanted();
  g_a = webgpu::xr_present::stereo_a();
  g_b = webgpu::xr_present::stereo_b();
  g_limitBits = static_cast<uint32_t>(
                    std::lround(std::clamp(webgpu::xr_present::stereo_limit() / 0.125f * 2048.f, 0.f, 2047.f)))
                << 21;
  if (placedWord != 0) {
    g_limitBits = 0;
  }
  if (g_frameActive && ++g_frames % 1800 == 1) {
    Log.info("3D: shift {:.4f}, offset {:.2f}; {} scene draws per eye and {} passes shared in the last frame", g_a, g_b,
             g_shifted, g_reused);
  }
  g_layer = !g_noLayer && placedWord != 0 && g_frameActive && webgpu::xr_present::layer_wanted() &&
            !webgpu::xr_present::layer_rests();
  g_layerPass = g_layerReady = false;
  g_layerFade = false;
  g_layerDraws = 0;
  g_shifted = 0;
  g_eye = g_frameActive ? -1 : 0;
  g_replaying = false;
  g_leftSubmitNs = 0;
}

uint32_t limit_bits() noexcept { return g_limitBits; }
bool frame_active() noexcept { return g_frameActive; }
bool replaying() noexcept { return g_replaying; }

void begin_pass(const detail::RenderPass& pass) noexcept {
  const auto& color = pass.colorAttachments[SceneColorAttachmentIndex];
  g_efbPass = g_eye != 0 && color.view && color.view.Get() == webgpu::g_frameBuffer.view.Get();
  g_passWidth = static_cast<float>(color.size.width);
  g_passHeight = static_cast<float>(color.size.height);
  g_word = 0;  // every pass sets its viewport first (recording.cpp)
}

void set_viewport(float width, float height) noexcept {
  // the scene: a viewport over (nearly) the whole EFB; partial ones (shadow maps, reflections and
  // other pictures drawn into a corner and copied out) stay as recorded
  const bool scene = g_efbPass && width >= 0.9f * g_passWidth && height >= 0.9f * g_passHeight;
  g_word = scene ? make_word(g_eye) : 0;
}

void end_pass() noexcept {
  g_efbPass = false;
  g_word = 0;
}

int64_t left_submit_ns() noexcept { return g_leftSubmitNs; }
void set_left_submit_ns(int64_t ns) noexcept { g_leftSubmitNs = ns; }

uint32_t draw_word(uint32_t currentPnMtx) noexcept {
  if ((currentPnMtx & MonoBit) != 0) {
    return 0;
  }
  if (g_word != 0 && !g_replaying) {
    ++g_shifted;
  }
  if (g_word != 0 && g_placedWord != 0) {
    if ((currentPnMtx & (SceneBit | HudBit)) == 0) {
      return 0;
    }
    return g_placedWord + (g_eye > 0 ? EyeWords : 0u);
  }
  return g_word;
}

void request(bool stereo) noexcept { g_request.store(stereo, std::memory_order_relaxed); }
bool take_request() noexcept { return g_request.load(std::memory_order_relaxed); }

void set_eye(int eye) noexcept {
  g_eye = eye;
  g_replaying = eye > 0;
}

void copy_left_eye(wgpu::CommandEncoder& cmd) {
  const auto& source = webgpu::present_source();
  if (!g_left.texture || g_left.size.width != source.size.width || g_left.size.height != source.size.height ||
      g_left.format != source.format) {
    g_left = webgpu::create_render_texture(source.size.width, source.size.height, false);
  }
  const wgpu::TexelCopyTextureInfo src{.texture = source.texture};
  const wgpu::TexelCopyTextureInfo dst{.texture = g_left.texture};
  const wgpu::Extent3D size{source.size.width, source.size.height, 1};
  cmd.CopyTextureToTexture(&src, &dst, &size);
}

void note_reused(uint32_t passes) noexcept { g_reused = passes; }

void set_presented(bool stereo) noexcept { g_presented = stereo; }
bool presented() noexcept { return g_presented; }
const webgpu::TextureWithSampler& left_eye() noexcept { return g_left; }

bool drawn_now(uint32_t currentPnMtx, bool textured) noexcept {
  if (!g_layer || g_word == 0) {
    return !g_layerPass;
  }
  const bool hud = (currentPnMtx & HudBit) != 0;
  const bool own = (currentPnMtx & MonoBit) == 0 && (hud || (currentPnMtx & LayerBit) != 0);
  if (!g_layerPass) {
    g_layerDraws += own ? 1 : 0;
    return !own;
  }
  g_layerHud |= own && hud;
  // A plain colour over the whole picture after the display (the game fades out or in) covers the hands too.
  const bool fade = g_layerHud && !textured && (currentPnMtx & (SceneBit | HudBit)) == 0;
  g_layerFade |= fade;
  return own || fade;
}
bool layer_wanted() noexcept { return g_layer && g_layerDraws != 0; }
bool efb_pass() noexcept { return g_efbPass; }
void begin_layer(bool on) noexcept {
  g_layerPass = on;
  g_layerHud = false;
}
LayerTargets layer_targets(int eye, int ground, const detail::RenderPass& pass) {
  const auto& color = pass.colorAttachments[SceneColorAttachmentIndex];
  const auto other = pass.colorAttachmentCount > 1 ? pass.colorAttachments[1].format : wgpu::TextureFormat::Undefined;
  auto& h = g_hands;
  if (!h.depthView || h.other != other || h.width != color.size.width || h.height != color.size.height || h.samples != pass.msaaSamples ||
      h.color != color.format || h.depth != pass.depthStencilFormat) {
    h.width = color.size.width;
    h.height = color.size.height;
    h.samples = pass.msaaSamples;
    h.color = color.format;
    h.depth = pass.depthStencilFormat;
    h.other = other;
    const auto make = [&](const char* label, wgpu::TextureFormat format, uint32_t samples, wgpu::TextureUsage usage) {
      const wgpu::TextureDescriptor desc{
          .label = label,
          .usage = wgpu::TextureUsage::RenderAttachment | usage,
          .dimension = wgpu::TextureDimension::e2D,
          .size = {h.width, h.height, 1},
          .format = format,
          .mipLevelCount = 1,
          .sampleCount = samples,
      };
      return webgpu::g_device.CreateTexture(&desc).CreateView();
    };
    for (auto& ofEye : h.view) {
      for (auto& view : ofEye) {
        view = make("Hands", h.color, 1, wgpu::TextureUsage::TextureBinding);
      }
    }
    h.multi = h.samples > 1 ? make("Hands, samples", h.color, h.samples, wgpu::TextureUsage::None) : wgpu::TextureView{};
    h.depthView = make("Hands, depth", h.depth, h.samples, wgpu::TextureUsage::None);
    h.otherView = other != wgpu::TextureFormat::Undefined ? make("Hands, other", other, h.samples, wgpu::TextureUsage::None) : wgpu::TextureView{};
    Log.info("the hands' picture: {}x{}", h.width, h.height);
  }
  const auto& view = h.view[eye][ground];
  return h.multi ? LayerTargets{h.multi, view, h.depthView, h.otherView} : LayerTargets{view, {}, h.depthView, h.otherView};
}
void drop_layer() noexcept {
  Log.warn("no picture of their own for the hands");
  g_noLayer = true;
}
void note_layer() noexcept {
  g_layerReady = true;
  g_fadeRun = g_layerFade ? g_fadeRun + 1 : 0;
}
// (One that is always there is not a fade but a clear quad.)
bool layer_whole() noexcept { return g_fadeRun != 0 && g_fadeRun <= 90; }
bool layer_ready() noexcept { return g_layerReady; }
void draw_layer(const wgpu::RenderPassEncoder& pass, int eye) {
  auto& h = g_hands;
  if (!h.pipeline) {
    wgpu::ShaderSourceWGSL source{};
    source.code = R"(@group(0) @binding(0) var samp: sampler;
@group(0) @binding(1) var on_black: texture_2d<f32>;
@group(0) @binding(2) var on_white: texture_2d<f32>;
struct Out { @builtin(position) pos: vec4f, @location(0) uv: vec2f }
@vertex fn vs_main(@builtin(vertex_index) i: u32) -> Out {
  let p = vec2f(f32((i << 1u) & 2u), f32(i & 2u));
  return Out(vec4f(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0), p);
}
@fragment fn fs_main(in: Out) -> @location(0) vec4f {
  let b = textureSampleLevel(on_black, samp, in.uv, 0.0).rgb;
  let through = textureSampleLevel(on_white, samp, in.uv, 0.0).rgb - b;
  let a = 1.0 - max(through.r, max(through.g, through.b));
  return vec4f(b, select(select(a, 0.0, a < 0.012), 1.0, a > 0.985));
}
)";
    const wgpu::ShaderModuleDescriptor moduleDesc{.nextInChain = &source, .label = "Hands"};
    const auto module = webgpu::g_device.CreateShaderModule(&moduleDesc);
    const wgpu::ColorTargetState target{.format = webgpu::g_graphicsConfig.surfaceConfiguration.format};
    const wgpu::FragmentState fragment{.module = module, .entryPoint = "fs_main", .targetCount = 1, .targets = &target};
    const wgpu::RenderPipelineDescriptor desc{
        .label = "Hands",
        .vertex = {.module = module, .entryPoint = "vs_main"},
        .primitive = {.topology = wgpu::PrimitiveTopology::TriangleList},
        .fragment = &fragment,
    };
    h.pipeline = webgpu::g_device.CreateRenderPipeline(&desc);
    const wgpu::SamplerDescriptor samplerDesc{
        .magFilter = wgpu::FilterMode::Linear,
        .minFilter = wgpu::FilterMode::Linear,
    };
    h.sampler = webgpu::g_device.CreateSampler(&samplerDesc);
  }
  const std::array entries{
      wgpu::BindGroupEntry{.binding = 0, .sampler = h.sampler},
      wgpu::BindGroupEntry{.binding = 1, .textureView = h.view[eye][0]},
      wgpu::BindGroupEntry{.binding = 2, .textureView = h.view[eye][1]},
  };
  const wgpu::BindGroupDescriptor desc{
      .layout = h.pipeline.GetBindGroupLayout(0),
      .entryCount = entries.size(),
      .entries = entries.data(),
  };
  pass.SetPipeline(h.pipeline);
  pass.SetBindGroup(0, webgpu::g_device.CreateBindGroup(&desc), 0, nullptr);
  pass.Draw(3);
}

void shutdown() noexcept {
  g_left = {};
  g_hands = {};
}

} // namespace aurora::gfx::stereo
