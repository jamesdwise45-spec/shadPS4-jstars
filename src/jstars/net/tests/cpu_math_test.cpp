// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// cpu_math_test.cpp -- the canonical guest reciprocal estimates (core/cpu_math_det.h): known AMD outputs, the
// handshake digest of the software path against the value an AMD CPU gives natively, and on this PC: which path the
// start-up probe picks and that every path gives the same digest whether the native instruction is used or not.
// "--long" also sweeps all 2^32 inputs through the native instruction and the chosen path.

#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>

#include "core/cpu_math_det.h"
#include "jstars/net/handshake.h"
#include "jstars/netcore/tests/check.h"

using namespace JStars::Net;
namespace Det = Core::CpuMathDet;

// The handshake digest (DeterminismDigest with plain RCPPS / RSQRTPS) measured on an AMD EPYC 9V74 (Zen 4, CI,
// MXCSR 0x1F80). The canonical definition must reproduce it bit for bit over all 262144 lanes.
static constexpr uint64_t kAmdZen4Digest = 0xf5b560fa9aeaea51ULL;
// The same digest seeded with the game thread's MXCSR 0x9FC0 (FTZ + DAZ), as sent in the handshake: in-game pair on
// 1101aaa, host xor-fix and join table both sent a0cbea62a7dae3b3.
static constexpr uint64_t kAmdDigestGameMxcsr = 0xa0cbea62a7dae3b3ULL;

// Known AMD results (input, rcp, rsqrt), raw bits.
static constexpr uint32_t kKnown[][3] = {
    {0x3F800000, 0x3F7FF000, 0x3F7FF800}, {0x40000000, 0x3EFFF000, 0x3F350000},
    {0x3F000000, 0x3FFFF000, 0x3FB50000}, {0x40400000, 0x3EAAA800, 0x3F13C800},
    {0xC0400000, 0xBEAAA800, 0xFFC00000}, {0x3FC00000, 0x3F2AA800, 0x3F510800},
    {0x41200000, 0x3DCCC000, 0x3EA1E800}, {0x3DCCCCCD, 0x41200000, 0x404A6800},
    {0x3A83126F, 0x447A0000, 0x41FCF800}, {0x47F12000, 0x3707E000, 0x3B3A8800},
    {0xBF400000, 0xBFAAA800, 0xFFC00000}, {0x40490FDB, 0x3EA2F800, 0x3F107000},
    {0x7149F2CA, 0x0DA24000, 0x26902000}, {0x0DA24260, 0x7149F800, 0x58636000},
    {0x3F7FFFFF, 0x3F800000, 0x3F800000}, {0x3F800001, 0x3F7FF000, 0x3F7FF800},
    {0x3FFFFFFF, 0x3F000000, 0x3F350800}, {0x00800000, 0x7E7FF000, 0x5EFFF800},
    {0x00800001, 0x7E7FF000, 0x5EFFF800}, {0x7F7FFFFF, 0x00000000, 0x1F800000},
    {0x7E800000, 0x00000000, 0x1FFFF800}, {0x7E7FFFFF, 0x00800000, 0x20000000},
    {0x01000000, 0x7DFFF000, 0x5EB50000}, {0x00000000, 0x7F800000, 0x7F800000},
    {0x80000000, 0xFF800000, 0xFF800000}, {0x00000001, 0x7F800000, 0x7F800000},
    {0x807FFFFF, 0xFF800000, 0xFF800000}, {0x7F800000, 0x00000000, 0x00000000},
    {0xFF800000, 0x80000000, 0xFFC00000}, {0x3F9D70A4, 0x3F502000, 0x3F66D800},
    {0x4049999A, 0x3EA28800, 0x3F104000}, {0x447A0000, 0x3A831000, 0x3D018800},
    {0x3C23D70A, 0x42C80800, 0x41200000}, {0xEAA79987, 0x94438800, 0xFFC00000},
    {0x829A7245, 0xFC543000, 0xFFC00000}, {0xD340BBCD, 0xABAA0800, 0xFFC00000},
    {0xCC73A942, 0xB2868000, 0xFFC00000}, {0xDE503A67, 0xA09D6000, 0xFFC00000},
    {0x3193CA54, 0x4D5DB800, 0x466E4000}, {0x10E5E945, 0x6E0E8000, 0x56BF0800},
    {0x29645F8B, 0x558F7800, 0x4A878800}, {0x9FCFF454, 0xDF1D9000, 0xFFC00000},
    {0x6ED4E94B, 0x1019E000, 0x27C68000}, {0x8FE46024, 0xEF0F7800, 0xFFC00000},
    {0xACA1C789, 0xD24A9800, 0xFFC00000}, {0x0D9FE5B9, 0x714CF000, 0x58651000},
    {0xDADAD121, 0xA415C000, 0xFFC00000},
    // NaNs come back quieted, payload kept (signalling and quiet, both signs)
    {0x7F800001, 0x7FC00001, 0x7FC00001}, {0xFFA00000, 0xFFE00000, 0xFFE00000},
    {0x7FC00000, 0x7FC00000, 0x7FC00000}, {0x7FFFFFFF, 0x7FFFFFFF, 0x7FFFFFFF},
};

