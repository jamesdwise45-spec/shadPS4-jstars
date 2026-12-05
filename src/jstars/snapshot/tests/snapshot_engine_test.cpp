// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// Host tests of the region snapshot engine: hash (SIMD == portable), compare, region list parse,
// random-write fuzz (save / mutate / restore to random earlier frames vs a reference copy, both
// ring modes, several chunk sizes and thread counts, with and without a dirty hint), exclusion
// masks, ring wrap / discard, full-memory digest, and the Session facade's refusal rules.

#include <cstring>
#include <map>
#include <vector>
#include "jstars/snapshot/hash64.h"
#include "jstars/snapshot/snapshot.h"
#include "jstars/snapshot/tests/check.h"
#include "jstars/snapshot/verify.h"
#include "jstars/snapshot/worker_pool.h"

using namespace JStars::Snapshot;
using JStars::Snapshot::Test::Rng;

namespace {

void TestHash() {
    Rng rng(1);
    std::vector<u8> buf(8192 + 64);
    for (auto& b : buf) {
        b = static_cast<u8>(rng.Next());
    }
    for (int i = 0; i < 3000; ++i) {
        const size_t len = rng.Below(i < 2000 ? 300 : 8192);
        const size_t off = rng.Below(64);
        const u64 seed = rng.Below(4) == 0 ? rng.Next() : 0;
        CHECK(Hash64(buf.data() + off, len, seed) == Hash64Scalar(buf.data() + off, len, seed));
    }
    // Sensitivity: every single-bit flip in a 2 KiB buffer changes the hash.
    std::vector<u8> a(buf.begin(), buf.begin() + 2048);
    const u64 h0 = Hash64(a.data(), a.size());
    int unchanged = 0;
    for (size_t bit = 0; bit < a.size() * 8; bit += 7) {
        a[bit / 8] ^= static_cast<u8>(1u << (bit % 8));
        unchanged += Hash64(a.data(), a.size()) == h0;
        a[bit / 8] ^= static_cast<u8>(1u << (bit % 8));
    }
    CHECK(unchanged == 0);
    CHECK(Hash64(a.data(), a.size(), 1) != h0);
    CHECK(Hash64(a.data(), 0) != Hash64(a.data(), 0, 5));
    // Length is part of the hash (zero tail).
    std::vector<u8> z(128, 0);
    CHECK(Hash64(z.data(), 64) != Hash64(z.data(), 65));

    for (int i = 0; i < 2000; ++i) {
        const size_t len = rng.Below(1000);
        std::vector<u8> x(len + 1), y;
        for (auto& b : x) {
            b = static_cast<u8>(rng.Next());
        }
        y = x;
        const bool flip = len && rng.Below(2);
        if (flip) {
            y[rng.Below(len)] ^= static_cast<u8>(1 + rng.Below(255));
        }
        CHECK(BytesEqual(x.data(), y.data(), len) == !flip);
    }
}

// Moving 8-byte words around inside a 1 KiB block must change the hash: a doubly linked list
// whose nodes sit 64 bytes apart only swaps pointer values between nodes when it is relinked, and
// a hash that sums each lane's words in any order sees no change (the engine then keeps a stale
// chunk and a resim rewind tears the list: the attachment-list hang).
void TestHashPermutation() {
    Rng rng(9);
    int unchanged = 0, trials = 0;
    for (int i = 0; i < 4000; ++i) {
        const size_t len = 64 + rng.Below(4096 - 64);
        std::vector<u8> a(len);
        for (auto& b : a) {
            b = static_cast<u8>(rng.Next());
        }
        const size_t words = len / 8;
        size_t w1 = rng.Below(words), w2;
        if (i % 2 == 0) {
            // Same lane (offset mod 64), other stripe.
            const size_t lane = w1 % 8;
            w2 = (rng.Below(words / 8) * 8) + lane;
            if (w2 >= words) {
                continue;
            }
        } else {
            w2 = rng.Below(words);
        }
        u64 x, y;
        std::memcpy(&x, a.data() + w1 * 8, 8);
        std::memcpy(&y, a.data() + w2 * 8, 8);
        if (w1 == w2 || x == y) {
            continue;
        }
        const u64 h0 = Hash64(a.data(), len);
        const u64 s0 = Hash64Scalar(a.data(), len);
        std::memcpy(a.data() + w1 * 8, &y, 8);
        std::memcpy(a.data() + w2 * 8, &x, 8);
        ++trials;
        unchanged += Hash64(a.data(), len) == h0;
        unchanged += Hash64Scalar(a.data(), len) == s0;
    }
    CHECK(trials > 1000);
    CHECK(unchanged == 0);
    // Three-way rotation of list pointers (insert at the head of a list) within one block.
    std::vector<u8> blk(1024, 0);
    u64 vals[3] = {0x211495d40ull, 0x211495d80ull, 0x211495dc0ull};
    for (int k = 0; k < 3; ++k) {
        std::memcpy(blk.data() + 0x100 + k * 0x80 + 8, &vals[k], 8);
    }
    const u64 r0 = Hash64(blk.data(), blk.size());
    for (int k = 0; k < 3; ++k) {
        std::memcpy(blk.data() + 0x100 + k * 0x80 + 8, &vals[(k + 1) % 3], 8);
    }
    CHECK(Hash64(blk.data(), blk.size()) != r0);
}

// Engine in hash-detect mode: a frame whose only change is two pointers swapped between list
// nodes 64 bytes apart is saved and restored exactly.
void TestHashDetectSwap() {
    std::vector<u8> mem(16 * 1024);
    Rng rng(31);
    for (auto& b : mem) {
        b = static_cast<u8>(rng.Next());
    }
    RegionSet set;
    set.Add("heap", mem.data(), mem.size());
    set.Finalize();
    Engine eng;
    EngineConfig cfg;
    cfg.mode = EngineConfig::Mode::Diff;
    cfg.chunk_size = 1024;
    cfg.max_frames = 8;
    cfg.detect = EngineConfig::Detect::Hash;
    CHECK(eng.Configure(set, cfg) == Status::Ok);
    CHECK(eng.Save(1) == Status::Ok);
    const std::vector<u8> f1 = mem;
    auto swap_words = [&](size_t a, size_t b) {
        u64 x, y;
        std::memcpy(&x, mem.data() + a, 8);
        std::memcpy(&y, mem.data() + b, 8);
        std::memcpy(mem.data() + a, &y, 8);
        std::memcpy(mem.data() + b, &x, 8);
    };
    swap_words(0x1d48, 0x1d88); // node->next of two nodes 64 bytes apart, same 1 KiB chunk
    CHECK(eng.Save(2) == Status::Ok);
    const std::vector<u8> f2 = mem;
    mem[0x1d48] ^= 0x5a; // the frame after: any change
    CHECK(eng.Save(3) == Status::Ok);
    CHECK(eng.Load(2) == Status::Ok);
    CHECK(mem == f2);
    CHECK(eng.Load(1) == Status::Ok);
    CHECK(mem == f1);
}

void TestParse() {
    RegionSet set;
    std::string err;
    CHECK(set.Parse("# fight state\nversion 7\nregion heap 0x10000 0x2000\r\n"
                    "region stack 0x20000 4096\nexclude heap 0x100 0x10 # cache ptr\n",
                    &err));
    CHECK(set.version == 7);
    CHECK(set.Regions().size() == 2);
    CHECK(set.Regions()[0].size == 0x2000);
    CHECK(set.Regions()[0].exclude.size() == 1);
    CHECK(set.Finalize() == Status::Ok);
    CHECK(set.IncludedBytes() == 0x2000 + 4096 - 0x10);
    RegionSet bad;
    CHECK(!bad.Parse("region x 0x1000 0x100\nexclude x 0x200 0x10\n", &err));
    CHECK(!err.empty());
    RegionSet overlap;
    CHECK(overlap.Parse("region a 0x1000 0x200\nregion b 0x1100 0x200\n", &err));
    CHECK(overlap.Finalize() == Status::BadRegion);
    // Layout hash depends on chunk size and exclusions.
    CHECK(set.LayoutHash(1024) != set.LayoutHash(512));
}

bool StackResolver(void* ctx, std::string_view name, std::string_view kind, u64* addr, u64* size) {
    if (kind != "main_stack") {
        return false;
    }
    *addr = reinterpret_cast<u64>(ctx);
    *size = 0x800;
    return name == "main_stack";
}

void TestJson() {
    static u8 stack_area[0x800];
    const char* json = R"({
      "version": 3, "game": "CUSA01593", "note": "esc \"q\" \u00e9",
      "regions": [
        { "name": "fighters", "addr": "0x100000", "size": "0x40000",
          "exclude": [ { "offset": "0x120", "size": 8, "why": "cache ptr" },
                       { "offset": 4096, "size": "0x10" } ] },
        { "name": "rng", "addr": 2097152, "size": 64, "exclude": [] },
        { "name": "main_stack", "kind": "main_stack" }
      ],
      "exclude": [ { "addr": "0x100200", "size": 16, "why": "timer" } ]
    })";
    RegionSet set;
    std::string err;
    CHECK(set.ParseJson(json, &err, &StackResolver, stack_area));
    CHECK(err.empty());
    CHECK(set.version == 3);
    CHECK(set.Regions().size() == 3);
    if (set.Regions().size() == 3) {
        CHECK(reinterpret_cast<u64>(set.Regions()[0].base) == 0x100000);
        CHECK(set.Regions()[0].exclude.size() == 3);
        CHECK(set.Regions()[1].size == 64);
        CHECK(set.Regions()[2].base == stack_area && set.Regions()[2].size == 0x800);
    }
    CHECK(set.Finalize() == Status::Ok);
    CHECK(set.IncludedBytes() == 0x40000 - 8 - 16 - 16 + 64 + 0x800);
    // Errors: unresolved kind, bad number, malformed JSON, exclusion outside the region.
    RegionSet a, b, c, d;
    CHECK(!a.ParseJson(R"({"regions":[{"name":"heap_x","kind":"heap_block"}]})", &err));
    CHECK(err.find("unresolved") != std::string::npos);
    CHECK(!b.ParseJson(R"({"regions":[{"name":"x","addr":"0xZZ","size":4}]})", &err));
    CHECK(!c.ParseJson(R"({"regions":[{"name":"x","addr":1,"size":4},]})", &err));
    CHECK(!d.ParseJson(R"({"regions":[{"name":"x","addr":4096,"size":16,"exclude":[{"offset":8,"size":16}]}]})", &err));
}

