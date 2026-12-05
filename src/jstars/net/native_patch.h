// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// native_patch.h -- the hook point that neutralises the game's own online netcode in a native Online Battle
// (native_online.h): a table of guarded instruction patches (native_addresses.h kPatches). Modelled on the owner's
// earlier project (jsp_net_native_fight: guarded patches whose original words are checked first and refused on any
// mismatch, active only while the session owns the fight), ported to byte patches of the PS4 eboot.
//   - Applied only with JSTARS_NETPLAY_NATIVE_ONLINE=1 and only in the online battle scene (Gate), reverted when the
//     scene is left or the setting is off.
//   - All or nothing: every patch's expected bytes are read and checked before anything is written; one mismatch
//     refuses the whole table (logged with what was found). A patch already showing its replacement counts as
//     applied (a scene re-entry after a crash-free restart of the gate). A write that fails reverts the ones done.
//   - Unconfirmed patches (not yet proven at run time by the address lane) are skipped unless allowed (testing:
//     JSTARS_NETPLAY_NATIVE_UNCONFIRMED=1).
//   - Revert writes the expected bytes back only where the replacement still reads back.
// Pure, host-tested (tests/native_patch_test.cpp); the glue's code write unprotects the page and flushes the
// instruction cache, at a frame boundary on the main thread (the only thread that runs the patched functions).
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
    int skipped = 0;  // unconfirmed and not allowed
    std::string text; // one log line
};

class Table {
public:
    explicit Table(std::span<const NativeAddr::PatchDef> defs, bool allow_unconfirmed = false);
    /// All or nothing at eboot base `base`.
    Result Apply(uint64_t base, const CodeAccess& code);
    /// Back to the expected bytes (where the replacement still reads back).
    Result Revert(uint64_t base, const CodeAccess& code);
    bool Applied() const {
        return applied_;
    }

private:
    std::vector<NativeAddr::PatchDef> defs_;
    bool allow_unconfirmed_ = false;
    bool applied_ = false;
    std::vector<size_t> live_; // indices of the patches written by the last Apply
};

/// The arm's guest data words (native_addresses.h kArmWrites, offsets from the share pad SP): every old value is read
/// before anything is written (an unreadable word refuses the arm); Disarm writes the old values back where the armed
/// value still reads back (the PS3 disarm restored its two words the same way, while the same share pad existed).
class ArmWrites {
public:
    explicit ArmWrites(std::span<const NativeAddr::WordWrite> words);
    Result Arm(uint64_t sp, const CodeAccess& mem);
    Result Disarm(const CodeAccess& mem);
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

/// When to apply / revert: per first-run boundary.
class Gate {
public:
    enum class Action : uint8_t { None, Apply, Revert };
    /// `want` = setting on and in the online battle scene; `applied` = the table's state. A refused apply is not retried
    /// until `want` drops once (one refusal line per battle, not one per frame).
    Action Step(bool want, bool applied);
    void NoteRefused() {
        refused_ = true;
    }

private:
    bool refused_ = false;
};

std::string Hex(const uint8_t* p, size_t n);

} // namespace JStars::Net::NativePatch
