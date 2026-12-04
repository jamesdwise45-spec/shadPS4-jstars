// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <cstddef>
#include <memory>
#include <utility>
#include <vector>
#include "jstars/snapshot/page_tracker.h"
#include "jstars/snapshot/snapshot_engine.h"

// Dirty-page hint for the snapshot engine (resim netplay).
//
// Without a hint every Save hashes every chunk of the region set (hundreds of MiB per frame).
// RegionDirtyTracker write-protects the 4 KiB pages that hold the engine's included bytes through
// the shared ProtectionArbiter (its own client, SnapshotCpu, so the GPU page manager's protections
// and the GPU-mapped copy-on-write journal are never lifted or re-armed by it). The first write to
// a page faults; the handler marks the page dirty and lifts the tracker's protection. At a Save the
// dirty pages are collected and protected again, and only their chunks are compared; at a Load the
// dirty pages plus the chunks of the undone deltas are compared / restored.
//
// Exactness. A chunk the engine skips must equal the newest saved image. The tracker therefore
// falls back to a full (unhinted) Save/Load, and re-arms everything first, whenever it cannot vouch
// for every page:
//  - not armed yet (first save after Configure), or Invalidate() was called (a Save that was dropped
//    again, any engine error);
//  - the mapping generation changed (guest map/unmap/mprotect: the OS protection of a page may have
//    been replaced behind the arbiter's back). Re-arming re-issues the OS calls (ResyncLocked);
//  - writers that do not fault (the memory manager's backing-alias writes used by the GPU command
//    processor and the buffer/texture caches) report their range through MarkWritten().
// Every `verify_every`-th hinted operation runs the full detection instead and counts the changed
// chunks the hint would have missed (must stay 0; a full operation is exact either way). A miss
// turns the hint off for good (HintOff(): every later operation is full, nothing is protected).
//
// Untracked pages (SetUntracked, e.g. the page holding the boundary rsp, which the saving thread's
// own host frames share) are never protected and their chunks are in every hint.
//
// Faults while not armed. Disarm / Configure / the first Arm run while other threads write. A
// write that faulted on a page of this tracker (current or previous run list) while its protection
// was being changed is retried once the page is writable again, never passed on as unhandled.
//
// Ordering. Collect exchanges the dirty bits and re-protects their pages under the arbiter lock
// before the engine reads memory; the fault handler marks + unprotects under the same lock. A write
// lands before the re-protect (the following copy sees it) or faults after it (next collect). A
// MarkWritten() runs after its write, so a collect that misses it leaves the bit for the next one.
namespace JStars::Snapshot {

class RegionDirtyTracker {
public:
    explicit RegionDirtyTracker(ProtectionArbiter& arbiter, size_t page = 4096);
    ~RegionDirtyTracker();
    RegionDirtyTracker(const RegionDirtyTracker&) = delete;
    RegionDirtyTracker& operator=(const RegionDirtyTracker&) = delete;

    /// Mapping generation (e.g. guest map + unmap + protect events): any change since the last arm
    /// makes the next operation a full one. nullptr = no such source.
    using GenerationFn = u64 (*)(void* ctx);
    void SetGeneration(GenerationFn fn, void* ctx) {
        gen_fn = fn;
        gen_ctx = ctx;
    }
    /// Every n-th hinted operation is a verified full one (0 = never).
    void SetVerifyEvery(u32 n) {
        verify_every = n;
    }

    /// Builds the page list from the engine's chunks (after Engine::Configure). Disarms first.
    void Configure(const Engine& engine);
    /// Lifts every protection of this tracker; the next operation is a full one.
    void Disarm();
    /// The next operation is a full one (re-arms first). Use after anything that may leave the
    /// engine's newest image different from live memory outside the dirty set.
    void Invalidate() {
        invalid = true;
    }
    /// Pages overlapping [addr, addr+size) are left out of the next Configure (never protected)
    /// and their chunks are named in every hint. Replaces the previous list; size 0 clears it.
    void SetUntracked(uintptr_t addr, size_t size);
    /// A verified operation found a change the hint did not name: the hint is off from then on.
    bool HintOff() const {
        return hint_off;
    }
    bool Armed() const {
        return armed.load(std::memory_order_acquire);
    }

