#pragma once

#include <filesystem>
#include <optional>
#include <vector>

#include "texture_convert.hpp"

namespace aurora::gfx::png {
std::optional<ConvertedTexture> parse_png_bytes(ArrayRef<uint8_t> bytes) noexcept;
std::optional<ConvertedTexture> load_png_file(const std::filesystem::path& path) noexcept;
// RGBA8 rows (width * 4 bytes each, top first) as a PNG file (texture dumps).
bool encode_rgba8_png(uint32_t width, uint32_t height, ArrayRef<uint8_t> pixels, std::vector<uint8_t>& out) noexcept;
bool write_rgba8_png(const std::filesystem::path& path, uint32_t width, uint32_t height,
                     ArrayRef<uint8_t> pixels) noexcept;
} // namespace aurora::gfx::png