// Arena with three regions and gaps; region bytes have exclusions.
struct Arena {
    std::vector<u8> mem;
    RegionSet set;
    std::vector<std::pair<u64, u64>> included; // [off, len) runs (arena offsets)
    std::vector<std::pair<u64, u64>> other;    // excluded + outside runs

    Arena() : mem(512 * 1024) {
        Rng rng(77);
        for (auto& b : mem) {
            b = static_cast<u8>(rng.Next());
        }
        const int a = set.Add("a", mem.data() + 4096, 120000);
        const int b = set.Add("b", mem.data() + 140000, 16384);
        const int c = set.Add("c", mem.data() + 200000, 200003);
        set.Exclude(a, 1000, 100);
        set.Exclude(a, 50000, 8192);
        set.Exclude(a, 119990, 10);
        set.Exclude(c, 0, 77);
        set.Exclude(c, 100000, 1);
        set.Exclude(c, 100000, 300); // overlapping: merged by Finalize
        (void)b;
        set.Finalize();
        std::vector<u8> mask(mem.size(), 0);
        for (const Region& r : set.Regions()) {
            const u64 off = r.base - mem.data();
            std::memset(mask.data() + off, 1, r.size);
            for (const Exclusion& e : r.exclude) {
                std::memset(mask.data() + off + e.offset, 0, e.size);
            }
        }
        for (u64 i = 0; i < mask.size();) {
            u64 j = i;
            while (j < mask.size() && mask[j] == mask[i]) {
                ++j;
            }
            (mask[i] ? included : other).push_back({i, j - i});
            i = j;
        }
    }
};

