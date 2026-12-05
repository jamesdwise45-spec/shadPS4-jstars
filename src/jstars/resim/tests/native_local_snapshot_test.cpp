// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// native_local_snapshot_test.cpp -- native online's per-PC ranges (net/native_local.h) with the real snapshot engine,
// the way resim_link wires them (Configure: RegionSet::ExcludeRange; parked hook: Store::Save / Restore):
//   - two "PCs" whose fight state differs only in per-PC bytes (me, views, share pad words) get equal save checksums
//     and region hashes in both ring modes (the cross-PC desync check never sees them); a shared byte still shows;
//   - a rewind restores the shared bytes, gives SaveLocal ranges back this PC's own saved value and leaves Keep ranges
//     as they are live, over a run of random saves / mutations / loads checked against a reference model.

#include <cstring>
#include <map>
#include <memory>
#include <vector>

#include "jstars/net/native_local.h"
#include "jstars/snapshot/region_set.h"
#include "jstars/snapshot/snapshot_engine.h"
#include "jstars/netcore/tests/check.h"

using namespace JStars::Snapshot;
namespace NL = JStars::Net::NativeLocal;

namespace {

struct Rng {
    u64 s;
    explicit Rng(u64 seed) : s(seed * 0x9E3779B97F4A7C15ull + 1) {}
    u64 Next() {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return s;
    }
    u64 Below(u64 n) {
        return n ? Next() % n : 0;
    }
};

constexpr size_t kSize = 64 * 1024;
constexpr size_t kKeepOff = 0x1100, kKeepLen = 0x14;   // share pad words
constexpr size_t kSaveOff = 0x2210, kSaveLen = 12;     // viewers + me

struct Pc {
    // The checksum covers the region layout, base addresses included (guest addresses are the same on both PCs), so
    // two "PCs" in one process share one buffer and take turns with their contents.
    std::shared_ptr<std::vector<u8>> buf = std::make_shared<std::vector<u8>>(kSize);
    std::vector<u8>& mem = *buf;
    Pc() = default;
    explicit Pc(std::shared_ptr<std::vector<u8>> shared) : buf(std::move(shared)), mem(*buf) {}
    NL::RangeSet local;
    RegionSet set;
    Engine eng;
    NL::Store store;
    u64 Addr(size_t off) {
        return reinterpret_cast<u64>(mem.data() + off);
    }
    NL::ReadFn R() {
        return [](uint64_t a, void* d, size_t n) {
            std::memcpy(d, reinterpret_cast<const void*>(a), n);
            return true;
        };
    }
    NL::WriteFn W() {
        return [](uint64_t a, const void* s, size_t n) {
            std::memcpy(reinterpret_cast<void*>(a), s, n);
            return true;
        };
    }
    bool Configure(EngineConfig::Mode mode) {
        local = NL::RangeSet{};
        local.Add({"share pad words", Addr(kKeepOff), kKeepLen, NL::Mode::Keep});
        local.Add({"viewers+me", Addr(kSaveOff), kSaveLen, NL::Mode::SaveLocal});
        if (!local.Finalize())
            return false;
        set = RegionSet{};
        set.Add("fight", mem.data(), kSize);
        for (const auto& r : local.Ranges())
            set.ExcludeRange(reinterpret_cast<const void*>(r.addr), r.size);
        if (set.Finalize() != Status::Ok)
            return false;
        EngineConfig cfg;
        cfg.mode = mode;
        cfg.threads = 2;
        cfg.max_frames = 12;
        return eng.Configure(set, cfg) == Status::Ok;
    }
    Status Save(Frame f, SaveResult* r) {
        if (!store.Save(f, local, R()))
            return Status::BadRegion;
        return eng.Save(f, r);
    }
    Status Load(Frame f) {
        if (!store.Has(f))
            return Status::FrameNotSaved;
        store.DropAfter(f);
        if (!store.Restore(f, local, W()))
            return Status::BadRegion;
        return eng.Load(f);
    }
};

void TestCrossPc(EngineConfig::Mode mode) {
    auto shared = std::make_shared<std::vector<u8>>(kSize);
    Pc host(shared), join(shared);
    std::vector<u8> hm(kSize), jm;
    Rng rng(7);
    for (auto& v : hm)
        v = static_cast<u8>(rng.Next());
    jm = hm;
    const u32 me_h = 0, me_j = 1;
    std::memcpy(hm.data() + kSaveOff + 8, &me_h, 4);
    std::memcpy(jm.data() + kSaveOff + 8, &me_j, 4);
    hm[kKeepOff] = 2;
    jm[kKeepOff] = 1;
    CHECK(host.Configure(mode) && join.Configure(mode), "configure");
    // each PC saves with its own contents in the shared buffer
    auto save = [&](Frame f, SaveResult* a, SaveResult* b) {
        *shared = hm;
        const bool ok_h = host.Save(f, a) == Status::Ok;
        *shared = jm;
        const bool ok_j = join.Save(f, b) == Status::Ok;
        return ok_h && ok_j;
    };
    SaveResult a, b;
    CHECK(save(0, &a, &b), "save");
    CHECK(a.checksum == b.checksum, "checksums equal although me / share pad differ");
    CHECK(a.region_hashes && b.region_hashes && a.region_hashes[0] == b.region_hashes[0], "region hash equal");
    // the per-PC bytes change on one PC only: still equal; a shared byte: differs
    jm[kSaveOff + 2] ^= 0x55;
    jm[kKeepOff + 3] ^= 0x55;
    CHECK(save(1, &a, &b) && a.checksum == b.checksum, "per-PC changes never show");
    jm[kSaveOff + kSaveLen] ^= 1; // first byte after the range: shared
    CHECK(save(2, &a, &b) && a.checksum != b.checksum, "a shared byte next to the range shows");
}

void TestRewind(EngineConfig::Mode mode) {
    Pc pc;
    Rng rng(11 + u64(mode));
    for (auto& v : pc.mem)
        v = static_cast<u8>(rng.Next());
    CHECK(pc.Configure(mode), "configure");
    std::map<Frame, std::vector<u8>> ref; // the whole buffer at each save
    Frame next = 0;
    int loads = 0;
    for (int step = 0; step < 400; ++step) {
        const u32 op = static_cast<u32>(rng.Below(10));
        if (op < 6 || ref.empty()) {
            SaveResult r;
            CHECK(pc.Save(next, &r) == Status::Ok, "save %lld", static_cast<long long>(next));
            ref[next] = pc.mem;
            ++next;
            while (ref.size() > 12)
                ref.erase(ref.begin());
            pc.store.DiscardBefore(ref.begin()->first);
        } else if (op < 8) {
            for (int k = 0; k < 40; ++k)
                pc.mem[rng.Below(kSize)] = static_cast<u8>(rng.Next());
            pc.mem[kKeepOff + rng.Below(kKeepLen)] ^= 0x80; // the live share pad words move
            pc.mem[kSaveOff + rng.Below(kSaveLen)] ^= 0x40; // and so do the views
        } else {
            auto it = ref.begin();
            std::advance(it, static_cast<long>(rng.Below(ref.size())));
            const Frame f = it->first;
            std::vector<u8> keep(pc.mem.begin() + kKeepOff, pc.mem.begin() + kKeepOff + kKeepLen);
            CHECK(pc.Load(f) == Status::Ok, "load %lld", static_cast<long long>(f));
            ++loads;
            std::vector<u8> want = it->second;
            std::memcpy(want.data() + kKeepOff, keep.data(), kKeepLen); // Keep: the live value
            CHECK(pc.mem == want, "frame %lld: shared and save-local bytes back, keep bytes live", static_cast<long long>(f));
            ref.erase(std::next(it), ref.end()); // the engine dropped the newer frames
            next = f + 1;
        }
    }
    CHECK(loads > 20, "loads %d", loads);
}

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    TestCrossPc(EngineConfig::Mode::Diff);
    TestCrossPc(EngineConfig::Mode::Copy);
    TestRewind(EngineConfig::Mode::Diff);
    TestRewind(EngineConfig::Mode::Copy);
    return Check::Finish("native_local_snapshot_test");
}
