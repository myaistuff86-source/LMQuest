#pragma once

#include <string_view>

#include <webgpu/webgpu_cpp.h>

namespace aurora::webgpu::gpu_prof {

void initialize();
// 0210: AURORA_GPU_PROFILE=<seconds> is set (text profile without Tracy).
bool text_profile_requested();
void shutdown();

void frame_begin(const wgpu::CommandEncoder& encoder);
void frame_end(const wgpu::CommandEncoder& encoder);
void after_submit();
// 0249: counts for a frame's encoded GX passes, commands and draws, printed by the AURORA_GPU_PROFILE
// text line, so a change in passes/draws per frame can be proven. Free with the text profile off.
bool counts_enabled();
void note_encoded_pass(uint32_t commands, uint32_t draws, uint64_t vertices);
const wgpu::PassTimestampWrites* pass_writes(std::string_view name);

class Zone {
public:
  Zone(const wgpu::CommandEncoder& encoder, std::string_view name);
  ~Zone();
  Zone(const Zone&) = delete;
  Zone& operator=(const Zone&) = delete;

private:
  const wgpu::CommandEncoder* m_encoder = nullptr;
  uint32_t m_endQuery = 0;
};

} // namespace aurora::webgpu::gpu_prof
