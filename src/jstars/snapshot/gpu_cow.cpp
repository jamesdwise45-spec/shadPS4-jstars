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
    return static_cast<u8>(3u & ~((denied | (denied >> 2) | (denied >> 4) | (denied >> 6)) & 3u));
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
        if (c == Snapshot || c == SnapshotCpu) {
            const bool was = (before & mask) != 0;
            const bool is = bits != 0;
            if (was != is) {
                (c == Snapshot ? snapshot_pages : cpu_pages) += is ? 1 : static_cast<u64>(-1);
            }
        }
        return before;
    };

    if (c == Gpu) {
        ++gpu_calls;
        if (snapshot_pages == 0 && cpu_pages == 0) {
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

void GuestArbiter::ResyncLocked(uintptr_t addr, size_t len) {
    if (len == 0 || !Contains(addr)) {
        return;
    }
    uintptr_t p = addr >> kPageBits;
    const uintptr_t last = std::min<uintptr_t>((addr + len + kPage - 1) >> kPageBits,
                                               uintptr_t{1} << (address_bits - kPageBits));
    while (p < last) {
        const u8 eff = EffectiveOf(Denied(p));
        uintptr_t q = p + 1;
        while (q < last && EffectiveOf(Denied(q)) == eff) {
            ++q;
        }
        Os(p, q - p, eff);
        p = q;
    }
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
    epochs.clear();
    dropped_pages.clear();
    other_lifted.clear();
    other_pending.store(false, std::memory_order_relaxed);
    live_start = 0;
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
    if (entries.size() >= max_pages && live_start != 0 && !restoring) {
        Compact(); // discarded epochs still hold the front of the store
    }
    // The fault happens before the write: the page still holds its pre-image.
    u8* dst = entries.size() < max_pages ? SlabFor(entries.size()) : nullptr;
    if (dst != nullptr) {
        std::memcpy(dst, reinterpret_cast<const void*>(pg), page);
        entries.push_back({pg, other_writer});
        if (other_writer) {
            ++other_pages;
            other_lifted.push_back(pg);
            other_pending.store(true, std::memory_order_relaxed);
        }
    } else {
        ++dropped;
        dropped_pages.push_back(pg);
    }
    arbiter.SetAllowedLocked(ProtectionArbiter::Snapshot, pg, page, kAccessReadWrite);
    const bool writable = (arbiter.EffectiveLocked(pg) & kAccessWrite) != 0;
    if (!writable) {
        ++passed_on;
    }
    arbiter.Unlock();
    return writable ? Fault::Retry : Fault::PassOn;
}

void CowJournal::OnOtherWritesDone() {
    arbiter.Lock();
    // Per-frame epochs only (resim): Restore() (synctest windows) keeps one pre-image per page.
    if (armed.load(std::memory_order_relaxed) && !restoring && !epochs.empty()) {
        for (const uintptr_t pg : other_lifted) {
            arbiter.SetAllowedLocked(ProtectionArbiter::Snapshot, pg, page, kAccessRead);
        }
    }
    other_lifted.clear();
    other_pending.store(false, std::memory_order_relaxed);
    arbiter.Unlock();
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

// ---- per-frame epochs --------------------------------------------------------------------------

void CowJournal::ArmEpochs(std::vector<Range> r, u64 tag) {
    Arm(std::move(r));
    arbiter.Lock();
    epochs.push_back({tag, entries.size(), dropped});
    arbiter.Unlock();
}

void CowJournal::NewEpoch(u64 tag) {
    arbiter.Lock();
    if (!armed.load(std::memory_order_relaxed) || (!epochs.empty() && epochs.back().tag == tag)) {
        arbiter.Unlock();
        return;
    }
    const size_t from = epochs.empty() ? live_start : epochs.back().start;
    for (size_t i = from; i < entries.size(); ++i) {
        arbiter.SetAllowedLocked(ProtectionArbiter::Snapshot, entries[i].page, page, kAccessRead);
    }
    for (const uintptr_t pg : dropped_pages) {
        arbiter.SetAllowedLocked(ProtectionArbiter::Snapshot, pg, page, kAccessRead);
    }
    dropped_pages.clear();
    other_lifted.clear(); // protected again above
    other_pending.store(false, std::memory_order_relaxed);
    epochs.push_back({tag, entries.size(), dropped});
    arbiter.Unlock();
}

bool CowJournal::CanRestore(u64 tag) const {
    arbiter.Lock();
    bool ok = false;
    if (armed.load(std::memory_order_relaxed)) {
        for (const Epoch& e : epochs) {
            if (e.tag == tag) {
                ok = dropped == e.dropped;
                break;
            }
        }
    }
    arbiter.Unlock();
    return ok;
}

size_t CowJournal::PagesSince(u64 tag) const {
    for (const Epoch& e : epochs) {
        if (e.tag == tag) {
            return entries.size() - e.start;
        }
    }
    return 0;
}

bool CowJournal::RestoreToEpoch(u64 tag, bool include_other, RestoreResult* out) {
    RestoreResult res;
    arbiter.Lock();
    size_t k = epochs.size();
    for (size_t i = 0; i < epochs.size(); ++i) {
        if (epochs[i].tag == tag) {
            k = i;
            break;
        }
    }
    if (k == epochs.size() || !armed.load(std::memory_order_relaxed) ||
        dropped != epochs[k].dropped) {
        arbiter.Unlock();
        return false;
    }
    const size_t from = epochs[k].start;
    const size_t to = entries.size();
    // Lift the Snapshot protection of the pages to put back (a page the GPU caches watch still
    // faults into the GPU handler on the write, like a game write).
    for (size_t i = from; i < to; ++i) {
        arbiter.SetAllowedLocked(ProtectionArbiter::Snapshot, entries[i].page, page,
                                 kAccessReadWrite);
    }
    // The copy runs unlocked (a write can fault into a handler that takes the lock). A GPU-thread
    // fault meanwhile may append (entries can reallocate, so the copy works from its own list)
    // but must not Compact() (it would move the slab under the copy): `restoring` stops that.
    std::vector<Entry> todo(entries.begin() + static_cast<std::ptrdiff_t>(from),
                            entries.begin() + static_cast<std::ptrdiff_t>(to));
    restoring = true;
    other_lifted.clear();
    other_pending.store(false, std::memory_order_relaxed);
    arbiter.Unlock();
    // Each page's pre-images, oldest first: the page goes back to its oldest one. Between two
    // pre-images (or the newest one and the page now) only that entry's writer wrote the page: the
    // game after a game fault, the GPU thread after a GPU-thread fault (OnOtherWritesDone protects
    // the page again after the GPU thread's packet, so the game's next write faults). Unless
    // include_other, what the GPU thread wrote stays: the bytes its stretches changed are laid over
    // the oldest pre-image. (Putting them back can undo a fence or label the GPU already wrote, and
    // the game would wait for it forever; keeping the whole page, as before, kept the game's own
    // writes of that frame next to restored neighbours: torn lists, a main thread walking a cycle.)
    std::vector<size_t> order(todo.size());
    for (size_t j = 0; j < order.size(); ++j) {
        order[j] = j;
    }
    std::stable_sort(order.begin(), order.end(),
                     [&](size_t a, size_t b) { return todo[a].page < todo[b].page; });
    std::vector<u8> merged, now;
    for (size_t a = 0; a < order.size();) {
        size_t b = a + 1;
        bool any_other = todo[order[a]].other;
        while (b < order.size() && todo[order[b]].page == todo[order[a]].page) {
            any_other = any_other || todo[order[b]].other;
            ++b;
        }
        u8* const dst = reinterpret_cast<u8*>(todo[order[a]].page);
        const u8* const oldest = slab + (from + order[a]) * page;
        if (!any_other || include_other) {
            std::memcpy(dst, oldest, page);
        } else {
            merged.assign(oldest, oldest + page);
            for (size_t k = a; k < b; ++k) {
                if (!todo[order[k]].other) {
                    continue;
                }
                const u8* pre = slab + (from + order[k]) * page;
                const u8* next = nullptr;
                if (k + 1 < b) {
                    next = slab + (from + order[k + 1]) * page;
                } else {
                    now.assign(dst, dst + page);
                    next = now.data();
                }
                for (size_t x = 0; x < page; ++x) {
                    if (next[x] != pre[x]) {
                        merged[x] = next[x];
                    }
                }
            }
            std::memcpy(dst, merged.data(), page);
            ++res.skipped_other;
        }
        ++res.restored;
        a = b;
    }
    arbiter.Lock();
    restoring = false;
    // Everything journaled since `from` (a GPU-thread fault may have added pages meanwhile) is
    // write-protected again: the epoch starts over at the restored state.
    for (size_t i = from; i < entries.size(); ++i) {
        arbiter.SetAllowedLocked(ProtectionArbiter::Snapshot, entries[i].page, page, kAccessRead);
    }
    entries.resize(from);
    epochs.resize(k + 1);
    arbiter.Unlock();
    if (out != nullptr) {
        *out = res;
    }
    return true;
}

void CowJournal::DiscardEpochsBefore(u64 tag) {
    arbiter.Lock();
    size_t j = 0;
    while (j + 1 < epochs.size() && epochs[j].tag < tag && epochs[j + 1].tag <= tag) {
        ++j;
    }
    if (j > 0) {
        epochs.erase(epochs.begin(), epochs.begin() + static_cast<std::ptrdiff_t>(j));
        live_start = epochs.front().start;
        if (live_start > max_pages / 2) {
            Compact();
        }
    }
    arbiter.Unlock();
}

void CowJournal::Compact() {
    const size_t n = entries.size() - live_start;
    if (live_start == 0) {
        return;
    }
    if (n != 0) {
        std::memmove(slab, slab + live_start * page, n * page);
        std::copy(entries.begin() + static_cast<std::ptrdiff_t>(live_start), entries.end(),
                  entries.begin());
    }
    entries.resize(n);
    for (Epoch& e : epochs) {
        e.start -= live_start;
    }
    live_start = 0;
}

// ---- process-wide instances -------------------------------------------------------------------

namespace Detail {
std::atomic<GuestArbiter*> g_guest_arbiter{nullptr};
std::atomic<CowJournal*> g_guest_journal{nullptr};
} // namespace Detail

bool ResimArbiterWanted(const char* netplay, const char* window, const char* resim_gpu, const char* fightstate) {
    if (netplay == nullptr || window == nullptr || std::strtol(window, nullptr, 10) <= 0 ||
        (resim_gpu != nullptr && resim_gpu[0] == '0') || fightstate == nullptr || *fightstate == '\0') {
        return false;
    }
    // The roles GameLink::ParseOptions accepts (the session replay player too: same run as the recording);
    // anything else leaves netplay off there.
    const std::string_view np(netplay);
    return np == "host" || np == "replay" || (np.size() > 5 && (np.substr(0, 5) == "host:" || np.substr(0, 5) == "join:"));
}

bool GuestArbiterRequested() {
    static const bool on = [] {
        // Resim netplay (JSTARS_NETPLAY + JSTARS_NETPLAY_WINDOW > 0 + a fight-state list) rewinds
        // GPU-mapped memory too, unless JSTARS_NETPLAY_RESIM_GPU=0.
        if (std::getenv("JSTARS_SYNCTEST") == nullptr &&
            ResimArbiterWanted(std::getenv("JSTARS_NETPLAY"), std::getenv("JSTARS_NETPLAY_WINDOW"),
                               std::getenv("JSTARS_NETPLAY_RESIM_GPU"), std::getenv("JSTARS_FIGHTSTATE"))) {
            return true;
        }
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
