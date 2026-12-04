// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// diverge_test.cpp -- the divergence finder (diverge.h): page hashes fold pointers into module images (same state at
// another load address hashes the same), list parsing, and two simulated copies written through Writer and read
// back: the first differing frame and page are where the copies were made to differ.

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "jstars/net/diverge.h"
#include "jstars/netcore/tests/check.h"

using namespace JStars::Net;

namespace {

// A fake guest: `size` bytes at `base`.
struct Mem {
    uint64_t base;
    std::vector<uint8_t> bytes;
    bool Read(uint64_t addr, void* dst, size_t n) const {
        if (addr < base || addr + n > base + bytes.size()) {
            return false;
        }
        std::memcpy(dst, bytes.data() + (addr - base), n);
        return true;
    }
    void Put64(uint64_t addr, uint64_t v) {
        std::memcpy(bytes.data() + (addr - base), &v, 8);
    }
};

std::string WorkDir(int argc, char** argv) {
    for (int i = argc - 1; i >= 1; --i) {
        if (std::strcmp(argv[i], "--long") != 0) {
            return argv[i];
        }
    }
    return (std::filesystem::temp_directory_path() / "diverge_test").string();
}

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    const std::string work = WorkDir(argc, argv);

    { // folding: the same data with pointers into the image at another base hashes equal; real changes do not
        std::vector<uint8_t> a(Diverge::kPage, 0), b(Diverge::kPage, 0);
        const uint64_t base_a = 0xb360000, base_b = 0xb580000, image_size = 0x1000000;
        for (int i = 0; i < 64; ++i) {
            const uint64_t pa = base_a + 0x1234 + i * 16, pb = base_b + 0x1234 + i * 16;
            std::memcpy(a.data() + i * 32, &pa, 8);
            std::memcpy(b.data() + i * 32, &pb, 8);
            const uint64_t v = 0xabc0000 + i; // below both images: a plain value
            std::memcpy(a.data() + i * 32 + 8, &v, 8);
            std::memcpy(b.data() + i * 32 + 8, &v, 8);
        }
        const Diverge::Image ia[] = {{"eboot.bin", base_a, image_size}};
        const Diverge::Image ib[] = {{"eboot.bin", base_b, image_size}};
        CHECK(Diverge::HashPage(a.data(), a.size(), ia) == Diverge::HashPage(b.data(), b.size(), ib),
              "relocated pointers fold to the same hash");
        CHECK(Diverge::HashPage(a.data(), a.size(), {}) != Diverge::HashPage(b.data(), b.size(), {}),
              "without images they differ");
        b[100] ^= 1;
        CHECK(Diverge::HashPage(a.data(), a.size(), ia) != Diverge::HashPage(b.data(), b.size(), ib),
              "one bit of real data differs");
        CHECK(Diverge::HashPage(a.data(), 13, {}) != Diverge::HashPage(a.data(), 12, {}), "length matters");
    }
    { // lists
        const auto f = Diverge::ParseFrames(" 870, 860-862 ,870,x,5-3,");
        CHECK(f == std::vector<uint32_t>({860, 861, 862, 870}), "frames parsed, sorted, unique (%zu)", f.size());
        CHECK(Diverge::ParseFrames("0-100000").size() == 10000, "capped at 10000 frames");
        std::vector<Diverge::Range> r;
        std::string err;
        CHECK(Diverge::ParseRanges("0x200000000:0x10000, 4096:8192", r, err) && r.size() == 2 &&
                  r[0].base == 0x200000000ull && r[0].size == 0x10000 && r[1].base == 4096 && r[1].name == "r1",
              "ranges parsed (%s)", err.c_str());
        r.clear();
        CHECK(!Diverge::ParseRanges("0x1000", r, err) && !err.empty(), "missing size rejected");
        CHECK(!Diverge::ParseRanges("0x1000:0", r, err), "zero size rejected");
    }
    { // two copies through the writer: identical until frame 7, then one word of page 2 of range 1 differs
        const uint64_t base_h = 0x40000000, base_j = 0x40000000;
        Mem h{base_h, std::vector<uint8_t>(0x8000, 0)}, j{base_j, std::vector<uint8_t>(0x8000, 0)};
        const std::vector<Diverge::Range> rh = {{"eboot.bin.w0", base_h, 0x3000}, {"eboot.bin.w1", base_h + 0x3000, 0x4800}};
        const std::vector<Diverge::Range> rj = {{"eboot.bin.w0", base_j, 0x3000}, {"eboot.bin.w1", base_j + 0x3000, 0x4800}};
        const std::string dh = work + "/dv_h", dj = work + "/dv_j";
        Diverge::Writer wh, wj;
        std::string err;
        CHECK(wh.Open(dh, rh, {{"eboot.bin", base_h, 0x8000}}, err) && wj.Open(dj, rj, {{"eboot.bin", base_j, 0x8000}}, err),
              "writers open (%s)", err.c_str());
        CHECK(wh.Ranges().size() == 2 && wh.Ranges()[1].size == 0x5000, "range rounded out to whole pages");
        size_t first_count = 0, later_max = 0;
        for (uint32_t frame = 1; frame <= 12; ++frame) {
            // same game logic on both: a counter in page 0 and a pointer to it in page 1
            h.Put64(base_h + 0x10, frame);
            j.Put64(base_j + 0x10, frame);
            h.Put64(base_h + 0x1008, base_h + 0x10);
            j.Put64(base_j + 0x1008, base_j + 0x10);
            if (frame >= 7) {
                j.Put64(base_j + 0x3000 + 2 * 0x1000 + 0x18, 0xBAD0 + frame); // range 1, page 2, word 3
            }
            const size_t nh = wh.Frame(frame, [&](uint64_t a, void* d, size_t n) { return h.Read(a, d, n); });
            wj.Frame(frame, [&](uint64_t a, void* d, size_t n) { return j.Read(a, d, n); });
            if (frame == 1) {
                first_count = nh;
            } else {
                later_max = std::max(later_max, nh);
            }
            if (frame == 7) {
                CHECK(wh.Dump(frame, [&](uint64_t a, void* d, size_t n) { return h.Read(a, d, n); }, err) &&
                          wj.Dump(frame, [&](uint64_t a, void* d, size_t n) { return j.Read(a, d, n); }, err),
                      "dumps written (%s)", err.c_str());
            }
        }
        wh.Close();
        wj.Close();
        CHECK(first_count == 3 + 5, "first frame lists every page (%zu)", first_count);
        CHECK(later_max == 1, "later frames list only changed pages (%zu)", later_max);
        Diverge::Replay ph, pj;
        CHECK(Diverge::ReadPages(dh + "/pages.bin", ph, err) && Diverge::ReadPages(dj + "/pages.bin", pj, err),
              "read back (%s)", err.c_str());
        CHECK(ph.frames.size() == 12 && pj.frames.size() == 12, "12 frames each");
        uint32_t first_diff = 0;
        size_t diff_range = 99, diff_page = 99;
        for (size_t i = 0; i < ph.frames.size() && i < pj.frames.size() && first_diff == 0; ++i) {
            for (size_t r = 0; r < ph.states[i].size() && first_diff == 0; ++r) {
                for (size_t p = 0; p < ph.states[i][r].size(); ++p) {
                    if (ph.states[i][r][p] != pj.states[i][r][p]) {
                        first_diff = ph.frames[i];
                        diff_range = r;
                        diff_page = p;
                        break;
                    }
                }
            }
        }
        CHECK(first_diff == 7 && diff_range == 1 && diff_page == 2, "first difference frame %u range %zu page %zu",
              first_diff, diff_range, diff_page);
        std::FILE* f = std::fopen((dh + "/dump_7.bin").c_str(), "rb");
        long size = 0;
        if (f != nullptr) {
            std::fseek(f, 0, SEEK_END);
            size = std::ftell(f);
            std::fclose(f);
        }
        CHECK(size == 8 + 8 + 2 * 24 + 0x3000 + 0x5000, "dump size %ld", size);
        std::FILE* rf = std::fopen((dh + "/ranges.txt").c_str(), "r");
        char line[256] = {};
        int ranges = 0, images = 0;
        while (rf != nullptr && std::fgets(line, sizeof line, rf) != nullptr) {
            ranges += std::strncmp(line, "range ", 6) == 0;
            images += std::strncmp(line, "image ", 6) == 0;
        }
        if (rf != nullptr) {
            std::fclose(rf);
        }
        CHECK(ranges == 2 && images == 1, "ranges.txt lists 2 ranges and 1 image");
        // a cut-off last record (process killed mid-write) keeps the frames before it
        {
            std::FILE* pf = std::fopen((dh + "/pages.bin").c_str(), "ab");
            const uint32_t hdr[2] = {13, 5};
            std::fwrite(hdr, 4, 2, pf);
            std::fwrite(hdr, 4, 1, pf);
            std::fclose(pf);
            Diverge::Replay cut;
            CHECK(Diverge::ReadPages(dh + "/pages.bin", cut, err) && cut.frames.size() == 12,
                  "truncated record ignored (%zu frames)", cut.frames.size());
        }
        std::error_code ec;
        std::filesystem::remove_all(dh, ec);
        std::filesystem::remove_all(dj, ec);
    }
    return Check::Finish("diverge_test");
}
