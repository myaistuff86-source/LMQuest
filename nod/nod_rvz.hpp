// LMQuest: GameCube discs in Dolphin's RVZ format (its docs/WiaAndRvz.md), packed with zstd, as Dolphin does it, or not
// packed at all. All numbers are big-endian. The disc is cut into chunks; each is stored packed, plain, or not at all (zeros).
// "RVZ packing" also leaves out the discs' random padding: only its seed is stored, and it is made again here.
#pragma once
#include <zstd.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <functional>
#include <list>
#include <string>
#include <vector>

namespace rvz {
inline uint32_t b32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
inline uint64_t b64(const uint8_t* p) { return (uint64_t)b32(p) << 32 | b32(p + 4); }

// The padding's random numbers (a lagged Fibonacci generator, k = 521, j = 32).
class Junk {
public:
  explicit Junk(const uint8_t seed[68]) {
    for (int i = 0; i < 17; i++) buf[i] = b32(seed + 4 * i);
    for (int i = 17; i < 521; i++) buf[i] = buf[i - 17] << 23 ^ buf[i - 16] >> 9 ^ buf[i - 1];
    for (uint32_t& x : buf) x = (x & 0xFF00FFFF) | (x >> 2 & 0x00FF0000);
    for (int i = 0; i < 4; i++) next();
  }
  void skip(size_t n) {
    at += n;
    while (at >= kBytes) next(), at -= kBytes;
  }
  void make(uint8_t* out, size_t n) {
    for (size_t i = 0; i < n; i++) {
      out[i] = (uint8_t)(buf[at / 4] >> (24 - 8 * (at % 4)));
      if (++at == kBytes) next(), at = 0;
    }
  }

private:
  static constexpr size_t kBytes = 521 * 4;
  uint32_t buf[521];
  size_t at = 0;
  void next() {
    for (int i = 0; i < 32; i++) buf[i] ^= buf[i + 521 - 32];
    for (int i = 32; i < 521; i++) buf[i] ^= buf[i - 32];
  }
};

class Image {
public:
  using ReadFile = std::function<bool(uint64_t, uint8_t*, size_t)>;
  uint64_t size = 0;  // the disc's

  // False: not an RVZ (error empty), or one that cannot be read.
  bool open(ReadFile file, uint64_t fileSize, std::string& error) {
    read = std::move(file);
    uint8_t head[0x48], disc[0xDC];
    if (fileSize < sizeof head + sizeof disc || !read(0, head, sizeof head) || std::memcmp(head, "RVZ\1", 4) != 0) return false;
    error = "a damaged .rvz file";
    if (b32(head + 12) < sizeof disc || !read(sizeof head, disc, sizeof disc)) return false;
    if (b32(head + 8) > 0x01000000) {
      error = "an .rvz of a newer kind";
      return false;
    }
    size = b64(head + 36);
    const uint32_t method = b32(disc + 4);
    if (method != 0 && method != 5) {
      error = "an .rvz packed with an older method: convert it with Dolphin to .iso, or to .rvz with Zstandard";
      return false;
    }
    zstd = method == 5;
    chunk = b32(disc + 12);
    std::memcpy(first, disc + 16, sizeof first);
    if (b32(disc + 144) != 0) {
      error = "a Wii disc";
      return false;
    }
    const uint32_t raws = b32(disc + 180), count = b32(disc + 196);
    if (size == 0 || size > (16ull << 30) || chunk < 0x8000 || chunk > (64u << 20) || (chunk & (chunk - 1)) != 0 || raws == 0 || raws > 4096 || count == 0 ||
        count > (1u << 22))
      return false;
    std::vector<uint8_t> table;
    if (!stored(b64(disc + 184), b32(disc + 192), (size_t)raws * 24, table)) return false;
    for (uint32_t i = 0; i < raws; i++) {
      const uint8_t* p = &table[(size_t)i * 24];
      Raw r{b64(p), b64(p + 8), b32(p + 16), b32(p + 20)};
      const uint64_t before = r.at % 0x8000;  // it counts from a whole sector
      r.at -= before, r.size += before;
      if (r.at > size || r.size > size - r.at + 0x8000 || r.group > count || r.groups > count - r.group || (r.size + chunk - 1) / chunk > r.groups) return false;
      raw.push_back(r);
    }
    if (!stored(b64(disc + 200), b32(disc + 208), (size_t)count * 12, table)) return false;
    groups.resize(count);
    for (uint32_t i = 0; i < count; i++) {
      const uint8_t* p = &table[(size_t)i * 12];
      groups[i] = {(uint64_t)b32(p) << 2, b32(p + 4), b32(p + 8)};
    }
    error.clear();
    return true;
  }