static Det::Tables g_tables;
static Det::Path g_path = Det::Path::Table;
static Det::NativeFn g_native = nullptr;

static void ViaPath(Det::Path p, const float in[4], float rcp[4], float rsqrt[4]) {
    uint32_t b[4], r[4], q[4];
    std::memcpy(b, in, sizeof(b));
    Det::Estimate(p, g_native, g_tables, b, r, q);
    std::memcpy(rcp, r, sizeof(r));
    std::memcpy(rsqrt, q, sizeof(q));
}
static void ViaTable(const float in[4], float rcp[4], float rsqrt[4]) {
    ViaPath(Det::Path::Table, in, rcp, rsqrt);
}
static void ViaChosen(const float in[4], float rcp[4], float rsqrt[4]) {
    ViaPath(g_path, in, rcp, rsqrt);
}
// An AMD CPU's native RCPPS / RSQRTPS. CI's AMD EPYC 9V74 gives kAmdZen4Digest natively, the same as the canonical
// definition, so the canonical bits stand in for it here; on an AMD host the real instruction runs as the host path.
static void AmdNativeStandIn(const uint32_t in[4], uint32_t rcp[4], uint32_t rsqrt[4]) {
    for (int l = 0; l < 4; ++l) {
        rcp[l] = Det::Rcp(in[l]);
        rsqrt[l] = Det::Rsqrt(in[l]);
    }
}
static void ViaAmdNative(const float in[4], float rcp[4], float rsqrt[4]) {
    uint32_t b[4], r[4], q[4];
    std::memcpy(b, in, sizeof(b));
    Det::Estimate(Det::Path::Native, &AmdNativeStandIn, g_tables, b, r, q);
    std::memcpy(rcp, r, sizeof(r));
    std::memcpy(rsqrt, q, sizeof(q));
}
static void ViaXorFix(const float in[4], float rcp[4], float rsqrt[4]) {
    ViaPath(Det::Path::XorFix, in, rcp, rsqrt);
}

static void ViaScalar(const float in[4], float rcp[4], float rsqrt[4]) {
    for (int l = 0; l < 4; ++l) {
        uint32_t b, r, q;
        std::memcpy(&b, &in[l], 4);
        r = Det::Rcp(b);
        q = Det::Rsqrt(b);
        std::memcpy(&rcp[l], &r, 4);
        std::memcpy(&rsqrt[l], &q, 4);
    }
}

