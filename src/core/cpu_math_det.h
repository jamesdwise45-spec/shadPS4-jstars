// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// cpu_math_det.h -- one definition of the guest's approximate reciprocals (RCPPS / RSQRTPS and their VEX forms) that
// every PC computes the same way, whatever its CPU.
//
// The PS4 runs these instructions on an AMD CPU. Guest code runs natively here, and Intel CPUs return slightly
// different bits (AMD CPUs return what the tables below hold). The canonical result is a pure function of the input:
//   rcp(x):   NaN -> x with the quiet bit set; +-inf -> +-0; +-0 and denormals -> +-inf; biased exponent e >= 253 -> +-0;
//             otherwise sign | (253 - e) << 23 | kAmdRcpMantissa[mantissa >> 11] << 11
//   rsqrt(x): NaN -> quiet x; +-0 and denormals -> +-inf; other negatives (and -inf) -> the default NaN 0xFFC00000;
//             +inf -> +0; otherwise ((380 - e) >> 1) << 23 | kAmdRsqrtMantissa[(e & 1) << 12 | mantissa >> 11] << 11
// so it depends only on the top 21 bits (sign, exponent, 12 mantissa bits) plus the NaN payload.
//
// JSTARS_CPU_MATH_DET picks how a PC reaches the canonical result (ProbeHost decides, once, at start):
//   Native  the CPU's own instruction already gives it for every input (AMD Zen measured so far): nothing is patched;
//   XorFix  native result XOR a small correction picked by the input's top 21 bits (Intel measured so far);
//   Table   software only: a 2^21-entry result table (any CPU, used when neither of the above checks out, or forced).
//
// Standard library + SSE intrinsics only (host-testable).
#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

#if defined(_M_X64) || defined(__x86_64__)
#include <immintrin.h>
#define JSTARS_CPU_MATH_X86 1
#endif

