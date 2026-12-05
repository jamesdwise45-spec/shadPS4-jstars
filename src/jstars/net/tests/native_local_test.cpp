// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// native_local_test.cpp -- per-PC state (native_local.h): the range set (merge, conflict, mask, overlap), the masked
// read the cross-PC checks hash (two PCs that differ only in local bytes hash alike, any other byte still shows), the
// seed write that keeps this PC's local bytes, the SaveLocal store over save / rewind / discard, and the process-wide
// set.

#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "jstars/net/native_local.h"
#include "jstars/netcore/hash.h"
#include "jstars/netcore/tests/check.h"

using namespace JStars::Net::NativeLocal;

namespace {

struct Mem {
    uint64_t base = 0x1000;
    std::vector<uint8_t> b = std::vector<uint8_t>(256, 0);
    ReadFn R() {
        return [this](uint64_t a, void* d, size_t n) {
            if (a < base || a + n > base + b.size())
                return false;
            std::memcpy(d, b.data() + (a - base), n);
            return true;
        };
    }
    WriteFn W() {
        return [this](uint64_t a, const void* s, size_t n) {
            if (a < base || a + n > base + b.size())
                return false;
            std::memcpy(b.data() + (a - base), s, n);
            return true;
        };
    }
};

RangeSet Set() {
    RangeSet s;
    s.Add({"me", 0x1010, 4, Mode::SaveLocal});
    s.Add({"view", 0x1008, 8, Mode::SaveLocal}); // touches "me": merged
    s.Add({"sp", 0x1040, 0x14, Mode::Keep});
    std::string err;
    CHECK(s.Finalize(&err), "finalize: %s", err.c_str());
    return s;
}

void TestSet() {
    const RangeSet s = Set();
    CHECK(s.Ranges().size() == 2, "merged to 2 (%zu)", s.Ranges().size());
    CHECK(s.Ranges()[0].addr == 0x1008 && s.Ranges()[0].size == 12, "view+me");
    CHECK(s.Bytes(Mode::SaveLocal) == 12 && s.Bytes(Mode::Keep) == 0x14, "bytes");
    CHECK(s.Overlaps(0x1000, 9) && !s.Overlaps(0x1000, 8) && s.Overlaps(0x1053, 1) && !s.Overlaps(0x1054, 4),
          "overlaps");
    CHECK(s.Describe().find("save-local") != std::string::npos && s.Describe().find("keep") != std::string::npos,
          "%s", s.Describe().c_str());

    RangeSet bad;
    std::string err;
    CHECK(!bad.Add({"z", 0x10, 0, Mode::Keep}, &err), "empty refused");
    CHECK(!bad.Add({"w", ~0ull - 2, 8, Mode::Keep}, &err), "wrap refused");
    bad.Add({"a", 0x100, 8, Mode::Keep});
    bad.Add({"b", 0x104, 8, Mode::SaveLocal});
    CHECK(!bad.Finalize(&err) && err.find("different modes") != std::string::npos, "conflict: %s", err.c_str());
    RangeSet touch;
    touch.Add({"a", 0x100, 8, Mode::Keep});
    touch.Add({"b", 0x108, 8, Mode::SaveLocal});
    CHECK(touch.Finalize() && touch.Ranges().size() == 2, "touching ranges of different modes stay apart");

    uint8_t buf[0x60];
    std::memset(buf, 0xFF, sizeof buf);
    const uint64_t n = s.Mask(0x1000, buf, sizeof buf);
    CHECK(n == 12 + 0x14, "masked %llu", static_cast<unsigned long long>(n));
    CHECK(buf[7] == 0xFF && buf[8] == 0 && buf[19] == 0 && buf[20] == 0xFF && buf[0x40] == 0 && buf[0x53] == 0 &&
              buf[0x54] == 0xFF,
          "mask edges");
    CHECK(s.Mask(0x2000, buf, 16) == 0 && s.Mask(0x1000, nullptr, 16) == 0, "outside / null");
    CHECK(RangeSet{}.Mask(0x1000, buf, 16) == 0 && RangeSet{}.Empty(), "empty set");
}

void TestCrossPc() {
    const RangeSet s = Set();
    Mem host, join;
    for (size_t i = 0; i < host.b.size(); ++i)
        host.b[i] = join.b[i] = uint8_t(i * 7);
    const uint32_t me_h = 0, me_j = 1;
    std::memcpy(host.b.data() + 0x10, &me_h, 4);
    std::memcpy(join.b.data() + 0x10, &me_j, 4);
    host.b[0x40] = 2; // share pad sync state differs
    join.b[0x40] = 1;
    auto hash = [&](Mem& m) {
        std::vector<uint8_t> v(0x80);
        CHECK(MaskedRead(s, m.R(), 0x1000, v.data(), v.size()), "read");
        return JStars::Netcore::HashBytes(v.data(), v.size());
    };
    CHECK(hash(host) == hash(join), "PCs differing only in local bytes hash alike");
    join.b[0x30] ^= 1;
    CHECK(hash(host) != hash(join), "a shared byte still shows");
    std::vector<uint8_t> v(4);
    CHECK(!MaskedRead(s, nullptr, 0x1000, v.data(), 4) && !MaskedRead(s, host.R(), 0x9000, v.data(), 4), "no read");

    // the seed from the host keeps the joiner's own me
    std::vector<uint8_t> seed(host.b.begin(), host.b.begin() + 0x80);
    CHECK(PreservingWrite(s, join.R(), join.W(), 0x1000, seed.data(), seed.size()), "seed write");
    uint32_t me = 9;
    std::memcpy(&me, join.b.data() + 0x10, 4);
    CHECK(me == me_j && join.b[0x40] == 1 && join.b[0x30] == host.b[0x30], "own me and SP kept, the rest seeded");
    CHECK(PreservingWrite(s, nullptr, join.W(), 0x1060, seed.data(), 8), "no overlap: plain write");
    CHECK(!PreservingWrite(s, nullptr, join.W(), 0x1000, seed.data(), 0x20), "overlap without a read: refused");
    CHECK(!PreservingWrite(s, join.R(), nullptr, 0x1000, seed.data(), 4), "no write fn");
}

void TestStore() {
    const RangeSet s = Set();
    Mem m;
    Store st;
    for (int32_t f = 0; f < 10; ++f) {
        m.b[0x10] = uint8_t(f); // me changes per frame (it does not in the game; the store must not care)
        m.b[0x08] = uint8_t(100 + f);
        m.b[0x40] = uint8_t(200 + f); // Keep: never saved
        CHECK(st.Save(f, s, m.R()), "save %d", f);
    }
    CHECK(st.Frames() == 10 && st.Has(3), "saved");
    CHECK(st.Restore(3, s, m.W()), "restore 3");
    CHECK(m.b[0x10] == 3 && m.b[0x08] == 103 && m.b[0x40] == 209, "save-local back to 3, keep stays live");
    // a re-save of frame 4 after the rewind drops the later frames
    CHECK(st.Save(4, s, m.R()) && st.Frames() == 5 && !st.Has(5), "re-save drops later frames");
    st.DiscardBefore(2);
    CHECK(!st.Has(1) && st.Has(2) && st.Frames() == 3, "discard");
    CHECK(!st.Restore(1, s, m.W()), "discarded frame refused");
    RangeSet other = s;
    other.Add({"x", 0x1080, 4, Mode::SaveLocal});
    other.Finalize();
    CHECK(!st.Restore(2, other, m.W()), "a different set refused");
    Mem bad;
    bad.base = 0x5000;
    const size_t before = st.Frames();
    CHECK(!st.Save(2, s, bad.R()), "unreadable: not saved");
    CHECK(st.Frames() == before && st.Has(2), "a failed save drops nothing");
    st.Clear();
    CHECK(st.Frames() == 0, "clear");
}

void TestCurrent() {
    CHECK(Current() && Current()->Empty(), "empty by default");
    uint8_t b[16];
    std::memset(b, 1, sizeof b);
    CHECK(MaskCurrent(0x1008, b, 16) == 0, "nothing masked");
    SetCurrent(std::make_shared<const RangeSet>(Set()));
    CHECK(MaskCurrent(0x1008, b, 16) == 12 && b[0] == 0 && b[12] == 1, "masked with the set");
    SetCurrent(nullptr);
    CHECK(Current()->Empty(), "cleared");
}

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    TestSet();
    TestCrossPc();
    TestStore();
    TestCurrent();
    return Check::Finish("native_local_test");
}