int main(int argc, char** argv) {
    const bool long_run = argc > 1 && std::string(argv[1]) == "--long";

    // ---- the definition
    {
        int bad = 0;
        for (const auto& k : kKnown) {
            if (Det::Rcp(k[0]) != k[1] || Det::Rsqrt(k[0]) != k[2]) {
                if (++bad <= 4)
                    std::printf("  known %08x: rcp %08x (want %08x) rsqrt %08x (want %08x)\n", k[0], Det::Rcp(k[0]),
                                k[1], Det::Rsqrt(k[0]), k[2]);
            }
        }
        CHECK(bad == 0, "known AMD outputs (%d of %zu differ)", bad, sizeof(kKnown) / sizeof(kKnown[0]));
        static_assert(Det::Rcp(0x3F800000u) == 0x3F7FF000u && Det::Rsqrt(0x40800000u) == 0x3EFFF800u,
                      "compile-time definition");
        // Low 11 input bits never matter except in NaN payloads.
        int low = 0;
        for (uint32_t k = 0; k < Det::kKeyCount; k += 97) {
            const uint32_t b = k << 11;
            if (Det::IsNaN(b))
                continue;
            low += Det::Rcp(b) != Det::Rcp(b | 0x7FF) || Det::Rsqrt(b) != Det::Rsqrt(b | 0x7FF);
        }
        CHECK(low == 0, "result depends on the top 21 bits only (%d)", low);
        // Every result's low 11 mantissa bits are zero (12-bit estimates) except NaNs.
        int wide = 0;
        for (uint32_t k = 0; k < Det::kKeyCount; k += 13) {
            const uint32_t b = k << 11;
            if (!Det::IsNaN(b))
                wide += ((Det::Rcp(b) | Det::Rsqrt(b)) & 0x7FF) != 0;
        }
        CHECK(wide == 0, "12-bit results (%d)", wide);
    }

    // ---- software path digest == AMD hardware digest
    const auto t0 = std::chrono::steady_clock::now();
    g_tables.Build();
    const double build_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    {
        const uint64_t ds = DeterminismDigest(ViaScalar), dt = DeterminismDigest(ViaTable);
        CHECK(ds == kAmdZen4Digest, "scalar definition reproduces the AMD Zen 4 digest (%016llx)",
              (unsigned long long)ds);
        CHECK(dt == kAmdZen4Digest, "table path (no native instruction) reproduces it (%016llx)",
              (unsigned long long)dt);
        RESULT("cpu_math_digest_canonical", "%016llx", (unsigned long long)dt);
        RESULT("cpu_math_table_build_ms", "%.1f", build_ms);
    }

#ifdef JSTARS_CPU_MATH_X86
    // ---- this PC: the probe, and the same digest on every path
    {
        g_native = &Det::NativeSse;
        const auto p0 = std::chrono::steady_clock::now();
        const Det::ProbeResult pr = Det::ProbeHost(g_native, g_tables);
        const double probe_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - p0).count();
        g_path = pr.path;
        RESULT("cpu_math_host_path", "%s", Det::PathName(pr.path));
        RESULT("cpu_math_native_rcp_keys_off", "%u", pr.native_rcp_mismatch_keys);
        RESULT("cpu_math_native_rsqrt_keys_off", "%u", pr.native_rsqrt_mismatch_keys);
        RESULT("cpu_math_xor_fits", "%d", pr.xor_fits ? 1 : 0);
        RESULT("cpu_math_probe_ms", "%.1f", probe_ms);
        CHECK(pr.path != Det::Path::Table || !pr.xor_fits, "table chosen only when the XOR fix does not fit");
        const uint64_t dc = DeterminismDigest(ViaChosen);
        CHECK(dc == kAmdZen4Digest, "chosen path (%s) gives the AMD digest (%016llx)", Det::PathName(pr.path),
              (unsigned long long)dc);
        if (pr.path == Det::Path::Native) {
            CHECK(DeterminismDigest(IntrinsicRecip) == kAmdZen4Digest, "native CPU already gives the AMD digest");
        }
        if (pr.path == Det::Path::XorFix) {
            // Also with the native instruction forced through the XOR fix on every key (the guest code on Intel).
            CHECK(DeterminismDigest([](const float in[4], float r[4], float q[4]) {
                      ViaPath(Det::Path::XorFix, in, r, q);
                  }) == kAmdZen4Digest,
                  "XOR fix gives the AMD digest");
        }
        // A forced table probe never touches the native instruction.
        Det::Tables forced;
        forced.Build();
        CHECK(Det::ProbeHost(g_native, forced, false).path == Det::Path::Table, "forced table");
        CHECK(Det::ProbeHost(nullptr, forced).path == Det::Path::Table, "no native instruction -> table");

        // Cost of the host copy per four lanes (not the guest patch; see the benchmark in the research notes).
        uint32_t in[4] = {0x3F800000, 0x40490FDB, 0x3DCCCCCD, 0x447A0000}, r[4], q[4];
        volatile uint32_t sink = 0;
        for (const Det::Path p : {Det::Path::Native, Det::Path::Table, g_path}) {
            constexpr int kIters = 2'000'000;
            const auto b0 = std::chrono::steady_clock::now();
            for (int i = 0; i < kIters; ++i) {
                in[i & 3] += 0x1000;
                Det::Estimate(p, g_native, g_tables, in, r, q);
                sink = sink + r[0] + q[3];
            }
            const double ns =
                std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - b0).count() / kIters;
            RESULT((std::string("cpu_math_host_ns_") + Det::PathName(p)).c_str(), "%.1f", ns);
        }

        // ---- the handshake value (CpuMathHandshakeValue, what game_link sends) for each configuration, from the same
        // inputs, at the default MXCSR and at the game thread's 0x9FC0. Only the path digest and the count of sites
        // left native go in, so AMD on the native path (nothing patched) must equal Intel xor-fix and table (393 patched).
