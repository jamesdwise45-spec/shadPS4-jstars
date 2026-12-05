// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include "jstars/snapshot/snapshot_types.h"

// Fast 64-bit non-cryptographic hash for state checksums ("JSH64").
//
// Eight 64-bit accumulator lanes consume 64-byte stripes. Per lane and stripe, with d the input
// word and k a fixed lane key:
//     x = d ^ (k + s * S);   acc[i] += lo32(x) * hi32(x);   acc[i ^ 1] += d;
// where s is the stripe's index in its 1 KiB block and S a fixed odd step (so moving a word to
// another stripe of the block changes the hash).
// Every 16 stripes (1 KiB) each lane is scrambled: acc = (acc ^ acc >> 29) * P (mod 2^64).
// The tail (< 64 bytes) is folded word by word into the same lanes, the last partial word
// zero-padded; the 8 lanes, the length and the seed are then folded through a 64-bit finaliser.
//
// The AVX2 path and the portable path are bit-identical by construction (the test checks it on
// random lengths and alignments), so peers on different CPUs agree on every checksum.
namespace JStars::Snapshot {

/// Hash of `len` bytes at `data`.
u64 Hash64(const void* data, size_t len, u64 seed = 0);

/// Portable reference implementation (no SIMD). Same result as Hash64.
u64 Hash64Scalar(const void* data, size_t len, u64 seed = 0);

/// 64-bit finaliser (avalanche): used to combine hashes.
inline u64 Mix64(u64 x) {
    x ^= x >> 32;
    x *= 0xd6e8feb86659fd93ULL;
    x ^= x >> 32;
    x *= 0xd6e8feb86659fd93ULL;
    x ^= x >> 32;
    return x;
}

/// True if the `len` bytes at a and b are equal (SIMD compare, early exit).
bool BytesEqual(const void* a, const void* b, size_t len);

} // namespace JStars::Snapshot
