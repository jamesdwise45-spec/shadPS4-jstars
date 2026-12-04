// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// Host test of the boundary thunk: a SysV "guest" loop (assembly) keeps its state in callee-saved
// registers, on its stack and in MXCSR / x87 CW, and calls the thunk at one site. The hook saves
// the context at state 3, then at state 6 restores the "guest memory" (state word + the stack
// words above the entry rsp) and asks the thunk to resume at state 3's context. The guest must
// continue from state 3 with every register, the stack marker, MXCSR and the x87 CW as they were,
// and receive the hook's return value. A resume at another rsp must be refused. The FP guard must
// flag a changed rounding mode. The same run goes through every thunk entry (each with its own
// kind): the frame must name the entry and kind, and the capture / resume must be identical. With
// no hook each entry forwards to its own passthrough; the pad helpers read both kinds right.

#include <cstddef>
#include <cstring>
#include <vector>
#include "jstars/snapshot/boundary.h"
#include "jstars/snapshot/tests/check.h"

using namespace JStars::Snapshot;

namespace {

struct Obs {
    u64 rbx, rbp, r12, r13, r14, marker, result; // +0..+48
    u32 mxcsr;                                   // +56
    u16 fcw;                                     // +60
    u16 pad;
    u64 r15; // +64
};
static_assert(sizeof(Obs) == 72);

struct GuestCtx {
    u64 state;   // +0
    u32 tmp32;   // +8
    u16 tmp16;   // +12
    u16 pad;
    u64 nobs;    // +16
    Obs obs[64]; // +24
    void* thunk; // +4632: the thunk entry the guest calls
};
static_assert(offsetof(GuestCtx, thunk) == 4632);

} // namespace

extern "C" __attribute__((sysv_abi)) void test_guest_loop(GuestCtx* ctx);

// The guest: derives every register from `state`, sets rounding modes from it, pushes a marker,
// calls the thunk, then records what it sees after the call. Stops when the call returns 0.
__asm__(R"(
    .att_syntax prefix
    .text
    .globl test_guest_loop
    .p2align 4
test_guest_loop:
    pushq   %rbx
    pushq   %rbp
    pushq   %r12
    pushq   %r13
    pushq   %r14
    pushq   %r15
    movq    %rdi, %r15
2:
    movq    0(%r15), %rbx
    leaq    1(%rbx), %rbp
    leaq    2(%rbx), %r12
    leaq    (%rbx,%rbx,2), %r13
    movq    %rbx, %r14
    xorq    $0x5a5a, %r14
    movq    %rbx, %rax
    andq    $3, %rax
    shlq    $13, %rax
    orq     $0x1f80, %rax
    movl    %eax, 8(%r15)
    ldmxcsr 8(%r15)
    movq    %rbx, %rax
    shrq    $2, %rax
    andq    $3, %rax
    shlq    $10, %rax
    orq     $0x037f, %rax
    movw    %ax, 12(%r15)
    fldcw   12(%r15)
    imulq   $7, %rbx, %rax
    pushq   %rax
    movq    %r15, %rdi
    callq   *4632(%r15)
    popq    %rcx
    movq    16(%r15), %rdx
    imulq   $72, %rdx, %rdx
    leaq    24(%r15,%rdx), %rdx
    movq    %rbx, 0(%rdx)
    movq    %rbp, 8(%rdx)
    movq    %r12, 16(%rdx)
    movq    %r13, 24(%rdx)
    movq    %r14, 32(%rdx)
    movq    %rcx, 40(%rdx)
    movq    %rax, 48(%rdx)
    stmxcsr 56(%rdx)
    fnstcw  60(%rdx)
    movq    %r15, 64(%rdx)
    incq    16(%r15)
    testq   %rax, %rax
    jz      3f
    leaq    1(%rbx), %rcx
    movq    %rcx, 0(%r15)
    jmp     2b
3:
    movl    $0x1f80, 8(%r15)
    ldmxcsr 8(%r15)
    movw    $0x027f, 12(%r15)
    fldcw   12(%r15)
    popq    %r15
    popq    %r14
    popq    %r13
    popq    %r12
    popq    %rbp
    popq    %rbx
    retq
)");

