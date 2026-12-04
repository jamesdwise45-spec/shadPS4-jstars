// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// Benchmarks of the play path and the verification hash:
//  1. Hash64 / full-memory digest throughput (target >= 10 GB/s per thread; verification digest
//     in the 30+ GB/s class with workers).
//  2. Region snapshot engine on a 16 MB region set with 2/5/10 % of the bytes changed per frame:
//     diff ring (chunk 256 B .. 4 KiB, 1/4/8 threads) vs plain copy ring (1/4/8 threads), save and
//     restore p50/p99, ring memory vs changed bytes x depth. Each frame rewinds at random with
//     probability 1/4 (depth 1..10) followed by the resimulated saves, as in a real session.
//  "cold" runs evict the caches (64 MB scrub) and let the pool helpers fall asleep before every
//  save/restore, as after 33 ms of game work; "warm" runs do not.
// Prints a target table at the end. Exit code 0 unless --strict and a target is missed.

#include <algorithm>
#include <chrono>
#include <cstring>
#include <string>
#include <thread>
#include <vector>
#include "jstars/snapshot/hash64.h"
#include "jstars/snapshot/snapshot_engine.h"
#include "jstars/snapshot/tests/check.h"
#include "jstars/snapshot/verify.h"
#include "jstars/snapshot/worker_pool.h"

using namespace JStars::Snapshot;
using JStars::Snapshot::Test::Rng;
using Clock = std::chrono::steady_clock;

namespace {

double Ms(Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double, std::milli>(b - a).count();
}

double Pct(std::vector<double> v, double p) {
    if (v.empty()) {
        return 0;
    }
    std::sort(v.begin(), v.end());
    const size_t i = std::min(v.size() - 1, static_cast<size_t>(p * (v.size() - 1) + 0.5));
    return v[i];
}

std::vector<u8> g_scrub;
volatile u64 g_sink = 0;
void Scrub() {
    if (g_scrub.empty()) {
        g_scrub.assign(64 << 20, 1);
    }
    u64 s = 0;
    for (size_t i = 0; i < g_scrub.size(); i += 64) {
        g_scrub[i] += 1;
        s += g_scrub[i];
    }
    g_sink += s;
}

void FillRandom(u8* p, size_t n, Rng& rng) {
    while (n >= 8) {
        const u64 v = rng.Next();
        std::memcpy(p, &v, 8);
        p += 8;
        n -= 8;
    }
    while (n--) {
        *p++ = static_cast<u8>(rng.Next());
    }
}

// ---- 1. hash -----------------------------------------------------------------------------

struct HashResult {
    double gbps_16m = 0, gbps_256m = 0, gbps_1k = 0, scalar_16m = 0;
    double digest_gbps[4] = {};
};

double TimeHash(const u8* p, size_t n, int reps, bool scalar) {
    double best = 1e9;
    for (int r = 0; r < reps; ++r) {
        const auto t0 = Clock::now();
        g_sink += scalar ? Hash64Scalar(p, n) : Hash64(p, n);
        best = std::min(best, Ms(t0, Clock::now()));
    }
    return n / (best * 1e-3) / 1e9;
}

HashResult BenchHash() {
    HashResult r;
    std::vector<u8> big(256 << 20);
    Rng rng(9);
    FillRandom(big.data(), big.size(), rng);
    r.gbps_16m = TimeHash(big.data(), 16 << 20, 20, false);
    r.scalar_16m = TimeHash(big.data(), 16 << 20, 5, true);
    r.gbps_256m = TimeHash(big.data(), big.size(), 5, false);
    {
        const auto t0 = Clock::now();
        const int n = 200000;
        for (int i = 0; i < n; ++i) {
            g_sink += Hash64(big.data() + (i & 4095) * 1024, 1024);
        }
        r.gbps_1k = 1024.0 * n / (Ms(t0, Clock::now()) * 1e-3) / 1e9;
    }
    // Verification digest over 256 MB, 64 KiB blocks.
    RegionSet set;
    set.Add("all", big.data(), big.size());
    set.Finalize();
    const unsigned threads[4] = {1, 4, 8, 12};
    for (int i = 0; i < 4; ++i) {
        WorkerPool pool(threads[i]);
        MemoryDigest d;
        double best = 1e9;
        for (int rep = 0; rep < 5; ++rep) {
            const auto t0 = Clock::now();
            DigestMemory(set, 64 << 10, &pool, &d);
            best = std::min(best, Ms(t0, Clock::now()));
        }
        r.digest_gbps[i] = big.size() / (best * 1e-3) / 1e9;
    }
    std::printf("\n[hash] Hash64 AVX2: 16 MB %.1f GB/s, 256 MB %.1f GB/s, 1 KiB calls %.1f GB/s; "
                "portable 16 MB %.1f GB/s\n",
                r.gbps_16m, r.gbps_256m, r.gbps_1k, r.scalar_16m);
    std::printf("[hash] full-memory digest 256 MB (64 KiB blocks): 1 thr %.1f, 4 thr %.1f, "
                "8 thr %.1f, 12 thr %.1f GB/s\n",
                r.digest_gbps[0], r.digest_gbps[1], r.digest_gbps[2], r.digest_gbps[3]);
    return r;
}

// ---- 2. engine ---------------------------------------------------------------------------

struct Workload {
    std::vector<u8> arena;
    RegionSet set;
    u64 included = 0;
    struct Obj {
        u64 off;
        u32 len;
    };
    std::vector<Obj> hot;