struct FuzzConfig {
    EngineConfig::Mode mode;
    u32 chunk;
    u32 threads;
    bool hint;
    int ops;
    bool hash_detect = false;
};

void Fuzz(const FuzzConfig& fc, u64 seed) {
    Arena ar;
    Engine eng;
    EngineConfig cfg;
    cfg.mode = fc.mode;
    cfg.chunk_size = fc.chunk;
    cfg.threads = fc.threads;
    cfg.max_frames = 12;
    cfg.detect = fc.hash_detect ? EngineConfig::Detect::Hash : EngineConfig::Detect::Compare;
    CHECK(eng.Configure(ar.set, cfg) == Status::Ok);
    ChunkHint hint;
    hint.Resize(eng.ChunkCount());
    std::map<Frame, std::vector<u8>> ref;
    Rng rng(seed);
    Frame next = 1;
    CHECK(eng.Save(next, nullptr) == Status::Ok);
    ref[next] = ar.mem;
    std::vector<u8> before;
    u64 loads = 0;
    for (int op = 0; op < fc.ops; ++op) {
        const u64 kind = rng.Below(100);
        if (kind < 45) {
            const int runs = 1 + static_cast<int>(rng.Below(20));
            for (int i = 0; i < runs; ++i) {
                const u64 len = 1 + rng.Below(rng.Below(50) == 0 ? 20000 : 300);
                const u64 off = rng.Below(ar.mem.size() - len);
                for (u64 k = 0; k < len; ++k) {
                    ar.mem[off + k] = static_cast<u8>(rng.Next());
                }
                if (fc.hint) {
                    eng.HintRange(&hint, ar.mem.data() + off, len);
                }
            }
        } else if (kind < 75) {
            next += 1 + static_cast<Frame>(rng.Below(3));
            SaveResult res;
            const Status st = eng.Save(next, &res, fc.hint ? &hint : nullptr);
            CHECK(st == Status::Ok);
            hint.Clear();
            ref[next] = ar.mem;
            if (rng.Below(8) == 0) {
                for (u32 r = 0; r < res.region_count; ++r) {
                    CHECK(res.region_hashes[r] == eng.RecomputeRegionHash(r));
                }
            }
        } else if (kind < 90) {
            // Restore to a random retained frame.
            std::vector<Frame> frames;
            for (const auto& [f, _] : ref) {
                if (eng.HasFrame(f)) {
                    frames.push_back(f);
                }
            }
            CHECK(!frames.empty());
            const Frame target = frames[rng.Below(frames.size())];
            before = ar.mem;
            LoadResult lr;
            CHECK(eng.Load(target, &lr, fc.hint ? &hint : nullptr) == Status::Ok);
            hint.Clear();
            ++loads;
            const std::vector<u8>& want = ref[target];
            bool inc_ok = true, other_ok = true;
            for (const auto& [o, l] : ar.included) {
                inc_ok &= std::memcmp(ar.mem.data() + o, want.data() + o, l) == 0;
            }
            for (const auto& [o, l] : ar.other) {
                other_ok &= std::memcmp(ar.mem.data() + o, before.data() + o, l) == 0;
            }
            CHECK(inc_ok);
            CHECK(other_ok); // excluded / outside bytes never touched by a restore
            CHECK(eng.Newest() == target);
            u64 sum = 0;
            const u64* hashes = eng.RegionHashes(target, &sum);
            CHECK(hashes != nullptr);
            if (hashes && rng.Below(4) == 0) {
                for (u32 r = 0; r < ar.set.Regions().size(); ++r) {
                    CHECK(hashes[r] == eng.RecomputeRegionHash(r));
                }
            }
            for (auto it = ref.begin(); it != ref.end();) {
                it = it->first > target ? ref.erase(it) : std::next(it);
            }
            next = target;
        } else {
            const Frame newest = eng.Newest();
            const Frame cut = newest - static_cast<Frame>(rng.Below(8));
            eng.DiscardBefore(cut);
            CHECK(eng.HasFrame(newest));
            CHECK(eng.Oldest() >= std::min(cut, newest));
        }
        // Drop references the engine no longer holds.
        for (auto it = ref.begin(); it != ref.end();) {
            it = eng.HasFrame(it->first) ? std::next(it) : ref.erase(it);
        }
        CHECK(eng.Stats().frames <= cfg.max_frames);
    }
    const RingStats st = eng.Stats();
    std::printf("  fuzz mode=%s chunk=%u threads=%u hint=%d ops=%d loads=%llu ring=%u frames "
                "delta=%llu B\n",
                fc.mode == EngineConfig::Mode::Copy ? "copy"
                : fc.hash_detect                    ? "diff-hash"
                                                    : "diff",
                fc.chunk, fc.threads,
                fc.hint, fc.ops, (unsigned long long)loads, st.frames,
                (unsigned long long)st.delta_bytes);
}

