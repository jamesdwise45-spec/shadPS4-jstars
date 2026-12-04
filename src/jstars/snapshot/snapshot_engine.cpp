// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <cstring>
#include "jstars/snapshot/hash64.h"
#include "jstars/snapshot/snapshot_engine.h"
#include "jstars/snapshot/worker_pool.h"

namespace JStars::Snapshot {

namespace {

constexpr u64 kChunkSalt = 0x9e3779b97f4a7c15ULL;
constexpr u64 kRegionSalt = 0xc2b2ae3d27d4eb4fULL;

inline u64 ChunkTerm(u64 chunk, u64 hash) {
    return Mix64(hash + (chunk + 1) * kChunkSalt);
}

/// Growable byte buffer that does not zero-fill (vector<u8>::resize would).
struct ByteBuf {
    std::unique_ptr<u8[]> data;
    size_t size = 0;
    size_t cap = 0;
    u8* Append(size_t n) {
        if (size + n > cap) {
            size_t nc = cap ? cap * 2 : 4096;
            while (nc < size + n) {
                nc *= 2;
            }
            std::unique_ptr<u8[]> nd(new u8[nc]);
            if (size) {
                std::memcpy(nd.get(), data.get(), size);
            }
            data = std::move(nd);
            cap = nc;
        }
        u8* p = data.get() + size;
        size += n;
        return p;
    }
};

struct Chunk {
    u8* live;
    u8* base;
    u64 off; // offset in the packed image (base / copy slots)
    u32 len;
    u32 region;
};

struct SlicePart {
    std::vector<u32> ids;
    std::vector<u64> old_hash;
    ByteBuf bytes;
    void Clear() {
        ids.clear();
        old_hash.clear();
        bytes.size = 0;
    }
};

struct Record {
    Frame frame = kNoFrame;
    bool has_delta = false;
    std::vector<SlicePart> parts;
    std::vector<u64> region_hashes;
    u64 checksum = 0;
    std::unique_ptr<u8[]> slot; // Copy mode: full packed image of the included bytes
    void ClearDelta() {
        has_delta = false;
        for (SlicePart& p : parts) {
            p.Clear();
        }
    }
};

} // namespace

struct Engine::Impl {
    EngineConfig cfg;
    RegionSet set;
    u64 layout_hash = 0;
    std::vector<Chunk> chunks; // sorted by live address
    std::vector<u32> slice_begin; // slices + 1 entries
    std::unique_ptr<u8[]> base;
    u64 base_size = 0;
    std::vector<u64> chunk_hash;
    std::vector<u64> region_sum;
    std::unique_ptr<WorkerPool> pool;
    std::vector<std::vector<u64>> worker_region_delta; // per worker scratch
    bool configured = false;
    bool base_valid = false;

    std::vector<Record> ring;
    u32 head = 0;
    u32 count = 0;

    Record& At(u32 i) {
        return ring[(head + i) % ring.size()];
    }
    const Record& At(u32 i) const {
        return ring[(head + i) % ring.size()];
    }
    u32 Slices() const {
        return static_cast<u32>(slice_begin.size() - 1);
    }

    void ExportHashes(Record& rec) {
        rec.region_hashes.resize(region_sum.size());
        for (size_t r = 0; r < region_sum.size(); ++r) {
            rec.region_hashes[r] = Mix64(region_sum[r] + (r + 1) * kRegionSalt);
        }
        rec.checksum = Hash64(rec.region_hashes.data(), rec.region_hashes.size() * sizeof(u64),
                              layout_hash);
    }

    // ---- parallel jobs -------------------------------------------------------------------

    enum class JobKind { Keyframe, Save, Load, CopySave, CopyLoad, Drift };
    struct Job {
        Impl* self;
        JobKind kind;
        Record* rec;            // Save: record receiving the delta
        u32 undo_from = 0;      // Load: ring positions [undo_to, undo_from) applied newest first
        u32 undo_to = 0;
        bool write_live = true; // Load: false = only rewind base (drop the newest save)
        u8* slot = nullptr;     // Copy mode
        bool hash = true;
        const ChunkHint* hint = nullptr;
        const ChunkHint* verify = nullptr; // full detection; count changes it does not name
        std::vector<std::vector<u32>>* drift = nullptr; // Drift: changed chunks per slice
        std::atomic<u32> next_slice{0};
        std::atomic<u64> changed{0};
        std::atomic<u64> missed{0};
    };

