#pragma once
// Texture packs come as .7z too. 7-Zip's own code (sevenzip/, public domain) reads the list and unpacks; its SzArEx_Extract
// wants a whole "solid" block in memory, which for a texture pack is all of it. Here the block goes by in pieces and only one
// file at a time is kept. LZMA, LZMA2 and stored blocks: what 7-Zip makes of pictures.
#include "sevenzip/7z.h"
#include "sevenzip/7zCrc.h"
#include "sevenzip/LzmaDec.h"
#include "sevenzip/Lzma2Dec.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

class Quest7z {
public:
    struct Entry {
        std::string name;
        std::uint64_t size = 0;
        std::uint32_t index = 0;
    };
    using Bytes = std::vector<std::uint8_t>;

    explicit Quest7z(const std::filesystem::path& file) {
        static const bool table = (CrcGenerateTable(), true);
        (void)table;
        SzArEx_Init(&ar_);
        in_.f = std::fopen(file.c_str(), "rb");
        if (!in_.f) throw std::runtime_error("this file could not be opened");
        in_.vt.Read = [](ISeekInStreamPtr p, void* buf, size_t* size) -> SRes {
            auto* f = reinterpret_cast<const In*>(p)->f;
            const size_t want = *size;
            *size = want ? std::fread(buf, 1, want, f) : 0;
            return *size == want || !std::ferror(f) ? SZ_OK : SZ_ERROR_READ;
        };
        in_.vt.Seek = [](ISeekInStreamPtr p, Int64* pos, ESzSeek origin) -> SRes {
            auto* f = reinterpret_cast<const In*>(p)->f;
            if (fseeko(f, off_t(*pos), origin == SZ_SEEK_SET ? SEEK_SET : origin == SZ_SEEK_CUR ? SEEK_CUR : SEEK_END) != 0) return SZ_ERROR_READ;
            *pos = ftello(f);
            return SZ_OK;
        };
        LookToRead2_CreateVTable(&look_, False);
        look_.buf = lookBuf_;
        look_.bufSize = sizeof(lookBuf_);
        look_.realStream = &in_.vt;
        LookToRead2_INIT(&look_)
        const SRes r = SzArEx_Open(&ar_, &look_.vt, &alloc(), &alloc());
        if (r != SZ_OK) {
            free();
            throw std::runtime_error(r == SZ_ERROR_NO_ARCHIVE ? "this is not a .7z file" : r == SZ_ERROR_UNSUPPORTED ? "this .7z has a password or an unusual packing: unpack it on the PC and copy the folder"
                                                                                                    : "this .7z is damaged: download it again");
        }
        for (UInt32 i = 0; i < ar_.NumFiles; i++) {
            if (SzArEx_IsDir(&ar_, i)) continue;
            std::vector<UInt16> wide(SzArEx_GetFileNameUtf16(&ar_, i, nullptr));
            if (wide.empty() || wide.size() > 4096) continue;
            SzArEx_GetFileNameUtf16(&ar_, i, wide.data());
            Entry e;
            for (const UInt16 c : wide)  // (textures have plain names)
                if (c) e.name += c == '\\' ? '/' : c < 127 ? char(c) : '_';
            e.size = SzArEx_GetFileSize(&ar_, i);
            e.index = i;
            entries_.push_back(std::move(e));
        }
    }
    ~Quest7z() { free(); }
    Quest7z(const Quest7z&) = delete;
    Quest7z& operator=(const Quest7z&) = delete;

    const std::vector<Entry>& entries() const { return entries_; }

    // The files `wanted` says yes to, in the order they are packed in.
    void read(const std::function<bool(const Entry&)>& wanted, const std::function<void(const Entry&, const Bytes&)>& file) {
        for (UInt32 folder = 0; folder < ar_.db.NumFolders; folder++) {
            std::vector<const Entry*> all;  // of this block
            const UInt32 from = ar_.FolderToFile[folder], to = ar_.FolderToFile[folder + 1];
            for (const Entry& e : entries_)
                if (e.index >= from && e.index < to && ar_.FileToFolder[e.index] == folder && wanted(e)) all.push_back(&e);
            if (!all.empty()) block(folder, all, file);
        }
    }

private:
    struct In {
        ISeekInStream vt;
        std::FILE* f = nullptr;
    } in_{};
    CLookToRead2 look_{};
    Byte lookBuf_[1 << 16];
    CSzArEx ar_{};
    std::vector<Entry> entries_;

    static const ISzAlloc& alloc() {
        static const ISzAlloc a = {[](ISzAllocPtr, size_t n) -> void* { return n ? std::malloc(n) : nullptr; }, [](ISzAllocPtr, void* p) { std::free(p); }};
        return a;
    }
    void free() {
        SzArEx_Free(&ar_, &alloc());
        if (in_.f) std::fclose(in_.f);
        in_.f = nullptr;
    }
    [[noreturn]] static void damaged() { throw std::runtime_error("this .7z is damaged: download it again"); }

