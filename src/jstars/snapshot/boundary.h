// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include "jstars/snapshot/snapshot_types.h"

// Boundary CPU state of the main gameplay thread: setjmp/longjmp at a guest SysV call site.
//
// The pad-read imports are registered as boundary thunk entries instead of the HLE functions
// (BoundaryThunk(i); entry 0 is also exported as jstars_snapshot_boundary_thunk). Each entry has
// its own passthrough and kind (the import's signature) and shares one capture path and one hook;
// the frame says which entry was called. On every call the thunk:
//   1. stores the caller's callee-saved registers (rbx, rbp, r12-r15), its rsp at entry (which
//      points at the return address), the return address, MXCSR and the x87 control word into a
//      BoundaryFrame on the stack, plus the six SysV argument registers;
//   2. calls the boundary hook with that frame (the hook calls the real HLE function with
//      frame->args and stores its return value in frame->result);
//   3. if the hook asked for a resume (frame->resume != nullptr), loads that saved context
//      (callee-saved registers, MXCSR, x87 CW, rsp), writes the saved return address at rsp and
//      returns there with rax = frame->result; otherwise returns normally.
// The guest therefore continues "from the pad read of frame F" with F's registers. Everything the
// guest keeps in memory (including its stack above rsp) comes back from the memory snapshot; the
// host frames below rsp are never snapshotted. Resume is only allowed at the same rsp as the
// current call (same site, same depth), so restoring the guest stack never overwrites live host
// frames.
namespace JStars::Snapshot {

struct BoundaryContext {
    u64 rbx, rbp, r12, r13, r14, r15; // +0
    u64 rsp;                          // +48: rsp at thunk entry (points at the return address)
    u64 rip;                          // +56: return address
    u32 mxcsr;                        // +64
    u16 fcw;                          // +68
    u16 pad;                          // +70
};
static_assert(sizeof(BoundaryContext) == 72);

/// The signature of the import an entry stands for (how the hook reads args and result).
enum class BoundaryKind : u32 {
    PadRead = 0,      // int f(s32 handle, OrbisPadData* data, s32 num): samples written or < 0
    PadReadState = 1, // int f(s32 handle, OrbisPadData* data): one sample, ORBIS_OK or < 0
};

/// Number of thunk entries (independent imports that can go through the thunk).
inline constexpr u32 kBoundaryEntries = 4;

struct BoundaryFrame {
    BoundaryContext ctx;             // +0
    u64 args[6];                     // +72: rdi rsi rdx rcx r8 r9
    u64 result;                      // +120: returned in rax
    const BoundaryContext* resume;   // +128: non-null = resume there instead of returning
    u32 entry;                       // +136: thunk entry that was called (written by the thunk)
    BoundaryKind kind;               // +140: that entry's kind (written before the hook runs)
};
static_assert(sizeof(BoundaryFrame) == 144);
static_assert(offsetof(BoundaryFrame, args) == 72);
static_assert(offsetof(BoundaryFrame, result) == 120);
static_assert(offsetof(BoundaryFrame, resume) == 128);
static_assert(offsetof(BoundaryFrame, entry) == 136);
static_assert(offsetof(BoundaryFrame, kind) == 140);

/// Pad buffer of a pad-kind frame (args[1] for both kinds).
inline u64 BoundaryPadData(const BoundaryFrame* f) {
    return f->args[1];
}
/// Samples the guest asked for: num for PadRead, 1 for PadReadState.
inline std::int32_t BoundaryPadRequested(const BoundaryFrame* f) {
    return f->kind == BoundaryKind::PadReadState ? 1 : static_cast<std::int32_t>(f->args[2]);
}
/// Samples the call wrote (from frame->result): PadRead returns the count, PadReadState
/// returns ORBIS_OK (one sample) or a negative error (none).
inline std::int32_t BoundaryPadSamples(const BoundaryFrame* f) {
    const std::int32_t r = static_cast<std::int32_t>(f->result);
    if (f->kind == BoundaryKind::PadReadState) {
        return r >= 0 ? 1 : 0;
    }
    return r > 0 ? r : 0;
}

/// The hook: runs the real function (frame->args), sets frame->result, may call RequestResume.
using BoundaryHook = void (*)(BoundaryFrame* frame, void* user);

/// Installs the hook called by the thunk for every entry (nullptr = each entry only forwards to
/// its passthrough).
void SetBoundaryHook(BoundaryHook hook, void* user);
/// Entry 0's SysV function (kind PadRead), called with the original arguments when no hook is
/// installed. Same as SetBoundaryPassthrough(0, sysv_fn, BoundaryKind::PadRead).
void SetBoundaryPassthrough(void* sysv_fn);
/// Sets an entry's real SysV function and kind. Returns false for entry >= kBoundaryEntries.
bool SetBoundaryPassthrough(u32 entry, void* sysv_fn, BoundaryKind kind);
/// Address to register as the guest import for an entry (nullptr when out of range).
void* BoundaryThunk(u32 entry);
/// An entry's passthrough (nullptr when unset or out of range).
void* BoundaryPassthrough(u32 entry);
/// Calls the passthrough of the entry the frame came from with the frame's arguments (0 when
/// unset). Hooks use this to run the real function.
u64 CallBoundaryPassthrough(const BoundaryFrame* frame);

/// Asks the thunk to resume at `ctx` instead of returning. Refused with StackMismatch unless
/// ctx->rsp equals this call's entry rsp. `ctx` is read by the thunk after the hook returns:
/// keep it in persistent storage (the session ring), never on the hook's stack.
Status RequestResume(BoundaryFrame* frame, const BoundaryContext* ctx);

/// Calls a SysV function pointer with the frame's six argument registers (helper for hooks).
u64 CallWithFrameArgs(void* sysv_fn, const BoundaryFrame* frame);

/// Floating-point control state of the calling thread.
struct FpControl {
    u32 mxcsr;
    u16 fcw;
};
FpControl ReadFpControl();

/// Asserts that MXCSR and the x87 control word stay at the session's values at every boundary
/// capture and after the HLE call returns (other host DLLs, drivers or HLE code can change
/// rounding / FTZ / DAZ / precision, which silently breaks determinism). Only control bits are
/// compared: the MXCSR exception flags (bits 0-5) are sticky status and change normally.
class FpControlGuard {
public:
    static constexpr u32 kMxcsrControlMask = 0xffc0;
    static constexpr u16 kFcwControlMask = 0x1f3f;

