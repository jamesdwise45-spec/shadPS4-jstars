// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// diverge.h -- divergence finder: per-frame 4 KiB page hashes of chosen guest ranges, written at each frame boundary
// on the main thread, so two copies' logs can be compared offline (tools\netplay\Find-Divergence.ps1). Pure and
// fmt-free (host-tested); game_link.cpp picks the ranges and reads guest memory.
//
// Env (game_link.cpp): JSTARS_DIVERGE_DIR=<dir> turns it on (one dir per copy).
//   JSTARS_DIVERGE_MODULES=eboot.bin[,libc.prx,...]  writable PT_LOAD segments (.data/.bss) of these modules
//   JSTARS_DIVERGE_RANGES=<addr>:<size>[,...]         extra guest ranges (hex or decimal; heap blocks, pools)
//   JSTARS_DIVERGE_STACK=1                            the main thread's stack from the boundary's stack pointer up
//                                                     (host frames in it make it noisy; off by default)
//   JSTARS_DIVERGE_DUMP_FRAME=N[,M,A-B,A-B/S]          raw copy of every range at those frames (dump_<frame>.bin;
//                                                     A-B/S = every S-th frame from A to B)
//   JSTARS_DIVERGE_FIGHT=<object bytes>|1             also the heap objects behind the fight-state items
//                                                     (game_link.cpp: opens once every item resolves)
//   JSTARS_DIVERGE_FROM=N / JSTARS_DIVERGE_TO=M       hash only frames N..M (default all)
//
// Files in the dir:
//   ranges.txt   one line per range: "range <id> <name> <base hex> <size hex>", and one per module image
//                "image <name> <base hex> <size hex>" (the tool uses these to tell a pointer that differs only
//                by the load address from a real difference).
//   pages.bin    "JSDVPG01", then per hashed frame: u32 frame, u32 n, n x {u32 range, u32 page, u64 hash}; the
//                first record of a range lists all its pages, later ones only the pages whose hash changed.
//   dump_<N>.bin "JSDVDP01", u32 frame, u32 ranges, per range {u32 id, u32 pad, u64 base, u64 size, bytes}.
// Hashes fold every 8-byte word that points into a listed module image to (image index, offset), so equal states
// hash equal even if the module bases differ (JSTARS_NETPLAY_FIXED_LAYOUT=0 runs).
#pragma once

#include <cstdint>
#include <cstdio>
#include <functional>
#include <span>
#include <string>
#include <vector>

namespace JStars::Net::Diverge {

inline constexpr uint64_t kPage = 4096;

struct Range {
    std::string name;
    uint64_t base = 0;
    uint64_t size = 0;
};

struct Image {
    std::string name;
    uint64_t base = 0;
    uint64_t size = 0;
};

// Hash of one page (`n` bytes, n % 8 == 0 not required); words pointing into an image are folded.
uint64_t HashPage(const uint8_t* p, size_t n, std::span<const Image> images);

// "N", "N,M", "A-B" lists -> sorted frames (bounded to 10000 entries).
std::vector<uint32_t> ParseFrames(const std::string& text);
// "<addr>:<size>[,...]" -> ranges named "r0", "r1", ...; false on a syntax error (err says where).
bool ParseRanges(const std::string& text, std::vector<Range>& out, std::string& err);

// Reads guest memory; false = unreadable (the page then hashes as a fixed marker).
using ReadFn = std::function<bool(uint64_t addr, void* dst, size_t n)>;

class Writer {
public:
    ~Writer();
    // Creates the dir's files (overwrites); ranges are page-aligned outward.
    bool Open(const std::string& dir, std::vector<Range> ranges, std::vector<Image> images, std::string& err);
    bool IsOpen() const { return pages_ != nullptr; }
    // Hashes every page and appends the changed ones for `frame`. Returns the number of pages written.
    size_t Frame(uint32_t frame, const ReadFn& read);
    // Raw copy of all ranges.
    bool Dump(uint32_t frame, const ReadFn& read, std::string& err);
    void Close();
    const std::vector<Range>& Ranges() const { return ranges_; }
    uint64_t FramesWritten() const { return frames_; }
    uint64_t BytesHashed() const { return bytes_; }

private:
    std::string dir_;
    std::vector<Range> ranges_;
    std::vector<Image> images_;
    std::vector<std::vector<uint64_t>> last_; // per range, per page
    std::vector<bool> first_;
    std::FILE* pages_ = nullptr;
    std::vector<uint8_t> buf_;
    uint64_t frames_ = 0;
    uint64_t bytes_ = 0;
};

// ---- reading back (the host tests; the tool reimplements this in Python) ----

// Page hashes of every range after each frame: state[frame][range][page].
struct Replay {
    std::vector<uint32_t> frames;
    std::vector<std::vector<std::vector<uint64_t>>> states;
};
bool ReadPages(const std::string& path, Replay& out, std::string& err);

} // namespace JStars::Net::Diverge