namespace Core::CpuMathDet {

#include "core/cpu_math_det_tables.inc"

inline constexpr std::uint32_t kKeyCount = 1u << 21; // index = input bits >> 11
inline constexpr std::uint32_t kQuietBit = 0x00400000u;
inline constexpr std::uint32_t kDefaultNaN = 0xFFC00000u;

// XOR corrections Intel -> AMD (as found by rr's study of these instructions and shipped in shadPS4's tables).
inline constexpr std::array<std::int32_t, 17> kRcpXorValues = {
    0x00000000, 0x00001000, 0x00000800, 0x00001800, 0x00003000, 0x00007000, 0x00003800, 0x00007800, 0x0000f800,
    0x0000f000, 0x0007f800, 0x0003f800, 0x000ff000, 0x0001f000, 0x001ff800, 0x0001f800, 0x000ff800};
inline constexpr std::array<std::int32_t, 22> kRsqrtXorValues = {
    0x00000000, 0x00000800, 0x00001800, 0x00001000, 0x00007000, 0x00003000, 0x0000f000, 0x00003800,
    0x00007800, 0x0003f800, 0x0000f800, 0x0001f800, 0x0001f000, 0x0007f000, 0x0003f000, 0x000ff000,
    0x000ff800, 0x0007f800, 0x001ff800, 0x003ff800, 0x001ff000, 0x007ff800};

constexpr bool IsNaN(std::uint32_t b) {
    return (b & 0x7F800000u) == 0x7F800000u && (b & 0x007FFFFFu) != 0;
}

/// The canonical (AMD) RCPPS result for one lane, as raw bits.
constexpr std::uint32_t Rcp(std::uint32_t b) {
    const std::uint32_t s = b & 0x80000000u;
    const std::uint32_t e = (b >> 23) & 0xFFu;
    if (e == 0xFFu) {
        return (b & 0x007FFFFFu) != 0 ? (b | kQuietBit) : s;
    }
    if (e == 0) {
        return s | 0x7F800000u;
    }
    if (e >= 253) {
        return s;
    }
    return s | ((253u - e) << 23) | (std::uint32_t(kAmdRcpMantissa[(b >> 11) & 0xFFFu]) << 11);
}

/// The canonical (AMD) RSQRTPS result for one lane, as raw bits.
constexpr std::uint32_t Rsqrt(std::uint32_t b) {
    const std::uint32_t s = b & 0x80000000u;
    const std::uint32_t e = (b >> 23) & 0xFFu;
    if (IsNaN(b)) {
        return b | kQuietBit;
    }
    if (e == 0) {
        return s | 0x7F800000u;
    }
    if (s != 0) {
        return kDefaultNaN;
    }
    if (e == 0xFFu) {
        return 0;
    }
    return (((380u - e) >> 1) << 23) |
           (std::uint32_t(kAmdRsqrtMantissa[((e & 1u) << 12) | ((b >> 11) & 0xFFFu)]) << 11);
}

/// Fills the 2^21-entry result tables (index = input bits >> 11; NaN entries hold the quieted key, the real NaN
/// result keeps the input's low bits and is merged separately).
inline void BuildTables(std::uint32_t* rcp, std::uint32_t* rsqrt) {
    for (std::uint32_t k = 0; k < kKeyCount; ++k) {
        rcp[k] = Rcp(k << 11);
        rsqrt[k] = Rsqrt(k << 11);
    }
}

enum class Path : std::uint8_t { Native = 0, XorFix = 1, Table = 2 };

inline const char* PathName(Path p) {
    switch (p) {
    case Path::Native:
        return "native";
    case Path::XorFix:
        return "xor-fix";
    case Path::Table:
        return "table";
    }
    return "?";
}

/// The canonical tables and, for XorFix, the per-key correction indices (+3 bytes: the guest code reads them with a
/// 32-bit gather).
struct Tables {
    std::vector<std::uint32_t> rcp, rsqrt;
    std::vector<std::uint8_t> rcp_index, rsqrt_index;
    void Build() {
        rcp.assign(kKeyCount, 0);
        rsqrt.assign(kKeyCount, 0);
        BuildTables(rcp.data(), rsqrt.data());
    }
    std::uint32_t RcpOf(std::uint32_t b) const {
        return IsNaN(b) ? (b | kQuietBit) : rcp[b >> 11];
    }
    std::uint32_t RsqrtOf(std::uint32_t b) const {
        return IsNaN(b) ? (b | kQuietBit) : rsqrt[b >> 11];
    }
};

/// Native RCPPS / RSQRTPS on four lanes of raw bits.
using NativeFn = void (*)(const std::uint32_t in[4], std::uint32_t rcp[4], std::uint32_t rsqrt[4]);

#ifdef JSTARS_CPU_MATH_X86
inline void NativeSse(const std::uint32_t in[4], std::uint32_t rcp[4], std::uint32_t rsqrt[4]) {
    const __m128 v = _mm_castsi128_ps(_mm_loadu_si128(reinterpret_cast<const __m128i*>(in)));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(rcp), _mm_castps_si128(_mm_rcp_ps(v)));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(rsqrt), _mm_castps_si128(_mm_rsqrt_ps(v)));
}
#endif

struct ProbeResult {
    Path path = Path::Table;
    std::uint32_t native_rcp_mismatch_keys = 0;   // keys where the native result differs from canonical
    std::uint32_t native_rsqrt_mismatch_keys = 0;
    bool xor_fits = false;                        // every native difference is one of the known XOR corrections
    bool low_bits_ignored = true;                 // native result ignores input bits 10..0 (second pass)
};

/// Low 11 input bits used by the second probe pass for key k (fixed, so every PC probes the same inputs).
constexpr std::uint32_t ProbeLowBits(std::uint32_t k) {
    std::uint32_t h = k * 0x9E3779B1u;
    h ^= h >> 15;
    return (h * 0x85EBCA77u >> 7) & 0x7FFu;
}