    /// Sets the expected values (session start, from the first boundary capture).
    void Expect(u32 mxcsr, u16 fcw) {
        want_mxcsr = mxcsr & kMxcsrControlMask;
        want_fcw = fcw & kFcwControlMask;
        armed = true;
    }
    void ExpectFrom(const BoundaryContext& ctx) {
        Expect(ctx.mxcsr, ctx.fcw);
    }
    /// Checks a captured boundary context. Unarmed: arms from it and returns Ok.
    Status Check(const BoundaryContext& ctx);
    /// Checks the calling thread's current state (after the HLE function returned).
    Status CheckCurrent();
    u64 Mismatches() const {
        return mismatches;
    }
    FpControl LastBad() const {
        return last_bad;
    }

private:
    Status Compare(u32 mxcsr, u16 fcw);
    u32 want_mxcsr = 0;
    u16 want_fcw = 0;
    bool armed = false;
    u64 mismatches = 0;
    FpControl last_bad{};
};

} // namespace JStars::Snapshot

/// The thunk entries (assembly, SysV ABI). Register these addresses as the guest imports
/// (BoundaryThunk(i) returns them). jstars_snapshot_boundary_thunk is entry 0.
extern "C" void jstars_snapshot_boundary_thunk();
extern "C" void jstars_snapshot_boundary_thunk_1();
extern "C" void jstars_snapshot_boundary_thunk_2();
extern "C" void jstars_snapshot_boundary_thunk_3();
