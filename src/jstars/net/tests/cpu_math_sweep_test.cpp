// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// cpu_math_sweep_test.cpp -- core/cpu_math_det_sweep.h on a synthetic function: a reciprocal estimate reached only
// through a switch table is accepted; bytes that merely decode as one (after a return, never branched to) are
// rejected; anything past the table is dropped; known and overlapping instructions are skipped; red-zone use is seen.

#include <cstdio>
#include <cstring>
#include <map>

#include "core/cpu_math_det_sweep.h"
#include "jstars/netcore/tests/check.h"

namespace Det = Core::CpuMathDet;
using K = Det::SweepInsn::Kind;

struct Fake {
    std::map<std::uintptr_t, Det::SweepInsn> code;
    std::map<std::uintptr_t, std::int32_t> words;
    void Op(std::uintptr_t a, std::uint32_t len, K k = K::Other, std::uintptr_t target = 0) {
        Det::SweepInsn i;
        i.length = len;
        i.kind = k;
        i.target = target;
        code[a] = i;
    }
    void Recip(std::uintptr_t a) {
        Op(a, 4);
        code[a].reciprocal = true;
    }
    void Lea(std::uintptr_t a, std::uintptr_t table) {
        Op(a, 7);
        code[a].rip_lea_target = table;
    }
    Det::SweepResult Run(std::uintptr_t start, std::uintptr_t end, std::map<std::uintptr_t, std::uint32_t> known = {}) {
        return Det::SweepMissedReciprocals(
            start, end,
            [&](std::uintptr_t a, std::uintptr_t limit) {
                auto it = code.find(a);
                Det::SweepInsn none;
                if (it == code.end() || a + it->second.length > limit)
                    return none;
                return it->second;
            },
            [&](std::uintptr_t a, std::int32_t* v) {
                auto it = words.find(a);
                if (it == words.end())
                    return false;
                *v = it->second;
                return true;
            },
            [&](std::uintptr_t a) { return known.contains(a); },
            [&](std::uintptr_t a, std::uint32_t len) {
                for (const auto& [k, l] : known)
                    if (k != a && k < a + len && a < k + l)
                        return true;
                return false;
            });
    }
};

static const Det::SweepSite* Find(const Det::SweepResult& r, std::uintptr_t a) {
    for (const auto& s : r.sites)
        if (s.address == a)
            return &s;
    return nullptr;
}

int main() {
    // Function 0x100..0x240:
    //   0x100 cmp / ja 0x1a0 / lea rcx,[rip->0x200] / movsxd / add / jmp rcx      (switch dispatch)
    //   0x120 case 0:  op, jmp 0x1a0
    //   0x130 case 1:  vrsqrtps (missed by the decode), op, jcc 0x150, ret
    //   0x150          vrcpps (reached by the jcc), ret
    //   0x160 bytes that decode as vrsqrtps, never branched to, then ret
    //   0x1a0 known tail: vrsqrtps (known), ret
    //   0x200 table: two entries -> 0x120, 0x130, then an entry that leaves the function
    //   0x220 bytes that decode as vrcpps after the table
    Fake f;
    f.Op(0x100, 3);
    f.Op(0x103, 6, K::CondBranch, 0x1a0);
    f.Lea(0x109, 0x200);
    f.Op(0x110, 4);
    f.Op(0x114, 3);
    f.Op(0x117, 2, K::IndirectJump);
    for (std::uintptr_t a = 0x119; a < 0x120; ++a)
        f.Op(a, 1); // nop padding
    f.Op(0x120, 4);
    f.Op(0x124, 5, K::Jump, 0x1a0);
    for (std::uintptr_t a = 0x129; a < 0x130; ++a)
        f.Op(a, 1);
    f.Recip(0x130);
    f.Op(0x134, 4);
    f.Op(0x138, 6, K::CondBranch, 0x150);
    f.Op(0x13e, 1, K::Return);
    for (std::uintptr_t a = 0x13f; a < 0x150; ++a)
        f.Op(a, 1);
    f.Recip(0x150);
    f.Op(0x154, 1, K::Return);
    for (std::uintptr_t a = 0x155; a < 0x160; ++a)
        f.Op(a, 1);
    f.Recip(0x160);
    f.Op(0x164, 1, K::Return);
    for (std::uintptr_t a = 0x165; a < 0x1a0; ++a)
        f.Op(a, 1);
    f.Recip(0x1a0);
    f.Op(0x1a4, 1, K::Return);
    for (std::uintptr_t a = 0x1a5; a < 0x200; ++a)
        f.Op(a, 1);
    f.words[0x200] = 0x120 - 0x200;
    f.words[0x204] = 0x130 - 0x200;
    f.words[0x208] = 0x7000; // leaves the function: end of table
    f.Recip(0x220);
    // What the control-flow decode found: dispatch and the known tail.
    std::map<std::uintptr_t, std::uint32_t> known = {{0x100, 3}, {0x103, 6}, {0x109, 7}, {0x110, 4},
                                                     {0x114, 3}, {0x117, 2}, {0x1a0, 4}, {0x1a4, 1}};
    auto r = f.Run(0x100, 0x240, known);
    CHECK(r.data_start == 0x200, "sweep stops at the table (%#zx)", size_t(r.data_start));
    CHECK(r.seeds == 2, "two table entries used (%zu)", r.seeds);
    const auto* a = Find(r, 0x130);
    const auto* b = Find(r, 0x150);
    const auto* c = Find(r, 0x160);
    CHECK(a && a->accepted, "case reached through the table: accepted");
    CHECK(b && b->accepted, "block reached by a branch from a case: accepted");
    CHECK(c && !c->accepted, "look-alike bytes never reached: rejected");
    CHECK(!Find(r, 0x1a0), "known instruction is not a candidate");
    CHECK(!Find(r, 0x220), "bytes past the table are not candidates");
    CHECK(r.sites.size() == 3 && !r.red_zone, "three candidates, no red zone (%zu)", r.sites.size());

    // A candidate overlapping a known instruction is skipped.
    auto known2 = known;
    known2[0x15e] = 4; // covers 0x15e..0x161
    auto r2 = f.Run(0x100, 0x240, known2);
    CHECK(!Find(r2, 0x160), "overlapping candidate skipped");

    // Red-zone use anywhere in the swept range is reported.
    f.code[0x134].red_zone = true;
    CHECK(f.Run(0x100, 0x240, known).red_zone, "red zone seen");
    f.code[0x134].red_zone = false;

    // No table (no LEA): nothing is reached, every candidate is rejected.
    Fake g;
    g.Op(0x10, 3);
    g.Recip(0x13);
    g.Op(0x17, 1, K::Return);
    auto r3 = g.Run(0x10, 0x18);
    CHECK(r3.sites.size() == 1 && !r3.sites[0].accepted && r3.seeds == 0, "no switch table: rejected");

    // A decode failure ends the sweep.
    Fake h;
    h.Op(0x10, 3);
    h.Recip(0x20); // 0x13..0x1f does not decode
    auto r4 = h.Run(0x10, 0x30);
    CHECK(r4.sites.empty(), "sweep ends at bytes that do not decode");

    return Check::Finish("cpu_math_sweep_test");
}