  bool readAt(uint64_t offset, uint8_t* out, size_t len) {
    while (len > 0) {
      if (offset < sizeof first) {  // the disc's first bytes are in the header
        const size_t n = (size_t)std::min<uint64_t>(len, sizeof first - offset);
        std::memcpy(out, first + offset, n);
        out += n, offset += n, len -= n;
        continue;
      }
      const Raw* r = nullptr;
      uint64_t until = size;
      for (const Raw& i : raw) {
        if (offset >= i.at && offset < i.at + i.size) r = &i;
        else if (i.at > offset) until = std::min(until, i.at);
      }
      if (r == nullptr) {  // nothing is stored for it
        if (offset >= size) return false;
        const size_t n = (size_t)std::min<uint64_t>(len, until - offset);
        std::memset(out, 0, n);
        out += n, offset += n, len -= n;
        continue;
      }
      const uint64_t in = offset - r->at, number = in / chunk, start = number * chunk;
      const size_t whole = (size_t)std::min<uint64_t>(chunk, r->size - start);
      const std::vector<uint8_t>* data = group((uint32_t)(r->group + number), whole, start);
      if (data == nullptr) return false;
      const size_t n = (size_t)std::min<uint64_t>(len, whole - (in - start));
      std::memcpy(out, data->data() + (in - start), n);
      out += n, offset += n, len -= n;
    }
    return true;
  }

private:
  struct Raw {
    uint64_t at, size;
    uint32_t group, groups;
  };
  struct Group {
    uint64_t at;
    uint32_t size, packed;
  };
  struct Kept {
    uint32_t number;
    std::vector<uint8_t> data;
  };
  ReadFile read;
  bool zstd = false;
  uint32_t chunk = 0;
  uint8_t first[0x80] = {};
  std::vector<Raw> raw;
  std::vector<Group> groups;
  std::list<Kept> kept;  // the last ones used, newest first

  static bool unpack(const std::vector<uint8_t>& in, std::vector<uint8_t>& out) {  // exactly out.size() bytes
    const size_t n = ZSTD_decompress(out.data(), out.size(), in.data(), in.size());
    return !ZSTD_isError(n) && n == out.size();
  }
  bool stored(uint64_t at, uint32_t bytes, size_t want, std::vector<uint8_t>& out) {
    if (bytes > (256u << 20)) return false;
    std::vector<uint8_t> in(bytes);
    if (!read(at, in.data(), in.size())) return false;
    if (!zstd) {
      out = std::move(in);
      return out.size() >= want;
    }
    out.assign(want, 0);
    return unpack(in, out);
  }
  const std::vector<uint8_t>* group(uint32_t number, size_t whole, uint64_t start) {
    for (auto i = kept.begin(); i != kept.end(); ++i)
      if (i->number == number) {
        kept.splice(kept.begin(), kept, i);
        return &kept.front().data;
      }
    if (number >= groups.size()) return nullptr;
    const Group& g = groups[number];
    std::vector<uint8_t> data(whole, 0);
    if (const uint32_t bytes = g.size & 0x7FFFFFFF; bytes != 0) {
      if (bytes > 2 * chunk + 0x10000 || g.packed > 2 * chunk + 0x10000) return nullptr;
      std::vector<uint8_t> in(bytes);
      if (!read(g.at, in.data(), in.size())) return nullptr;
      if (g.size >> 31) {
        std::vector<uint8_t> open(g.packed != 0 ? g.packed : whole);
        if (!unpack(in, open)) return nullptr;
        in = std::move(open);
      }
      if (g.packed == 0) {
        if (in.size() < whole) return nullptr;
        std::memcpy(data.data(), in.data(), whole);
      } else {  // runs: a length, then the bytes themselves or (its highest bit set) the padding's seed
        size_t from = 0, to = 0;
        while (to < whole) {
          if (in.size() - from < 4) return nullptr;
          const uint32_t word = b32(&in[from]);
          const size_t n = word & 0x7FFFFFFF;
          from += 4;
          if (n > whole - to) return nullptr;
          if (word >> 31) {
            if (in.size() - from < 68) return nullptr;
            Junk junk(&in[from]);
            junk.skip((size_t)((start + to) % 0x8000));
            junk.make(&data[to], n);
            from += 68;
          } else {
            if (in.size() - from < n) return nullptr;
            std::memcpy(data.data() + to, in.data() + from, n);
            from += n;
          }
          to += n;
        }
      }
    }
    const size_t most = std::max<size_t>(3, (16u << 20) / chunk);
    while (kept.size() >= most) kept.pop_back();
    kept.push_front({number, std::move(data)});
    return &kept.front().data;
  }
};
}  // namespace rvz
