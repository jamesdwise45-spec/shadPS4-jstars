// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// native_patch.h -- the hook point that neutralises the game's own online netcode in a native Online Battle
// (native_online.h): a table of guarded instruction patches (native_addresses.h kPatches). Modelled on the owner's
// earlier project (jsp_net_native_fight: guarded patches whose original words are checked first and refused on any
// mismatch, active only while the session owns the fight), ported to byte patches of the PS4 eboot.
//   - Applied only with JSTARS_NETPLAY_NATIVE_ONLINE=1 and only in the online battle scene (Gate), reverted when the
//     scene is left or the setting is off.
//   - All or nothing: every patch's expected bytes (more than the write) are read and checked before anything is
//     written; one mismatch refuses the whole table (logged with what was found). A patch already showing its
//     replacement counts as applied. A write that fails reverts the ones done.
//   - An unconfirmed patch (not yet proven at run time by the address lane) refuses the takeover unless allowed
//     (testing: JSTARS_NETPLAY_NATIVE_UNCONFIRMED=1).
//   - Revert writes the expected bytes back only for the patches it wrote, where the replacement still reads back.
//   - Takeover: patches and share pad words as one step.
// Pure, host-tested (tests/native_patch_test.cpp). The glue's code write (glue/native_glue.cpp WriteCode) unprotects
// the page, stores the bytes as ONE aligned 8-byte interlocked store (a thread running into the entry sees either the
// old or the new instructions, never half), restores the protection and flushes the instruction cache. It runs at a
// frame boundary on the game's main thread (the pad read boundary), which is the thread that runs the battle mode's
// update (slot 4); guest threads are not parked for it.
#pragma once

#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <vector>

#include "jstars/net/native_addresses.h"

namespace JStars::Net::NativePatch {

struct CodeAccess {
    std::function<bool(uint64_t addr, void* dst, size_t n)> read;
    std::function<bool(uint64_t addr, const void* src, size_t n)> write; // code write (unprotect + flush)
};

struct Result {
    bool ok = false;
    int applied = 0;  // patches written (or found already applied) / reverted
    int skipped = 0;  // unconfirmed (refused unless allowed)
    std::string text; // one log line
};

class Table {
public:
    explicit Table(std::span<const NativeAddr::PatchDef> defs, bool allow_unconfirmed = false);
    /// All or nothing at eboot base `base`. An unconfirmed patch (not allowed) refuses the whole table.
    Result Apply(uint64_t base, const CodeAccess& code);
    /// Back to the expected bytes: only the patches this table wrote, and only where the replacement still reads back.
    Result Revert(uint64_t base, const CodeAccess& code);
    bool Applied() const {
        return applied_;
    }

private:
    std::vector<NativeAddr::PatchDef> defs_;
    bool allow_unconfirmed_ = false;
    bool applied_ = false;
    std::vector<size_t> written_; // patches written by the last Apply (the ones found already there are not ours)
};

/// The arm's guest data words (native_addresses.h kArmWrites, offsets from the share pad SP): every old value is read
/// before anything is written (an unreadable word refuses the arm); Disarm writes the old values back only when the
/// share pad re-resolved now is still the one armed (a freed / replaced share pad is never written) and only where the
/// armed value still reads back.
class ArmWrites {
public:
    explicit ArmWrites(std::span<const NativeAddr::WordWrite> words);
    Result Arm(uint64_t sp, const CodeAccess& mem);
    Result Disarm(uint64_t sp_now, const CodeAccess& mem);
    bool Armed() const {
        return armed_;
    }
    uint64_t Base() const {
        return sp_;
    }

private:
    std::vector<NativeAddr::WordWrite> words_;
    std::vector<uint32_t> old_;
    uint64_t sp_ = 0;
    bool armed_ = false;
};

/// The takeover as ONE all-or-nothing step: the patches, then the share pad words; a refused second step takes the
/// first back. Off: both back. Callers check the mode object (mode_ok) first: a stale object refuses the arm.
class Takeover {
public:
    Takeover(std::span<const NativeAddr::PatchDef> defs, std::span<const NativeAddr::WordWrite> words,
             bool allow_unconfirmed = false)
        : patches_(defs, allow_unconfirmed), words_(words) {}
    Result Arm(bool mode_ok, uint64_t eboot, uint64_t sp, const CodeAccess& code, const CodeAccess& data);
    Result Disarm(uint64_t eboot, uint64_t sp_now, const CodeAccess& code, const CodeAccess& data);
    bool Armed() const {
        return patches_.Applied() && words_.Armed();
    }
    bool Any() const {
        return patches_.Applied() || words_.Armed();
    }

private:
    Table patches_;
    ArmWrites words_;
};

/// When to apply / revert: per first-run boundary.
class Gate {
public:
    enum class Action : uint8_t { None, Apply, Revert };
    /// `want` = setting on and in the online battle scene; `applied` = the takeover's state. A refused apply is not
    /// retried until `want` drops once (one refusal line per battle, not one per frame).
    Action Step(bool want, bool applied);
    void NoteRefused() {
        refused_ = true;
    }

private:
    bool refused_ = false;
};

std::string Hex(const uint8_t* p, size_t n);

} // namespace JStars::Net::NativePatch
