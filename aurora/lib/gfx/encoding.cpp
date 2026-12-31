#include "encoding.hpp"

#include "frame.hpp"

#include "clear.hpp"
#include "depth_peek.hpp"
#include "efb_blend6.hpp"
#include "pipeline_cache.hpp"
#include "recording.hpp"
#include "stereo.hpp"
#include "tex_copy_conv.hpp"
#include "tex_palette_conv.hpp"
#include "../gx/gx.hpp"
#include "../gx/pipeline.hpp"
#ifdef AURORA_ENABLE_RMLUI
#include "../rmlui/pipeline.hpp"
#endif
#include "../webgpu/gpu.hpp"
#include "../webgpu/gpu_prof.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include <tracy/Tracy.hpp>

namespace aurora::gfx {
using namespace detail;
using webgpu::g_device;
using webgpu::g_queue;

namespace {
constexpr Module Log{"aurora::gfx"};
WGPURenderPipeline g_currentPipeline = nullptr;

void apply_viewport(const wgpu::RenderPassEncoder& pass, const Viewport& vp) {
  const float minDepth = gx::UseReversedZ ? 1.f - vp.zfar : vp.znear;
  const float maxDepth = gx::UseReversedZ ? 1.f - vp.znear : vp.zfar;
  pass.SetViewport(vp.left, vp.top, vp.width, vp.height, minDepth, maxDepth);
}

void apply_scissor(const wgpu::RenderPassEncoder& pass, const ClipRect& sc, const wgpu::Extent3D& size) {
  const auto x = std::clamp(static_cast<uint32_t>(sc.x), 0u, size.width);
  const auto y = std::clamp(static_cast<uint32_t>(sc.y), 0u, size.height);
  const auto w = std::clamp(static_cast<uint32_t>(sc.width), 0u, size.width - x);
  const auto h = std::clamp(static_cast<uint32_t>(sc.height), 0u, size.height - y);
  pass.SetScissorRect(x, y, w, h);
}

DrawContext make_draw_context(const RenderPass& passInfo) {
  auto& res = resources();
  return {
      .device = g_device,
      .queue = g_queue,
      .vertexBuffer = res.vertexBuffer,
      .indexBuffer = res.indexBuffer,
      .uniformBuffer = res.uniformBuffer,
      .storageBuffer = res.storageBuffer,
      .layout = passInfo.target_layout(),
  };
}

void render_custom_draw(const CustomDrawCommand& draw, const wgpu::RenderPassEncoder& pass,
                        const RenderPass& passInfo) {
  const auto drawType = find_runtime_draw_type(draw.type);
  if (!drawType) {
    // Unregistered between record and replay; the command is a no-op.
    return;
  }

  const auto context = make_draw_context(passInfo);
  drawType->draw(context, pass, draw.payload.data(), draw.payloadSize, drawType->userdata);
}

void execute_encoder_task(wgpu::CommandEncoder& cmd, FramePacket& frame, const EncoderTask& task) {
  const auto taskType = find_runtime_encoder_task_type(task.type);
  if (!taskType) {
    // Unregistered between record and encode; the task is a no-op.
    return;
  }

  auto& res = resources();
  const EncoderTaskContext context{
      .device = g_device,
      .queue = g_queue,
      .vertexBuffer = res.vertexBuffer,
      .indexBuffer = res.indexBuffer,
      .uniformBuffer = res.uniformBuffer,
      .storageBuffer = res.storageBuffer,
  };
  taskType->callback(context, cmd, task.payload.data(), task.payloadSize, taskType->userdata);
  if (taskType->afterSubmit != nullptr) {
    const auto payload = task.payload;
    const auto payloadSize = task.payloadSize;
    const auto callback = taskType->afterSubmit;
    const auto userdata = taskType->userdata;
    frame.afterSubmitCallbacks.emplace_back([payload, payloadSize, callback, userdata] {
      const EncoderTaskCompletionContext completionContext{
          .device = g_device,
          .queue = g_queue,
      };
      callback(completionContext, payload.data(), payloadSize, userdata);
    });
  }
}

void render_pass(const wgpu::RenderPassEncoder& pass, FramePacket& frame, RenderPass& passInfo) {
  ZoneScoped;
  g_currentPipeline = nullptr;
#ifdef AURORA_GFX_DEBUG_GROUPS
  std::vector<std::string> lastDebugGroupStack;
#endif
  Viewport currentViewport{};
  ClipRect currentScissor{};
  bool hasViewport = false;
  bool hasScissor = false;

  // Bind bind group for the whole pass
  pass.SetBindGroup(0, resources().staticBindGroup);
  pass.SetBindGroup(2, gx::g_emptyTextureBindGroup);
  // 0229: consecutive GX draws skip the state the previous one set (gx::render_seq).
  // AURORA_GX_SEQ=0: every GX draw sets all of its state (gx::render), for A/B comparisons.
  static const bool seqOn = [] {
    const char* e = std::getenv("AURORA_GX_SEQ");
    return !(e && e[0] == '0');
  }();
  gx::RenderSeqState seq;
  stereo::begin_pass(passInfo); // which of this pass's draws carry the eye's shift

  for (auto& cmd : passInfo.commands) {
#ifdef AURORA_GFX_DEBUG_GROUPS
    {
      size_t firstDiff = lastDebugGroupStack.size();
      for (size_t i = 0; i < lastDebugGroupStack.size(); ++i) {
        if (i >= cmd.debugGroupStack.size() || cmd.debugGroupStack[i] != lastDebugGroupStack[i]) {
          firstDiff = i;
          break;
        }
      }
      for (size_t i = firstDiff; i < lastDebugGroupStack.size(); ++i) {
        pass.PopDebugGroup();
      }
      for (size_t i = firstDiff; i < cmd.debugGroupStack.size(); ++i) {
        pass.PushDebugGroup(cmd.debugGroupStack[i].c_str());
      }
      lastDebugGroupStack = cmd.debugGroupStack;
    }
#endif
    switch (cmd.type) {
    case CommandType::SetViewport: {
      const auto& vp = cmd.data.setViewport;
      apply_viewport(pass, vp);
      currentViewport = vp;
      hasViewport = true;
      stereo::set_viewport(vp.width, vp.height);
    } break;
    case CommandType::SetScissor: {
      const auto& sc = cmd.data.setScissor;
      apply_scissor(pass, sc, passInfo.colorAttachments[SceneColorAttachmentIndex].size);
      currentScissor = sc;
      hasScissor = true;
    } break;
    case CommandType::Draw: {
      auto& draw = cmd.data.draw;
      if (const gx::DrawData* gxDraw = seqOn ? gx_draw_payload(draw) : nullptr) {
        gx::render_seq(*gxDraw, pass, seq);
      } else if (draw.encoder != nullptr) {
        seq.valid = false;  // another draw type may set any pass state
        draw.encoder(draw.payload.data(), pass, passInfo);
        seq.valid = false;
      }
    } break;
    case CommandType::CustomDraw: {
      render_custom_draw(cmd.data.customDraw, pass, passInfo);
      seq.valid = false;
      g_currentPipeline = nullptr;
      pass.SetBindGroup(0, resources().staticBindGroup);
      pass.SetBindGroup(2, gx::g_emptyTextureBindGroup);
      if (hasViewport) {
        apply_viewport(pass, currentViewport);
      }
      if (hasScissor) {
        apply_scissor(pass, currentScissor, passInfo.colorAttachments[SceneColorAttachmentIndex].size);
      }
    } break;
    case CommandType::DebugMarker: {
#if defined(AURORA_GFX_DEBUG_GROUPS)
      pass.InsertDebugMarker(wgpu::StringView(frame.debugMarkers[cmd.data.debugMarkerIndex]));
#endif
    } break;
    }
  }

#ifdef AURORA_GFX_DEBUG_GROUPS
  for (size_t i = 0; i < lastDebugGroupStack.size(); ++i) {
    pass.PopDebugGroup();
  }
#endif
  stereo::end_pass();
}

void render(wgpu::CommandEncoder& cmd, FramePacket& frame, RenderPass& passInfo, uint32_t passIndex) {
  ZoneScoped;
  if (!passInfo.sealed) {
    return;
  }

  // What is for the CPU (copies to its memory, the depth snapshot) happens once, with the left eye.
  if (!stereo::replaying()) {
    for (const auto& op : passInfo.ramPreOps) {
      op(cmd, frame);
    }
  }
  for (const auto& conv : passInfo.paletteConvs) {
    tex_palette_conv::run(cmd, conv);
  }
  if (passInfo.discardable) {
    // This pass has no effect and can be safely discarded (e.g. an empty EFB segment between two back-to-back pass
    // breaks, or an unresolved offscreen pass).
    return;
  }

  std::array<wgpu::RenderPassColorAttachment, MaxColorAttachments> attachments{};
  for (uint32_t i = 0; i < passInfo.colorAttachmentCount; ++i) {
    const auto& source = passInfo.colorAttachments[i];
    attachments[i] = {
        .view = source.view,
        .resolveTarget = source.resolveView,
        .loadOp = source.loadOp != wgpu::LoadOp::Undefined ? source.loadOp
                                                           : (source.clear ? wgpu::LoadOp::Clear : wgpu::LoadOp::Load),
        .storeOp = source.storeOp,
        .clearValue =
            {
                .r = source.clearValue.x(),
                .g = source.clearValue.y(),
                .b = source.clearValue.z(),
                .a = source.clearValue.w(),
            },
    };
  }
  wgpu::RenderPassDepthStencilAttachment depthStencilAttachment{};
  const wgpu::RenderPassDepthStencilAttachment* depthStencilAttachmentPtr = nullptr;
  if (passInfo.depthStencilView) {
    depthStencilAttachment = {
        .view = passInfo.depthStencilView,
        .depthLoadOp = passInfo.hasDepth ? (passInfo.depthLoadOp != wgpu::LoadOp::Undefined
                                                ? passInfo.depthLoadOp
                                                : (passInfo.clearDepth ? wgpu::LoadOp::Clear : wgpu::LoadOp::Load))
                                         : wgpu::LoadOp::Undefined,
        .depthStoreOp = passInfo.hasDepth ? passInfo.depthStoreOp : wgpu::StoreOp::Undefined,
        .depthClearValue = passInfo.clearDepthValue,
        .stencilLoadOp = passInfo.hasStencil ? passInfo.stencilLoadOp : wgpu::LoadOp::Undefined,
        .stencilStoreOp = passInfo.hasStencil ? passInfo.stencilStoreOp : wgpu::StoreOp::Undefined,
        .stencilClearValue = passInfo.stencilClearValue,
    };
    depthStencilAttachmentPtr = &depthStencilAttachment;
  }
  const auto label = passInfo.label.empty() ? fmt::format("Render pass {}", passIndex)
                                            : fmt::format("{} {}", passInfo.label, passIndex);
  const wgpu::RenderPassDescriptor renderPassDescriptor{
      .label = label.c_str(),
      .colorAttachmentCount = passInfo.colorAttachmentCount,
      .colorAttachments = attachments.data(),
      .depthStencilAttachment = depthStencilAttachmentPtr,
      .timestampWrites = stereo::replaying() ? nullptr : webgpu::gpu_prof::pass_writes(label),
  };

  auto pass = cmd.BeginRenderPass(&renderPassDescriptor);
  render_pass(pass, frame, passInfo);
  if (webgpu::gpu_prof::counts_enabled()) {
    uint32_t draws = 0;
    uint64_t vertices = 0;
    for (const auto& command : passInfo.commands) {
      draws += command.type == CommandType::Draw || command.type == CommandType::CustomDraw ? 1u : 0u;
      if (const gx::DrawData* gxDraw = command.type == CommandType::Draw ? gx_draw_payload(command.data.draw) : nullptr) {
        vertices += uint64_t(gxDraw->indexCount != 0 ? gxDraw->indexCount : gxDraw->vtxCount) * gxDraw->instanceCount;
      }
    }
    webgpu::gpu_prof::note_encoded_pass(static_cast<uint32_t>(passInfo.commands.size()), draws, vertices);
  }
  pass.End();

  // 0176: RGBA6 blend results stored as 6-bit values before anything reads the target.
  efb_blend6::after_pass(cmd, frame, passInfo);

  if (passInfo.captureDepthSnapshot && !stereo::replaying()) {
    depth_peek::encode_frame_snapshot(cmd, passInfo.copySourceDepthView,
                                      passInfo.colorAttachments[SceneColorAttachmentIndex].size, passInfo.msaaSamples);
  }

  if (passInfo.resolveTarget) {
    const auto& dstSize = passInfo.resolveTarget->size;
    const bool needsConversion = tex_copy_conv::needs_conversion(passInfo.resolveFormat);
    const bool needsScaling = dstSize.width != static_cast<uint32_t>(passInfo.resolveRect.width) ||
                              dstSize.height != static_cast<uint32_t>(passInfo.resolveRect.height);
    const bool isDepth = gx::is_depth_format(passInfo.resolveFormat);
    // 0243: the resolve above may have left the quantized color in its scratch, when this copy is
    // the last reader of the pass's color target; the copy reads it from there.
    const auto quantized = efb_blend6::copy_source_over(passInfo);
    const bool readQuantized = !isDepth && (quantized.view || quantized.texture);
    // Depth copies from a multisampled EFB read sample 0 (tex_copy_conv's MS depth pipelines).
    const tex_copy_conv::ConvRequest convReq{
        .fmt = passInfo.resolveFormat,
        .srcFmt = passInfo.resolveSourceFormat,
        .srcView = isDepth ? passInfo.copySourceDepthView
                           : (readQuantized ? quantized.view : passInfo.copySourceView),
        .uniformRange = passInfo.resolveUniformRange,
        .dst = passInfo.resolveTarget,
        .sampleFilter = needsScaling ? tex_copy_conv::SampleFilter::Linear : tex_copy_conv::SampleFilter::Nearest,
        .srcSamples = isDepth ? passInfo.msaaSamples : 1u,
    };
    const bool needsOpaqueAlpha = !isDepth && !gx::efb_has_alpha(convReq.srcFmt);
    const bool sameFormat =
        passInfo.resolveTarget->format == passInfo.colorAttachments[SceneColorAttachmentIndex].format;
    if (needsConversion) {
      tex_copy_conv::run(cmd, convReq);
    } else if (needsScaling || needsOpaqueAlpha || !sameFormat || passInfo.resolveFiltered) {
      tex_copy_conv::blit(cmd, convReq);
    } else {
      const webgpu::gpu_prof::Zone zone{cmd, "EFB copy"};
      const wgpu::TexelCopyTextureInfo src{
          .texture = readQuantized ? quantized.texture : passInfo.copySourceTexture,
          .origin =
              wgpu::Origin3D{
                  .x = static_cast<uint32_t>(passInfo.resolveRect.x),
                  .y = static_cast<uint32_t>(passInfo.resolveRect.y),
              },
      };
      const wgpu::TexelCopyTextureInfo dst{
          .texture = passInfo.resolveTarget->texture,
      };
      const wgpu::Extent3D size{
          .width = static_cast<uint32_t>(passInfo.resolveRect.width),
          .height = static_cast<uint32_t>(passInfo.resolveRect.height),
          .depthOrArrayLayers = 1,
      };
      cmd.CopyTextureToTexture(&src, &dst, &size);
    }
  }

  if (!stereo::replaying()) {
    for (const auto& op : passInfo.ramPostOps) {
      op(cmd, frame);
    }
  }

  if (passInfo.snapshotColorDst) {
    const webgpu::gpu_prof::Zone zone{cmd, "Pass snapshot"};
    const wgpu::TexelCopyTextureInfo src{
        .texture = passInfo.copySourceTexture,
    };
    const wgpu::TexelCopyTextureInfo dst{
        .texture = passInfo.snapshotColorDst,
    };
    const wgpu::Extent3D size{
        .width = passInfo.colorAttachments[SceneColorAttachmentIndex].size.width,
        .height = passInfo.colorAttachments[SceneColorAttachmentIndex].size.height,
        .depthOrArrayLayers = 1,
    };
    cmd.CopyTextureToTexture(&src, &dst, &size);
  }
  if (passInfo.snapshotDepthDst) {
    tex_copy_conv::snapshot_depth(cmd, passInfo.copySourceDepthView, passInfo.msaaSamples, passInfo.snapshotDepthDst);
  }
  if (passInfo.snapshotNormalDst) {
    const webgpu::gpu_prof::Zone zone{cmd, "Normal snapshot"};
    const wgpu::TexelCopyTextureInfo src{
        .texture = passInfo.copySourceNormalTexture,
    };
    const wgpu::TexelCopyTextureInfo dst{
        .texture = passInfo.snapshotNormalDst,
    };
    const wgpu::Extent3D size{
        .width = passInfo.colorAttachments[SceneColorAttachmentIndex].size.width,
        .height = passInfo.colorAttachments[SceneColorAttachmentIndex].size.height,
        .depthOrArrayLayers = 1,
    };
    cmd.CopyTextureToTexture(&src, &dst, &size);
  }
}

constexpr uint64_t VertexStagingOffset = 0;
constexpr uint64_t UniformStagingOffset = VertexStagingOffset + VertexBufferSize;
constexpr uint64_t IndexStagingOffset = UniformStagingOffset + UniformBufferSize;
constexpr uint64_t StorageStagingOffset = IndexStagingOffset + IndexBufferSize;
constexpr uint64_t TextureUploadStagingOffset = StorageStagingOffset + StorageBufferSize;

constexpr uint32_t align_down_copy_offset(uint32_t value) noexcept { return value & ~3u; }

void copy_staging_buffer_range(wgpu::CommandEncoder& cmd, const FramePacket& frame, uint32_t& copied,
                               uint32_t highWater, uint64_t stagingOffset, const wgpu::Buffer& dst) {
  if (highWater <= copied) {
    return;
  }
  const uint32_t copyStart = align_down_copy_offset(copied);
  const uint32_t copyEnd = AURORA_ALIGN(highWater, 4);
  cmd.CopyBufferToBuffer(staging_buffer(frame.stagingBuffer), stagingOffset + copyStart, dst, copyStart,
                         copyEnd - copyStart);
  copied = highWater;
}

bool needs_staging_copy(const FramePacket& frame, const FrameOp& op) {
  const auto& highWater = op.highWater;
  if (highWater.verts > frame.copied.verts || highWater.uniforms > frame.copied.uniforms ||
      highWater.indices > frame.copied.indices || highWater.storage > frame.copied.storage) {
    return true;
  }
  if constexpr (UseTextureBuffer) {
    return op.textureUploads.size() > frame.copied.textureUploadCount;
  }
  return false;
}

void copy_staging_to_high_water(wgpu::CommandEncoder& cmd, FramePacket& frame, const FrameOp& op) {
  if (!needs_staging_copy(frame, op)) {
    return;
  }
  const webgpu::gpu_prof::Zone zone{cmd, "Staging copies"};
  const auto& highWater = op.highWater;
  auto& res = resources();
  copy_staging_buffer_range(cmd, frame, frame.copied.verts, highWater.verts, VertexStagingOffset, res.vertexBuffer);
  copy_staging_buffer_range(cmd, frame, frame.copied.uniforms, highWater.uniforms, UniformStagingOffset,
                            res.uniformBuffer);
  copy_staging_buffer_range(cmd, frame, frame.copied.indices, highWater.indices, IndexStagingOffset, res.indexBuffer);
  copy_staging_buffer_range(cmd, frame, frame.copied.storage, highWater.storage, StorageStagingOffset,
                            res.storageBuffer);

  if constexpr (UseTextureBuffer) {
    for (size_t i = frame.copied.textureUploadCount; i < op.textureUploads.size(); ++i) {
      const auto& item = *op.textureUploads[i];
      const wgpu::TexelCopyBufferInfo buf{
          .layout =
              wgpu::TexelCopyBufferLayout{
                  .offset = item.buffer ? item.layout.offset : item.layout.offset + TextureUploadStagingOffset,
                  .bytesPerRow = AURORA_ALIGN(item.layout.bytesPerRow, 256),
                  .rowsPerImage = item.layout.rowsPerImage,
              },
          .buffer = item.buffer ? item.buffer : staging_buffer(frame.stagingBuffer),
      };
      cmd.CopyBufferToTexture(&buf, &item.tex, &item.size);
    }
    frame.copied.textureUpload = highWater.textureUpload;
    frame.copied.textureUploadCount = op.textureUploads.size();
  }
}
} // namespace

namespace detail {
void encode_op(wgpu::CommandEncoder& cmd, FramePacket& frame, const FrameOp& op) {
  // 0212: the previous pass's 6-bit resolve, unless this pass clears that target unseen.
  efb_blend6::before_op(cmd, frame, op.type == FrameOpType::RenderPass ? op.renderPass : nullptr);
  copy_staging_to_high_water(cmd, frame, op);
  switch (op.type) {
  case FrameOpType::RenderPass:
    if (op.renderPass != nullptr) {
      render(cmd, frame, *op.renderPass, op.index);
    }
    break;
  case FrameOpType::TextureCopy:
    if (op.textureCopy != nullptr) {
      const webgpu::gpu_prof::Zone zone{cmd, "Texture copy"};
      cmd.CopyTextureToTexture(&op.textureCopy->src, &op.textureCopy->dst, &op.textureCopy->size);
    }
    break;
  case FrameOpType::EncoderTask:
    if (op.encoderTask != nullptr) {
      execute_encoder_task(cmd, frame, *op.encoderTask);
    }
    break;
  }
}
} // namespace detail

namespace stereo {
namespace {
// A pass whose every draw is alike for both eyes and whose picture ends up in a texture no other pass of the
// frame writes, followed by a pass that clears its target: the left eye's copy is the right eye's too.
bool same_for_both(const FramePacket& frame, size_t index) {
  const auto& op = frame.ops[index];
  if (op.type != FrameOpType::RenderPass || op.renderPass == nullptr || !op.renderPass->resolveTarget) {
    return false;
  }
  const RenderPass& pass = *op.renderPass;
  bool any = false;
  for (const auto& cmd : pass.commands) {
    if (cmd.type == CommandType::CustomDraw) {
      return false;
    }
    if (cmd.type == CommandType::Draw) {
      const gx::DrawData* draw = gx_draw_payload(cmd.data.draw);
      if (draw == nullptr || (draw->immediateData.currentPnMtx & MonoBit) == 0) {
        return false;
      }
      any = true;
    }
  }
  if (!any || pass.snapshotColorDst || pass.snapshotDepthDst) {
    return false;
  }
  bool cleared = false, found = false;
  for (size_t i = 0; i < frame.ops.size(); ++i) {
    const auto& other = frame.ops[i];
    if (i == index || other.type != FrameOpType::RenderPass || other.renderPass == nullptr) {
      continue;
    }
    const RenderPass& next = *other.renderPass;
    if (next.resolveTarget.get() == pass.resolveTarget.get()) {
      return false;
    }
    if (i > index && !found && !next.discardable) {
      found = true;
      const auto& color = next.colorAttachments[SceneColorAttachmentIndex];
      cleared = color.view.Get() == pass.colorAttachments[SceneColorAttachmentIndex].view.Get() &&
                (color.clear || color.loadOp == wgpu::LoadOp::Clear) &&
                (next.clearDepth || next.depthLoadOp == wgpu::LoadOp::Clear);
    }
  }
  return cleared;
}
} // namespace

// The frame's ops again for the right eye. The staging copies and texture uploads were encoded with the
// left eye; tasks with an after-submit step (readbacks) happen once.
// The hands' picture for the eye that was just encoded (stereo.hpp): the draws that were left out of the room's.
static void encode_layer(wgpu::CommandEncoder& cmd, FramePacket& frame, int eye) {
  const RenderPass* like = nullptr;
  const auto usable = [&](const FrameOp& op) -> RenderPass* {
    if (op.type != FrameOpType::RenderPass || op.renderPass == nullptr || !op.renderPass->sealed ||
        op.renderPass->discardable || !op.renderPass->depthStencilView || op.renderPass->colorAttachmentCount > 2 ||
        op.renderPass->hasStencil) {
      return nullptr;
    }
    begin_pass(*op.renderPass);
    const bool efb = efb_pass();
    end_pass();
    return efb && (like == nullptr || like->target_layout().key == op.renderPass->target_layout().key) ? op.renderPass
                                                                                                         : nullptr;
  };
  for (size_t i = 0; i < frame.ops.size() && like == nullptr; ++i) {
    like = usable(frame.ops[i]);
  }
  if (like == nullptr) {
    drop_layer();
    return;
  }
  for (int ground = 0; ground < 2; ++ground) {
    const auto targets = layer_targets(eye, ground, *like);
    const double shade = ground;
    const std::array colors{wgpu::RenderPassColorAttachment{
        .view = targets.color,
        .resolveTarget = targets.resolve,
        .loadOp = wgpu::LoadOp::Clear,
        .storeOp = targets.resolve ? wgpu::StoreOp::Discard : wgpu::StoreOp::Store,
        .clearValue = {shade, shade, shade, 0.0},
    }, wgpu::RenderPassColorAttachment{
        .view = targets.other,
        .loadOp = wgpu::LoadOp::Clear,
        .storeOp = wgpu::StoreOp::Discard,
    }};
    const wgpu::RenderPassDepthStencilAttachment depth{
        .view = targets.depth,
        .depthLoadOp = wgpu::LoadOp::Clear,
        .depthStoreOp = wgpu::StoreOp::Discard,
        .depthClearValue = gx::UseReversedZ ? 0.f : 1.f,
    };
    const wgpu::RenderPassDescriptor desc{
        .label = "Hands",
        .colorAttachmentCount = targets.other ? 2u : 1u,
        .colorAttachments = colors.data(),
        .depthStencilAttachment = &depth,
    };
    const auto pass = cmd.BeginRenderPass(&desc);
    g_currentPipeline = nullptr;
    pass.SetBindGroup(0, resources().staticBindGroup);
    pass.SetBindGroup(2, gx::g_emptyTextureBindGroup);
    gx::RenderSeqState seq;
    begin_layer(true);
    for (const auto& op : frame.ops) {
      RenderPass* from = usable(op);
      if (from == nullptr) {
        continue;
      }
      begin_pass(*from);
      for (auto& command : from->commands) {
        if (command.type == CommandType::SetViewport) {
          const auto& vp = command.data.setViewport;
          apply_viewport(pass, vp);
          set_viewport(vp.width, vp.height);
        } else if (command.type == CommandType::SetScissor) {
          apply_scissor(pass, command.data.setScissor, from->colorAttachments[SceneColorAttachmentIndex].size);
        } else if (command.type == CommandType::Draw) {
          if (const gx::DrawData* draw = gx_draw_payload(command.data.draw)) {
            gx::render_seq(*draw, pass, seq);
          }
        }
      }
      end_pass();
    }
    begin_layer(false);
    pass.End();
    g_currentPipeline = nullptr;
  }
  if (eye == 1) {
    note_layer();
  }
}

void encode_right_eye(wgpu::CommandEncoder& cmd, FramePacket& frame) {
  ZoneScoped;
  copy_left_eye(cmd);
  const bool layer = layer_wanted(); // the draws left out were counted with the left eye
  if (layer) {
    encode_layer(cmd, frame, 0);
  }
  set_eye(1);
  uint32_t reused = 0;
  for (size_t index = 0; index < frame.ops.size(); ++index) {
    const auto& op = frame.ops[index];
    if (same_for_both(frame, index)) {
      ++reused;
      continue;
    }
    switch (op.type) {
    case FrameOpType::RenderPass:
      if (op.renderPass != nullptr) {
        render(cmd, frame, *op.renderPass, op.index);
      }
      break;
    case FrameOpType::TextureCopy:
      if (op.textureCopy != nullptr) {
        cmd.CopyTextureToTexture(&op.textureCopy->src, &op.textureCopy->dst, &op.textureCopy->size);
      }
      break;
    case FrameOpType::EncoderTask:
      if (op.encoderTask != nullptr) {
        if (const auto taskType = find_runtime_encoder_task_type(op.encoderTask->type);
            taskType && taskType->afterSubmit == nullptr) {
          execute_encoder_task(cmd, frame, *op.encoderTask);
        }
      }
      break;
    }
  }
  if (layer) {
    encode_layer(cmd, frame, 1);
  }
  set_eye(-1);
  note_reused(reused);
}
} // namespace stereo

void reset_bound_pipeline() noexcept { g_currentPipeline = nullptr; }

void bind_pipeline(const wgpu::RenderPipeline& pipeline, const wgpu::RenderPassEncoder& pass) {
  if (pipeline.Get() == g_currentPipeline) {
    return;
  }
  pass.SetPipeline(pipeline);
  g_currentPipeline = pipeline.Get();
}

bool bind_pipeline(PipelineRef ref, const wgpu::RenderPassEncoder& pass) {
  CompiledPipeline pipeline;
  if (!get_pipeline(ref, pipeline)) {
    return false;
  }
  AURORA_ASSERT(!pipeline.prepass, "Prepass pipelines require individual binding");
  bind_pipeline(pipeline.main, pass);
  return true;
}
} // namespace aurora::gfx