    static void RunJob(void* ctx, unsigned worker) {
        Job& job = *static_cast<Job*>(ctx);
        Impl& s = *job.self;
        std::vector<u64>& rdelta = s.worker_region_delta[worker];
        u64 changed = 0;
        for (;;) {
            const u32 slice = job.next_slice.fetch_add(1, std::memory_order_relaxed);
            if (slice >= s.Slices()) {
                break;
            }
            switch (job.kind) {
            case JobKind::Keyframe:
                changed += s.KeyframeSlice(slice, rdelta);
                break;
            case JobKind::Save:
                changed += s.SaveSlice(slice, job.rec->parts[slice], job, rdelta);
                break;
            case JobKind::Load:
                changed += s.LoadSlice(slice, job, rdelta);
                break;
            case JobKind::CopySave:
                changed += s.CopySaveSlice(slice, job.slot, job.hash, rdelta);
                break;
            case JobKind::CopyLoad:
                changed += s.CopyLoadSlice(slice, job.slot);
                break;
            case JobKind::Drift:
                changed += s.DriftSlice(slice, (*job.drift)[slice]);
                break;
            }
        }
        job.changed.fetch_add(changed, std::memory_order_relaxed);
    }

    // ---- job width ----------------------------------------------------------------------------

    u32 last_width = 0;
    u32 hinted_width = 0; // width of the last hinted save (0: none yet); Prewake wakes as many

    // Auto width (dirty_bench, 950 dirty pages per frame): a hinted save names ~3 MiB of chunks,
    // most of them unchanged (one 1 KiB compare each); the caller alone is as fast as 1-2 helpers
    // there and burns the least CPU. An undone chunk costs about four times as much (delta copy,
    // compare, copy back, rehash), so a load undoing two or more frames gets two helpers.
    static constexpr u64 kUndoneWeight = 4;
    static constexpr u64 kOneHelperBytes = 8ull << 20;  // below: the caller alone
    static constexpr u64 kTwoHelperBytes = 12ull << 20; // below: one helper, above: two

    u64 HintedChunks(const ChunkHint& h) const {
        u64 n = 0;
        for (const u64 w : h.bits) {
            n += static_cast<u64>(__builtin_popcountll(w));
        }
        return n;
    }

    // Width (caller included) for a hinted job over `hinted` hinted and `undone` undone chunks.
    u32 HintedWidth(u64 hinted, u64 undone = 0) {
        u32 helpers = cfg.hinted_helpers;
        if (helpers == EngineConfig::kAutoHelpers) {
            const u64 bytes = (hinted + kUndoneWeight * undone) * cfg.chunk_size;
            helpers = bytes < kOneHelperBytes ? 0 : bytes < kTwoHelperBytes ? 1 : 2;
        }
        return std::min<u32>(helpers, cfg.threads - 1) + 1;
    }

    void RunWidth(Job& job, u32 width, u32 spin) {
        last_width = width;
        pool->Run(&Impl::RunJob, &job, width, spin);
    }
    void RunFull(Job& job) {
        RunWidth(job, cfg.threads, cfg.full_spin_us);
    }

    void RunAll(Job& job, u32 width = 0, u32 spin = 0) {
        for (auto& v : worker_region_delta) {
            std::fill(v.begin(), v.end(), 0);
        }
        if (width == 0) {
            RunFull(job);
        } else {
            RunWidth(job, width, spin);
        }
        for (const auto& v : worker_region_delta) {
            for (size_t r = 0; r < v.size(); ++r) {
                region_sum[r] += v[r];
            }
        }
    }

    u64 CopySaveSlice(u32 slice, u8* slot, bool hash, std::vector<u64>& rdelta) {
        for (u32 c = slice_begin[slice]; c < slice_begin[slice + 1]; ++c) {
            const Chunk& ch = chunks[c];
            u8* dst = slot + ch.off;
            std::memcpy(dst, ch.live, ch.len);
            if (hash) {
                rdelta[ch.region] += ChunkTerm(c, Hash64(dst, ch.len));
            }
        }
        return slice_begin[slice + 1] - slice_begin[slice];
    }

    u64 CopyLoadSlice(u32 slice, const u8* slot) {
        for (u32 c = slice_begin[slice]; c < slice_begin[slice + 1]; ++c) {
            const Chunk& ch = chunks[c];
            std::memcpy(ch.live, slot + ch.off, ch.len);
        }
        return slice_begin[slice + 1] - slice_begin[slice];
    }