namespace {

struct HookState {
    BoundaryContext saved{};
    u64 saved_stack[4]{};
    u64 saved_state = 0;
    bool restored = false;
    Status refused = Status::Ok;
    BoundaryContext wrong{};
    int calls = 0;
    std::vector<u64> seen_states;
    FpControlGuard guard;
    Status guard_at_3 = Status::Ok;
    Status guard_at_4 = Status::Ok;
    u32 want_entry = 0;
    BoundaryKind want_kind = BoundaryKind::PadRead;
    int bad_entry = 0;
};

void Hook(BoundaryFrame* f, void* user) {
    HookState& h = *static_cast<HookState*>(user);
    GuestCtx* g = reinterpret_cast<GuestCtx*>(f->args[0]);
    ++h.calls;
    if (f->entry != h.want_entry || f->kind != h.want_kind) {
        ++h.bad_entry;
    }
    h.seen_states.push_back(g->state);
    f->result = 100 + g->state;
    if (g->state == 0) {
        h.guard.ExpectFrom(f->ctx); // round-to-nearest at state 0
    }
    if (g->state == 3 && !h.restored) {
        h.saved = f->ctx;
        std::memcpy(h.saved_stack, reinterpret_cast<const void*>(f->ctx.rsp), sizeof(h.saved_stack));
        h.saved_state = g->state;
        h.guard_at_3 = h.guard.Check(f->ctx); // state 3: MXCSR round toward zero -> mismatch
    }
    if (g->state == 4) {
        h.guard_at_4 = h.guard.Check(f->ctx); // state 4: round nearest, x87 RC=1 -> mismatch
    }
    if (g->state == 6 && !h.restored) {
        h.restored = true;
        // Scramble the FP control state: the resume must bring back the saved one.
        const u32 weird_mxcsr = 0x9fc0;
        const u16 weird_fcw = 0x0c7f;
        __asm__ volatile("ldmxcsr %0" ::"m"(weird_mxcsr));
        __asm__ volatile("fldcw %0" ::"m"(weird_fcw));
        // "Restore guest memory": the state word and the stack words above the entry rsp.
        g->state = h.saved_state;
        std::memcpy(reinterpret_cast<void*>(f->ctx.rsp), h.saved_stack, sizeof(h.saved_stack));
        CHECK(RequestResume(f, &h.saved) == Status::Ok);
        f->result = 200;
        return;
    }
    if (g->state == 8) {
        h.wrong = h.saved;
        h.wrong.rsp -= 16;
        h.refused = RequestResume(f, &h.wrong);
        CHECK(f->resume == nullptr);
        h.refused = h.refused == Status::StackMismatch ? h.refused : Status::Ok;
    }
    if (g->state >= 10) {
        f->result = 0;
    }
}

u64 PS4_PASSTHROUGH_CALLS = 0;
u64 g_passthrough_arg = 0;
extern "C" __attribute__((sysv_abi)) u64 Passthrough(u64 a, u64, u64, u64, u64, u64) {
    ++PS4_PASSTHROUGH_CALLS;
    g_passthrough_arg = a;
    return 0; // ends the guest loop
}

// Per-entry passthroughs: each counts its own calls.
u64 g_entry_calls[kBoundaryEntries]{};
u64 g_entry_arg[kBoundaryEntries]{};
template <u32 N>
__attribute__((sysv_abi)) u64 EntryPassthrough(u64 a, u64, u64, u64, u64, u64) {
    ++g_entry_calls[N];
    g_entry_arg[N] = a;
    return 0;
}
void* const kEntryPassthrough[kBoundaryEntries] = {
    reinterpret_cast<void*>(&EntryPassthrough<0>), reinterpret_cast<void*>(&EntryPassthrough<1>),
    reinterpret_cast<void*>(&EntryPassthrough<2>), reinterpret_cast<void*>(&EntryPassthrough<3>)};

// Hook that runs the entry's real function through CallBoundaryPassthrough.
int g_forward_calls = 0;
void ForwardHook(BoundaryFrame* f, void*) {
    ++g_forward_calls;
    f->result = CallBoundaryPassthrough(f);
}

// The save / resume run through one entry (see the file comment).
void RunResumeTest(u32 entry, BoundaryKind kind) {
    HookState h;
    h.want_entry = entry;
    h.want_kind = kind;
    GuestCtx g{};
    g.thunk = BoundaryThunk(entry);
    CHECK(g.thunk != nullptr);
    CHECK(SetBoundaryPassthrough(entry, nullptr, kind));
    SetBoundaryHook(&Hook, &h);
    const FpControl before = ReadFpControl();
    test_guest_loop(&g);
    const FpControl after = ReadFpControl();
    SetBoundaryHook(nullptr, nullptr);
    CHECK(h.bad_entry == 0);

    // Expected sequence of observed states: 0..5, then 3 (resumed, result 200), 4..10.
    const u64 expect[] = {0, 1, 2, 3, 4, 5, 3, 4, 5, 6, 7, 8, 9, 10};
    CHECK(g.nobs == sizeof(expect) / sizeof(expect[0]));
    for (u64 i = 0; i < g.nobs && i < 14; ++i) {
        const Obs& o = g.obs[i];
        const u64 s = expect[i];
        CHECK(o.rbx == s);
        CHECK(o.rbp == s + 1);
        CHECK(o.r12 == s + 2);
        CHECK(o.r13 == 3 * s);
        CHECK(o.r14 == (s ^ 0x5a5a));
        CHECK(o.marker == 7 * s);
        CHECK(o.r15 == reinterpret_cast<u64>(&g));
        CHECK((o.mxcsr & 0xffc0) == (0x1f80 | ((s & 3) << 13)));
        CHECK((o.fcw & 0x0f3f) == ((0x037f | (((s >> 2) & 3) << 10)) & 0x0f3f));
        const u64 want_result = i == 6 ? 200 : (s >= 10 ? 0 : 100 + s);
        CHECK(o.result == want_result);
    }
    CHECK(h.restored);
    CHECK(h.refused == Status::StackMismatch);
    CHECK(h.guard_at_3 == Status::FpControlMismatch);
    CHECK(h.guard_at_4 == Status::FpControlMismatch);
    CHECK(h.guard.Mismatches() == 3); // state 3 once, state 4 before and after the resume
    // The host's own FP state is intact after the loop (the guest restores defaults itself).
    CHECK(before.fcw == after.fcw || (after.fcw & 0x0f3f) == 0x027f);
}

} // namespace

