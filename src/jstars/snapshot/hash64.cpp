// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstring>
#include "jstars/snapshot/hash64.h"

#if defined(__AVX2__)
#include <immintrin.h>
#endif

namespace JStars::Snapshot {

namespace {

constexpr u64 kLaneKey[8] = {
    0x8a5cd789635d2dffULL, 0x121fd2155c472f96ULL, 0x368d9b6f2d1b7a5dULL, 0xc6a3b4e0f17d9e23ULL,
    0x5f0b2c9d84e1a7b3ULL, 0xe31d6a4795c2b08fULL, 0x7b9e0d3a61f4c852ULL, 0x2d47f8b1c05e396bULL,
};
constexpr u64 kLaneInit[8] = {
    0x243f6a8885a308d3ULL, 0x13198a2e03707344ULL, 0xa4093822299f31d0ULL, 0x082efa98ec4e6c89ULL,
    0x452821e638d01377ULL, 0xbe5466cf34e90c6cULL, 0xc0ac29b7c97c50ddULL, 0x3f84d5b5b5470917ULL,
};
// Added to the lane keys once per stripe of a 1 KiB block, so a word's term depends on its
// stripe: without it the terms of a lane were summed in any order and two words swapped between
// stripes of a block (list pointers of nodes 64 bytes apart) left the hash unchanged.
constexpr u64 kStripeStep = 0xc2b2ae3d27d4eb4fULL;
constexpr u64 kScramble = 0x9e3779b1ULL; // 32-bit multiplier: AVX2 does it as two 32x32 products
constexpr u64 kLenMul = 0x9e3779b97f4a7c15ULL;
constexpr size_t kStripe = 64;
constexpr size_t kStripesPerBlock = 16;

inline u64 Load64(const u8* p) {
    u64 v;
    std::memcpy(&v, p, 8);
    return v;
}

inline void Word(u64 acc[8], unsigned lane, u64 d, u64 stripe) {
    const u64 x = d ^ (kLaneKey[lane] + stripe * kStripeStep);
    acc[lane] += (x & 0xffffffffULL) * (x >> 32);
    acc[lane ^ 1] += d;
}

inline void Scramble(u64 acc[8]) {
    for (int i = 0; i < 8; ++i) {
        acc[i] = (acc[i] ^ (acc[i] >> 29)) * kScramble;
    }
}

inline void InitLanes(u64 acc[8], u64 seed) {
    for (int i = 0; i < 8; ++i) {
        acc[i] = kLaneInit[i] ^ seed;
    }
}

// Tail (< 64 bytes, at stripe `stripe` of its block): whole words, then the zero-padded partial
// word, then the finaliser.
u64 Finish(u64 acc[8], const u8* p, size_t rest, size_t total_len, u64 seed, u64 stripe) {
    unsigned lane = 0;
    while (rest >= 8) {
        Word(acc, lane++, Load64(p), stripe);
        p += 8;
        rest -= 8;
    }
    if (rest) {
        u64 d = 0;
        std::memcpy(&d, p, rest);
        Word(acc, lane, d, stripe);
    }
    u64 h = seed ^ (static_cast<u64>(total_len) * kLenMul);
    for (int i = 0; i < 8; ++i) {
        h += Mix64(acc[i] + static_cast<u64>(i) * kLenMul);
    }
    return Mix64(h);
}

} // namespace

u64 Hash64Scalar(const void* data, size_t len, u64 seed) {
    const u8* p = static_cast<const u8*>(data);
    u64 acc[8];
    InitLanes(acc, seed);
    size_t stripes = len / kStripe;
    size_t in_block = 0;
    for (size_t s = 0; s < stripes; ++s) {
        for (unsigned i = 0; i < 8; ++i) {
            Word(acc, i, Load64(p + 8 * i), in_block);
        }
        p += kStripe;
        if (++in_block == kStripesPerBlock) {
            Scramble(acc);
            in_block = 0;
        }
    }
    return Finish(acc, p, len % kStripe, len, seed, in_block);
}

#if defined(__AVX2__)

namespace {

inline __m256i StripeHalf(__m256i acc, __m256i d, __m256i key) {
    const __m256i x = _mm256_xor_si256(d, key);
    const __m256i prod = _mm256_mul_epu32(x, _mm256_srli_epi64(x, 32));
    // acc[i ^ 1] += d: swap the two 64-bit words of each 128-bit half.
    const __m256i swapped = _mm256_shuffle_epi32(d, _MM_SHUFFLE(1, 0, 3, 2));
    return _mm256_add_epi64(acc, _mm256_add_epi64(prod, swapped));
}

inline __m256i ScrambleV(__m256i acc, __m256i mul) {
    acc = _mm256_xor_si256(acc, _mm256_srli_epi64(acc, 29));
    const __m256i lo = _mm256_mul_epu32(acc, mul);
    const __m256i hi = _mm256_mul_epu32(_mm256_srli_epi64(acc, 32), mul);
    return _mm256_add_epi64(lo, _mm256_slli_epi64(hi, 32));
}

} // namespace

u64 Hash64(const void* data, size_t len, u64 seed) {
    const u8* p = static_cast<const u8*>(data);
    alignas(32) u64 acc[8];
    InitLanes(acc, seed);
    __m256i a0 = _mm256_load_si256(reinterpret_cast<const __m256i*>(acc));
    __m256i a1 = _mm256_load_si256(reinterpret_cast<const __m256i*>(acc + 4));
    const __m256i k0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(kLaneKey));
    const __m256i k1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(kLaneKey + 4));
    const __m256i mul = _mm256_set1_epi64x(static_cast<long long>(kScramble));
    const __m256i step = _mm256_set1_epi64x(static_cast<long long>(kStripeStep));
    size_t stripes = len / kStripe;
    // Whole 1 KiB blocks.
    while (stripes >= kStripesPerBlock) {
        __m256i s0 = k0, s1 = k1;
        for (size_t s = 0; s < kStripesPerBlock; ++s) {
            const __m256i d0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p));
            const __m256i d1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + 32));
            a0 = StripeHalf(a0, d0, s0);
            a1 = StripeHalf(a1, d1, s1);
            s0 = _mm256_add_epi64(s0, step);
            s1 = _mm256_add_epi64(s1, step);
            p += kStripe;
        }
        a0 = ScrambleV(a0, mul);
        a1 = ScrambleV(a1, mul);
        stripes -= kStripesPerBlock;
    }
    __m256i s0 = k0, s1 = k1;
    for (size_t s = 0; s < stripes; ++s) {
        const __m256i d0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p));
        const __m256i d1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p + 32));
        a0 = StripeHalf(a0, d0, s0);
        a1 = StripeHalf(a1, d1, s1);
        s0 = _mm256_add_epi64(s0, step);
        s1 = _mm256_add_epi64(s1, step);
        p += kStripe;
    }
    _mm256_store_si256(reinterpret_cast<__m256i*>(acc), a0);
    _mm256_store_si256(reinterpret_cast<__m256i*>(acc + 4), a1);
    return Finish(acc, p, len % kStripe, len, seed, stripes);
}