void TestRing() {
    std::vector<u8> mem(64 * 1024, 0);
    RegionSet set;
    set.Add("m", mem.data(), mem.size());
    Engine eng;
    EngineConfig cfg;
    cfg.max_frames = 4;
    cfg.chunk_size = 256;
    CHECK(eng.Configure(set, cfg) == Status::Ok);
    for (Frame f = 1; f <= 10; ++f) {
        mem[f * 1000] = static_cast<u8>(f);
        CHECK(eng.Save(f) == Status::Ok);
    }
    CHECK(eng.Stats().frames == 4);
    CHECK(eng.Oldest() == 7);
    CHECK(eng.Newest() == 10);
    CHECK(!eng.HasFrame(6));
    CHECK(eng.Load(6) == Status::FrameNotSaved);
    CHECK(eng.Save(10) == Status::FrameNotNewer);
    CHECK(eng.Save(9) == Status::FrameNotNewer);
    CHECK(eng.Load(7) == Status::Ok);
    CHECK(mem[8000] == 0 && mem[7000] == 7 && mem[10000] == 0);
    CHECK(eng.Newest() == 7);
    CHECK(eng.Save(8) == Status::Ok);
    eng.DiscardBefore(100); // keeps the newest
    CHECK(eng.Stats().frames == 1 && eng.Newest() == 8);
    CHECK(eng.Stats().delta_bytes == 0);
    // DropNewest rewinds the base without touching live memory.
    mem[5] = 55;
    CHECK(eng.Save(9) == Status::Ok);
    mem[5] = 66;
    CHECK(eng.DropNewest() == Status::Ok);
    CHECK(eng.Newest() == 8 && mem[5] == 66);
    CHECK(eng.Load(8) == Status::Ok);
    CHECK(mem[5] == 0);
    // Bad configs.
    EngineConfig badc;
    badc.chunk_size = 1000;
    CHECK(eng.Configure(set, badc) == Status::BadConfig);
    CHECK(eng.Save(1) == Status::NotConfigured);
}

