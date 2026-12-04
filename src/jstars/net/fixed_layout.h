// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// fixed_layout.h -- the same guest memory layout on both netplay copies. Pure and fmt-free (host-tested).
//
// Why (pair run 20261204-011454): the eboot was loaded at 0xb360000 in one copy and 0xb580000 in the other. The
// emulator reserves every free host region of more than 16 MiB from 0x400000 up as guest address space
// (address_space.cpp) and the guest's first mapping without an address (the eboot) lands at the start of the lowest
// one; below ~200 MiB the host process has its own heaps, thread stacks and driver allocations, which ASLR and the
// load order place differently in every process. Every pointer stored in guest memory then differs between the
// copies, so page hashes cannot be compared, and anything the game derives from a pointer (hash tables keyed by
// address, sort orders) can differ.
//
// With the option on, free host regions below `floor` are left to the host and every region above it starts no
// lower than `floor`; all later guest mappings are chosen by the emulator's deterministic allocator from that same
// starting point, so equal call sequences give equal addresses (thread stacks, the thread heap, flexible and direct
// mappings, TLS blocks included). The address-space digest (all reserved regions) is logged: equal digests on both
// copies mean equal layouts; a different digest means a host allocation sits inside the guest range in one copy.
//
// Env: on when JSTARS_NETPLAY is set (not "0") unless JSTARS_NETPLAY_FIXED_LAYOUT=0; JSTARS_NETPLAY_FIXED_LAYOUT=1
// also turns it on without netplay (single-copy A/B); JSTARS_NETPLAY_LAYOUT_FLOOR=<hex|dec> moves the floor.
#pragma once

#include <cstdint>
#include <span>

namespace JStars::Net::FixedLayout {

inline constexpr uint64_t kDefaultFloor = 0x40000000ull; // 1 GiB: far above the host's low allocations
inline constexpr uint64_t kMinFloor = 0x400000ull;
inline constexpr uint64_t kMaxFloor = 0x7C0000000ull; // keep most of the system-managed area (ends 0x7FFFFBFFF)

struct Options {
    bool on = false;
    uint64_t floor = 0;
};

// Pure parse of the three variables (nullptr = unset).
Options Parse(const char* netplay, const char* fixed_layout, const char* floor);
// From the process environment.
Options FromEnv();

// A free host region [base, base + size) as scanned. Clips it to start at `floor` (aligned up to `align`, a power of
// two); false = drop it (ends at or below the floor, or less than `min_size` is left).
bool Clip(uint64_t floor, uint64_t align, uint64_t min_size, uint64_t& base, uint64_t& size);

struct Region {
    uint64_t base = 0;
    uint64_t size = 0;
};
// Order-sensitive FNV-1a digest of the regions (base and size).
uint64_t Digest(std::span<const Region> regions);

} // namespace JStars::Net::FixedLayout