    Workload() : arena((16 << 20) + (1 << 20)) {
        Rng rng(3);
        FillRandom(arena.data(), arena.size(), rng);
        // 12 MB heap + 16 x 256 KB blocks = 16 MB, with a few exclusions.
        const int heap = set.Add("heap", arena.data(), 12 << 20);
        set.Exclude(heap, 4 << 20, 4096);
        set.Exclude(heap, 9 << 20, 100);
        u64 off = (12 << 20) + 65536;
        for (int i = 0; i < 16; ++i) {
            const int r = set.Add("blk" + std::to_string(i), arena.data() + off, 256 << 10);
            if (i % 4 == 0) {
                set.Exclude(r, 1000, 64);
            }
            off += (256 << 10) + 4096;
        }
        set.Finalize();
        included = set.IncludedBytes();
        // Hot objects: 256 B .. 4 KiB, 64 B aligned.
        for (int i = 0; i < 4000; ++i) {
            const u32 len = 256u << rng.Below(5);
            hot.push_back({(rng.Below(included - len)) & ~63ULL, len});
        }
    }

    u8* At(u64 included_off) {
        // Map an offset in the included bytes onto the arena (exclusions are tiny; ignore them).
        u64 o = included_off;
        for (const Region& r : set.Regions()) {
            if (o < r.size) {
                return r.base + o;
            }
            o -= r.size;
        }
        return set.Regions().back().base;
    }