void TestModesAgree() {
    Arena ar;
    Engine diff, copy;
    EngineConfig c1, c2;
    c1.chunk_size = c2.chunk_size = 512;
    c2.mode = EngineConfig::Mode::Copy;
    c2.threads = 3;
    CHECK(diff.Configure(ar.set, c1) == Status::Ok);
    CHECK(copy.Configure(ar.set, c2) == Status::Ok);
    Rng rng(5);
    for (Frame f = 1; f <= 20; ++f) {
        for (int i = 0; i < 50; ++i) {
            ar.mem[rng.Below(ar.mem.size())] = static_cast<u8>(rng.Next());
        }
        SaveResult a, b;
        CHECK(diff.Save(f, &a) == Status::Ok);
        CHECK(copy.Save(f, &b) == Status::Ok);
        CHECK(a.checksum == b.checksum);
    }
    // Digest with block == chunk gives the engine's region hashes and checksum.
    MemoryDigest d;
    WorkerPool pool(4);
    DigestMemory(ar.set, 512, &pool, &d);
    u64 sum = 0;
    const u64* h = diff.RegionHashes(20, &sum);
    for (u32 r = 0; r < ar.set.Regions().size(); ++r) {
        CHECK(d.region_hash[r] == h[r]);
    }
    CHECK(d.checksum == sum);
    CHECK(d.bytes == ar.set.IncludedBytes());
    // An excluded byte does not change the digest; an included byte changes exactly one block.
    MemoryDigest d2, d3;
    const Region& ra = ar.set.Regions()[0];
    ra.base[1050] ^= 0xff; // inside exclusion [1000,1100)
    DigestMemory(ar.set, 512, nullptr, &d2);
    CHECK(DiffDigests(d, d2).empty());
    CHECK(d2.checksum == d.checksum);
    ra.base[5000] ^= 0x01;
    DigestMemory(ar.set, 512, &pool, &d3);
    const auto diffs = DiffDigests(d, d3);
    CHECK(diffs.size() == 1);
    if (diffs.size() == 1) {
        const auto& blk = d3.blocks[diffs[0]];
        CHECK(blk.region == 0 && blk.offset <= 5000 && 5000 < blk.offset + blk.len);
    }
}

