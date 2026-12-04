// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Pack index (index.tsv and folder scan), the replacement fit rules, the format table and the dump sidecar.

#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

#include "jstars/gfx/tests/check.h"
#include "jstars/gfx/tex_pack.h"

using namespace JStars::Gfx;

namespace {

DdsInfo Repl(std::uint32_t dxgi, std::uint32_t w, std::uint32_t h, std::uint32_t mips) {
    DdsInfo d;
    d.dxgi = dxgi;
    d.width = w;
    d.height = h;
    d.mips = mips;
    return d;
}

} // namespace

int main() {
    // ---- index.tsv
    {
        PackIndex idx;
        std::vector<std::string> errors;
        const std::string text = "# J-Stars HD pack\r\n"
                                 "00000000000000aa\t00000000000000aa.dds\t512\t512\t10\t98\t349552\r\n"
                                 "\n"
                                 "00000000000000BB\tchars/00000000000000bb.dds\t256\t128\t9\t71\t21848\n"
                                 "00000000000000cc\t../evil.dds\t1\t1\t1\t98\t16\n"
                                 "00000000000000dd\tC:/abs.dds\t1\t1\t1\t98\t16\n"
                                 "00000000000000ee\tnot_dds.png\t1\t1\t1\t98\t16\n"
                                 "zz\tx.dds\t1\t1\t1\t98\t16\n"
                                 "00000000000000ff\tf.dds\t1\t1\t1\t98\n"
                                 "0000000000000011\tg.dds\t1\tx\t1\t98\t16\n"
                                 "00000000000000aa\taa2.dds\t512\t512\t10\t98\t100\n";
        const std::size_t added = idx.LoadTsv(text, &errors);
        CHECK(added == 2, "added %zu", added);
        CHECK(idx.Size() == 2, "size %zu", idx.Size());
        CHECK(errors.size() == 7, "errors %zu", errors.size());
        const PackEntry* a = idx.Find(0xaa);
        CHECK(a && a->file == "aa2.dds" && a->bytes == 100, "duplicate: last wins");
        const PackEntry* b = idx.Find(0xbb);
        CHECK(b && b->file == "chars/00000000000000bb.dds" && b->width == 256 && b->height == 128 && b->mips == 9 &&
                  b->dxgi == 71,
              "entry b parsed");
        CHECK(idx.KnownBytes() == 100 + 21848, "known bytes %llu",
              static_cast<unsigned long long>(idx.KnownBytes()));
        CHECK(!idx.Find(0xcc) && !idx.Find(0xdd) && !idx.Find(0xee), "unsafe/odd paths rejected");
    }

    // ---- folder scan names
    {
        PackIndex idx;
        CHECK(idx.AddFile("0123456789abcdef.dds"), "plain key name");
        CHECK(idx.AddFile("fedcba9876543210_ichigo_face.DDS"), "key with note, upper ext");
        CHECK(!idx.AddFile("0123456789abcdef.dds"), "duplicate accepted");
        CHECK(!idx.AddFile("0123456789abcdef.png"), "png accepted");
        CHECK(!idx.AddFile("0123456789abcdefX.dds"), "17th char not underscore accepted");
        CHECK(!idx.AddFile("0123456789abcde.dds"), "short key accepted");
        CHECK(!idx.AddFile("index.tsv"), "index accepted");
        CHECK(!idx.AddFile("g123456789abcdef.dds"), "non-hex accepted");
        CHECK(idx.Size() == 2 && idx.Find(0x0123456789abcdefull) && idx.Find(0xfedcba9876543210ull), "scan size");
        CHECK(idx.Find(0xfedcba9876543210ull)->bytes == 0, "scan bytes unknown");
    }

    // ---- fit rules
    {
        const OrigTex bc3{256, 128, 9, Family::Bc3};
        CHECK(CheckFit(bc3, Repl(Dxgi::Bc7, 1024, 512, 11)).ok, "x4 BC7 with full chain");
        CHECK(CheckFit(bc3, Repl(Dxgi::Bc7, 1024, 512, 11)).scale == 4, "scale 4");
        CHECK(CheckFit(bc3, Repl(Dxgi::Bc1, 512, 256, 9)).ok, "x2 BC1 with 9 mips");
        CHECK(CheckFit(bc3, Repl(Dxgi::Bc7, 256, 128, 9)).ok, "x1 recompress");
        CHECK(!CheckFit(bc3, Repl(Dxgi::Bc7, 512, 256, 8)).ok, "fewer mips accepted");
        CHECK(!CheckFit(bc3, Repl(Dxgi::Bc7, 512, 512, 10)).ok, "aspect change accepted");
        CHECK(!CheckFit(bc3, Repl(Dxgi::Bc7, 384, 192, 9)).ok, "non-integer scale accepted");
        CHECK(!CheckFit(bc3, Repl(Dxgi::Bc7, 256 * 9, 128 * 9, 12)).ok, "scale 9 accepted");
        CHECK(!CheckFit(bc3, Repl(Dxgi::Bc4, 512, 256, 9)).ok, "BC4 replacement accepted");
        CHECK(!CheckFit(bc3, Repl(Dxgi::Bc5, 512, 256, 9)).ok, "BC5 replacement accepted");
        CHECK(!CheckFit(bc3, Repl(Dxgi::R8, 512, 256, 9)).ok, "R8 replacement accepted");
        DdsInfo arr = Repl(Dxgi::Bc7, 512, 256, 9);
        arr.array_size = 2;
        CHECK(!CheckFit(bc3, arr).ok, "array accepted");
        DdsInfo cube = Repl(Dxgi::Bc7, 512, 256, 9);
        cube.cube = true;
        cube.array_size = 6;
        CHECK(!CheckFit(bc3, cube).ok, "cube accepted");
        CHECK(!CheckFit(OrigTex{256, 128, 1, Family::Bc5}, Repl(Dxgi::Bc7, 512, 256, 1)).ok, "BC5 source (normals)");
        CHECK(!CheckFit(OrigTex{256, 128, 1, Family::R8}, Repl(Dxgi::Bc7, 512, 256, 1)).ok, "R8 source (data)");
        CHECK(!CheckFit(OrigTex{256, 128, 1, Family::Rgb10A2}, Repl(Dxgi::Bc7, 512, 256, 1)).ok, "10:10:10:2 source");
        CHECK(!CheckFit(OrigTex{0, 128, 1, Family::Bc3}, Repl(Dxgi::Bc7, 512, 256, 1)).ok, "zero-size source");
        CHECK(CheckFit(OrigTex{8192, 8192, 1, Family::Rgba8}, Repl(Dxgi::Bc7, 16384, 16384, 1)).ok, "max dim");
        CHECK(!CheckFit(OrigTex{8192, 8192, 1, Family::Rgba8}, Repl(Dxgi::Bc7, 32768, 32768, 1)).ok, "over max");
        CHECK(CheckFit(OrigTex{100, 60, 1, Family::R5G6B5}, Repl(Dxgi::Bc1, 200, 120, 1)).ok, "565 source, NPOT");
    }

    // ---- format table
    {
        CHECK(FromVk(137) && FromVk(137)->family == Family::Bc3 && FromVk(137)->dxgi == Dxgi::Bc3, "vk BC3");
        CHECK(FromVk(146) && FromVk(146)->srgb && FromVk(146)->family == Family::Bc7, "vk BC7 sRGB");
        CHECK(FromVk(131) && FromVk(131)->family == Family::Bc1, "vk BC1 RGB");
        CHECK(FromDxgi(Dxgi::Bc1) && FromDxgi(Dxgi::Bc1)->vk == 133, "dxgi BC1 -> RGBA variant");
        CHECK(!FromVk(0) && !FromVk(999) && !FromDxgi(0) && !FromDxgi(2), "unknown formats");
        CHECK(ReplacementVk(Family::Bc7, true) == 146 && ReplacementVk(Family::Bc7, false) == 145, "BC7 pick");
        CHECK(ReplacementVk(Family::Bc1, true) == 134 && ReplacementVk(Family::Rgba8, true) == 43, "BC1/RGBA pick");
        CHECK(ReplacementVk(Family::Bc5, false) == 0 && ReplacementVk(Family::R8, false) == 0, "no data formats");
        for (std::uint32_t vk : {37u, 43u, 44u, 50u, 131u, 132u, 133u, 134u, 135u, 136u, 137u, 138u, 145u, 146u}) {
            const FormatInfo* f = FromVk(vk);
            CHECK(f && IsReplaceableSource(f->family) && IsReplacementFormat(f->family), "vk %u replaceable", vk);
        }
        for (std::uint32_t vk : {9u, 16u, 139u, 141u, 64u}) {
            const FormatInfo* f = FromVk(vk);
            CHECK(f && !IsReplaceableSource(f->family), "vk %u must stay original", vk);
        }
    }

    // ---- dump sidecar
    {
        DumpMeta m;
        m.key = 0x00ff00ff00ff00ffull;
        m.desc.width = 256;
        m.desc.height = 128;
        m.desc.levels = 9;
        m.desc.vk_format = 137;
        m.dxgi = Dxgi::Bc3;
        m.bytes = 43704;
        const std::string j = DumpJson(m);
        CHECK(j.find("\"key\": \"00ff00ff00ff00ff\"") != std::string::npos, "json key");
        CHECK(j.find("\"width\": 256") != std::string::npos && j.find("\"levels\": 9") != std::string::npos,
              "json dims");
        CHECK(j.find("\"dxgi_format\": 77") != std::string::npos && j.find("\"srgb\": false") != std::string::npos,
              "json format");
        CHECK(j.front() == '{' && j.find('}') != std::string::npos, "json braces");
    }

    // ---- lookup cost: index Find on a 20000-entry pack
    {
        PackIndex idx;
        std::string text;
        for (std::uint32_t i = 0; i < 20000; ++i) {
            const std::string k = KeyHex(0x1000000000000000ull + i * 7919ull);
            text += k + "\t" + k + ".dds\t512\t512\t10\t98\t349552\n";
        }
        CHECK(idx.LoadTsv(text) == 20000, "big index");
        const auto t0 = std::chrono::steady_clock::now();
        std::uint64_t hits = 0;
        for (std::uint32_t r = 0; r < 50; ++r) {
            for (std::uint32_t i = 0; i < 20000; ++i) {
                hits += idx.Find(0x1000000000000000ull + i * 7919ull + (r & 1)) != nullptr;
            }
        }
        const double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count();
        CHECK(hits >= 20000 * 25, "hits %llu", static_cast<unsigned long long>(hits));
        RESULT("index_find_ns", "%.1f", ns / (50.0 * 20000.0));
        RESULT("index_listed_mb_20000", "%llu", static_cast<unsigned long long>(idx.KnownBytes() >> 20));
    }

    return Check::Finish("tex_pack_test");
}
