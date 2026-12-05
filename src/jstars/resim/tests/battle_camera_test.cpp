// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// battle_camera_test.cpp -- the per-fighter battle cameras of the fight hash (battle_camera.h) on fake guest memory:
// the manager / id table walk, the vtable and fighter-index match, absent and broken tables, the item names / chains,
// and the mask (the +0x1c8 qword and pointer-valued qwords left out, every other byte kept).

#include <cstring>
#include <map>
#include <vector>

#include "jstars/netcore/tests/check.h"
#include "jstars/resim/battle_camera.h"

namespace BC = JStars::Resim::BattleCamera;

namespace {

constexpr uint64_t kEboot = 0x800000000ull;

struct Mem {
    std::map<uint64_t, uint8_t> b;
    template <typename T>
    void Put(uint64_t a, T v) {
        uint8_t raw[sizeof(T)];
        std::memcpy(raw, &v, sizeof(T));
        for (size_t i = 0; i < sizeof(T); ++i)
            b[a + i] = raw[i];
    }
    BC::ReadFn R() {
        return [this](uint64_t a, void* d, size_t n) {
            auto* o = static_cast<uint8_t*>(d);
            for (size_t i = 0; i < n; ++i) {
                const auto it = b.find(a + i);
                if (it == b.end())
                    return false;
                o[i] = it->second;
            }
            return true;
        };
    }
};

// holder 0x1000, manager 0x2000, table 0x3000, values 0x4000, cameras at 0x10000 + 0x1000*k
Mem World(const std::vector<std::pair<uint64_t, int32_t>>& cams) {
    Mem m;
    m.Put<uint64_t>(kEboot + BC::kManagerHolder, 0x1000);
    m.Put<uint64_t>(0x1000 + BC::kManager, 0x2000);
    m.Put<uint64_t>(0x2000 + BC::kTable, 0x3000);
    m.Put<uint64_t>(0x3000 + BC::kValues, 0x4000);
    m.Put<uint32_t>(0x3000 + BC::kCount, static_cast<uint32_t>(cams.size()));
    for (size_t k = 0; k < cams.size(); ++k) {
        const uint64_t c = 0x10000 + 0x1000 * k;
        m.Put<uint64_t>(0x4000 + 8 * k, c);
        m.Put<uint64_t>(c, cams[k].first);
        m.Put<int32_t>(c + BC::kFighterIndex, cams[k].second);
    }
    return m;
}

void TestFind() {
    const uint64_t t2 = kEboot + BC::kVptr, other = kEboot + 0x7d0080;
    Mem m = World({{other, 0}, {t2, 1}, {t2, 0}, {t2, 0}, {other, 1}});
    CHECK(BC::Find(m.R(), kEboot, 0) == 0x12000, "fighter 0: the first type-2 camera of fighter 0 (id order)");
    CHECK(BC::Find(m.R(), kEboot, 1) == 0x11000, "fighter 1: the render camera of fighter 1 is skipped");
    CHECK(BC::Find(m.R(), kEboot, 2) == 0, "fighter 2 (COM): no camera");
    CHECK(BC::Find(m.R(), kEboot + 0x10, 0) == 0, "another eboot base: no holder");

    Mem none = World({});
    CHECK(BC::Find(none.R(), kEboot, 0) == 0, "empty table");
    Mem big = World({{t2, 0}});
    big.Put<uint32_t>(0x3000 + BC::kCount, BC::kMaxCameras + 1);
    CHECK(BC::Find(big.R(), kEboot, 0) == 0, "a broken count is refused");
    Mem nomgr = World({{t2, 0}});
    nomgr.Put<uint64_t>(0x1000 + BC::kManager, 0);
    CHECK(BC::Find(nomgr.R(), kEboot, 0) == 0, "no manager yet");
    Mem hole = World({{t2, 0}, {t2, 1}});
    hole.Put<uint64_t>(0x4000, 0); // an empty entry
    CHECK(BC::Find(hole.R(), kEboot, 0) == 0 && BC::Find(hole.R(), kEboot, 1) == 0x11000, "empty entry skipped");
}

void TestNames() {
    CHECK(BC::ItemName(3) == "cam2_f3" && BC::ItemChain(3) == "battlecam:3", "names");
    for (int f = 0; f < BC::kFighters; ++f)
        CHECK(BC::ParseChain(BC::ItemChain(f)) == f, "chain %d round trip", f);
    CHECK(BC::ParseChain("battlecam:9") == -1 && BC::ParseChain("battlecam:") == -1 &&
              BC::ParseChain("battlecam:1x") == -1 && BC::ParseChain("eboot+0x7e5bb8->0xd0") == -1 &&
              BC::ParseChain("") == -1,
          "other chains");
}

void TestMask() {
    const size_t n = BC::kTo - BC::kFrom;
    std::vector<uint8_t> v(n);
    for (size_t i = 0; i < n; ++i)
        v[i] = static_cast<uint8_t>(i * 13 + 1);
    const uint64_t ptr = 0x20f4fd430ull;
    std::memcpy(v.data() + 0x40, &ptr, 8); // a pointer-valued qword at +0xd0
    const std::vector<uint8_t> orig = v;
    BC::Mask(v.data(), v.size(), [](uint64_t x) { return x >= 0x200000000ull && x < 0x300000000ull; });
    const size_t skip = BC::kSkipQword - BC::kFrom;
    bool ok = true;
    for (size_t i = 0; i < n; ++i) {
        const bool cleared = (i >= skip && i < skip + 8) || (i >= 0x40 && i < 0x48);
        ok = ok && (cleared ? v[i] == 0 : v[i] == orig[i]);
    }
    CHECK(ok, "only the +0x1c8 qword and the pointer are cleared");
    // eye / target (floats) stay
    CHECK(std::memcmp(v.data(), orig.data(), 0x20) == 0, "eye and target hashed");
    std::vector<uint8_t> w = orig;
    BC::Mask(w.data(), w.size(), nullptr);
    CHECK(w[0x40] == orig[0x40] && w[skip] == 0, "no pointer test: only the fixed qword");
}

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    TestFind();
    TestNames();
    TestMask();
    return Check::Finish("battle_camera_test");
}
