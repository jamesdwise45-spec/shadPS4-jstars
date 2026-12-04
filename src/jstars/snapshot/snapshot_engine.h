// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <memory>
#include <vector>
#include "jstars/snapshot/region_set.h"
#include "jstars/snapshot/snapshot_types.h"

// Region-list snapshot engine with an undo-delta ring.
//
// The engine keeps one "base" image: the included bytes of every region as of the newest saved
// frame. The regions are cut into chunks (chunk_size bytes, aligned to the region start; a chunk
// never spans an excluded range).
//
//   Save(F):  compare live vs base chunk by chunk; for each changed chunk, append the OLD bytes
//             (and old chunk hash) to frame F's undo delta, copy live -> base, rehash the chunk.
//             Region hashes are kept incrementally (sum of mixed chunk hashes), so only changed
//             chunks are hashed. Cost ~ one streaming compare of the set + the changed bytes.
//   Load(G):  apply the undo deltas newest -> G+1 to base (base becomes image G), then compare
//             live vs base and copy back the differing chunks. Frames after G are dropped.
//   DiscardBefore(F): frames < F can no longer be loaded; their deltas are freed.
//
// Chunks are grouped in slices; a slice is the unit of work for the worker pool and every frame
// delta is stored per slice, so save and restore parallelise without locks.
//
// Optional "maybe dirty" hint (full-memory mode with the dirty-page tracker): when given, only
// the hinted chunks are compared; the others are known equal to base.
namespace JStars::Snapshot {

class WorkerPool;

struct EngineConfig {
    /// Diff: undo-delta ring (compare against base, store changed chunks).
    /// Copy: plain ring of full slots (copy the included bytes wholesale each save, no compare).
    enum class Mode : u32 { Diff, Copy };
    Mode mode = Mode::Diff;
    /// Copy mode only: hash every chunk on save (Diff mode hashes changed chunks for free).
    bool hash_on_save = true;
    /// Diff mode change detection. Compare: byte compare live vs base (exact; reads both images).
    /// Hash: hash live and compare with the stored chunk hash (reads live only: about half the
    /// memory traffic; a change is missed only on a 64-bit hash collision, which the per-frame
    /// checksums and the synctest would report).
    enum class Detect : u32 { Compare, Hash };
    Detect detect = Detect::Hash;
    u32 chunk_size = 1024;      // power of two, 64..65536
    u32 max_frames = 12;        // saved frames kept (ring depth); oldest dropped on overflow
    u32 threads = 8;            // compare threads including the caller (8 = measured best)
    u32 slices_per_thread = 4;  // load balancing granularity
    /// Width of a hinted Save/Load (a dirty-page hint names a few MiB at most): helper threads
    /// beside the caller. kAutoHelpers: chosen per job from the bytes to compare (0-2 helpers).
    /// Unhinted operations (keyframe, full, verify, Copy mode, Drift) always use `threads`.
    /// The width never changes the results (slices are the unit of work, sums are per slice).
    static constexpr u32 kAutoHelpers = ~0u;
    u32 hinted_helpers = kAutoHelpers;
    u32 hinted_spin_us = 0;    // helpers spin after a hinted job (0: block at once)
    u32 full_spin_us = 0;      // helpers spin after an unhinted job
    u32 prewake_spin_us = 300; // Prewake(): spin of the woken helpers while waiting for the job
};

struct SaveResult {
    u64 checksum = 0;                // over all region hashes
    const u64* region_hashes = nullptr; // one per region, valid until the next engine call
    u32 region_count = 0;
    u64 changed_chunks = 0;
    u64 delta_bytes = 0;             // bytes stored for this frame's undo delta
    u64 tracked_pages = 0;           // 4 KiB pages holding included bytes
    u64 changed_pages = 0;           // of those, pages with a changed chunk (keyframe: all)
    u64 missed_chunks = 0;           // verify mode: changed chunks the verify hint did not name
};

struct LoadResult {
    u64 restored_chunks = 0;  // chunks written back to live memory
    u32 frames_undone = 0;    // deltas applied
    u64 missed_chunks = 0;    // verify mode: restored chunks neither undone nor in the verify hint
};

struct RingStats {
    u32 frames = 0;
    Frame oldest = kNoFrame;
    Frame newest = kNoFrame;
    u64 delta_bytes = 0;     // bytes held in undo deltas (data + per-chunk metadata)
    u64 delta_capacity = 0;  // bytes reserved by the delta buffers
    u64 base_bytes = 0;      // the base image
    u64 chunks = 0;
};

/// Bitmap over chunk indices: "this chunk may differ between live and base".
class ChunkHint {
public:
    void Resize(u64 chunks) {
        bits.assign((chunks + 63) / 64, 0);
    }
    void Set(u64 c) {
        bits[c >> 6] |= 1ULL << (c & 63);
    }
    bool Test(u64 c) const {
        return (bits[c >> 6] >> (c & 63)) & 1;
    }
    void Clear() {
        std::fill(bits.begin(), bits.end(), 0);
    }
    std::vector<u64> bits;
};

class Engine {
public:
    Engine();
    ~Engine();

