// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <string_view>
#include <vector>
#include "jstars/snapshot/snapshot_types.h"

// The versioned list of guest address ranges that make up the fight state (the play path), with
// per-region exclusion masks: byte ranges inside a region that are free-running or cache data
// (pointers that legitimately differ between peers, audio work areas...). Excluded bytes are
// never compared, copied, restored or hashed.
//
// In the emulator a guest address is also the host address (shadPS4 maps guest memory
// identity-style), so `base` is the guest VAddr cast to a pointer.
namespace JStars::Snapshot {

struct Exclusion {
    u64 offset; // from the region start
    u64 size;
};

struct Region {
    std::string name;
    u8* base = nullptr;
    u64 size = 0;
    std::vector<Exclusion> exclude; // sorted, merged by Finalize()
};

class RegionSet {
public:
    /// Bumped by whoever edits the list; part of the layout hash the peers compare at handshake.
    u32 version = 1;

    /// Adds a region; returns its index or -1 if size is 0.
    int Add(std::string name, void* base, u64 size);
    /// Excludes [offset, offset+size) of region `index`.
    Status Exclude(int index, u64 offset, u64 size);
    /// Excludes an absolute address range from whichever regions it overlaps.
    void ExcludeRange(const void* addr, u64 size);

    /// Sorts/merges exclusions and checks that regions do not overlap. Call before use.
    Status Finalize();

    const std::vector<Region>& Regions() const {
        return regions;
    }
    u64 TotalBytes() const;
    u64 IncludedBytes() const;

    /// Hash of the layout (version, names, addresses, sizes, exclusions, chunk size): both peers
    /// must agree on it or their region hashes are not comparable.
    u64 LayoutHash(u32 chunk_size) const;

    /// Text form, one item per line, '#' comments:
    ///   region <name> <hex addr> <hex size>
    ///   exclude <name> <hex offset> <hex size>
    ///   version <n>
    /// Addresses are guest addresses (identity-mapped). Returns false with a message on error.
    bool Parse(std::string_view text, std::string* error);

    /// Resolves a region whose address is only known at run time (an entry with "kind" and no
    /// "addr", e.g. the main thread's stack above the boundary rsp, or a heap block found by its
    /// allocation site). Return false to reject the entry. On entry *size holds the entry's
    /// "size" (0 if none). Returning true with *size == 0 adds nothing for that entry (the
    /// resolver may have added regions itself, or the entry is only a precondition).
    using Resolver = bool (*)(void* ctx, std::string_view name, std::string_view kind, u64* addr,
                              u64* size);

    /// JSON form (fightstate_v102.json, written by the M0 tools). Numbers are JSON integers or
    /// strings ("0x1f000" or "4096"); unknown keys are ignored:
    ///   { "version": 3,
    ///     "regions": [ { "name": "fighters", "addr": "0x8012340000", "size": "0x40000",
    ///                    "exclude": [ { "offset": "0x120", "size": 8, "why": "cache ptr" } ] },
    ///                  { "name": "main_stack", "kind": "main_stack" } ],
    ///     "exclude": [ { "addr": "0x8012350000", "size": 16, "why": "free-running timer" } ] }
    /// Top-level "exclude" entries are absolute and applied to whichever regions they overlap; an
    /// entry with "kind" instead of "addr" goes through the resolver ({ "kind": ..., "size": 8 }).
    bool ParseJson(std::string_view text, std::string* error, Resolver resolver = nullptr,
                   void* resolver_ctx = nullptr);

private:
    std::vector<Region> regions;
};

} // namespace JStars::Snapshot
