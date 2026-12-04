// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include "jstars/snapshot/hash64.h"
#include "jstars/snapshot/verify.h"
#include "jstars/snapshot/worker_pool.h"

namespace JStars::Snapshot {

namespace {
// Same combination as the engine (snapshot_engine.cpp): keep in sync.
constexpr u64 kChunkSalt = 0x9e3779b97f4a7c15ULL;
constexpr u64 kRegionSalt = 0xc2b2ae3d27d4eb4fULL;

struct DigestJob {
    const RegionSet* set;
    MemoryDigest* out;
    std::atomic<u64> next{0};
    std::vector<std::vector<u64>>* sums;
    // Engine chunk indices are global in address order; the digest numbers blocks the same way.
    const std::vector<u64>* global_index;
};

void DigestWork(void* ctx, unsigned worker) {
    DigestJob& job = *static_cast<DigestJob*>(ctx);
    MemoryDigest& d = *job.out;
    const auto& regs = job.set->Regions();
    std::vector<u64>& sum = (*job.sums)[worker];
    constexpr u64 kBatch = 16;
    for (;;) {
        const u64 b0 = job.next.fetch_add(kBatch, std::memory_order_relaxed);
        if (b0 >= d.blocks.size()) {
            return;
        }
        const u64 b1 = std::min<u64>(b0 + kBatch, d.blocks.size());
        for (u64 b = b0; b < b1; ++b) {
            const MemoryDigest::Block& blk = d.blocks[b];
            const u64 h = Hash64(regs[blk.region].base + blk.offset, blk.len);
            d.block_hash[b] = h;
            sum[blk.region] += Mix64(h + ((*job.global_index)[b] + 1) * kChunkSalt);
        }
    }
}
} // namespace

void DigestMemory(const RegionSet& set, u64 bs, WorkerPool* pool, MemoryDigest* out) {
    const auto& regs = set.Regions();
    out->block_size = bs;
    out->blocks.clear();
    out->bytes = 0;
    for (u32 r = 0; r < regs.size(); ++r) {
        const Region& reg = regs[r];
        u64 pos = 0;
        size_t ex = 0;
        while (pos < reg.size) {
            if (ex < reg.exclude.size() && pos >= reg.exclude[ex].offset) {
                pos = std::max(pos, reg.exclude[ex].offset + reg.exclude[ex].size);
                ++ex;
                continue;
            }
            u64 end = std::min<u64>(reg.size, (pos / bs + 1) * bs);
            if (ex < reg.exclude.size()) {
                end = std::min(end, reg.exclude[ex].offset);
            }
            out->blocks.push_back({r, pos, static_cast<u32>(end - pos)});
            out->bytes += end - pos;
            pos = end;
        }
    }
    // Global (address-ordered) index of each block, as the engine numbers its chunks.
    std::vector<u64> order(out->blocks.size());
    for (u64 i = 0; i < order.size(); ++i) {
        order[i] = i;
    }
    std::stable_sort(order.begin(), order.end(), [&](u64 a, u64 b) {
        return regs[out->blocks[a].region].base + out->blocks[a].offset <
               regs[out->blocks[b].region].base + out->blocks[b].offset;
    });
    std::vector<u64> global(order.size());
    for (u64 i = 0; i < order.size(); ++i) {
        global[order[i]] = i;
    }
    out->block_hash.assign(out->blocks.size(), 0);
    const unsigned workers = pool ? pool->Size() : 1;
    std::vector<std::vector<u64>> sums(workers, std::vector<u64>(regs.size(), 0));
    DigestJob job;
    job.set = &set;
    job.out = out;
    job.sums = &sums;
    job.global_index = &global;
    if (pool) {
        pool->Run(&DigestWork, &job);
    } else {
        DigestWork(&job, 0);
    }
    out->region_hash.assign(regs.size(), 0);
    for (u32 r = 0; r < regs.size(); ++r) {
        u64 s = 0;
        for (const auto& w : sums) {
            s += w[r];
        }
        out->region_hash[r] = Mix64(s + (static_cast<u64>(r) + 1) * kRegionSalt);
    }
    out->checksum = Hash64(out->region_hash.data(), out->region_hash.size() * sizeof(u64),
                           set.LayoutHash(static_cast<u32>(bs)));
}

std::vector<u64> DiffDigests(const MemoryDigest& a, const MemoryDigest& b) {
    std::vector<u64> diff;
    const u64 n = std::min(a.block_hash.size(), b.block_hash.size());
    for (u64 i = 0; i < n; ++i) {
        if (a.block_hash[i] != b.block_hash[i]) {
            diff.push_back(i);
        }
    }
    for (u64 i = n; i < std::max(a.block_hash.size(), b.block_hash.size()); ++i) {
        diff.push_back(i);
    }
    return diff;
}

} // namespace JStars::Snapshot