    /// What the next engine call gets. full: no hint (verify may be set).
    struct Plan {
        const ChunkHint* hint = nullptr;
        const ChunkHint* verify = nullptr;
        bool full = true;
        u64 dirty_pages = 0; // pages named by the hint (or verify hint)
    };
    /// Call while every other guest thread is parked, right before Engine::Save.
    Plan BeforeSave(const Engine& engine);
    /// Call while every other guest thread is parked, right before Engine::Load(frame).
    Plan BeforeLoad(const Engine& engine, Frame frame);
    /// After the engine call: ok = it succeeded; missed = Save/LoadResult::missed_chunks.
    void After(bool ok, u64 missed);

    enum class Fault { NotOurs, Retry, PassOn };
    /// Write-fault entry. Retry: the page is writable now. PassOn: another client still protects
    /// it (marked dirty anyway). NotOurs: not a page of this tracker, or one that some other
    /// client still protects while this tracker is not armed.
    Fault OnWriteFault(uintptr_t addr);
    /// A write that does not fault (backing alias) changed [addr, addr+size): marks it dirty.
    void MarkWritten(uintptr_t addr, size_t size);

    struct Counters {
        u64 tracked_pages = 0;
        u64 arms = 0;             // full re-arms (protect everything)
        u64 full_ops = 0;         // saves/loads without a hint (arm, invalid, generation)
        u64 hinted_ops = 0;
        u64 verified_ops = 0;
        u64 missed_chunks = 0;    // must stay 0
        u64 gen_changes = 0;      // full ops caused by a mapping change
        u64 hint_pages = 0;       // sum over hinted ops
        u64 marked_backing = 0;   // MarkWritten pages
        u64 lifted_for_load = 0;  // pages unprotected ahead of a load's writes
        u64 untracked_pages = 0;  // SetUntracked pages left out (always hinted)
        u64 late_faults = 0;      // faults retried while not armed (arm / disarm in progress)
    };
    const Counters& Stats() const {
        return counters;
    }
    u64 Faults() const {
        return faults.load(std::memory_order_relaxed);
    }

private:
    struct Run {
        uintptr_t start; // page aligned
        u32 pages;
        u32 first_bit;
    };
    const Run* FindLocked(uintptr_t addr) const;
    static const Run* FindIn(const std::vector<Run>& list, uintptr_t addr, size_t page);
    bool UntrackedPage(uintptr_t page_addr) const;
    void HintUntracked(const Engine& engine, ChunkHint* hint) const;
    u64 Generation() const {
        return gen_fn ? gen_fn(gen_ctx) : 0;
    }
    void Arm();
    // Snapshots the dirty bits into `pages` (bit indices); rearm = clear + protect them again.
    void Collect(bool rearm, std::vector<u32>* bits);
    void HintBits(const Engine& engine, const std::vector<u32>& bits, ChunkHint* hint) const;
    uintptr_t BitAddr(u32 bit) const;
    Plan Finish(const Engine& engine, const std::vector<u32>& bits);

    ProtectionArbiter& arbiter;
    size_t page;
    std::vector<Run> runs; // sorted by start
    std::vector<Run> retired_runs; // the run list before the last Configure (late faults)
    std::vector<std::pair<uintptr_t, uintptr_t>> untracked; // page-aligned [lo, hi)
    bool hint_off = false;
    u32 bits_total = 0;
    size_t words = 0;
    std::unique_ptr<std::atomic<u64>[]> dirty;
    std::atomic<bool> armed{false};
    bool invalid = true;
    u64 gen_at_arm = 0;
    u64 gen_before = 0;
    GenerationFn gen_fn = nullptr;
    void* gen_ctx = nullptr;
    u32 verify_every = 0;
    u64 op_count = 0;
    ChunkHint hint;
    std::vector<u32> scratch_bits;
    std::vector<u32> scratch_chunks;
    std::atomic<u64> faults{0};
    Counters counters;
};

/// The tracker the guest write-fault handler and the backing-alias writer report to (null = none).
void SetGuestCpuTracker(RegionDirtyTracker* t);

namespace Detail {
extern std::atomic<RegionDirtyTracker*> g_guest_cpu_tracker;
} // namespace Detail

/// Guest write fault for the snapshot clients (GPU-mapped journal, then the region tracker):
/// true = retry the access now; false = let the GPU page manager handle it.
bool GuestSnapshotWriteFault(uintptr_t addr, bool other_writer);

/// The memory manager wrote [addr, addr+size) through the backing alias (no fault).
inline void GuestBackingWritten(const void* addr, size_t size) {
    if (RegionDirtyTracker* t = Detail::g_guest_cpu_tracker.load(std::memory_order_acquire))
        [[unlikely]] {
        t->MarkWritten(reinterpret_cast<uintptr_t>(addr), size);
    }
}

} // namespace JStars::Snapshot
