#ifndef AURORA_TEXTURE_HPP
#define AURORA_TEXTURE_HPP

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace aurora::texture {

/// Wildcard hash values used by the replacement filename convention ("$" fields).
inline constexpr uint64_t kWildcardTextureHash = 0xFFFFFFFFFFFFFFFFull;
inline constexpr uint64_t kWildcardTlutHash = 0xFFFFFFFFFFFFFFFEull;

struct TextureSourceKey {
  uint64_t textureHash = 0;
  uint64_t tlutHash = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t format = 0;
  bool hasTlut = false;

  bool operator==(const TextureSourceKey&) const = default;
};

struct TexturePointerKey {
  const void* data = nullptr;

  bool operator==(const TexturePointerKey&) const = default;
};

using ReplacementKey = std::variant<TexturePointerKey, TextureSourceKey>;

struct RawTextureReplacement {
  std::span<const uint8_t> bytes;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t mipCount = 1;
  uint32_t gxFormat = 0;
  std::string_view label = {};
};

struct ReplacementOptions {
  int32_t priority = 0;
};

struct ReplacementRegistration {
  uint64_t id = 0;
  ReplacementKey key;
};

struct ReplacementGroup {
  std::vector<ReplacementRegistration> registrations;
};

/// Parses a replacement filename of the form "tex1_{w}x{h}[_m]_{texhash}[_{tluthash}]_{fmt}[_arb].dds|.png"
/// into the source key it addresses. Hash fields may be "$" (see the wildcard constants above).
/// Returns nullopt if the filename is invalid.
std::optional<TextureSourceKey> parse_replacement_filename(std::string_view filename) noexcept;

/// Publishing decoded replacements (LM 0248). Each one is uploaded at the end of a frame, on the
/// presenting thread, within a per-frame byte budget (gx::texture::ReplacementPublishBudgetBytes):
/// one too large for a frame is written a row range at a time over the following frames, and the
/// game's own texture is drawn until the last range lands, as for a replacement still loading.
/// Counters are cumulative since start; the worstFrame values cover the frames since the previous
/// call, so a caller that reports every few seconds sees that interval only.
struct TexturePublishStats {
  uint64_t completed = 0;        // replacements whose last row range was written
  uint64_t publishedBytes = 0;   // bytes uploaded for replacements
  uint64_t deferredFrames = 0;   // frames that ended with publishing still to do
  uint64_t evictions = 0;        // replacements released by set_replacement_cache_budget
  uint64_t queued = 0;           // replacements decoded and waiting for the budget
  uint64_t inFlightBytes = 0;    // bytes still to write for the replacement being published
  uint64_t worstFrameBytes = 0;  // worst single frame's publishing since the previous call
  uint64_t worstFrameMicros = 0; // time that publishing took on the presenting thread
  uint64_t budgetBytes = 0;      // the per-frame publish budget
};
TexturePublishStats texture_publish_stats();

/// Callback source for replacement files that do not live on the filesystem.
///
/// read() loads the entire encoded file at `path` into outBytes, returning false if the file is
/// unavailable. It must be thread safe: it is invoked lazily from Aurora worker threads without
/// internal registry locks held. `userData` must remain valid until unregistration returns;
/// unregistration may wait for one in-flight read callback to finish.
///
/// The callback must not call back into aurora::texture.
struct VirtualFileSource {
  bool (*read)(void* userData, const char* path, std::vector<uint8_t>& outBytes) = nullptr;
  void* userData = nullptr;
};

/// Registers an encoded (.dds/.png) replacement served through callbacks instead of the filesystem.
/// `path` is a relative '/'-separated virtual path whose final component follows the replacement
/// filename convention and determines the key. Mip sidecars are probed lazily by deriving
/// "{stem}_mipN{ext}" from `path` and calling source.read for each level until it returns false.
///
/// Returns ID 0 (invalid) if the filename does not parse or source.read is null.
ReplacementRegistration register_virtual_replacement(std::string_view path, VirtualFileSource source,
                                                     ReplacementOptions options = {});

ReplacementRegistration register_replacement(ReplacementKey key, RawTextureReplacement replacement,
                                             ReplacementOptions options = {});
void unregister_replacement(const ReplacementRegistration& registration);
void unregister_replacements(std::span<const ReplacementRegistration> registrations);
void unregister_replacements(const ReplacementGroup& group);
void unregister_replacements(const ReplacementKey& key);
void clear_replacements();

ReplacementGroup load_replacement_directory(const std::filesystem::path& root, ReplacementOptions options = {});
void reload_replacement_directory(const std::filesystem::path& root, ReplacementGroup& group,
                                  ReplacementOptions options = {});

bool has_replacement(const GXTexObj* obj, const GXTlutObj* tlut = nullptr);

/// Texture dumping for texture-pack makers (CF 0360). While enabled, every static GX texture the
/// renderer loads is written once per session to `directory` as an RGBA8 PNG named the way
/// Dolphin's "Dump Textures" names it: tex1_{w}x{h}[_m]_{texhash}[_{tluthash}]_{fmt}.png, "_m"
/// when the texture's min filter uses mipmaps, and (with `mips`) its mip levels as
/// "{name}_mip{N}.png". Existing files are kept. PNG encoding and file writes run on a background
/// thread. EFB copies are never dumped. Enabling re-resolves every cached texture so the textures
/// of the current scene are dumped at once. An empty directory disables dumping.
void set_texture_dump(const std::filesystem::path& directory, bool enabled, bool mips = true);

/// Dolphin's file name (without extension) for a source key: "tex1_{w}x{h}[_m]_{hash}[_{tlut}]_{fmt}".
std::string dolphin_texture_name(const TextureSourceKey& key, bool mipmapped);

/// Logs (info) the first use of every replacement: its file and the key it replaced.
void set_replacement_log(bool enabled);

/// Replacement GPU cache budget in bytes (least recently used replacements beyond it are
/// released and streamed in again when drawn). Default 4 GiB.
void set_replacement_cache_budget(uint64_t bytes);

struct ReplacementStats {
  uint64_t registrations = 0;    // source-key replacement files/raw entries registered
  uint64_t cachedTextures = 0;   // replacements resident on the GPU
  uint64_t cachedBytes = 0;      // their estimated GPU bytes
  uint64_t budgetBytes = 0;      // set_replacement_cache_budget
  uint64_t pendingLoads = 0;     // full-resolution loads queued or decoding
  uint64_t hits = 0;             // texture loads resolved to a replacement texture (since start)
  uint64_t failed = 0;           // replacement files that failed to load
  uint64_t dumped = 0;           // textures written by the dumper this session
  uint64_t dumpSkipped = 0;      // dump names that already existed on disk
  uint64_t dumpQueued = 0;       // waiting for the dump thread
};
ReplacementStats replacement_stats();

} // namespace aurora::texture

#endif
