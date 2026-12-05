// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// native_patch_test.cpp -- the guarded instruction patches and the arm's share pad words (native_patch.h) over fake
// memory: all-or-nothing apply, refusal on any unexpected byte (nothing written), already-applied code, unconfirmed
// entries skipped unless allowed, a failed write taken back, revert only where the replacement still reads back, the
// apply / revert gate (one refusal per battle), and the shipped table's expected bytes.

#include <cstring>
#include <string>
#include <vector>

#include "jstars/net/native_addresses.h"
#include "jstars/net/native_patch.h"
#include "jstars/netcore/tests/check.h"

using namespace JStars::Net;
using namespace JStars::Net::NativePatch;
using NativeAddr::PatchDef;

namespace {

struct Mem {
    uint64_t base = 0x400000;
    std::vector<uint8_t> b = std::vector<uint8_t>(0x1000, 0xCC);
    int writes = 0;
    int fail_at = -1; // the n-th write fails
    CodeAccess Fn() {
        CodeAccess c;
        c.read = [this](uint64_t a, void* d, size_t n) {
            if (a < base || a + n > base + b.size())
                return false;
            std::memcpy(d, b.data() + (a - base), n);
            return true;
        };
        c.write = [this](uint64_t a, const void* s, size_t n) {
            if (writes++ == fail_at || a < base || a + n > base + b.size())
                return false;
            std::memcpy(b.data() + (a - base), s, n);
            return true;
        };
        return c;
    }
    void Put(uint64_t off, const uint8_t* p, size_t n) {
        std::memcpy(b.data() + off, p, n);
    }
    bool Is(uint64_t off, const uint8_t* p, size_t n) const {
        return std::memcmp(b.data() + off, p, n) == 0;
    }
};

const PatchDef kDefs[] = {
    {"a", 0x100, 4, 6, {1, 2, 3, 4, 0x41, 0x42}, {9, 9, 9, 9}, true, ""},
    {"b", 0x200, 3, 3, {5, 6, 7}, {8, 8, 8}, true, ""},
};
const PatchDef kWithUnconfirmed[] = {
    kDefs[0],
    kDefs[1],
    {"c", 0x300, 2, 2, {0xA, 0xB}, {0xC, 0xD}, false, "unconfirmed"},
};

Mem Fresh() {
    Mem m;
    for (const auto& d : kWithUnconfirmed)
        m.Put(d.offset, d.expected, d.check_size);
    return m;
}

void TestApplyRevert() {
    Mem m = Fresh();
    Table t(kDefs);
    Result r = t.Apply(m.base, m.Fn());
    CHECK(r.ok && t.Applied() && r.applied == 2 && r.skipped == 0, "apply: %s", r.text.c_str());
    CHECK(m.Is(0x100, kDefs[0].repl, 4) && m.Is(0x200, kDefs[1].repl, 3), "written");
    CHECK(m.b[0x104] == 0x41 && m.b[0x105] == 0x42, "the checked tail is not written");
    CHECK(t.Apply(m.base, m.Fn()).ok, "second apply: no-op");
    r = t.Revert(m.base, m.Fn());
    CHECK(r.ok && r.applied == 2 && !t.Applied(), "revert: %s", r.text.c_str());
    CHECK(m.Is(0x100, kDefs[0].expected, 4) && m.Is(0x200, kDefs[1].expected, 3), "back");
    CHECK(t.Revert(m.base, m.Fn()).ok, "revert twice: no-op");

    // an unconfirmed patch refuses the whole table (nothing written), unless allowed
    Table unc(kWithUnconfirmed);
    const std::vector<uint8_t> before = m.b;
    r = unc.Apply(m.base, m.Fn());
    CHECK(!r.ok && !unc.Applied() && r.skipped == 1 && m.b == before, "unconfirmed refuses: %s", r.text.c_str());
    CHECK(r.text.find("unconfirmed") != std::string::npos, "%s", r.text.c_str());
    Table all(kWithUnconfirmed, true);
    r = all.Apply(m.base, m.Fn());
    CHECK(r.ok && r.applied == 3 && m.Is(0x300, kWithUnconfirmed[2].repl, 2), "unconfirmed allowed: %s",
          r.text.c_str());
    all.Revert(m.base, m.Fn());
    CHECK(m.Is(0x300, kWithUnconfirmed[2].expected, 2), "reverted");
}

void TestRefuse() {
    Mem m = Fresh();
    const uint8_t other[] = {1, 2, 0x77, 4};
    m.Put(0x100, other, 4); // patch a differs, b still fine
    Table t(kDefs);
    const std::vector<uint8_t> before = m.b;
    Result r = t.Apply(m.base, m.Fn());
    CHECK(!r.ok && !t.Applied(), "mismatch refuses");
    CHECK(m.b == before && m.writes == 0, "nothing written");
    CHECK(r.text.find("01 02 77 04 41 42") != std::string::npos &&
              r.text.find("expected 01 02 03 04 41 42") != std::string::npos,
          "names the bytes: %s", r.text.c_str());

    // the second patch mismatches: the first must not be written either
    Mem m2 = Fresh();
    const uint8_t o2[] = {5, 6, 0};
    m2.Put(0x200, o2, 3);
    Table t2(kDefs);
    CHECK(!t2.Apply(m2.base, m2.Fn()).ok && m2.writes == 0 && m2.Is(0x100, kDefs[0].expected, 4), "all or nothing");

    // only the checked tail differs (the written bytes look right): refused
    Mem mt = Fresh();
    mt.b[0x105] = 0x99;
    Table tt(kDefs);
    CHECK(!tt.Apply(mt.base, mt.Fn()).ok && mt.writes == 0, "tail mismatch refuses");

    // already applied (replacement reads back): counted as applied, not rewritten, and not reverted (not ours)
    Mem m3 = Fresh();
    m3.Put(0x100, kDefs[0].repl, 4);
    Table t3(kDefs);
    r = t3.Apply(m3.base, m3.Fn());
    CHECK(r.ok && r.applied == 2 && m3.writes == 1, "already there: %s", r.text.c_str());
    r = t3.Revert(m3.base, m3.Fn());
    CHECK(r.ok && r.applied == 1 && m3.Is(0x100, kDefs[0].repl, 4) && m3.Is(0x200, kDefs[1].expected, 3),
          "revert only what it wrote: %s", r.text.c_str());

    // a failed write takes back the ones done
    Mem m4 = Fresh();
    m4.fail_at = 1;
    Table t4(kDefs);
    r = t4.Apply(m4.base, m4.Fn());
    CHECK(!r.ok && !t4.Applied() && m4.Is(0x100, kDefs[0].expected, 4), "taken back: %s", r.text.c_str());

    // unreadable / no base
    Table t5(kDefs);
    CHECK(!t5.Apply(0, m.Fn()).ok, "no base");
    CHECK(!t5.Apply(m.base + 0x10000, m.Fn()).ok, "not readable");

    // revert where the code changed since: left alone, reported
    Mem m6 = Fresh();
    Table t6(kDefs);
    t6.Apply(m6.base, m6.Fn());
    const uint8_t changed[] = {0x42, 0x42, 0x42};
    m6.Put(0x200, changed, 3);
    r = t6.Revert(m6.base, m6.Fn());
    CHECK(!r.ok && r.applied == 1 && m6.Is(0x200, changed, 3) && m6.Is(0x100, kDefs[0].expected, 4),
          "partial revert: %s", r.text.c_str());
}

void TestGate() {
    Gate g;
    using A = Gate::Action;
    CHECK(g.Step(false, false) == A::None, "off");
    CHECK(g.Step(true, false) == A::Apply, "enter: apply");
    g.NoteRefused();
    CHECK(g.Step(true, false) == A::None, "refused: no retry in this battle");
    CHECK(g.Step(false, false) == A::None, "left");
    CHECK(g.Step(true, false) == A::Apply, "next battle: try again");
    CHECK(g.Step(true, true) == A::None, "applied: stay");
    CHECK(g.Step(false, true) == A::Revert, "left: revert");
}

void TestArm() {
    Mem m;
    const uint64_t sp = m.base + 0x10;
    const uint32_t old[] = {7, 1, 1, 0}; // the fake share pad: words at +0, +4, +8, +0xc
    const NativeAddr::WordWrite words[] = {{"x", 0x0, 1}, {"y", 0x4, 0}, {"z", 0x8, 0}, {"s", 0xc, 2}};
    for (int i = 0; i < 4; ++i)
        std::memcpy(m.b.data() + 0x10 + 4 * i, &old[i], 4);
    ArmWrites a(words);
    Result r = a.Arm(sp, m.Fn());
    CHECK(r.ok && a.Armed() && a.Base() == sp, "arm: %s", r.text.c_str());
    uint32_t v[4];
    std::memcpy(v, m.b.data() + 0x10, 16);
    CHECK(v[0] == 1 && v[1] == 0 && v[2] == 0 && v[3] == 2, "words written");
    // the game moved one word since: left as the game set it
    const uint32_t moved = 5;
    std::memcpy(m.b.data() + 0x14, &moved, 4);
    r = a.Disarm(sp, m.Fn());
    std::memcpy(v, m.b.data() + 0x10, 16);
    CHECK(!r.ok && r.applied == 3 && v[0] == 7 && v[1] == 5 && v[2] == 1 && v[3] == 0, "disarm: %s", r.text.c_str());
    CHECK(!a.Armed() && a.Disarm(sp, m.Fn()).ok, "disarm twice: no-op");
    // the share pad was replaced before the disarm: nothing written into the old memory
    ArmWrites g(words);
    CHECK(g.Arm(sp, m.Fn()).ok, "arm again");
    const std::vector<uint8_t> snap = m.b;
    r = g.Disarm(sp + 0x100, m.Fn());
    CHECK(r.ok && !g.Armed() && m.b == snap && r.text.find("gone") != std::string::npos, "stale share pad: %s",
          r.text.c_str());
    ArmWrites b(words);
    CHECK(!b.Arm(0, m.Fn()).ok && !b.Armed(), "no share pad: refused");
    CHECK(!b.Arm(m.base + 0x2000, m.Fn()).ok, "unreadable: refused");
    Mem f;
    f.fail_at = 2;
    ArmWrites c(words);
    const std::vector<uint8_t> before = f.b;
    CHECK(!c.Arm(f.base, f.Fn()).ok && f.b == before, "a failed write takes the arm back");

    // the shipped words: the PS3 arm with the PS4 offsets
    bool hs = false, act = false, req = false, sync = false;
    for (const auto& w : NativeAddr::kArmWrites) {
        hs |= w.offset == 0x7fc && w.value == 1;
        act |= w.offset == 0x7f0 && w.value == 0;
        req |= w.offset == 0x7f4 && w.value == 0;
        sync |= w.offset == 0x7ec && w.value == 2;
    }
    CHECK(hs && act && req && sync, "kArmWrites: handshake done, inactive, no start request, sync 2");
}

void TestTakeover() {
    const NativeAddr::WordWrite words[] = {{"x", 0x0, 1}, {"y", 0x4, 0}};
    // all or nothing: patches and words in one step
    Mem m = Fresh();
    const uint64_t sp = m.base + 0x800;
    Takeover t(kDefs, words);
    Result r = t.Arm(false, m.base, sp, m.Fn(), m.Fn());
    CHECK(!r.ok && !t.Any() && m.writes == 0, "no mode object: refused, nothing written");
    r = t.Arm(true, m.base, sp, m.Fn(), m.Fn());
    CHECK(r.ok && t.Armed(), "armed: %s", r.text.c_str());
    uint32_t w0 = 9;
    std::memcpy(&w0, m.b.data() + 0x800, 4);
    CHECK(w0 == 1 && m.Is(0x100, kDefs[0].repl, 4), "both parts there");
    r = t.Disarm(m.base, sp, m.Fn(), m.Fn());
    CHECK(r.ok && !t.Any() && m.Is(0x100, kDefs[0].expected, 4) && m.b[0x800] == 0xCC, "both parts back: %s",
          r.text.c_str());
    // the words fail (share pad not readable): the patches are taken back
    Mem m2 = Fresh();
    Takeover t2(kDefs, words);
    r = t2.Arm(true, m2.base, m2.base + 0x5000, m2.Fn(), m2.Fn());
    CHECK(!r.ok && !t2.Any() && m2.Is(0x100, kDefs[0].expected, 4) && m2.Is(0x200, kDefs[1].expected, 3),
          "half takeover taken back: %s", r.text.c_str());
    // an unconfirmed patch: the words are never written
    Mem m3 = Fresh();
    Takeover t3(kWithUnconfirmed, words);
    const std::vector<uint8_t> before = m3.b;
    CHECK(!t3.Arm(true, m3.base, m3.base + 0x800, m3.Fn(), m3.Fn()).ok && m3.b == before, "unconfirmed: nothing");
}

void TestShippedTable() {
    for (const auto& d : NativeAddr::kPatches) {
        CHECK(d.size > 0 && d.size <= 8 && d.check_size >= 16, "%s: sizes", d.name);
        CHECK(std::memcmp(d.expected, d.repl, d.size) != 0, "%s: replacement differs", d.name);
    }
    // the pad take: returns 1 at once (mov eax,1; ret) over 16 bytes read from the v1.02 eboot
    const auto& p = NativeAddr::kPatches[0];
    const uint8_t prologue[] = {0x55, 0x48, 0x89, 0xe5, 0x53, 0x50, 0x48, 0x89,
                                0xfb, 0xe8, 0x02, 0x80, 0x02, 0x00, 0x48, 0x89};
    const uint8_t ret1[] = {0xb8, 0x01, 0x00, 0x00, 0x00, 0xc3};
    CHECK(p.offset % 8 == 0 && p.size <= 8, "one aligned 8-byte store");
    CHECK(p.offset == 0xab780 && p.size == 6 && p.check_size == 16 && std::memcmp(p.expected, prologue, 16) == 0 &&
              std::memcmp(p.repl, ret1, 6) == 0,
          "pad take entry");
    CHECK(Hex(ret1, 3) == "b8 01 00", "hex");
}

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    TestApplyRevert();
    TestRefuse();
    TestGate();
    TestArm();
    TestTakeover();
    TestShippedTable();
    return Check::Finish("native_patch_test");
}
