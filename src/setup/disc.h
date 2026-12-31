#pragma once
// Read-only access to a user's disc image (ISO, CISO via nod/nod_gcn.cpp) during setup,
// independent of the disc the game later runs from (Aurora's DVD layer).
#include "port/install.h"

#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

struct NodHandle;

namespace setup {

class Disc {
public:
    Disc() = default;
    ~Disc();
    Disc(const Disc&) = delete;
    Disc& operator=(const Disc&) = delete;

    // Opens the image and identifies its main.dol. Returns false with a user-facing message.
    bool open(const std::string& utf8Path, std::string& error);
    port::GameVersion version() const { return version_; }
    const std::vector<std::uint8_t>& dol() const { return dol_; }
    std::string dolSha1() const;  // hex
    // The main.dol with a mod's changes to the game's code, for the module built from it.
    void setDol(std::vector<std::uint8_t> dol) { dol_ = std::move(dol); }
    // The raw disc image (decompressed), for patches made against it.
    std::uint64_t imageSize() const;
    bool readImage(std::uint64_t off, std::uint8_t* dst, size_t len) const;
    // From now on readFile() returns these bytes for `path` (a file changed by a mod).
    void overrideFile(const std::string& path, std::vector<std::uint8_t> bytes) { overrides_[path] = std::move(bytes); }
    // Reads a whole file by disc path ("/Map/map2.szp"); false if missing.
    bool readFile(const char* path, std::vector<std::uint8_t>& out) const;

private:
    NodHandle* disc_ = nullptr;
    NodHandle* part_ = nullptr;
    std::vector<std::uint8_t> dol_;
    std::map<std::string, std::vector<std::uint8_t>> overrides_;
    mutable std::map<std::string, std::pair<std::uint32_t, std::uint32_t>> files_;  // path -> offset, size
    port::GameVersion version_ = port::GameVersion::USA;
};

std::string hex(const std::uint8_t* data, size_t n);

}  // namespace setup