bool BytesEqual(const void* a, const void* b, size_t len) {
    const u8* pa = static_cast<const u8*>(a);
    const u8* pb = static_cast<const u8*>(b);
    while (len >= 128) {
        __m256i x0 = _mm256_xor_si256(_mm256_loadu_si256((const __m256i*)pa),
                                      _mm256_loadu_si256((const __m256i*)pb));
        __m256i x1 = _mm256_xor_si256(_mm256_loadu_si256((const __m256i*)(pa + 32)),
                                      _mm256_loadu_si256((const __m256i*)(pb + 32)));
        __m256i x2 = _mm256_xor_si256(_mm256_loadu_si256((const __m256i*)(pa + 64)),
                                      _mm256_loadu_si256((const __m256i*)(pb + 64)));
        __m256i x3 = _mm256_xor_si256(_mm256_loadu_si256((const __m256i*)(pa + 96)),
                                      _mm256_loadu_si256((const __m256i*)(pb + 96)));
        const __m256i o = _mm256_or_si256(_mm256_or_si256(x0, x1), _mm256_or_si256(x2, x3));
        if (!_mm256_testz_si256(o, o)) {
            return false;
        }
        pa += 128;
        pb += 128;
        len -= 128;
    }
    while (len >= 32) {
        const __m256i x = _mm256_xor_si256(_mm256_loadu_si256((const __m256i*)pa),
                                           _mm256_loadu_si256((const __m256i*)pb));
        if (!_mm256_testz_si256(x, x)) {
            return false;
        }
        pa += 32;
        pb += 32;
        len -= 32;
    }
    return len == 0 || std::memcmp(pa, pb, len) == 0;
}

#else

u64 Hash64(const void* data, size_t len, u64 seed) {
    return Hash64Scalar(data, len, seed);
}

bool BytesEqual(const void* a, const void* b, size_t len) {
    return std::memcmp(a, b, len) == 0;
}

#endif

const char* StatusName(Status s) {
    switch (s) {
    case Status::Ok:
        return "Ok";
    case Status::NotConfigured:
        return "NotConfigured";
    case Status::BadConfig:
        return "BadConfig";
    case Status::BadRegion:
        return "BadRegion";
    case Status::FrameNotNewer:
        return "FrameNotNewer";
    case Status::FrameNotSaved:
        return "FrameNotSaved";
    case Status::WorkerNotParked:
        return "WorkerNotParked";
    case Status::WorkerSiteMismatch:
        return "WorkerSiteMismatch";
    case Status::WorkerRaced:
        return "WorkerRaced";
    case Status::StackMismatch:
        return "StackMismatch";
    case Status::NoContext:
        return "NoContext";
    case Status::FpControlMismatch:
        return "FpControlMismatch";
    case Status::SyncStateMismatch:
        return "SyncStateMismatch";
    case Status::WorkerNotSettled:
        return "WorkerNotSettled";
    }
    return "?";
}

} // namespace JStars::Snapshot