/// Decides the cheapest path that gives the canonical result on this CPU, by running `native` over every key twice
/// (input bits 10..0 zero, then a fixed pattern). Fills t.rcp_index / t.rsqrt_index when the result is XorFix.
/// `allow_native` false skips Native/XorFix (Table forced). `t` must be built.
inline ProbeResult ProbeHost(NativeFn native, Tables& t, bool allow_native = true) {
    ProbeResult r;
    if (native == nullptr || !allow_native) {
        r.path = Path::Table;
        return r;
    }
    std::vector<std::uint8_t> ri(kKeyCount + 3, 0), si(kKeyCount + 3, 0);
    bool xor_ok = true;
    const auto find = [](const auto& values, std::uint32_t d) -> int {
        for (std::size_t i = 0; i < values.size(); ++i) {
            if (static_cast<std::uint32_t>(values[i]) == d) {
                return static_cast<int>(i);
            }
        }
        return -1;
    };
    std::uint32_t in[4], nr[4], ns[4];
    // Pass 1: low bits zero. Exactness and the XOR index per key.
    for (std::uint32_t k = 0; k < kKeyCount; k += 4) {
        for (std::uint32_t l = 0; l < 4; ++l) {
            in[l] = (k + l) << 11;
        }
        native(in, nr, ns);
        for (std::uint32_t l = 0; l < 4; ++l) {
            const std::uint32_t key = k + l;
            const std::uint32_t cr = t.RcpOf(in[l]), cs = t.RsqrtOf(in[l]);
            if (nr[l] != cr) {
                ++r.native_rcp_mismatch_keys;
            }
            if (ns[l] != cs) {
                ++r.native_rsqrt_mismatch_keys;
            }
            if (IsNaN(in[l])) {
                if (nr[l] != cr || ns[l] != cs) {
                    xor_ok = false; // XorFix merges NaNs itself, but a CPU that gets NaNs wrong is not trusted
                }
                continue;
            }
            const int a = find(kRcpXorValues, nr[l] ^ cr), b = find(kRsqrtXorValues, ns[l] ^ cs);
            if (a < 0 || b < 0) {
                xor_ok = false;
            } else {
                ri[key] = static_cast<std::uint8_t>(a);
                si[key] = static_cast<std::uint8_t>(b);
            }
        }
    }
    // Pass 2: the same keys with low bits set; the native result must not depend on them.
    bool native_exact = r.native_rcp_mismatch_keys == 0 && r.native_rsqrt_mismatch_keys == 0;
    for (std::uint32_t k = 0; k < kKeyCount; k += 4) {
        for (std::uint32_t l = 0; l < 4; ++l) {
            in[l] = ((k + l) << 11) | ProbeLowBits(k + l);
        }
        native(in, nr, ns);
        for (std::uint32_t l = 0; l < 4; ++l) {
            const std::uint32_t key = k + l;
            const std::uint32_t cr = t.RcpOf(in[l]), cs = t.RsqrtOf(in[l]);
            if (nr[l] != cr || ns[l] != cs) {
                native_exact = false;
            }
            if (IsNaN(in[l])) {
                if (nr[l] != cr || ns[l] != cs) {
                    xor_ok = false;
                }
                continue;
            }
            if ((nr[l] ^ static_cast<std::uint32_t>(kRcpXorValues[ri[key]])) != cr ||
                (ns[l] ^ static_cast<std::uint32_t>(kRsqrtXorValues[si[key]])) != cs) {
                r.low_bits_ignored = false;
                xor_ok = false;
            }
        }
    }
    r.xor_fits = xor_ok;
    if (native_exact) {
        r.path = Path::Native;
    } else if (xor_ok) {
        r.path = Path::XorFix;
        t.rcp_index = std::move(ri);
        t.rsqrt_index = std::move(si);
    } else {
        r.path = Path::Table;
    }
    return r;
}

/// The host-side copy of what patched guest code computes on this PC for one path (four lanes, raw bits).
inline void Estimate(Path path, NativeFn native, const Tables& t, const std::uint32_t in[4], std::uint32_t rcp[4],
                     std::uint32_t rsqrt[4]) {
    if (path != Path::Table && native != nullptr) {
        native(in, rcp, rsqrt);
    }
    for (int l = 0; l < 4; ++l) {
        const std::uint32_t b = in[l];
        switch (path) {
        case Path::Native:
            break;
        case Path::XorFix:
            if (IsNaN(b)) {
                rcp[l] = rsqrt[l] = b | kQuietBit;
            } else {
                rcp[l] ^= static_cast<std::uint32_t>(kRcpXorValues[t.rcp_index[b >> 11]]);
                rsqrt[l] ^= static_cast<std::uint32_t>(kRsqrtXorValues[t.rsqrt_index[b >> 11]]);
            }
            break;
        case Path::Table:
            rcp[l] = t.RcpOf(b);
            rsqrt[l] = t.RsqrtOf(b);
            break;
        }
    }
}

} // namespace Core::CpuMathDet
