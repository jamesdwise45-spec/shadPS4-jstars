// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include "jstars/snapshot/boundary.h"

#if !(defined(__x86_64__) || defined(_M_X64)) || !defined(__clang__) && !defined(__GNUC__)
#error "boundary thunk needs x86-64 and GNU-style top-level asm (clang / clang-cl / gcc)"
#endif

#define JSTARS_SYSV __attribute__((sysv_abi))

namespace JStars::Snapshot {

namespace {
std::atomic<BoundaryHook> g_hook{nullptr};
std::atomic<void*> g_hook_user{nullptr};
std::atomic<void*> g_passthrough[kBoundaryEntries]{};
std::atomic<u32> g_kind[kBoundaryEntries]{};
using SysvFn6 = u64(JSTARS_SYSV*)(u64, u64, u64, u64, u64, u64);
} // namespace

void SetBoundaryHook(BoundaryHook hook, void* user) {
    g_hook_user.store(user, std::memory_order_release);
    g_hook.store(hook, std::memory_order_release);
}

void SetBoundaryPassthrough(void* sysv_fn) {
    SetBoundaryPassthrough(0, sysv_fn, BoundaryKind::PadRead);
}

bool SetBoundaryPassthrough(u32 entry, void* sysv_fn, BoundaryKind kind) {
    if (entry >= kBoundaryEntries) {
        return false;
    }
    g_kind[entry].store(static_cast<u32>(kind), std::memory_order_release);
    g_passthrough[entry].store(sysv_fn, std::memory_order_release);
    return true;
}

void* BoundaryThunk(u32 entry) {
    switch (entry) {
    case 0:
        return reinterpret_cast<void*>(&jstars_snapshot_boundary_thunk);
    case 1:
        return reinterpret_cast<void*>(&jstars_snapshot_boundary_thunk_1);
    case 2:
        return reinterpret_cast<void*>(&jstars_snapshot_boundary_thunk_2);
    case 3:
        return reinterpret_cast<void*>(&jstars_snapshot_boundary_thunk_3);
    default:
        return nullptr;
    }
}
static_assert(kBoundaryEntries == 4, "add the new entries to BoundaryThunk and the assembly");

void* BoundaryPassthrough(u32 entry) {
    return entry < kBoundaryEntries ? g_passthrough[entry].load(std::memory_order_acquire)
                                    : nullptr;
}

u64 CallBoundaryPassthrough(const BoundaryFrame* f) {
    void* fn = BoundaryPassthrough(f->entry);
    return fn ? CallWithFrameArgs(fn, f) : 0;
}

Status RequestResume(BoundaryFrame* frame, const BoundaryContext* ctx) {
    if (!ctx) {
        return Status::NoContext;
    }
    if (ctx->rsp != frame->ctx.rsp) {
        return Status::StackMismatch;
    }
    frame->resume = ctx;
    return Status::Ok;
}

u64 CallWithFrameArgs(void* sysv_fn, const BoundaryFrame* f) {
    return reinterpret_cast<SysvFn6>(sysv_fn)(f->args[0], f->args[1], f->args[2], f->args[3],
                                              f->args[4], f->args[5]);
}

FpControl ReadFpControl() {
    FpControl fp{};
    __asm__ volatile("stmxcsr %0" : "=m"(fp.mxcsr));
    __asm__ volatile("fnstcw %0" : "=m"(fp.fcw));
    return fp;
}

Status FpControlGuard::Compare(u32 mxcsr, u16 fcw) {
    if ((mxcsr & kMxcsrControlMask) == want_mxcsr && (fcw & kFcwControlMask) == want_fcw) {
        return Status::Ok;
    }
    ++mismatches;
    last_bad = FpControl{mxcsr, fcw};
    return Status::FpControlMismatch;
}

Status FpControlGuard::Check(const BoundaryContext& ctx) {
    if (!armed) {
        ExpectFrom(ctx);
        return Status::Ok;
    }
    return Compare(ctx.mxcsr, ctx.fcw);
}

Status FpControlGuard::CheckCurrent() {
    const FpControl fp = ReadFpControl();
    if (!armed) {
        Expect(fp.mxcsr, fp.fcw);
        return Status::Ok;
    }
    return Compare(fp.mxcsr, fp.fcw);
}

} // namespace JStars::Snapshot

