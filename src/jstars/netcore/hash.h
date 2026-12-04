// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// hash.h -- 64-bit hashing helpers used for checksums, chain hashes and manifests.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace JStars::Netcore {

inline uint64_t Mix64(uint64_t x) {
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebULL;
    x ^= x >> 31;
    return x;
}

// Hash a byte range 8 bytes at a time (values, never pointers: the host must hash values).
inline uint64_t HashBytes(const void* data, size_t n, uint64_t seed = 0) {
    const auto* p = static_cast<const uint8_t*>(data);
    uint64_t h = Mix64(seed ^ (0x9E3779B97F4A7C15ULL * (n + 1)));
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t v;
        std::memcpy(&v, p + i, 8);
        h = Mix64(h ^ v) + 0x9E3779B97F4A7C15ULL;
    }
    uint64_t tail = 0;
    for (size_t k = 0; i < n; ++i, ++k)
        tail |= uint64_t(p[i]) << (8 * k);
    return Mix64(h ^ tail ^ n);
}

inline uint64_t HashCombine(uint64_t a, uint64_t b) {
    return Mix64(a ^ (b + 0x9E3779B97F4A7C15ULL + (a << 6) + (a >> 2)));
}

// Chain hash over checkpoint frames: once two timelines differ at some frame, every later chain value differs too,
// which is what makes the binary search for the first diverging frame valid.
inline uint64_t ChainHash(uint64_t prev, int32_t frame, uint64_t checksum) {
    return Mix64(prev ^ Mix64(checksum + uint64_t(uint32_t(frame)) * 0xD6E8FEB86659FD93ULL));
}

} // namespace JStars::Netcore