int main() {
    CHECK(BoundaryThunk(0) == reinterpret_cast<void*>(&jstars_snapshot_boundary_thunk));
    CHECK(BoundaryThunk(kBoundaryEntries) == nullptr);
    CHECK(!SetBoundaryPassthrough(kBoundaryEntries, nullptr, BoundaryKind::PadRead));
    for (u32 i = 0; i < kBoundaryEntries; ++i) {
        for (u32 j = 0; j < i; ++j) {
            CHECK(BoundaryThunk(i) != BoundaryThunk(j));
        }
    }
    RunResumeTest(0, BoundaryKind::PadRead);
    RunResumeTest(1, BoundaryKind::PadReadState);
    RunResumeTest(2, BoundaryKind::PadReadState);
    RunResumeTest(3, BoundaryKind::PadRead);

    // No hook: the thunk forwards to the passthrough with the original arguments.
    SetBoundaryHook(nullptr, nullptr);
    SetBoundaryPassthrough(reinterpret_cast<void*>(&Passthrough));
    CHECK(BoundaryPassthrough(0) == reinterpret_cast<void*>(&Passthrough));
    GuestCtx g2{};
    g2.thunk = reinterpret_cast<void*>(&jstars_snapshot_boundary_thunk);
    test_guest_loop(&g2);
    CHECK(PS4_PASSTHROUGH_CALLS == 1);
    CHECK(g2.nobs == 1 && g2.obs[0].rbx == 0 && g2.obs[0].result == 0);
    CHECK(g_passthrough_arg == reinterpret_cast<u64>(&g2));

    // Each entry forwards to its own passthrough, without a hook and through a hook.
    for (u32 i = 0; i < kBoundaryEntries; ++i) {
        CHECK(SetBoundaryPassthrough(i, kEntryPassthrough[i],
                                     i == 1 || i == 2 ? BoundaryKind::PadReadState
                                                      : BoundaryKind::PadRead));
    }
    for (int pass = 0; pass < 2; ++pass) {
        SetBoundaryHook(pass == 0 ? nullptr : &ForwardHook, nullptr);
        for (u32 i = 0; i < kBoundaryEntries; ++i) {
            GuestCtx gi{};
            gi.thunk = BoundaryThunk(i);
            test_guest_loop(&gi);
            CHECK(gi.nobs == 1 && gi.obs[0].result == 0);
            for (u32 j = 0; j < kBoundaryEntries; ++j) {
                CHECK(g_entry_calls[j] == (j <= i ? pass + 1u : static_cast<u64>(pass)));
            }
            CHECK(g_entry_arg[i] == reinterpret_cast<u64>(&gi));
        }
    }
    CHECK(g_forward_calls == static_cast<int>(kBoundaryEntries));
    SetBoundaryHook(nullptr, nullptr);
    CHECK(PS4_PASSTHROUGH_CALLS == 1);

    // Pad helpers: scePadRead (count in args[2], result = samples) and scePadReadState (one
    // sample, result ORBIS_OK or a negative error).
    {
        BoundaryFrame f{};
        f.args[1] = 0x1000;
        f.args[2] = 4;
        f.kind = BoundaryKind::PadRead;
        f.result = 3;
        CHECK(BoundaryPadData(&f) == 0x1000);
        CHECK(BoundaryPadRequested(&f) == 4);
        CHECK(BoundaryPadSamples(&f) == 3);
        f.result = static_cast<u64>(static_cast<s64>(-2137911294)); // an error code
        CHECK(BoundaryPadSamples(&f) == 0);
        f.kind = BoundaryKind::PadReadState;
        f.args[2] = 0xdeadbeef; // garbage third register: ignored
        CHECK(BoundaryPadRequested(&f) == 1);
        CHECK(BoundaryPadSamples(&f) == 0);
        f.result = 0; // ORBIS_OK
        CHECK(BoundaryPadSamples(&f) == 1);
    }

    // Guard on the current thread.
    FpControlGuard cur;
    CHECK(cur.CheckCurrent() == Status::Ok); // arms
    CHECK(cur.CheckCurrent() == Status::Ok);
    return JStars::Snapshot::Test::Finish("boundary_thunk_test");
}