    // Live vs base (the newest saved image) without changing anything.
    u64 DriftSlice(u32 slice, std::vector<u32>& out) {
        out.clear();
        for (u32 c = slice_begin[slice]; c < slice_begin[slice + 1]; ++c) {
            const Chunk& ch = chunks[c];
            const bool differs = cfg.detect == EngineConfig::Detect::Hash
                                     ? Hash64(ch.live, ch.len) != chunk_hash[c]
                                     : !BytesEqual(ch.live, ch.base, ch.len);
            if (differs) {
                out.push_back(c);
            }
        }
        return out.size();
    }

    // Distinct 4 KiB pages of the given chunks (ascending chunk order = address order).
    template <typename F>
    u64 CountPages(u64 n, F&& chunk_at) const {
        u64 pages = 0;
        u64 last = ~0ULL;
        for (u64 i = 0; i < n; ++i) {
            const Chunk& ch = chunks[chunk_at(i)];
            const u64 first = reinterpret_cast<u64>(ch.live) >> 12;
            const u64 end = (reinterpret_cast<u64>(ch.live) + ch.len - 1) >> 12;
            for (u64 p = first; p <= end; ++p) {
                if (p != last) {
                    ++pages;
                    last = p;
                }
            }
        }
        return pages;
    }
    u64 tracked_pages = 0;

    u64 KeyframeSlice(u32 slice, std::vector<u64>& rdelta) {
        for (u32 c = slice_begin[slice]; c < slice_begin[slice + 1]; ++c) {
            const Chunk& ch = chunks[c];
            std::memcpy(ch.base, ch.live, ch.len);
            const u64 h = Hash64(ch.base, ch.len);
            chunk_hash[c] = h;
            rdelta[ch.region] += ChunkTerm(c, h);
        }
        return slice_begin[slice + 1] - slice_begin[slice];
    }

    inline void SaveChunk(u32 c, SlicePart& part, std::vector<u64>& rdelta) {
        const Chunk& ch = chunks[c];
        part.ids.push_back(c);
        part.old_hash.push_back(chunk_hash[c]);
        std::memcpy(part.bytes.Append(ch.len), ch.base, ch.len);
        std::memcpy(ch.base, ch.live, ch.len);
        const u64 h = Hash64(ch.base, ch.len);
        rdelta[ch.region] += ChunkTerm(c, h) - ChunkTerm(c, chunk_hash[c]);
        chunk_hash[c] = h;
    }

    u64 SaveSlice(u32 slice, SlicePart& part, Job& job, std::vector<u64>& rdelta) {
        part.Clear();
        const u32 begin = slice_begin[slice];
        const u32 end = slice_begin[slice + 1];
        if (const ChunkHint* hint = job.hint) {
            // Skip whole zero words of the hint (most of the set is clean).
            u32 c = begin;
            while (c < end) {
                if ((c & 63) == 0 && c + 64 <= end && hint->bits[c >> 6] == 0) {
                    c += 64;
                    continue;
                }
                if (hint->Test(c) && !BytesEqual(chunks[c].live, chunks[c].base, chunks[c].len)) {
                    SaveChunk(c, part, rdelta);
                }
                ++c;
            }
            return part.ids.size();
        }
        u64 missed = 0;
        const ChunkHint* verify = job.verify;
        if (cfg.detect == EngineConfig::Detect::Hash) {
            for (u32 c = begin; c < end; ++c) {
                if (Hash64(chunks[c].live, chunks[c].len) != chunk_hash[c]) {
                    missed += verify != nullptr && !verify->Test(c);
                    SaveChunk(c, part, rdelta);
                }
            }
        } else {
            for (u32 c = begin; c < end; ++c) {
                if (!BytesEqual(chunks[c].live, chunks[c].base, chunks[c].len)) {
                    missed += verify != nullptr && !verify->Test(c);
                    SaveChunk(c, part, rdelta);
                }
            }
        }
        if (missed) {
            job.missed.fetch_add(missed, std::memory_order_relaxed);
        }
        return part.ids.size();
    }

