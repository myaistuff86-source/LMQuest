// setup/disc.h on the headset: the player's disc image (ISO, NKit ISO or CISO) through nod/nod_gcn.cpp.
#include "setup/disc.h"

#include "port/dol.h"

#include <nod.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string_view>

namespace setup {
namespace {
std::uint32_t be32(const std::uint8_t* p) { return std::uint32_t(p[0]) << 24 | std::uint32_t(p[1]) << 16 | std::uint32_t(p[2]) << 8 | p[3]; }

int64_t readAt(void* file, uint64_t off, void* out, size_t len) {
    auto* f = static_cast<std::FILE*>(file);
    if (fseeko(f, off_t(off), SEEK_SET) != 0) return -1;
    const size_t n = std::fread(out, 1, len, f);
    return n || !std::ferror(f) ? int64_t(n) : -1;
}
int64_t length(void* file) {
    auto* f = static_cast<std::FILE*>(file);
    return fseeko(f, 0, SEEK_END) == 0 ? int64_t(ftello(f)) : -1;
}
void close(void* file) { std::fclose(static_cast<std::FILE*>(file)); }
}  // namespace

std::string hex(const std::uint8_t* data, size_t n) {
    static const char* d = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; i++) {
        s += d[data[i] >> 4];
        s += d[data[i] & 15];
    }
    return s;
}

Disc::~Disc() {
    nod_free(part_);
    nod_free(disc_);
}

bool Disc::open(const std::string& path, std::string& error) {
    std::uint8_t head[0x440] = {};
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
        error = "This file could not be opened.";
        return false;
    }
    const NodDiscStream stream{f, &readAt, &length, &close};  // (nod closes it, also if this fails)
    if (nod_disc_open_stream(&stream, nullptr, &disc_) != NOD_RESULT_OK || !readImage(0, head, sizeof(head)) || be32(head + 0x1C) != 0xC2339F3D) {
        const char* why = disc_ ? nullptr : nod_error_message();
        error = why && std::strstr(why, ".rvz") ? std::string("This is ") + why : "This is not a GameCube disc image, or it is damaged.";
        return false;
    }
    const std::string id(reinterpret_cast<const char*>(head), 6);
    if (id.rfind("GLM", 0) != 0) {
        error = "This is not Luigi's Mansion.";
        return false;
    }
    NodPartitionMeta meta{};
    if (nod_disc_open_partition_kind(disc_, NOD_PARTITION_KIND_DATA, nullptr, &part_) != NOD_RESULT_OK ||
        nod_partition_meta(part_, &meta) != NOD_RESULT_OK || !meta.raw_dol.data) {
        error = "This disc image is damaged.";
        return false;
    }
    dol_.assign(meta.raw_dol.data, meta.raw_dol.data + meta.raw_dol.size);
    switch (port::dol::identify(dol_.data(), dol_.size())) {
    case port::dol::Version::GLME01: version_ = port::GameVersion::USA; return true;
    case port::dol::Version::GLMP01: version_ = port::GameVersion::PAL; return true;
    case port::dol::Version::GLMJ01: version_ = port::GameVersion::JPN; return true;
    default: break;
    }
    error = "This disc has a changed or unknown game program.";
    return false;
}

std::string Disc::dolSha1() const {
    const auto d = port::dol::sha1(dol_.data(), dol_.size());
    return hex(d.data(), d.size());
}

std::uint64_t Disc::imageSize() const {
    const int64_t n = nod_seek(disc_, 0, SEEK_END);
    return n > 0 ? std::uint64_t(n) : 0;
}

bool Disc::readImage(std::uint64_t off, std::uint8_t* dst, size_t len) const {
    if (nod_seek(disc_, std::int64_t(off), SEEK_SET) != std::int64_t(off)) return false;
    while (len) {
        const int64_t n = nod_read(disc_, dst, len);
        if (n <= 0) return false;
        dst += n;
        len -= size_t(n);
    }
    return true;
}

bool Disc::readFile(const char* path, std::vector<std::uint8_t>& out) const {
    if (const auto it = overrides_.find(path); it != overrides_.end()) {
        out = it->second;
        return true;
    }
    if (files_.empty()) {  // the disc's file table, once
        std::uint8_t at[12];
        if (!readImage(0x420, at, sizeof(at))) return false;
        const std::uint32_t size = be32(at + 8);
        if (size < 12 || size > 4u << 20) return false;
        std::vector<std::uint8_t> fst(size);
        if (!readImage(be32(at + 4), fst.data(), size)) return false;
        const std::uint32_t count = be32(&fst[8]);
        if (count > size / 12) return false;
        std::vector<std::pair<std::uint32_t, size_t>> dirs;  // end, length of the path above
        std::string here = "/";
        for (std::uint32_t i = 1; i < count; i++) {
            while (!dirs.empty() && i >= dirs.back().first) here.resize(dirs.back().second), dirs.pop_back();
            const std::uint8_t* e = &fst[size_t(i) * 12];
            std::string name;
            for (size_t p = size_t(count) * 12 + (be32(e) & 0xFFFFFF); p < size && fst[p] && name.size() < 256; p++) name += char(fst[p]);
            if (e[0]) dirs.emplace_back(be32(e + 8), here.size()), here += name + "/";
            else files_[here + name] = {be32(e + 4), be32(e + 8)};
        }
    }
    auto it = files_.find(path);
    if (it == files_.end())  // as the game does: capitals or not
        it = std::find_if(files_.begin(), files_.end(), [&](const auto& f) {
            const auto low = [](char c) { return c >= 'A' && c <= 'Z' ? char(c + 32) : c; };
            const std::string_view want = path;
            return f.first.size() == want.size() && std::equal(want.begin(), want.end(), f.first.begin(), [&](char a, char b) { return low(a) == low(b); });
        });
    if (it == files_.end() || it->second.second > 256u << 20) return false;
    out.resize(it->second.second);
    return readImage(it->second.first, out.data(), out.size());
}

}  // namespace setup
