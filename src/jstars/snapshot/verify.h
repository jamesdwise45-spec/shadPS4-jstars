// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <vector>
#include "jstars/snapshot/region_set.h"

// Full-memory verification (synctest path): hash every writable guest range (exclusion masks
// applied) in fixed blocks, in parallel, with no page faults and no tracking. Two digests of the
// same frame (first pass vs resimulated, or local vs remote) are compared block by block to name
// the exact ranges that diverged. With block_size == the engine's chunk size the per-region
// hashes equal the engine's region hashes.
namespace JStars::Snapshot {

class WorkerPool;

struct MemoryDigest {
    u64 block_size = 0;
    u64 bytes = 0;                  // included bytes hashed
    std::vector<u64> region_hash;   // per region (same form as Engine region hashes)
    std::vector<u64> block_hash;    // per block, in RegionSet order then address order
    struct Block {
        u32 region;
        u64 offset;
        u32 len;
    };
    std::vector<Block> blocks;      // block -> location (same indexing as block_hash)
    u64 checksum = 0;
};

/// Hashes `regions` (finalized) into `out`. `pool` may be nullptr (single thread).
void DigestMemory(const RegionSet& regions, u64 block_size, WorkerPool* pool, MemoryDigest* out);

/// Indices of blocks whose hashes differ (digests must come from the same layout).
std::vector<u64> DiffDigests(const MemoryDigest& a, const MemoryDigest& b);

} // namespace JStars::Snapshot