    u64 LoadSlice(u32 slice, Job& job, std::vector<u64>& rdelta) {
        // 1. Undo deltas so base becomes the target image. Walk them oldest (G+1) first: its
        //    entry for a chunk holds the chunk's bytes at G, so later (newer) entries for the
        //    same chunk are skipped. Hot chunks that change every frame are copied once, not
        //    once per rewound frame. stamp[c] == epoch marks "already restored in this Load".
        const u32 epoch = load_epoch;
        for (u32 pos = job.undo_to; pos < job.undo_from; ++pos) {
            const SlicePart& part = At(pos).parts[slice];
            const u8* src = part.bytes.data.get();
            for (size_t i = 0; i < part.ids.size(); ++i) {
                const u32 c = part.ids[i];
                const Chunk& ch = chunks[c];
                if (stamp[c] != epoch) {
                    stamp[c] = epoch;
                    std::memcpy(ch.base, src, ch.len);
                    rdelta[ch.region] +=
                        ChunkTerm(c, part.old_hash[i]) - ChunkTerm(c, chunk_hash[c]);
                    chunk_hash[c] = part.old_hash[i];
                }
                src += ch.len;
            }
        }
        if (!job.write_live) {
            return 0;
        }
        // 2. Write back every chunk where live differs from the target image. Chunks restored
        //    in step 1 are copied without checking (they almost always differ).
        u64 restored = 0;
        u64 missed = 0;
        const u32 begin = slice_begin[slice];
        const u32 end = slice_begin[slice + 1];
        if (const ChunkHint* hint = job.hint) {
            for (u32 c = begin; c < end; ++c) {
                const Chunk& ch = chunks[c];
                bool differs;
                if (stamp[c] == epoch) {
                    differs = true;
                } else if ((c & 63) == 0 && c + 64 <= end && hint->bits[c >> 6] == 0) {
                    // A clean hint word: only undone chunks can need a copy in it.
                    for (u32 k = c; k < c + 64; ++k) {
                        if (stamp[k] == epoch) {
                            std::memcpy(chunks[k].live, chunks[k].base, chunks[k].len);
                            ++restored;
                        }
                    }
                    c += 63;
                    continue;
                } else {
                    differs = hint->Test(c) && !BytesEqual(ch.live, ch.base, ch.len);
                }
                if (differs) {
                    std::memcpy(ch.live, ch.base, ch.len);
                    ++restored;
                }
            }
            return restored;
        }
        for (u32 c = begin; c < end; ++c) {
            const Chunk& ch = chunks[c];
            bool differs;
            if (stamp[c] == epoch) {
                differs = true;
            } else {
                if (cfg.detect == EngineConfig::Detect::Hash) {
                    differs = Hash64(ch.live, ch.len) != chunk_hash[c];
                } else {
                    differs = !BytesEqual(ch.live, ch.base, ch.len);
                }
                missed += differs && job.verify != nullptr && !job.verify->Test(c);
            }
            if (differs) {
                std::memcpy(ch.live, ch.base, ch.len);
                ++restored;
            }
        }
        if (missed) {
            job.missed.fetch_add(missed, std::memory_order_relaxed);
        }
        return restored;
    }

    std::vector<u32> stamp; // per chunk: load_epoch of the Load that restored it
    u32 load_epoch = 0;

