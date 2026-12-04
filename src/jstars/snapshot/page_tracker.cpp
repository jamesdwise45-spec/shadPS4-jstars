// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <thread>
#include "jstars/snapshot/page_tracker.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <csignal>
#include <sys/mman.h>
#endif

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

namespace JStars::Snapshot {

void ProtectionArbiter::Relax() {
#if defined(__x86_64__) || defined(_M_X64)
    _mm_pause();
#else
    std::this_thread::yield();
#endif
}

// ---- RangeArbiter ------------------------------------------------------------------------

bool RangeArbiter::DefaultOsProtect(void* addr, size_t size, u8 access) {
#ifdef _WIN32
    const DWORD prot = access == kAccessReadWrite ? PAGE_READWRITE
                       : (access & kAccessRead)   ? PAGE_READONLY
                                                  : PAGE_NOACCESS;
    DWORD old;
    return VirtualProtect(addr, size, prot, &old) != 0;
#else
    int prot = PROT_NONE;
    if (access & kAccessRead) {
        prot |= PROT_READ;
    }
    if (access & kAccessWrite) {
        prot |= PROT_WRITE | PROT_READ;
    }
    return mprotect(addr, size, prot) == 0;
#endif
}

RangeArbiter::RangeArbiter(void* base_, size_t size_, size_t page_size_, OsProtectFn fn)
    : base(reinterpret_cast<uintptr_t>(base_)), size(size_), page_size(page_size_), os_protect(fn) {
    const size_t pages = (size + page_size - 1) / page_size;
    wish.assign(pages, 0xff);         // every client allows read+write
    effective.assign(pages, kAccessReadWrite);
}

u8 RangeArbiter::Intersect(u8 w) {
    return static_cast<u8>((w & 3) & ((w >> 2) & 3) & ((w >> 4) & 3) & ((w >> 6) & 3));
}

void RangeArbiter::ResyncLocked(uintptr_t addr, size_t len) {
    if (len == 0 || addr + len <= base || addr >= base + size) {
        return;
    }
    const uintptr_t lo = addr < base ? base : addr;
    const uintptr_t hi = addr + len > base + size ? base + size : addr + len;
    size_t p = (lo - base) / page_size;
    const size_t last = (hi - base + page_size - 1) / page_size;
    while (p < last) {
        size_t q = p + 1;
        while (q < last && effective[q] == effective[p]) {
            ++q;
        }
        os_protect(reinterpret_cast<void*>(base + p * page_size), (q - p) * page_size, effective[p]);
        ++os_calls;
        os_pages += q - p;
        p = q;
    }
}

void RangeArbiter::SetAllowedLocked(Client c, uintptr_t addr, size_t len, u8 allowed) {
    if (len == 0 || addr + len <= base || addr >= base + size) {
        return;
    }
    const uintptr_t lo = addr < base ? base : addr;
    const uintptr_t hi = addr + len > base + size ? base + size : addr + len;
    const size_t first = (lo - base) / page_size;
    const size_t last = (hi - base + page_size - 1) / page_size;
    const u8 shift = static_cast<u8>(2 * c);
    const u8 mask = static_cast<u8>(3u << shift);
    const u8 bits = static_cast<u8>((allowed & 3u) << shift);
    size_t run_start = 0;
    size_t run_len = 0;
    u8 run_eff = 0;
    const auto flush = [&] {
        if (run_len) {
            os_protect(reinterpret_cast<void*>(base + run_start * page_size), run_len * page_size,
                       run_eff);
            ++os_calls;
            os_pages += run_len;
            run_len = 0;
        }
    };
    for (size_t p = first; p < last; ++p) {
        wish[p] = static_cast<u8>((wish[p] & ~mask) | bits);
        const u8 eff = Intersect(wish[p]);
        if (eff == effective[p]) {
            flush();
            continue;
        }
        effective[p] = eff;
        if (run_len && (eff != run_eff || run_start + run_len != p)) {
            flush();
        }
        if (!run_len) {
            run_start = p;
            run_eff = eff;
        }
        ++run_len;
    }
    flush();
}

u8 RangeArbiter::EffectiveLocked(uintptr_t addr) const {
    if (!Contains(addr)) {
        return kAccessReadWrite;
    }
    return effective[(addr - base) / page_size];
}

u8 RangeArbiter::AllowedLocked(Client c, uintptr_t addr) const {
    if (!Contains(addr)) {
        return kAccessReadWrite;
    }
    return static_cast<u8>((wish[(addr - base) / page_size] >> (2 * c)) & 3);
}

// ---- DirtyPageTracker ----------------------------------------------------------------------

DirtyPageTracker::DirtyPageTracker(ProtectionArbiter& arb, void* base_, size_t size_,
                                   size_t granule_)
    : arbiter(arb), base(reinterpret_cast<uintptr_t>(base_)), size(size_), granule(granule_) {
    granules = (size + granule - 1) / granule;
    words = (granules + 63) / 64;
    dirty.reset(new std::atomic<u64>[words]);
    for (size_t i = 0; i < words; ++i) {
        dirty[i].store(0, std::memory_order_relaxed);
    }
}

void DirtyPageTracker::Start() {
    arbiter.Lock();
    for (size_t i = 0; i < words; ++i) {
        dirty[i].store(0, std::memory_order_relaxed);
    }
    arbiter.SetAllowedLocked(ProtectionArbiter::Snapshot, base, size, kAccessRead);
    arbiter.Unlock();
}

void DirtyPageTracker::Stop() {
    arbiter.SetAllowed(ProtectionArbiter::Snapshot, base, size, kAccessReadWrite);
}

bool DirtyPageTracker::OnWriteFault(void* addr_) {
    const uintptr_t addr = reinterpret_cast<uintptr_t>(addr_);
    if (addr < base || addr >= base + size) {
        return false;
    }
    const size_t g = (addr - base) / granule;
    arbiter.Lock();
    dirty[g >> 6].fetch_or(1ULL << (g & 63), std::memory_order_relaxed);
    arbiter.SetAllowedLocked(ProtectionArbiter::Snapshot, base + g * granule, granule,
                             kAccessReadWrite);
    const bool writable = (arbiter.EffectiveLocked(addr) & kAccessWrite) != 0;
    arbiter.Unlock();
    faults.fetch_add(1, std::memory_order_relaxed);
    return writable;
}

size_t DirtyPageTracker::CollectAndRearm(std::vector<u32>* out) {
    constexpr size_t kBatchWords = 8; // 512 granules per lock hold
    size_t n = 0;
    for (size_t w0 = 0; w0 < words; w0 += kBatchWords) {
        const size_t w1 = w0 + kBatchWords < words ? w0 + kBatchWords : words;
        bool any = false;
        for (size_t w = w0; w < w1 && !any; ++w) {
            any = dirty[w].load(std::memory_order_relaxed) != 0;
        }
        if (!any) {
            continue;
        }
        arbiter.Lock();
        for (size_t w = w0; w < w1; ++w) {
            u64 bits = dirty[w].exchange(0, std::memory_order_relaxed);
            while (bits) {
                // Run of consecutive set bits -> one protect call.
                const unsigned start = static_cast<unsigned>(__builtin_ctzll(bits));
                const u64 shifted = bits >> start;
                const unsigned len =
                    shifted == ~0ULL ? 64 - start : static_cast<unsigned>(__builtin_ctzll(~shifted));
                const size_t g = w * 64 + start;
                arbiter.SetAllowedLocked(ProtectionArbiter::Snapshot, base + g * granule,
                                         static_cast<size_t>(len) * granule, kAccessRead);
                for (unsigned i = 0; i < len; ++i) {
                    out->push_back(static_cast<u32>(g + i));
                }
                n += len;
                bits &= len == 64 ? 0 : ~(((1ULL << len) - 1) << start);
            }
        }
        arbiter.Unlock();
    }
    return n;
}

bool DirtyPageTracker::IsDirty(size_t g) const {
    return (dirty[g >> 6].load(std::memory_order_relaxed) >> (g & 63)) & 1;
}

// ---- host fault hook -----------------------------------------------------------------------

namespace {
std::atomic<DirtyPageTracker*> g_tracker{nullptr};
std::atomic<HostWriteFaultFn> g_hook_fn{nullptr};
std::atomic<void*> g_hook_ctx{nullptr};

bool Dispatch(void* addr) {
    DirtyPageTracker* t = g_tracker.load(std::memory_order_acquire);
    if (t && t->OnWriteFault(addr)) {
        return true;
    }
    const HostWriteFaultFn fn = g_hook_fn.load(std::memory_order_acquire);
    return fn != nullptr && fn(g_hook_ctx.load(std::memory_order_acquire), addr);
}

#ifdef _WIN32
void* g_veh = nullptr;

LONG CALLBACK HostVeh(EXCEPTION_POINTERS* ep) {
    const EXCEPTION_RECORD* rec = ep->ExceptionRecord;
    if (rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && rec->NumberParameters >= 2 &&
        rec->ExceptionInformation[0] == 1) {
        if (Dispatch(reinterpret_cast<void*>(rec->ExceptionInformation[1]))) {
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
#else
struct sigaction g_old_action;
bool g_posix_installed = false;

void HostSegv(int sig, siginfo_t* info, void* uctx) {
    if (Dispatch(info->si_addr)) {
        return;
    }
    // Not ours: hand it to the handler that was installed before (it keeps its installation, so
    // later faults in its own memory still reach it through us).
    if ((g_old_action.sa_flags & SA_SIGINFO) != 0 && g_old_action.sa_sigaction != nullptr) {
        g_old_action.sa_sigaction(sig, info, uctx);
        return;
    }
    if (g_old_action.sa_handler != SIG_DFL && g_old_action.sa_handler != SIG_IGN &&
        g_old_action.sa_handler != nullptr) {
        g_old_action.sa_handler(sig);
        return;
    }
    sigaction(SIGSEGV, &g_old_action, nullptr); // default action: the re-executed access dies
}
#endif
} // namespace

bool InstallHostWriteFaultHook(HostWriteFaultFn fn, void* ctx) {
    g_hook_ctx.store(ctx, std::memory_order_release);
    g_hook_fn.store(fn, std::memory_order_release);
    return InstallHostFaultHandler(g_tracker.load(std::memory_order_acquire));
}

bool InstallHostFaultHandler(DirtyPageTracker* tracker) {
    g_tracker.store(tracker, std::memory_order_release);
#ifdef _WIN32
    if (!g_veh) {
        g_veh = AddVectoredExceptionHandler(1, HostVeh);
    }
    return g_veh != nullptr;
#else
    if (g_posix_installed) {
        return true; // installing twice would chain the handler to itself
    }
    struct sigaction sa{};
    sa.sa_sigaction = HostSegv;
    sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    g_posix_installed = sigaction(SIGSEGV, &sa, &g_old_action) == 0;
    return g_posix_installed;
#endif
}

void RemoveHostFaultHandler() {
    g_tracker.store(nullptr, std::memory_order_release);
    g_hook_fn.store(nullptr, std::memory_order_release);
#ifdef _WIN32
    if (g_veh) {
        RemoveVectoredExceptionHandler(g_veh);
        g_veh = nullptr;
    }
#else
    if (g_posix_installed) {
        sigaction(SIGSEGV, &g_old_action, nullptr);
        g_posix_installed = false;
    }
#endif
}

} // namespace JStars::Snapshot