extern "C" JSTARS_SYSV void jstars_snapshot_boundary_dispatch(JStars::Snapshot::BoundaryFrame* f) {
    using namespace JStars::Snapshot;
    f->kind = f->entry < kBoundaryEntries
                  ? static_cast<BoundaryKind>(g_kind[f->entry].load(std::memory_order_acquire))
                  : BoundaryKind::PadRead;
    const BoundaryHook hook = g_hook.load(std::memory_order_acquire);
    if (hook) {
        hook(f, g_hook_user.load(std::memory_order_acquire));
        // Re-check the hook's resume request (it may have written frame->resume directly).
        if (f->resume && f->resume->rsp != f->ctx.rsp) {
            f->resume = nullptr;
        }
        return;
    }
    f->result = CallBoundaryPassthrough(f);
}

// Frame layout: see BoundaryFrame. 152 bytes keep rsp 16-byte aligned at the dispatcher call
// (rsp = 8 mod 16 at entry).
// Each entry loads its index into r11d (caller-saved scratch, never an argument register in
// SysV) and jumps to the shared capture path; the entries push nothing, so rsp at the capture is
// still the guest's rsp at the call and the frame is identical for every entry.
// clang-cl assembles module-level asm in Intel syntax by default: switch explicitly.
__asm__(R"(
    .att_syntax prefix
    .text
    .globl jstars_snapshot_boundary_thunk
    .globl jstars_snapshot_boundary_thunk_1
    .globl jstars_snapshot_boundary_thunk_2
    .globl jstars_snapshot_boundary_thunk_3
    .p2align 4
jstars_snapshot_boundary_thunk:
    movl    $0, %r11d
    jmp     jstars_snapshot_boundary_common
    .p2align 4
jstars_snapshot_boundary_thunk_1:
    movl    $1, %r11d
    jmp     jstars_snapshot_boundary_common
    .p2align 4
jstars_snapshot_boundary_thunk_2:
    movl    $2, %r11d
    jmp     jstars_snapshot_boundary_common
    .p2align 4
jstars_snapshot_boundary_thunk_3:
    movl    $3, %r11d
    jmp     jstars_snapshot_boundary_common
    .p2align 4
jstars_snapshot_boundary_common:
    subq    $152, %rsp
    movq    %rbx, 0(%rsp)
    movq    %rbp, 8(%rsp)
    movq    %r12, 16(%rsp)
    movq    %r13, 24(%rsp)
    movq    %r14, 32(%rsp)
    movq    %r15, 40(%rsp)
    leaq    152(%rsp), %rax
    movq    %rax, 48(%rsp)
    movq    152(%rsp), %rax
    movq    %rax, 56(%rsp)
    stmxcsr 64(%rsp)
    fnstcw  68(%rsp)
    movw    $0, 70(%rsp)
    movq    %rdi, 72(%rsp)
    movq    %rsi, 80(%rsp)
    movq    %rdx, 88(%rsp)
    movq    %rcx, 96(%rsp)
    movq    %r8, 104(%rsp)
    movq    %r9, 112(%rsp)
    movq    $0, 120(%rsp)
    movq    $0, 128(%rsp)
    movl    %r11d, 136(%rsp)
    movl    $0, 140(%rsp)
    movq    %rsp, %rdi
    callq   jstars_snapshot_boundary_dispatch
    movq    128(%rsp), %r11
    movq    120(%rsp), %rax
    testq   %r11, %r11
    jnz     1f
    addq    $152, %rsp
    retq
1:
    movq    0(%r11), %rbx
    movq    8(%r11), %rbp
    movq    16(%r11), %r12
    movq    24(%r11), %r13
    movq    32(%r11), %r14
    movq    40(%r11), %r15
    ldmxcsr 64(%r11)
    fldcw   68(%r11)
    movq    56(%r11), %rcx
    movq    48(%r11), %rsp
    movq    %rcx, (%rsp)
    retq
)");
