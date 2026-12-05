// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// battle_camera.h -- the per-fighter "type 2" battle cameras in the fight hash (rewind_common FightHashes items
// cam2_f0..cam2_f8). Header only and pure (reads through a callback): resim/tests/battle_camera_test.cpp.
//
// Why (research/MOVE_DIRECTION_CAMERA.md): movement is camera-relative. The walk turn (0x2c850) rotates the stick by
// the fighter's own battle camera look vector (target +0xa0 - eye +0x90), and the camera update 0x48000 (run for
// every active camera by the camera manager, no view read) keeps smoothed state, timers and mode there. So the
// cameras are simulation state. They are in the snapshot already (the region list covers every CPU-writable mapping,
// fightstate_v102.h), and these items put them into the cross-PC compare too: a camera divergence shows the frame it
// happens instead of a frame later through positions. Not per-PC: never masked by native_local. (The render cameras,
// vptr eboot+0x7d0080, are another class: derived per frame, not hashed.)
//
// Lookup (static, CUSA01593 v1.02): camera manager M = *(*(eboot+0x7e6fe8) + 0x20) (0xd7a00() + 0x20); its id table
// T = *(M+0x8): T+0x0 sorted u32 ids, T+0x10 camera pointers, T+0x20 u32 count (0x2682b0 binary search). A type-2
// camera has vptr eboot+0x7b11b0 (ctor 0x46170) and its fighter index at +0xf4. Item f = the first type-2 camera
// with fighter index f in id order (the same on both PCs: the same fight state). Hashed: +0x90..+0x3b0 (eye, target
// and every field the update writes), with the qword at +0x1c8 (set to 0 by the ctor; may hold a pointer) and any
// qword whose value is a guest address left out (the heap layout is not part of the compare). COM fighters have no
// type-2 camera: their items read 0 (unresolved), like any absent item.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <string>

namespace JStars::Resim::BattleCamera {

inline constexpr uint64_t kManagerHolder = 0x7e6fe8; // eboot offset: *(this) = 0xd7a00()
inline constexpr uint64_t kManager = 0x20;           // holder + 0x20: the camera manager
inline constexpr uint64_t kTable = 0x8;              // manager + 0x8: the id table
inline constexpr uint64_t kValues = 0x10;            // table + 0x10: camera pointers
inline constexpr uint64_t kCount = 0x20;             // table + 0x20: u32 entries
inline constexpr uint64_t kVptr = 0x7b11b0;          // eboot offset of the type-2 camera vtable
inline constexpr uint64_t kFighterIndex = 0xf4;      // camera + 0xf4: s32 fighter index
inline constexpr uint64_t kFrom = 0x90, kTo = 0x3b0; // hashed bytes
inline constexpr uint64_t kSkipQword = 0x1c8;        // left out (ctor sets 0; may be a pointer)
inline constexpr int kFighters = 9;                  // battle+0xd0 .. +0x110 (the fighter roots)
inline constexpr uint32_t kMaxCameras = 512;         // sanity bound on the table
/// Off: Find() walks the whole camera table for every item on every checksum, through guest reads that query the
/// host page map; nine items cost ~140 ms per frame in a linked fight (7 fps). Back on once the camera addresses
/// are cached per fight.
inline constexpr bool kInFightHash = false;

/// Item chain text: "battlecam:<f>" (not a sync-item chain; rewind_common resolves it here).
inline constexpr const char* kChainPrefix = "battlecam:";

inline std::string ItemName(int f) {
    return "cam2_f" + std::to_string(f);
}
inline std::string ItemChain(int f) {
    return std::string(kChainPrefix) + std::to_string(f);
}
/// The fighter index of a "battlecam:<f>" chain, -1 for any other chain.
inline int ParseChain(const std::string& chain) {
    const std::string p = kChainPrefix;
    if (chain.size() <= p.size() || chain.compare(0, p.size(), p) != 0) {
        return -1;
    }
    int f = 0;
    for (size_t i = p.size(); i < chain.size(); ++i) {
        if (chain[i] < '0' || chain[i] > '9' || f > 1000) {
            return -1;
        }
        f = f * 10 + (chain[i] - '0');
    }
    return f < kFighters ? f : -1;
}

using ReadFn = std::function<bool(uint64_t addr, void* dst, size_t n)>;

/// The type-2 camera of fighter `f` (its address), 0 when there is none or the manager / table does not read.
inline uint64_t Find(const ReadFn& read, uint64_t eboot, int f) {
    const auto q = [&](uint64_t a, uint64_t* v) { return a != 0 && read(a, v, sizeof *v) && *v != 0; };
    uint64_t holder = 0, mgr = 0, table = 0, values = 0;
    uint32_t count = 0;
    if (!q(eboot + kManagerHolder, &holder) || !q(holder + kManager, &mgr) || !q(mgr + kTable, &table) ||
        !q(table + kValues, &values) || !read(table + kCount, &count, sizeof count)) {
        return 0;
    }
    if (count > kMaxCameras) {
        return 0;
    }
    for (uint32_t i = 0; i < count; ++i) {
        uint64_t cam = 0, vt = 0;
        int32_t fi = -1;
        if (!q(values + 8ull * i, &cam) || !read(cam, &vt, sizeof vt) || vt != eboot + kVptr ||
            !read(cam + kFighterIndex, &fi, sizeof fi)) {
            continue;
        }
        if (fi == f) {
            return cam;
        }
    }
    return 0;
}

/// Clears the left-out qwords of the hashed bytes (`bytes` = camera + kFrom .. + kTo): the +0x1c8 qword and every
/// 8-aligned qword whose value `is_pointer` calls a guest address.
inline void Mask(uint8_t* bytes, size_t n, const std::function<bool(uint64_t)>& is_pointer) {
    for (size_t off = 0; off + 8 <= n; off += 8) {
        uint64_t v = 0;
        std::memcpy(&v, bytes + off, 8);
        if (kFrom + off == kSkipQword || (v != 0 && is_pointer && is_pointer(v))) {
            std::memset(bytes + off, 0, 8);
        }
    }
}

} // namespace JStars::Resim::BattleCamera
