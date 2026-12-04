// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// Host tests of the other-thread write probe (Engine::Drift) the in-game synctest runs before a
// rewind. The synctest crash (eboot .data / heaps rewound while the game's video thread kept
// running) is the class of bug: memory a second thread writes must never be rewound under it.
//   - no false positives: the saving thread's own writes before a save, and a second thread that
//     stops before the save, report nothing;
//   - a second thread writing DURING a save and after it is reported, and only its chunks;
//   - a second thread writing once AFTER a save is reported (exact chunk);
//   - Load still restores correctly after probes; Copy mode refuses; page counts in SaveResult.

#include <atomic>
#include <chrono>
#include <cstring>
#include <thread>
#include <vector>
#include "jstars/snapshot/snapshot.h"
#include "jstars/snapshot/tests/check.h"

using namespace JStars::Snapshot;

namespace {

constexpr u64 kSize = 1 << 20;
constexpr u32 kChunk = 1024;

struct Fixture {
    std::vector<u8> mem;
    u8* a = nullptr; // region "a": 512 KiB
    u8* b = nullptr; // region "b": 256 KiB, 64 KiB gap after a
    Engine eng;
    Fixture() : mem(kSize + 4096, 0) {
        u8* base = reinterpret_cast<u8*>((reinterpret_cast<uintptr_t>(mem.data()) + 4095) &
                                         ~uintptr_t(4095));
        a = base;
        b = base + (576 << 10);
        for (u64 i = 0; i < kSize; ++i) {
            base[i] = static_cast<u8>(i * 7);
        }
        RegionSet set;
        set.Add("a", a, 512 << 10);
        set.Add("b", b, 256 << 10);
        EngineConfig cfg;
        cfg.chunk_size = kChunk;
        cfg.threads = 4;
        CHECK(eng.Configure(set, cfg) == Status::Ok);
    }
    bool OnlyIn(const std::vector<u32>& chunks, const u8* lo, const u8* hi) const {
        for (const u32 c : chunks) {
            const u8* p;
            u32 len, region;
            eng.ChunkSpan(c, &p, &len, &region);
            if (p < lo || p + len > hi) {
                return false;
            }
        }
        return true;
    }
};

void Dwell(int us) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(us);
    while (std::chrono::steady_clock::now() < until) {
        std::this_thread::yield();
    }
}

void NoFalsePositives() {
    Fixture f;
    std::vector<u32> d;
    CHECK(f.eng.Drift(&d) == Status::FrameNotSaved && d.empty()); // nothing saved yet
    SaveResult r;
    CHECK(f.eng.Save(1, &r) == Status::Ok);
    CHECK(r.tracked_pages == (768 << 10) / 4096);
    CHECK(r.changed_pages == r.tracked_pages); // keyframe copies everything
    CHECK(f.eng.Drift(&d) == Status::Ok && d.empty());
    // The saving thread's own writes, then a save: nothing left over.
    f.a[10] = 1;
    f.a[4096 * 9 + 3] = 2;
    f.b[100] ^= 0xff;
    CHECK(f.eng.Save(2, &r) == Status::Ok);
    CHECK(r.changed_chunks == 3);
    CHECK(r.changed_pages == 3);
    CHECK(f.eng.Drift(&d) == Status::Ok && d.empty());
    // A second thread that finishes before the save.
    std::thread t([&] {
        for (int i = 0; i < 1000; ++i) {
            f.a[8192 + (i % 512)] = static_cast<u8>(i);
        }
    });
    t.join();
    CHECK(f.eng.Save(3, &r) == Status::Ok);
    Dwell(500);
    CHECK(f.eng.Drift(&d) == Status::Ok && d.empty());
}