#if defined(_M_X64) || defined(__x86_64__)
        {
            const unsigned saved = _mm_getcsr();
            for (const unsigned csr : {0x1F80u, 0x9FC0u}) {
                _mm_setcsr(csr);
                // The native instruction ignores FTZ / DAZ: the probe sees the same CPU under the game's MXCSR.
                Det::Tables again;
                again.Build();
                const Det::ProbeResult pc = Det::ProbeHost(g_native, again);
                CHECK(pc.path == pr.path && pc.native_rcp_mismatch_keys == pr.native_rcp_mismatch_keys &&
                          pc.native_rsqrt_mismatch_keys == pr.native_rsqrt_mismatch_keys,
                      "MXCSR %04x: same probe result", csr);
                const uint64_t amd = CpuMathHandshakeValue(ViaAmdNative, false, 0);   // AMD: native, 0 patched
                const uint64_t table = CpuMathHandshakeValue(ViaTable, true, 0);      // any CPU: table, 393 patched
                const uint64_t host = CpuMathHandshakeValue(ViaChosen, g_path != Det::Path::Native, 0);
                CHECK(amd == table && table == host, "MXCSR %04x: AMD native %016llx == table %016llx == this PC "
                      "(%s) %016llx", csr, (unsigned long long)amd, (unsigned long long)table,
                      Det::PathName(g_path), (unsigned long long)host);
                if (pr.path == Det::Path::XorFix) {
                    const uint64_t x = CpuMathHandshakeValue(ViaXorFix, true, 0);
                    CHECK(x == amd, "MXCSR %04x: xor-fix %016llx == AMD native", csr, (unsigned long long)x);
                }
                const uint64_t want = csr == 0x1F80u ? kAmdZen4Digest : kAmdDigestGameMxcsr;
                CHECK(amd == want, "MXCSR %04x: handshake value %016llx (want %016llx)", csr, (unsigned long long)amd,
                      (unsigned long long)want);
                CHECK(CpuMathHandshakeValue(ViaTable, true, 1) != table &&
                          CpuMathHandshakeValue(ViaAmdNative, false, 1) == amd,
                      "MXCSR %04x: a site left native changes a patching PC's value only", csr);
                RESULT(csr == 0x1F80u ? "cpu_math_handshake_1f80" : "cpu_math_handshake_9fc0", "%016llx",
                       (unsigned long long)host);
            }
            _mm_setcsr(saved);
        }
#endif

        if (long_run) {
            uint64_t off = 0;
            uint32_t b[4], nr[4], ns[4], cr[4], cs[4];
            for (uint64_t x = 0; x < (1ULL << 32); x += 4) {
                for (int l = 0; l < 4; ++l)
                    b[l] = uint32_t(x + l);
                Det::Estimate(g_path, g_native, g_tables, b, nr, ns);
                for (int l = 0; l < 4; ++l) {
                    cr[l] = Det::IsNaN(b[l]) ? (b[l] | Det::kQuietBit) : g_tables.rcp[b[l] >> 11];
                    cs[l] = Det::IsNaN(b[l]) ? (b[l] | Det::kQuietBit) : g_tables.rsqrt[b[l] >> 11];
                    off += nr[l] != cr[l] || ns[l] != cs[l];
                }
            }
            CHECK(off == 0, "all 2^32 inputs: chosen path == canonical (%llu differ)", (unsigned long long)off);
        }
    }
#endif
    return Check::Finish("cpu_math_test");
}
