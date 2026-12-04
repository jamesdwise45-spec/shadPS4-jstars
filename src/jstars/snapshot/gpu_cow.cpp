// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string_view>
#include "jstars/snapshot/gpu_cow.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#endif

namespace JStars::Snapshot {

// ---- GuestArbiter --------------------------------------------------------------------------

GuestArbiter::GuestArbiter(OsProtectFn fn, unsigned bits) : os_protect(fn), address_bits(bits) {
    l1.resize(size_t{1} << (address_bits - kPageBits - kL2Bits));
}

GuestArbiter::~GuestArbiter() = default;

u8* GuestArbiter::Block(uintptr_t page, bool create) {
    const size_t i = page >> kL2Bits;
    if (i >= l1.size()) {
        return nullptr;
    }
    if (!l1[i]) {
        if (!create) {
            return nullptr;
        }
        l1[i].reset(new u8[size_t{1} << kL2Bits]()); // zero = nothing denied
    }
    return l1[i].get() + (page & ((uintptr_t{1} << kL2Bits) - 1));
}

const u8* GuestArbiter::Block(uintptr_t page) const {
    const size_t i = page >> kL2Bits;
    if (i >= l1.size() || !l1[i]) {
        return nullptr;
    }
    return l1[i].get() + (page & ((uintptr_t{1} << kL2Bits) - 1));
}

u8 GuestArbiter::Denied(uintptr_t page) const {
    const u8* b = Block(page);
    return b ? *b : 0;
}

namespace {
inline u8 EffectiveOf(u8 denied) {
    return static_cast<u8>(3u & ~((denied | (denied >> 2) | (denied >> 4)) & 3u));
}
} // namespace

void GuestArbiter::Os(uintptr_t first_page, uintptr_t pages, u8 access) {
    os_protect(first_page << kPageBits, pages << kPageBits, access);
    ++os_calls;
    os_pages += pages;
}

void GuestArbiter::SetAllowedLocked(Client c, uintptr_t addr, size_t len, u8 allowed) {
    if (len == 0 || !Contains(addr)) {
        return;
    }
    const uintptr_t first = addr >> kPageBits;
    uintptr_t last = (addr + len + kPage - 1) >> kPageBits;
    last = std::min<uintptr_t>(last, uintptr_t{1} << (address_bits - kPageBits));
    const unsigned shift = 2u * c;
    const u8 mask = static_cast<u8>(3u << shift);
    const u8 bits = static_cast<u8>(((~allowed) & 3u) << shift);

    const auto set = [&](uintptr_t p) -> u8 {
        u8* b = Block(p, bits != 0);
        if (b == nullptr) {
            return 0; // nothing denied before or after
        }
        const u8 before = *b;
        *b = static_cast<u8>((before & ~mask) | bits);
        if (c == Snapshot) {
            const bool was = (before & mask) != 0;
            const bool is = bits != 0;
            if (was != is) {
                snapshot_pages += is ? 1 : static_cast<u64>(-1);
            }
        }
        return before;
    };

    if (c == Gpu) {
        ++gpu_calls;
        if (snapshot_pages == 0) {
            // Stock behaviour: one call for the caller's exact range and permission.
            for (uintptr_t p = first; p < last; ++p) {
                set(p);
            }
            os_protect(addr, len, allowed);
            ++os_calls;
            os_pages += last - first;
            return;
        }
        ++gpu_split;
        // Every page of the range gets an OS call (as stock), with the Snapshot protection kept.
        uintptr_t run_start = first;
        u8 run_eff = 0;
        for (uintptr_t p = first; p < last; ++p) {
            set(p);
            const u8 eff = EffectiveOf(Denied(p));
            if (p == first) {
                run_eff = eff;
            } else if (eff != run_eff) {
                Os(run_start, p - run_start, run_eff);
                run_start = p;
                run_eff = eff;
            }
        }
        Os(run_start, last - run_start, run_eff);
        return;
    }

    // Snapshot / Mapping: OS calls only where the effective protection changes.
    uintptr_t run_start = 0, run_len = 0;
    u8 run_eff = 0;
    const auto flush = [&] {
        if (run_len) {
            Os(run_start, run_len, run_eff);
            run_len = 0;
        }
    };
    for (uintptr_t p = first; p < last; ++p) {
        const u8 before = set(p);
        const u8 old_eff = EffectiveOf(before);
        const u8 eff = EffectiveOf(Denied(p));
        if (eff == old_eff) {
            flush();
            continue;
        }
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

u8 GuestArbiter::EffectiveLocked(uintptr_t addr) const {
    if (!Contains(addr)) {
        return kAccessReadWrite;
    }
    return EffectiveOf(Denied(addr >> kPageBits));
}

u8 GuestArbiter::AllowedLocked(Client c, uintptr_t addr) const {
    if (!Contains(addr)) {
        return kAccessReadWrite;
    }
    return static_cast<u8>(3u & ~((Denied(addr >> kPageBits) >> (2u * c)) & 3u));
}

// ---- CowJournal ------------------------------------------------------------------------------

CowJournal::CowJournal(ProtectionArbiter& arb, size_t max_bytes, size_t page_)
    : arbiter(arb), page(page_) {
    max_pages = max_bytes / page;
    entries.reserve(max_pages);
    slab_reserved = max_pages * page;
    if (slab_reserved != 0) {
#ifdef _WIN32
        slab = static_cast<u8*>(VirtualAlloc(nullptr, slab_reserved, MEM_RESERVE, PAGE_READWRITE));
#else
        void* p = mmap(nullptr, slab_reserved, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        slab = p == MAP_FAILED ? nullptr : static_cast<u8*>(p);
        slab_committed = slab ? slab_reserved : 0;
#endif
        if (slab == nullptr) {
            slab_reserved = 0;
            max_pages = 0;
        }
    }
}

CowJournal::~CowJournal() {
    Disarm();
    if (slab != nullptr) {
#ifdef _WIN32
        VirtualFree(slab, 0, MEM_RELEASE);
#else
        munmap(slab, slab_reserved);
#endif
    }
}

u8* CowJournal::SlabFor(size_t index) {
    const size_t off = index * page;
    if (slab == nullptr || off + page > slab_reserved) {
        return nullptr;
    }
#ifdef _WIN32
    if (off + page > slab_committed) {
        constexpr size_t kStep = 4u << 20;
        const size_t want = std::min(slab_reserved, ((off + page + kStep - 1) / kStep) * kStep);
        if (VirtualAlloc(slab + slab_committed, want - slab_committed, MEM_COMMIT,
                         PAGE_READWRITE) == nullptr) {
            return nullptr;
        }
        slab_committed = want;
    }
#endif
    return slab + off;
}

bool CowJournal::InRanges(uintptr_t addr) const {
    auto it = std::upper_bound(ranges.begin(), ranges.end(), addr,
                               [](uintptr_t a, const Range& r) { return a < r.end; });
    return it != ranges.end() && it->start <= addr;
}

void CowJournal::Arm(std::vector<Range> r) {
    std::sort(r.begin(), r.end(), [](const Range& a, const Range& b) { return a.start < b.start; });
    arbiter.Lock();
    if (armed.load(std::memory_order_relaxed)) {
        for (const Range& x : ranges) {
            arbiter.SetAllowedLocked(ProtectionArbiter::Snapshot, x.start, x.end - x.start,
                                     kAccessReadWrite);
        }
    }
    entries.clear();
    armed_pages = faults = passed_on = other_faults = other_pages = dropped = 0;
    ranges = std::move(r);
    for (const Range& x : ranges) {
        armed_pages += (x.end - x.start + page - 1) / page;
        arbiter.SetAllowedLocked(ProtectionArbiter::Snapshot, x.start, x.end - x.start,
                                 kAccessRead);
    }
    armed.store(true, std::memory_order_release);
    arbiter.Unlock();
}

void CowJournal::Disarm() {
    arbiter.Lock();
    if (armed.load(std::memory_order_relaxed)) {
        armed.store(false, std::memory_order_release);
        for (const Range& x : ranges) {
            arbiter.SetAllowedLocked(ProtectionArbiter::Snapshot, x.start, x.end - x.start,
                                     kAccessReadWrite);
        }
    }
    arbiter.Unlock();
}

CowJournal::Fault CowJournal::OnWriteFault(uintptr_t addr, bool other_writer) {
    if (!armed.load(std::memory_order_acquire)) {
        return Fault::NotOurs;
    }
    arbiter.Lock();
    if (!armed.load(std::memory_order_relaxed) || !InRanges(addr)) {
        arbiter.Unlock();
        return Fault::NotOurs;
    }
    ++faults;
    if (other_writer) {
        ++other_faults;
    }
    const uintptr_t pg = addr & ~(static_cast<uintptr_t>(page) - 1);
    if ((arbiter.AllowedLocked(ProtectionArbiter::Snapshot, pg) & kAccessWrite) != 0 ||
        (arbiter.EffectiveLocked(pg) & kAccessRead) == 0) {
        // Already journaled (another client protects it), or not readable yet (the GPU handler
        // makes it readable first; the write then faults here again and is journaled).
        ++passed_on;
        arbiter.Unlock();
        return Fault::PassOn;
    }
    // The fault happens before the write: the page still holds its pre-image.
    u8* dst = entries.size() < max_pages ? SlabFor(entries.size()) : nullptr;
    if (dst != nullptr) {
        std::memcpy(dst, reinterpret_cast<const void*>(pg), page);
        entries.push_back({pg, other_writer});
        if (other_writer) {
            ++other_pages;
        }
    } else {
        ++dropped;
    }
    arbiter.SetAllowedLocked(ProtectionArbiter::Snapshot, pg, page, kAccessReadWrite);
    const bool writable = (arbiter.EffectiveLocked(pg) & kAccessWrite) != 0;
    if (!writable) {
        ++passed_on;
    }
    arbiter.Unlock();
    return writable ? Fault::Retry : Fault::PassOn;
}

CowJournal::RestoreResult CowJournal::Restore(bool include_other) {
    Disarm();
    RestoreResult r;
    for (size_t i = 0; i < entries.size(); ++i) {
        if (entries[i].other && !include_other) {
            ++r.skipped_other;
            continue;
        }
        // Plain write: a page another client watches faults into that client's handler first.
        std::memcpy(reinterpret_cast<void*>(entries[i].page), slab + i * page, page);
        ++r.restored;
    }
    return r;
}

// ---- process-wide instances -------------------------------------------------------------------

namespace Detail {
std::atomic<GuestArbiter*> g_guest_arbiter{nullptr};
std::atomic<CowJournal*> g_guest_journal{nullptr};
} // namespace Detail

bool GuestArbiterRequested() {
    static const bool on = [] {
        const char* v = std::getenv("JSTARS_SYNCTEST");
        if (v == nullptr) {
            return false;
        }
        std::string_view s(v);
        size_t pos = 0;
        while (pos <= s.size()) {
            const size_t comma = s.find(',', pos);
            const std::string_view item =
                s.substr(pos, comma == std::string_view::npos ? s.npos : comma - pos);
            if (item.size() > 4 && item.substr(0, 4) == "gpu=") {
                return std::strtoull(std::string(item.substr(4)).c_str(), nullptr, 0) != 0;
            }
            if (comma == std::string_view::npos) {
                break;
            }
            pos = comma + 1;
        }
        return false;
    }();
    return on;
}

GuestArbiter* EnableGuestArbiter(GuestArbiter::OsProtectFn os_protect) {
    static std::mutex m;
    std::scoped_lock lk{m};
    if (GuestArbiter* a = ActiveGuestArbiter()) {
        return a;
    }
    auto* a = new GuestArbiter(os_protect); // lives for the process
    Detail::g_guest_arbiter.store(a, std::memory_order_release);
    return a;
}

} // namespace JStars::Snapshot