    void block(UInt32 folder, const std::vector<const Entry*>& all, const std::function<void(const Entry&, const Bytes&)>& file) {
        const CSzAr& db = ar_.db;
        CSzData sd;
        sd.Data = db.CodersData + db.FoCodersOffsets[folder];
        sd.Size = db.FoCodersOffsets[folder + 1] - db.FoCodersOffsets[folder];
        const Byte* props = sd.Data;
        CSzFolder how;
        if (SzGetNextFolderItem(&how, &sd) != SZ_OK) damaged();
        const CSzCoderInfo& coder = how.Coders[0];
        const bool lzma = coder.MethodID == 0x30101, lzma2 = coder.MethodID == 0x21, stored = coder.MethodID == 0;
        if (how.NumCoders != 1 || how.NumPackStreams != 1 || (!lzma && !lzma2 && !stored))
            throw std::runtime_error("this .7z has an unusual packing: unpack it on the PC and copy the folder");
        props += coder.PropsOffset;
        const UInt32 stream = db.FoStartPackStreamIndex[folder];
        std::uint64_t packed = db.PackPositions[stream + 1] - db.PackPositions[stream];
        const std::uint64_t size = SzAr_GetFolderUnpackSize(&db, folder);
        if (fseeko(in_.f, off_t(ar_.dataPos + db.PackPositions[stream]), SEEK_SET) != 0) damaged();

        struct Decoder {  // (frees itself)
            CLzma2Dec d;
            Bytes window;
            Decoder() { Lzma2Dec_CONSTRUCT(&d) }
            ~Decoder() { LzmaDec_FreeProbs(&d.decoder, &alloc()); }
        } dec;
        if (!stored) {
            const SRes r = lzma ? LzmaDec_AllocateProbs(&dec.d.decoder, props, coder.PropsSize, &alloc())
                                : coder.PropsSize == 1 ? Lzma2Dec_AllocateProbs(&dec.d, props[0], &alloc()) : SZ_ERROR_UNSUPPORTED;
            if (r == SZ_ERROR_MEM) throw std::runtime_error("there is not enough memory for this .7z: unpack it on the PC and copy the folder");
            if (r != SZ_OK) damaged();
            const std::uint64_t window = std::min<std::uint64_t>(std::max<std::uint64_t>(dec.d.decoder.prop.dicSize, 1 << 16), std::max<std::uint64_t>(size, 1 << 16));
            if (window > 1u << 30) throw std::runtime_error("this .7z needs too much memory: unpack it on the PC and copy the folder");
            dec.window.resize(size_t(window));
            dec.d.decoder.dic = dec.window.data();
            dec.d.decoder.dicBufSize = dec.window.size();
            if (lzma) LzmaDec_Init(&dec.d.decoder);
            else Lzma2Dec_Init(&dec.d);
        }
        Bytes in(1 << 18), out(1 << 18), now;
        size_t have = 0, at = 0;
        std::uint64_t done = 0;
        const std::uint64_t first = ar_.UnpackPositions[ar_.FolderToFile[folder]];
        size_t next = 0;
        while (next < all.size()) {
            if (at == have && packed) {
                have = std::fread(in.data(), 1, size_t(std::min<std::uint64_t>(in.size(), packed)), in_.f);
                if (!have) damaged();
                packed -= have, at = 0;
            }
            SizeT got = SizeT(std::min<std::uint64_t>(out.size(), size - done)), took = have - at;
            if (stored) {
                got = took = std::min(got, took);
                std::copy_n(in.data() + at, got, out.data());
            } else {
                ELzmaStatus status;
                const SRes r = lzma ? LzmaDec_DecodeToBuf(&dec.d.decoder, out.data(), &got, in.data() + at, &took, LZMA_FINISH_ANY, &status)
                                    : Lzma2Dec_DecodeToBuf(&dec.d, out.data(), &got, in.data() + at, &took, LZMA_FINISH_ANY, &status);
                if (r != SZ_OK) damaged();
            }
            if (!got && !took) damaged();
            at += took;
            // What of this piece belongs to which file:
            size_t p = 0;
            for (;;) {
                const Entry& e = *all[next];
                const std::uint64_t start = ar_.UnpackPositions[e.index] - first, end = start + e.size;
                const std::uint64_t here = done + p;
                if (end > size || e.size > 256u << 20) damaged();
                if (here < start) p += size_t(std::min<std::uint64_t>(start - here, got - p));
                if (done + p < start) break;
                if (now.empty()) now.reserve(size_t(e.size));
                const size_t n = size_t(std::min<std::uint64_t>(end - (done + p), got - p));
                now.insert(now.end(), out.begin() + std::ptrdiff_t(p), out.begin() + std::ptrdiff_t(p + n));
                p += n;
                if (now.size() < e.size) break;
                if (SzBitWithVals_Check(&ar_.CRCs, e.index) && CrcCalc(now.data(), now.size()) != ar_.CRCs.Vals[e.index]) damaged();
                file(e, now);
                now.clear();
                if (++next == all.size()) break;
            }
            done += got;
        }
    }
};