    /// Copies the region list, allocates the base image and the pool. Clears the ring.
    Status Configure(const RegionSet& regions, const EngineConfig& config);

    /// Saves live memory as frame `frame` (must be newer than the newest saved frame).
    /// The first save after Configure is a keyframe (full copy + full hash).
    /// `hint`: only the hinted chunks may differ from the newest saved image (dirty-page hint).
    /// `verify` (only without `hint`): full change detection, and every changed chunk that
    /// `verify` does not name is counted in SaveResult::missed_chunks (checks a dirty-page hint).
    Status Save(Frame frame, SaveResult* out = nullptr, const ChunkHint* hint = nullptr,
                const ChunkHint* verify = nullptr);

    /// Restores live memory to saved frame `frame` and drops newer frames.
    /// `hint`: only chunks in an undone delta or in `hint` are compared; the others are known
    /// equal to the newest saved image. `verify`: as for Save (LoadResult::missed_chunks).
    Status Load(Frame frame, LoadResult* out = nullptr, const ChunkHint* hint = nullptr,
                const ChunkHint* verify = nullptr);

    /// Chunks a Load(frame) would undo (in the deltas of the saved frames newer than `frame`),
    /// appended to `out` (unordered, may repeat). Nothing if `frame` is not saved or the newest.
    void ChunksAfter(Frame frame, std::vector<u32>* out) const;

    /// Wakes the compare helpers ahead of a Save/Load (see WorkerPool::Wake): as many as the last
    /// hinted save used (none for a caller-only save), all of them while no hinted save ran yet.
    /// Helpers a job needs beyond those are woken by the job itself.
    void Prewake();

    /// Workers (caller included) the last Save/Load/Drift ran with.
    u32 LastWidth() const;

    /// Forgets the newest save without touching live memory (e.g. a worker raced the copy).
    Status DropNewest();

    /// Frames older than `frame` will never be loaded: frees their deltas. The newest frame is
    /// always kept.
    void DiscardBefore(Frame frame);

    bool HasFrame(Frame frame) const;
    Frame Newest() const;
    Frame Oldest() const;
    RingStats Stats() const;

    /// Region hashes / checksum stored for a saved frame (nullptr if not saved).
    const u64* RegionHashes(Frame frame, u64* checksum = nullptr) const;

    /// Hash of one region's live bytes computed from scratch (excluded bytes skipped), in the
    /// same form as the incremental hashes. For tests and desync reports.
    u64 RecomputeRegionHash(u32 region) const;

    /// Chunks whose live bytes differ from the newest saved image, in address order (Diff mode;
    /// Copy mode or no save yet: BadConfig / FrameNotSaved and `out` empty). Reads live memory
    /// only. Called while the saving thread is still inside its boundary (it does not run guest
    /// code), every chunk it returns was written by ANOTHER thread after the save: memory that
    /// thread uses, which a rewind would change under it.
    Status Drift(std::vector<u32>* out);

    /// Live address, length and region index of chunk `c` (< ChunkCount()).
    void ChunkSpan(u32 c, const u8** addr, u32* len, u32* region) const;

    /// 4 KiB pages holding included bytes.
    u64 TrackedPages() const;

    /// Marks every chunk overlapping [addr, addr+size) in `hint` (sized by this engine).
    void HintRange(ChunkHint* hint, const void* addr, u64 size) const;
    u64 ChunkCount() const;
    u64 LayoutHash() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace JStars::Snapshot