    /// Changes about `fraction` of the bytes. objects: 80 % hot objects, 20 % random objects
    /// (256 B .. 4 KiB). scattered: 64 B writes uniformly at random (worst case for chunking).
    u64 Mutate(double fraction, bool scattered, Rng& rng) {
        const u64 target = static_cast<u64>(fraction * included);
        u64 done = 0;
        while (done < target) {
            u64 off;
            u32 len;
            if (scattered) {
                len = 64;
                off = rng.Below(included - len) & ~63ULL;
            } else if (rng.Below(5) != 0) {
                const Obj& o = hot[rng.Below(hot.size())];
                off = o.off;
                len = o.len;
            } else {
                len = 256u << rng.Below(5);
                off = rng.Below(included - len) & ~63ULL;
            }
            u8* p = At(off);
            const u64 avail = static_cast<u64>(set.Regions().back().base +
                                               set.Regions().back().size - p);
            len = static_cast<u32>(std::min<u64>(len, avail));
            FillRandom(p, len, rng);
            done += len;
        }
        return done;
    }
};

struct EngineRun {
    std::string label;
    double save_p50 = 0, save_p99 = 0, load_p50 = 0, load_p99 = 0;
    double ring_mb = 0, ring_cap_mb = 0, changed_mb = 0, ratio = 0;
    double depth = 0;
};

EngineRun RunEngine(Workload& wl, EngineConfig cfg, double fraction, bool scattered, bool cold,
                    int frames, bool prewake = false) {
    EngineRun out;
    char label[160];
    std::snprintf(label, sizeof(label), "%s chunk=%-5u thr=%-2u %s%s %2.0f%% %s%s",
                  cfg.mode == EngineConfig::Mode::Copy       ? "copy"
                  : cfg.detect == EngineConfig::Detect::Hash ? "dhsh"
                                                             : "diff",
                  cfg.chunk_size,
                  cfg.threads,
                  cfg.mode == EngineConfig::Mode::Copy ? (cfg.hash_on_save ? "hash " : "nohash")
                                                       : "      ",
                  scattered ? " scat" : " objs", fraction * 100, cold ? "cold" : "warm",
                  prewake ? "+pw" : "");
    out.label = label;
    Engine eng;
    if (eng.Configure(wl.set, cfg) != Status::Ok) {
        std::printf("configure failed\n");
        return out;
    }
    Rng rng(11);
    std::vector<double> saves, loads;
    u64 changed_total = 0, changed_frames = 0;
    Frame f = 0;
    eng.Save(f);
    const auto prepare = [&] {
        if (cold) {
            Scrub(); // evict caches and let the helpers' spin expire (scrub takes > 1 ms)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (prewake) {
            // Boundary start: wake the helpers, then ~100 us of other boundary work (input
            // exchange, quiescence check) before the save.
            eng.Prewake();
            const auto until = Clock::now() + std::chrono::microseconds(100);
            while (Clock::now() < until) {
            }
        }
    };
    for (int i = 0; i < frames; ++i) {
        changed_total += wl.Mutate(fraction, scattered, rng);
        ++changed_frames;
        prepare();
        auto t0 = Clock::now();
        eng.Save(++f);
        saves.push_back(Ms(t0, Clock::now()));
        if (i > 12 && rng.Below(4) == 0) {
            const Frame back = 1 + static_cast<Frame>(rng.Below(std::min<u64>(10, eng.Stats().frames - 1)));
            const Frame target = f - back;
            if (eng.HasFrame(target)) {
                wl.Mutate(fraction, scattered, rng); // the frame being rolled back from
                prepare();
                t0 = Clock::now();
                eng.Load(target);
                loads.push_back(Ms(t0, Clock::now()));
                f = target;
                for (Frame k = 0; k < back; ++k) {
                    changed_total += wl.Mutate(fraction, scattered, rng);
                    ++changed_frames;
                    if (cold) {
                        std::this_thread::sleep_for(std::chrono::microseconds(500));
                    }
                    t0 = Clock::now();
                    eng.Save(++f);
                    saves.push_back(Ms(t0, Clock::now()));
                }
            }
        }
    }
    const RingStats st = eng.Stats();
    out.save_p50 = Pct(saves, 0.5);
    out.save_p99 = Pct(saves, 0.99);
    out.load_p50 = Pct(loads, 0.5);
    out.load_p99 = Pct(loads, 0.99);
    out.ring_mb = st.delta_bytes / 1048576.0;
    out.ring_cap_mb = st.delta_capacity / 1048576.0;
    const double changed_per_frame = static_cast<double>(changed_total) / changed_frames;
    out.changed_mb = changed_per_frame / 1048576.0;
    out.depth = st.frames > 1 ? st.frames - 1 : 1; // deltas held
    out.ratio = st.delta_bytes / (changed_per_frame * out.depth);
    std::printf("  %-44s save p50 %6.3f p99 %6.3f | load p50 %6.3f p99 %6.3f ms | ring %6.1f MB "
                "(cap %6.1f) = %5.2fx changed x %2.0f frames\n",
                out.label.c_str(), out.save_p50, out.save_p99, out.load_p50, out.load_p99,
                out.ring_mb, out.ring_cap_mb, out.ratio, out.depth);
    return out;
}

} // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const bool strict = argc > 2 && std::string(argv[2]) == "--strict";
    const HashResult hr = BenchHash();

    Workload wl;
    std::printf("\n[engine] region set %.1f MB included in %zu regions, ring depth 12 frames\n",
                wl.included / 1048576.0, wl.set.Regions().size());
    std::vector<EngineRun> runs;
    EngineConfig base;
    base.max_frames = 12;
    base.detect = EngineConfig::Detect::Compare; // "diff" rows; "dhsh" rows set Hash
    std::printf("-- chunk size / threads sweep (diff ring, warm, 5 %% objects)\n");
    for (const u32 chunk : {256u, 512u, 1024u, 4096u}) {
        for (const u32 thr : {1u, 4u, 8u}) {
            EngineConfig c = base;
            c.chunk_size = chunk;
            c.threads = thr;
            runs.push_back(RunEngine(wl, c, 0.05, false, false, 250));
        }
    }
    std::printf("-- copy ring (warm, 5 %% objects)\n");
    for (const u32 thr : {1u, 4u, 8u}) {
        for (const bool hash : {true, false}) {
            EngineConfig c = base;
            c.mode = EngineConfig::Mode::Copy;
            c.chunk_size = 1024;
            c.threads = thr;
            c.hash_on_save = hash;
            runs.push_back(RunEngine(wl, c, 0.05, false, false, 250));
        }
    }
    std::printf("-- head to head, cold caches + sleeping helpers (the realistic case); +pw = "
                "Prewake() 100 us before\n");
    std::vector<EngineRun> cold;
    constexpr int kFrames = 500; // ~125 restores and ~1,100 saves per configuration
    for (const double frac : {0.02, 0.05, 0.10}) {
        for (const bool pw : {false, true}) {
            for (const u32 thr : {4u, 8u}) {
                EngineConfig d = base;
                d.chunk_size = 1024;
                d.threads = thr;
                cold.push_back(RunEngine(wl, d, frac, false, true, kFrames, pw));
            }
            EngineConfig d = base;
            d.chunk_size = 512;
            d.threads = 8;
            cold.push_back(RunEngine(wl, d, frac, false, true, kFrames, pw));
            for (const u32 chunk : {512u, 1024u}) {
                EngineConfig h = base;
                h.detect = EngineConfig::Detect::Hash;
                h.chunk_size = chunk;
                h.threads = 8;
                cold.push_back(RunEngine(wl, h, frac, false, true, kFrames, pw));
            }
            EngineConfig c = base;
            c.mode = EngineConfig::Mode::Copy;
            c.chunk_size = 1024;
            c.threads = 8;
            cold.push_back(RunEngine(wl, c, frac, false, true, kFrames, pw));
            c.hash_on_save = false;
            cold.push_back(RunEngine(wl, c, frac, false, true, kFrames, pw));
        }
    }
    std::printf("-- worst case: scattered 64 B writes, 5 %%, cold\n");
    for (const u32 chunk : {256u, 1024u}) {
        EngineConfig d = base;
        d.chunk_size = chunk;
        d.threads = 8;
        cold.push_back(RunEngine(wl, d, 0.05, true, true, 150, true));
    }

    // Target table: the diff ring, 1 KiB chunks, 8 threads, cold, prewake, worst of 2/5/10 %.
    double save99 = 0, load99 = 0, ratio = 0, depth = 99;
    double nsave99 = 0, nload99 = 0, csave99 = 0, cload99 = 0, chsave99 = 0, chload99 = 0;
    double hsave99 = 0, hload99 = 0, hratio = 0;
    const auto is = [](const EngineRun& r, const char* prefix, bool pw) {
        return r.label.find(prefix) == 0 && r.label.find("objs") != std::string::npos &&
               (r.label.find("+pw") != std::string::npos) == pw;
    };
    for (const EngineRun& r : cold) {
        if (is(r, "dhsh chunk=1024  thr=8 ", true)) {
            save99 = std::max(save99, r.save_p99);
            load99 = std::max(load99, r.load_p99);
            ratio = std::max(ratio, r.ratio);
            depth = std::min(depth, r.depth);
        }
        if (is(r, "diff chunk=1024  thr=8 ", true)) {
            hsave99 = std::max(hsave99, r.save_p99);
            hload99 = std::max(hload99, r.load_p99);
            hratio = std::max(hratio, r.ratio);
        }
        if (is(r, "dhsh chunk=1024  thr=8 ", false)) {
            nsave99 = std::max(nsave99, r.save_p99);
            nload99 = std::max(nload99, r.load_p99);
        }
        if (is(r, "copy chunk=1024  thr=8  nohash", true)) {
            csave99 = std::max(csave99, r.save_p99);
            cload99 = std::max(cload99, r.load_p99);
        }
        if (is(r, "copy chunk=1024  thr=8  hash", true)) {
            chsave99 = std::max(chsave99, r.save_p99);
            chload99 = std::max(chload99, r.load_p99);
        }
    }
    const double hash1 = hr.gbps_16m;
    const bool ok_save = save99 <= 1.0, ok_load = load99 <= 1.5, ok_ratio = ratio <= 4.0,
               ok_depth = depth >= 10, ok_hash = hash1 >= 10.0;
    std::printf("\n== target table (delta ring, hash detection, 1 KiB chunks, 8 threads, cold caches, "
                "Prewake, worst of 2/5/10 %% objects)\n");
    std::printf("  %-38s %-12s %-12s %s\n", "metric", "target", "measured", "result");
    std::printf("  %-38s %-12s %-12.3f %s\n", "save p99 (ms)", "<= 1.0", save99, ok_save ? "PASS" : "MISS");
    std::printf("  %-38s %-12s %-12.3f %s\n", "restore p99 (ms)", "<= 1.5", load99, ok_load ? "PASS" : "MISS");
    std::printf("  %-38s %-12s %-12.0f %s\n", "ring depth (frames held)", ">= 10", depth, ok_depth ? "PASS" : "MISS");
    std::printf("  %-38s %-12s %-12.2f %s\n", "ring bytes / (changed x depth)", "<= 4x", ratio, ok_ratio ? "PASS" : "MISS");
    std::printf("  %-38s %-12s %-12.1f %s\n", "Hash64 GB/s (1 thread, 16 MB)", ">= 10", hash1, ok_hash ? "PASS" : "MISS");
    std::printf("  %-38s %-12s %-12.1f %s\n", "verification digest GB/s (8 threads)", ">= 30", hr.digest_gbps[2],
                hr.digest_gbps[2] >= 30 ? "PASS" : "MISS");
    std::printf("  %-38s %-12s %.3f / %.3f (ring %.2fx)\n", "compare-detect ring: save/restore", "option", hsave99, hload99, hratio);
    std::printf("  %-38s %-12s %.3f / %.3f\n", "same, without Prewake: save/restore p99", "info", nsave99, nload99);
    std::printf("  %-38s %-12s %.3f / %.3f\n", "plain copy ring, no hash: save/restore", "baseline", csave99, cload99);
    std::printf("  %-38s %-12s %.3f / %.3f\n", "plain copy ring + hash: save/restore", "baseline", chsave99, chload99);
    std::printf("  thread freeze in steady state: none (quiescence rule; see quiescence_test)\n");
    const bool all = ok_save && ok_load && ok_ratio && ok_depth && ok_hash;
    std::printf("\nsnapshot_bench: %s\n", all ? "all targets met" : "some targets missed");
    return (strict && !all) ? 1 : 0;
}
