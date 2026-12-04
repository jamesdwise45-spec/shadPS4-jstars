// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// cpu_math_det_sweep.h -- finds reciprocal-estimate sites (RCPPS / RSQRTPS and VEX forms) that a function's
// control-flow decode did not reach, and accepts only those that are provably code. The decode misses code that is
// reached only through a switch table it cannot bound; such code is exactly what this accepts:
//   1. Linear sweep from the function start (an .eh_frame / known function start) up to the first rip-relative LEA
//      target inside the function, where this toolchain puts its switch tables; a byte that does not decode ends it.
//      Collects candidates (reciprocal, not a known instruction, not overlapping one), LEA targets and red-zone use.
//   2. Seeds: the entries of each table at a LEA target (int32 offsets relative to the table, as this toolchain emits;
//      read until an entry leaves the function).
//   3. Control-flow decode from those seeds, inside the swept range.
// A candidate is accepted only if step 3 reaches it as an instruction start. Bytes that only decode as a reciprocal
// by accident (constants, tables reached another way) are rejected and stay untouched.
//
// Standard library only (host-testable): the caller supplies the decoder and the memory reader.
#pragma once

#include <algorithm>
#include <cstdint>
#include <set>
#include <vector>

namespace Core::CpuMathDet {

struct SweepInsn {
    enum class Kind : std::uint8_t { Other, CondBranch, Jump, IndirectJump, Return, Stop };
    std::uint32_t length = 0;          // 0: does not decode
    Kind kind = Kind::Other;
    std::uintptr_t target = 0;         // relative branch target (CondBranch / Jump), 0 if none
    std::uintptr_t rip_lea_target = 0; // LEA reg, [rip + x]: the address, else 0
    bool reciprocal = false;
    bool red_zone = false;             // addresses memory below rsp (or in a way the model cannot bound)
};

struct SweepSite {
    std::uintptr_t address = 0;
    std::uint32_t length = 0;
    bool accepted = false; // reached from a switch-table entry
};

struct SweepResult {
    std::uintptr_t data_start = 0; // end of the swept range
    bool red_zone = false;         // some swept instruction uses the red zone
    std::vector<SweepSite> sites;  // candidates, in address order
    std::size_t seeds = 0;         // switch-table entries used as starts
};

/// decode(addr, limit) -> SweepInsn; read_s32(addr, &value) -> bool; known(addr) -> true if the control-flow decode
/// has an instruction starting at addr; overlaps(addr, len) -> true if [addr, addr+len) cuts into one it has.
template <class Decode, class ReadS32, class Known, class Overlaps>
SweepResult SweepMissedReciprocals(std::uintptr_t start, std::uintptr_t end, Decode&& decode, ReadS32&& read_s32,
                                   Known&& known, Overlaps&& overlaps, std::size_t max_table_entries = 1024) {
    SweepResult r;
    r.data_start = end;
    std::vector<std::uintptr_t> tables;
    std::vector<SweepSite> candidates;
    for (std::uintptr_t a = start; a < r.data_start;) {
        const SweepInsn in = decode(a, r.data_start);
        if (in.length == 0) {
            break;
        }
        r.red_zone |= in.red_zone;
        if (in.rip_lea_target > a && in.rip_lea_target < end) {
            tables.push_back(in.rip_lea_target);
            r.data_start = std::min(r.data_start, in.rip_lea_target);
        }
        if (in.reciprocal && !known(a) && !overlaps(a, in.length)) {
            candidates.push_back({a, in.length, false});
        }
        a += in.length;
    }
    // Switch-table entries -> block starts inside the swept range.
    std::vector<std::uintptr_t> work;
    for (const std::uintptr_t t : tables) {
        for (std::size_t i = 0; i < max_table_entries; ++i) {
            const std::uintptr_t at = t + i * 4;
            std::int32_t v = 0;
            if (at + 4 > end || !read_s32(at, &v)) {
                break;
            }
            const std::uintptr_t target = t + static_cast<std::intptr_t>(v);
            if (target < start || target >= r.data_start) {
                break;
            }
            work.push_back(target);
            ++r.seeds;
        }
    }
    std::set<std::uintptr_t> reached;
    while (!work.empty()) {
        std::uintptr_t a = work.back();
        work.pop_back();
        while (a >= start && a < r.data_start && !reached.contains(a)) {
            const SweepInsn in = decode(a, r.data_start);
            if (in.length == 0) {
                break;
            }
            reached.insert(a);
            if (in.kind == SweepInsn::Kind::CondBranch) {
                if (in.target != 0) {
                    work.push_back(in.target);
                }
            } else if (in.kind == SweepInsn::Kind::Jump) {
                if (in.target != 0) {
                    work.push_back(in.target);
                }
                break;
            } else if (in.kind != SweepInsn::Kind::Other) {
                break; // return, indirect jump, trap
            }
            a += in.length;
        }
    }
    for (auto& c : candidates) {
        if (c.address + c.length > r.data_start) {
            continue; // past a table found later in the sweep: dropped, not a candidate
        }
        c.accepted = reached.contains(c.address);
        r.sites.push_back(c);
    }
    return r;
}

} // namespace Core::CpuMathDet