void WriterDuringAndAfterSave() {
    Fixture f;
    CHECK(f.eng.Save(1) == Status::Ok);
    // Second thread hammers one page of region b (two chunks of it) during and after the save.
    u8* hot = f.b + 4096 * 5;
    std::atomic<bool> stop{false};
    std::atomic<u64> writes{0};
    std::thread t([&] {
        u64 i = 0;
        while (!stop.load(std::memory_order_relaxed)) {
            ++i;
            reinterpret_cast<volatile u64*>(hot)[(i % 2) * 128] = i; // offsets 0 and 1024
            writes.fetch_add(1, std::memory_order_relaxed);
        }
    });
    while (writes.load() < 1000) {
        std::this_thread::yield();
    }
    std::vector<u32> d;
    int caught = 0;
    for (Frame fr = 2; fr < 12; ++fr) {
        CHECK(f.eng.Save(fr) == Status::Ok); // the writer runs during the save
        Dwell(300);                          // ... and after it (the synctest's probe dwell)
        const u64 after = writes.load();     // make sure it wrote after the save (loaded host)
        while (writes.load() < after + 64) {
            std::this_thread::yield();
        }
        CHECK(f.eng.Drift(&d) == Status::Ok);
        CHECK(f.OnlyIn(d, hot, hot + 4096));
        caught += !d.empty();
    }
    CHECK(caught == 10); // every probe sees the running writer
    stop = true;
    t.join();
    // Writer stopped: after the next save the probe is clean again.
    CHECK(f.eng.Save(12) == Status::Ok);
    CHECK(f.eng.Drift(&d) == Status::Ok && d.empty());
}

void SingleWriteAfterSave() {
    Fixture f;
    CHECK(f.eng.Save(1) == Status::Ok);
    f.a[5000] = 9;
    CHECK(f.eng.Save(2) == Status::Ok);
    std::atomic<bool> saved{false};
    std::thread t([&] {
        while (!saved.load()) {
            std::this_thread::yield();
        }
        f.a[(300 << 10) + 17] ^= 0x5a; // one byte, after the save
    });
    saved = true;
    t.join();
    std::vector<u32> d;
    CHECK(f.eng.Drift(&d) == Status::Ok && d.size() == 1);
    if (d.size() == 1) {
        const u8* p;
        u32 len, region;
        f.eng.ChunkSpan(d[0], &p, &len, &region);
        CHECK(region == 0 && p == f.a + (300 << 10) && len == kChunk);
    }
    // Drift changes nothing: a Load to frame 1 restores both the own and the foreign write.
    CHECK(f.eng.Load(1) == Status::Ok);
    CHECK(f.a[5000] == static_cast<u8>(5000 * 7));
    CHECK(f.a[(300 << 10) + 17] == static_cast<u8>(((300 << 10) + 17) * 7));
    CHECK(f.eng.Drift(&d) == Status::Ok && d.empty());
}

void CompareModeAndCopyMode() {
    {
        std::vector<u8> m(64 << 10, 1);
        RegionSet set;
        set.Add("m", m.data(), m.size());
        EngineConfig cfg;
        cfg.detect = EngineConfig::Detect::Compare;
        cfg.threads = 2;
        Engine e;
        CHECK(e.Configure(set, cfg) == Status::Ok);
        CHECK(e.Save(1) == Status::Ok);
        m[40000] = 2;
        std::vector<u32> d;
        CHECK(e.Drift(&d) == Status::Ok && d.size() == 1);
    }
    {
        std::vector<u8> m(64 << 10, 1);
        RegionSet set;
        set.Add("m", m.data(), m.size());
        EngineConfig cfg;
        cfg.mode = EngineConfig::Mode::Copy;
        cfg.threads = 2;
        Engine e;
        CHECK(e.Configure(set, cfg) == Status::Ok);
        CHECK(e.Save(1) == Status::Ok);
        std::vector<u32> d{7};
        CHECK(e.Drift(&d) == Status::BadConfig && d.empty());
    }
}

} // namespace

int main() {
    NoFalsePositives();
    WriterDuringAndAfterSave();
    SingleWriteAfterSave();
    CompareModeAndCopyMode();
    return JStars::Snapshot::Test::Finish("shared_write_test");
}