    void NextLoadEpoch() {
        if (++load_epoch == 0) {
            std::fill(stamp.begin(), stamp.end(), 0);
            load_epoch = 1;
        }
    }
};

Engine::Engine() : impl(std::make_unique<Impl>()) {}
Engine::~Engine() = default;

Status Engine::Configure(const RegionSet& regions, const EngineConfig& config) {
    Impl& s = *impl;
    s.configured = false;
    s.base_valid = false;
    const u32 cs = config.chunk_size;
    if (cs < 64 || cs > 65536 || (cs & (cs - 1)) != 0 || config.max_frames < 2 ||
        config.threads < 1 || config.threads > 64 || config.slices_per_thread < 1) {
        return Status::BadConfig;
    }
    s.cfg = config;
    s.set = regions;
    if (const Status st = s.set.Finalize(); st != Status::Ok) {
        return st;
    }
    s.layout_hash = s.set.LayoutHash(cs);

    // Chunk table in address order.
    const auto& regs = s.set.Regions();
    std::vector<u32> order(regs.size());
    for (u32 i = 0; i < order.size(); ++i) {
        order[i] = i;
    }
    std::sort(order.begin(), order.end(),
              [&](u32 a, u32 b) { return regs[a].base < regs[b].base; });
    s.chunks.clear();
    u64 base_off = 0;
    for (const u32 r : order) {
        const Region& reg = regs[r];
        u64 pos = 0;
        size_t ex = 0;
        while (pos < reg.size) {
            if (ex < reg.exclude.size() && pos >= reg.exclude[ex].offset) {
                pos = std::max(pos, reg.exclude[ex].offset + reg.exclude[ex].size);
                ++ex;
                continue;
            }
            u64 end = std::min<u64>(reg.size, (pos / cs + 1) * cs);
            if (ex < reg.exclude.size()) {
                end = std::min(end, reg.exclude[ex].offset);
            }
            s.chunks.push_back(
                Chunk{reg.base + pos, nullptr, base_off, static_cast<u32>(end - pos), r});
            base_off += end - pos;
            pos = end;
        }
    }
    if (s.chunks.empty() || s.chunks.size() > 0xffffffffULL) {
        return Status::BadRegion;
    }
    s.base_size = base_off;
    s.tracked_pages = s.CountPages(s.chunks.size(), [](u64 i) { return i; });
    if (config.mode == EngineConfig::Mode::Diff) {
        s.base.reset(); // a reconfigure frees the old image before allocating the new one
        s.base.reset(new u8[base_off]);
        for (Chunk& ch : s.chunks) {
            ch.base = s.base.get() + ch.off;
        }
    } else {
        s.base.reset();
    }
    s.chunk_hash.assign(s.chunks.size(), 0);
    s.stamp.assign(s.chunks.size(), 0);
    s.load_epoch = 0;
    s.region_sum.assign(regs.size(), 0);

    const u32 n = static_cast<u32>(s.chunks.size());
    const u32 slices = std::max<u32>(1, std::min<u32>(n, config.threads * config.slices_per_thread));
    s.slice_begin.resize(slices + 1);
    for (u32 i = 0; i <= slices; ++i) {
        s.slice_begin[i] = static_cast<u32>(static_cast<u64>(n) * i / slices);
    }
    if (!s.pool || s.pool->Size() != config.threads) {
        s.pool = std::make_unique<WorkerPool>(config.threads);
    }
    s.hinted_width = 0;
    s.last_width = 0;
    s.worker_region_delta.assign(config.threads, std::vector<u64>(regs.size(), 0));
    s.ring.clear();
    s.ring.resize(config.max_frames);
    for (Record& rec : s.ring) {
        rec.parts.resize(slices);
    }
    s.head = 0;
    s.count = 0;
    s.configured = true;
    return Status::Ok;
}

Status Engine::Save(Frame frame, SaveResult* out, const ChunkHint* hint, const ChunkHint* verify) {
    Impl& s = *impl;
    if (!s.configured) {
        return Status::NotConfigured;
    }
    if (s.count > 0 && frame <= s.At(s.count - 1).frame) {
        return Status::FrameNotNewer;
    }
    if (s.count == s.ring.size()) {
        s.head = (s.head + 1) % s.ring.size();
        --s.count;
        s.At(0).ClearDelta();
    }
    Record& rec = s.At(s.count);
    rec.frame = frame;
    Impl::Job job;
    job.self = &s;
    job.rec = &rec;
    if (s.cfg.mode == EngineConfig::Mode::Copy) {
        if (!rec.slot) {
            rec.slot.reset(new u8[s.base_size]);
        }
        std::fill(s.region_sum.begin(), s.region_sum.end(), 0);
        job.kind = Impl::JobKind::CopySave;
        job.slot = rec.slot.get();
        job.hash = s.cfg.hash_on_save;
        s.RunAll(job);
        rec.has_delta = false;
        s.base_valid = true;
    } else if (!s.base_valid) {
        std::fill(s.region_sum.begin(), s.region_sum.end(), 0);
        job.kind = Impl::JobKind::Keyframe;
        s.RunAll(job);
        rec.ClearDelta();
        s.base_valid = true;
    } else {
        job.kind = Impl::JobKind::Save;
        job.hint = hint;
        job.verify = hint == nullptr ? verify : nullptr;
        if (hint != nullptr) {
            s.hinted_width = s.HintedWidth(s.HintedChunks(*hint));
            s.RunAll(job, s.hinted_width, s.cfg.hinted_spin_us);
        } else {
            s.RunAll(job);
        }
        rec.has_delta = s.count > 0;
        if (!rec.has_delta) {
            rec.ClearDelta();
        }
    }
    s.ExportHashes(rec);
    ++s.count;
    if (out) {
        out->checksum = rec.checksum;
        out->region_hashes = rec.region_hashes.data();
        out->region_count = static_cast<u32>(rec.region_hashes.size());
        out->changed_chunks = job.changed.load();
        out->missed_chunks = job.missed.load();
        u64 bytes = 0;
        for (const SlicePart& p : rec.parts) {
            bytes += p.bytes.size;
        }
        out->delta_bytes = bytes;
        out->tracked_pages = s.tracked_pages;
        if (job.kind == Impl::JobKind::Save) {
            // Slices are in address order and each slice's ids ascend.
            std::vector<u32> ids;
            ids.reserve(static_cast<size_t>(out->changed_chunks));
            for (const SlicePart& p : rec.parts) {
                ids.insert(ids.end(), p.ids.begin(), p.ids.end());
            }
            out->changed_pages = s.CountPages(ids.size(), [&](u64 i) { return ids[i]; });
        } else {
            out->changed_pages = s.tracked_pages; // keyframe / copy: everything was copied
        }
    }
    return Status::Ok;
}

Status Engine::Drift(std::vector<u32>* out) {
    Impl& s = *impl;
    out->clear();
    if (!s.configured) {
        return Status::NotConfigured;
    }
    if (s.cfg.mode != EngineConfig::Mode::Diff) {
        return Status::BadConfig;
    }
    if (!s.base_valid || s.count == 0) {
        return Status::FrameNotSaved;
    }
    std::vector<std::vector<u32>> per_slice(s.Slices());
    Impl::Job job;
    job.self = &s;
    job.kind = Impl::JobKind::Drift;
    job.drift = &per_slice;
    s.RunFull(job);
    for (const auto& v : per_slice) {
        out->insert(out->end(), v.begin(), v.end());
    }
    return Status::Ok;
}

void Engine::ChunkSpan(u32 c, const u8** addr, u32* len, u32* region) const {
    const auto& ch = impl->chunks[c];
    *addr = ch.live;
    *len = ch.len;
    *region = ch.region;
}

u64 Engine::TrackedPages() const {
    return impl->tracked_pages;
}

void Engine::ChunksAfter(Frame frame, std::vector<u32>* out) const {
    const Impl& s = *impl;
    u32 k = s.count;
    for (u32 i = 0; i < s.count; ++i) {
        if (s.At(i).frame == frame) {
            k = i;
        }
    }
    for (u32 i = k + 1; i < s.count; ++i) {
        for (const SlicePart& p : s.At(i).parts) {
            out->insert(out->end(), p.ids.begin(), p.ids.end());
        }
    }
}

Status Engine::Load(Frame frame, LoadResult* out, const ChunkHint* hint, const ChunkHint* verify) {
    Impl& s = *impl;
    if (!s.configured) {
        return Status::NotConfigured;
    }
    u32 k = s.count;
    for (u32 i = 0; i < s.count; ++i) {
        if (s.At(i).frame == frame) {
            k = i;
        }
    }
    if (k == s.count) {
        return Status::FrameNotSaved;
    }
    Impl::Job job;
    job.self = &s;
    if (s.cfg.mode == EngineConfig::Mode::Copy) {
        job.kind = Impl::JobKind::CopyLoad;
        job.slot = s.At(k).slot.get();
        s.RunFull(job);
    } else {
        job.kind = Impl::JobKind::Load;
        job.undo_from = s.count;
        job.undo_to = k + 1;
        job.hint = hint;
        job.verify = hint == nullptr ? verify : nullptr;
        s.NextLoadEpoch();
        if (hint != nullptr) {
            u64 undone = 0;
            for (u32 i = k + 1; i < s.count; ++i) {
                for (const SlicePart& p : s.At(i).parts) {
                    undone += p.ids.size();
                }
            }
            s.RunAll(job, s.HintedWidth(s.HintedChunks(*hint), undone), s.cfg.hinted_spin_us);
        } else {
            s.RunAll(job);
        }
    }
    for (u32 i = k + 1; i < s.count; ++i) {
        s.At(i).ClearDelta();
        s.At(i).frame = kNoFrame;
    }
    if (out) {
        out->restored_chunks = job.changed.load();
        out->missed_chunks = job.missed.load();
        out->frames_undone = s.count - (k + 1);
    }
    s.count = k + 1;
    return Status::Ok;
}

void Engine::Prewake() {
    Impl& s = *impl;
    if (!s.pool) {
        return;
    }
    const u32 width = s.hinted_width != 0 ? s.hinted_width : s.cfg.threads;
    if (width > 1) {
        s.pool->Wake(width, s.cfg.prewake_spin_us);
    }
}

u32 Engine::LastWidth() const {
    return impl->last_width;
}

Status Engine::DropNewest() {
    Impl& s = *impl;
    if (!s.configured || s.count == 0) {
        return Status::FrameNotSaved;
    }
    if (s.cfg.mode == EngineConfig::Mode::Diff) {
        if (s.count == 1) {
            s.base_valid = false; // the keyframe itself: next save is a keyframe again
        } else {
            Impl::Job job;
            job.self = &s;
            job.kind = Impl::JobKind::Load;
            job.undo_from = s.count;
            job.undo_to = s.count - 1;
            job.write_live = false;
            s.NextLoadEpoch();
            s.RunAll(job);
        }
    }
    s.At(s.count - 1).ClearDelta();
    s.At(s.count - 1).frame = kNoFrame;
    --s.count;
    return Status::Ok;
}

void Engine::DiscardBefore(Frame frame) {
    Impl& s = *impl;
    if (!s.configured) {
        return;
    }
    while (s.count > 1 && s.At(0).frame < frame) {
        s.At(0).ClearDelta();
        s.At(0).frame = kNoFrame;
        s.head = (s.head + 1) % s.ring.size();
        --s.count;
    }
    if (s.count > 0) {
        s.At(0).ClearDelta();
    }
}

bool Engine::HasFrame(Frame frame) const {
    for (u32 i = 0; i < impl->count; ++i) {
        if (impl->At(i).frame == frame) {
            return true;
        }
    }
    return false;
}

Frame Engine::Newest() const {
    return impl->count ? impl->At(impl->count - 1).frame : kNoFrame;
}

Frame Engine::Oldest() const {
    return impl->count ? impl->At(0).frame : kNoFrame;
}

RingStats Engine::Stats() const {
    const Impl& s = *impl;
    RingStats st;
    st.frames = s.count;
    st.oldest = Oldest();
    st.newest = Newest();
    st.base_bytes = s.base_size;
    st.chunks = s.chunks.size();
    for (const Record& rec : s.ring) {
        for (const SlicePart& p : rec.parts) {
            st.delta_bytes += p.bytes.size + p.ids.size() * sizeof(u32) + p.old_hash.size() * sizeof(u64);
            st.delta_capacity +=
                p.bytes.cap + p.ids.capacity() * sizeof(u32) + p.old_hash.capacity() * sizeof(u64);
        }
        if (rec.slot) {
            st.delta_capacity += s.base_size;
        }
    }
    if (s.cfg.mode == EngineConfig::Mode::Copy) {
        st.delta_bytes = static_cast<u64>(s.count) * s.base_size;
        st.base_bytes = 0;
    }
    return st;
}

const u64* Engine::RegionHashes(Frame frame, u64* checksum) const {
    for (u32 i = 0; i < impl->count; ++i) {
        const Record& rec = impl->At(i);
        if (rec.frame == frame) {
            if (checksum) {
                *checksum = rec.checksum;
            }
            return rec.region_hashes.data();
        }
    }
    return nullptr;
}

u64 Engine::RecomputeRegionHash(u32 region) const {
    const Impl& s = *impl;
    u64 sum = 0;
    for (u64 c = 0; c < s.chunks.size(); ++c) {
        const Chunk& ch = s.chunks[c];
        if (ch.region == region) {
            sum += ChunkTerm(c, Hash64(ch.live, ch.len));
        }
    }
    return Mix64(sum + (static_cast<u64>(region) + 1) * kRegionSalt);
}

void Engine::HintRange(ChunkHint* hint, const void* addr, u64 size) const {
    const Impl& s = *impl;
    const u8* a = static_cast<const u8*>(addr);
    const u8* e = a + size;
    // First chunk whose end is past a.
    auto it = std::upper_bound(s.chunks.begin(), s.chunks.end(), a,
                               [](const u8* p, const Chunk& ch) { return p < ch.live + ch.len; });
    for (; it != s.chunks.end() && it->live < e; ++it) {
        hint->Set(static_cast<u64>(it - s.chunks.begin()));
    }
}

u64 Engine::ChunkCount() const {
    return impl->chunks.size();
}

u64 Engine::LayoutHash() const {
    return impl->layout_hash;
}

} // namespace JStars::Snapshot