void TestSession() {
    std::vector<u8> mem(32 * 1024, 1);
    RegionSet set;
    set.Add("m", mem.data(), mem.size());
    Session s;
    SessionConfig cfg;
    cfg.engine.chunk_size = 256;
    cfg.park_timeout_us = 2000;
    CHECK(s.Configure(set, cfg) == Status::Ok);
    const int w = s.Workers().Register("job0");
    CHECK(w == 0);
    BoundaryContext ctx{};
    ctx.rsp = 0x1000;
    ctx.rip = 0x2000;
    ctx.mxcsr = 0x1f80;
    ctx.fcw = 0x037f;
    // Worker running: refused, nothing saved.
    CHECK(s.Save(1, nullptr, &ctx) == Status::WorkerNotParked);
    CHECK(!s.GetEngine().HasFrame(1));
    s.Workers().Park(w, 0xabc, 0x7000);
    CHECK(s.Save(1, nullptr, &ctx) == Status::Ok);
    mem[10] = 9;
    ctx.rbx = 42;
    CHECK(s.Save(2, nullptr, &ctx) == Status::Ok);
    // FP control changed at a boundary: refused.
    BoundaryContext bad = ctx;
    bad.mxcsr = 0x7f80; // round toward zero
    CHECK(s.Save(3, nullptr, &bad) == Status::FpControlMismatch);
    // Exception flag bits alone are not a mismatch.
    BoundaryContext flags = ctx;
    flags.mxcsr = 0x1f80 | 0x20;
    CHECK(s.Save(3, nullptr, &flags) == Status::Ok);
    // Worker parked elsewhere: restore refused, memory untouched.
    s.Workers().Unpark(w);
    s.Workers().Park(w, 0xabc, 0x7100);
    mem[10] = 77;
    const BoundaryContext* resume = nullptr;
    CHECK(s.Load(1, &resume) == Status::WorkerSiteMismatch);
    CHECK(mem[10] == 77);
    s.Workers().Unpark(w);
    s.Workers().Park(w, 0xabc, 0x7000);
    CHECK(s.Load(2, &resume) == Status::Ok);
    CHECK(resume && resume->rbx == 42);
    CHECK(mem[10] == 9);
    CHECK(s.Load(1, &resume) == Status::Ok);
    CHECK(resume && resume->rbx == 0 && mem[10] == 1);
    CHECK(s.Load(2, &resume) == Status::FrameNotSaved);
    CHECK(s.Stats().refused[static_cast<u32>(Status::WorkerNotParked)] == 1);
}

} // namespace

int main() {
    TestHash();
    TestHashPermutation();
    TestHashDetectSwap();
    TestParse();
    TestJson();
    TestRing();
    TestModesAgree();
    TestSession();
    const FuzzConfig configs[] = {
        {EngineConfig::Mode::Diff, 64, 1, false, 15000},
        {EngineConfig::Mode::Diff, 256, 4, false, 15000},
        {EngineConfig::Mode::Diff, 1024, 2, false, 15000},
        {EngineConfig::Mode::Diff, 4096, 1, false, 15000},
        {EngineConfig::Mode::Diff, 512, 3, true, 15000},
        {EngineConfig::Mode::Copy, 256, 1, false, 13000},
        {EngineConfig::Mode::Copy, 1024, 4, false, 13000},
        {EngineConfig::Mode::Diff, 256, 2, false, 8000, true},
        {EngineConfig::Mode::Diff, 1024, 8, false, 8000, true},
    };
    u64 seed = 1000;
    for (const FuzzConfig& fc : configs) {
        Fuzz(fc, ++seed);
    }
    return JStars::Snapshot::Test::Finish("snapshot_engine_test");
}
