// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include "jstars/snapshot/dirty_hint.h"
#include "jstars/snapshot/gpu_cow.h"

namespace JStars::Snapshot {

namespace {
constexpr size_t kBatchWords = 8; // 512 pages per arbiter-lock hold while collecting

inline unsigned Ctz(u64 v) {
    return static_cast<unsigned>(__builtin_ctzll(v));
}
} // namespace

RegionDirtyTracker::RegionDirtyTracker(ProtectionArbiter& arb, size_t page_) : arbiter(arb), page(page_) {}

RegionDirtyTracker::~RegionDirtyTracker() {
    Disarm();
}

const RegionDirtyTracker::Run* RegionDirtyTracker::FindIn(const std::vector<Run>& list, uintptr_t addr,
                                                          size_t page) {
    auto it = std::upper_bound(list.begin(), list.end(), addr,
                               [](uintptr_t a, const Run& r) { return a < r.start; });
    if (it == list.begin()) {
        return nullptr;
    }
    --it;
    return addr < it->start + static_cast<uintptr_t>(it->pages) * page ? &*it : nullptr;
}

const RegionDirtyTracker::Run* RegionDirtyTracker::FindLocked(uintptr_t addr) const {
    return FindIn(runs, addr, page);
}

void RegionDirtyTracker::SetUntracked(uintptr_t addr, size_t size) {
    untracked.clear();
    if (size != 0) {
        const uintptr_t mask = ~(static_cast<uintptr_t>(page) - 1);
        untracked.emplace_back(addr & mask, (addr + size + page - 1) & mask);
    }
}

bool RegionDirtyTracker::UntrackedPage(uintptr_t p) const {
    for (const auto& [lo, hi] : untracked) {
        if (p >= lo && p < hi) {
            return true;
        }
    }
    return false;
}

void RegionDirtyTracker::HintUntracked(const Engine& engine, ChunkHint* h) const {
    for (const auto& [lo, hi] : untracked) {
        engine.HintRange(h, reinterpret_cast<const void*>(lo), hi - lo);
    }
}

uintptr_t RegionDirtyTracker::BitAddr(u32 bit) const {
    auto it = std::upper_bound(runs.begin(), runs.end(), bit,
                               [](u32 b, const Run& r) { return b < r.first_bit; });
    --it;
    return it->start + static_cast<uintptr_t>(bit - it->first_bit) * page;
}

void RegionDirtyTracker::Configure(const Engine& engine) {
    Disarm();
    std::vector<Run> r;
    u32 bits = 0;
    u64 skipped = 0;
    uintptr_t last_skipped = 0;
    const uintptr_t mask = ~(static_cast<uintptr_t>(page) - 1);
    for (u64 c = 0; c < engine.ChunkCount(); ++c) {
        const u8* addr = nullptr;
        u32 len = 0, region = 0;
        engine.ChunkSpan(static_cast<u32>(c), &addr, &len, &region);
        const uintptr_t first = reinterpret_cast<uintptr_t>(addr) & mask;
        const uintptr_t end = (reinterpret_cast<uintptr_t>(addr) + len + page - 1) & mask;
        for (uintptr_t p = first; p < end; p += page) {
            if (UntrackedPage(p)) {
                skipped += p != last_skipped;
                last_skipped = p;
                continue; // never protected; HintUntracked names its chunks in every hint
            }
            if (!r.empty()) {
                Run& last = r.back();
                const uintptr_t last_end = last.start + static_cast<uintptr_t>(last.pages) * page;
                if (p < last_end) {
                    continue; // page already listed (chunks share pages)
                }
                if (p == last_end) {
                    ++last.pages;
                    ++bits;
                    continue;
                }
            }
            r.push_back({p, 1, bits});
            ++bits;
        }
    }
    arbiter.Lock();
    // A write that faulted on an old page just before Disarm lifted it may reach the handler only
    // now: OnWriteFault still finds it in the retired list and retries.
    retired_runs = std::move(runs);
    runs = std::move(r);
    bits_total = bits;
    words = (static_cast<size_t>(bits) + 63) / 64;
    dirty.reset(new std::atomic<u64>[words ? words : 1]);
    for (size_t i = 0; i < words; ++i) {
        dirty[i].store(0, std::memory_order_relaxed);
    }
    arbiter.Unlock();
    hint.Resize(engine.ChunkCount());
    invalid = true;
    counters.tracked_pages = bits; // the other counters run over the whole session
    counters.untracked_pages = skipped;
}

void RegionDirtyTracker::Disarm() {
    arbiter.Lock();
    if (armed.load(std::memory_order_relaxed)) {
        armed.store(false, std::memory_order_release);
        for (const Run& r : runs) {
            arbiter.SetAllowedLocked(ProtectionArbiter::SnapshotCpu, r.start,
                                     static_cast<size_t>(r.pages) * page, kAccessReadWrite);
        }
    }
    arbiter.Unlock();
    invalid = true;
}

void RegionDirtyTracker::Arm() {
    arbiter.Lock();
    // Armed before the first page is protected: a writer that faults on a page protected below
    // (it waits for the lock) then finds the tracker armed and the page in the runs.
    armed.store(true, std::memory_order_release);
    for (size_t i = 0; i < words; ++i) {
        dirty[i].store(0, std::memory_order_relaxed);
    }
    for (const Run& r : runs) {
        const size_t size = static_cast<size_t>(r.pages) * page;
        // Lift then deny: the arbiter's view is brought back to "denied by us" whatever it was,
        // then the OS is told the effective protection of every page even where the arbiter
        // believes it is already set (a guest mprotect / remap can have replaced it).
        arbiter.SetAllowedLocked(ProtectionArbiter::SnapshotCpu, r.start, size, kAccessReadWrite);
        arbiter.SetAllowedLocked(ProtectionArbiter::SnapshotCpu, r.start, size, kAccessRead);
        arbiter.ResyncLocked(r.start, size);
    }
    arbiter.Unlock();
    ++counters.arms;
}

void RegionDirtyTracker::Collect(bool rearm, std::vector<u32>* bits) {
    bits->clear();
    uintptr_t run_addr = 0;
    size_t run_pages = 0;
    size_t ri = 0;
    const auto flush = [&] {
        if (run_pages) {
            arbiter.SetAllowedLocked(ProtectionArbiter::SnapshotCpu, run_addr, run_pages * page,
                                     kAccessRead);
            run_pages = 0;
        }
    };
    for (size_t w0 = 0; w0 < words; w0 += kBatchWords) {
        const size_t w1 = std::min(words, w0 + kBatchWords);
        bool any = false;
        for (size_t w = w0; w < w1 && !any; ++w) {
            any = dirty[w].load(std::memory_order_relaxed) != 0;
        }
        if (!any) {
            continue;
        }
        if (!rearm) {
            for (size_t w = w0; w < w1; ++w) {
                for (u64 v = dirty[w].load(std::memory_order_relaxed); v; v &= v - 1) {
                    bits->push_back(static_cast<u32>(w * 64 + Ctz(v)));
                }
            }
            continue;
        }
        arbiter.Lock();
        for (size_t w = w0; w < w1; ++w) {
            for (u64 v = dirty[w].exchange(0, std::memory_order_relaxed); v; v &= v - 1) {
                const u32 b = static_cast<u32>(w * 64 + Ctz(v));
                bits->push_back(b);
                while (runs[ri].first_bit + runs[ri].pages <= b) {
                    ++ri;
                }
                const uintptr_t a = runs[ri].start + static_cast<uintptr_t>(b - runs[ri].first_bit) * page;
                if (run_pages && a == run_addr + run_pages * page) {
                    ++run_pages;
                } else {
                    flush();
                    run_addr = a;
                    run_pages = 1;
                }
            }
        }
        flush();
        arbiter.Unlock();
    }
}

void RegionDirtyTracker::HintBits(const Engine& engine, const std::vector<u32>& bits, ChunkHint* h) const {
    h->Clear();
    uintptr_t start = 0;
    size_t n = 0;
    for (const u32 b : bits) {
        const uintptr_t a = BitAddr(b);
        if (n && a == start + n * page) {
            ++n;
            continue;
        }
        if (n) {
            engine.HintRange(h, reinterpret_cast<const void*>(start), n * page);
        }
        start = a;
        n = 1;
    }
    if (n) {
        engine.HintRange(h, reinterpret_cast<const void*>(start), n * page);
    }
}

RegionDirtyTracker::Plan RegionDirtyTracker::Finish(const Engine& engine, const std::vector<u32>& bits) {
    Plan p;
    HintBits(engine, bits, &hint);
    HintUntracked(engine, &hint);
    p.dirty_pages = bits.size();
    ++op_count;
    if (verify_every != 0 && op_count % verify_every == 0) {
        p.verify = &hint;
        p.full = true;
        ++counters.verified_ops;
    } else {
        p.hint = &hint;
        p.full = false;
        ++counters.hinted_ops;
        counters.hint_pages += bits.size();
    }
    return p;
}

RegionDirtyTracker::Plan RegionDirtyTracker::BeforeSave(const Engine& engine) {
    gen_before = Generation();
    if (runs.empty()) {
        return {};
    }
    if (hint_off) {
        if (armed.load(std::memory_order_relaxed)) {
            Disarm();
        }
        ++counters.full_ops;
        return {};
    }
    if (!armed.load(std::memory_order_relaxed) || invalid || gen_before != gen_at_arm) {
        if (armed.load(std::memory_order_relaxed) && !invalid) {
            ++counters.gen_changes;
        }
        // Everything is protected (and clean) before the full save reads memory: a write after
        // this point faults and is in the next collect.
        Arm();
        gen_at_arm = gen_before;
        invalid = false;
        ++counters.full_ops;
        return {};
    }
    Collect(true, &scratch_bits);
    return Finish(engine, scratch_bits);
}

RegionDirtyTracker::Plan RegionDirtyTracker::BeforeLoad(const Engine& engine, Frame frame) {
    gen_before = Generation();
    if (runs.empty()) {
        return {};
    }
    if (hint_off) {
        if (armed.load(std::memory_order_relaxed)) {
            Disarm();
        }
        ++counters.full_ops;
        return {};
    }
    if (!armed.load(std::memory_order_relaxed) || invalid || gen_before != gen_at_arm) {
        if (armed.load(std::memory_order_relaxed) && !invalid) {
            ++counters.gen_changes;
        }
        Arm();
        gen_at_arm = gen_before;
        invalid = false;
        ++counters.full_ops;
        return {};
    }
    // Pages written since the newest save: compared (their bits stay set: the next save compares
    // them again, they may differ from the newest image after the load too).
    Collect(false, &scratch_bits);
    // Pages the load will write (the undone deltas' chunks): marked dirty and unprotected now, so
    // the copy does not fault page by page; the next save compares them.
    scratch_chunks.clear();
    engine.ChunksAfter(frame, &scratch_chunks);
    std::sort(scratch_chunks.begin(), scratch_chunks.end());
    scratch_chunks.erase(std::unique(scratch_chunks.begin(), scratch_chunks.end()), scratch_chunks.end());
    const uintptr_t mask = ~(static_cast<uintptr_t>(page) - 1);
    uintptr_t lo = 0, hi = 0; // pending page range [lo, hi)
    const auto flush = [&] {
        if (hi <= lo) {
            return;
        }
        arbiter.Lock();
        for (uintptr_t a = lo; a < hi; a += page) {
            if (const Run* r = FindLocked(a)) {
                const u32 b = r->first_bit + static_cast<u32>((a - r->start) / page);
                const u64 bit = 1ULL << (b & 63);
                if ((dirty[b >> 6].fetch_or(bit, std::memory_order_relaxed) & bit) == 0) {
                    ++counters.lifted_for_load;
                }
            }
        }
        arbiter.SetAllowedLocked(ProtectionArbiter::SnapshotCpu, lo, hi - lo, kAccessReadWrite);
        arbiter.Unlock();
        lo = hi = 0;
    };
    for (const u32 c : scratch_chunks) {
        const u8* addr = nullptr;
        u32 len = 0, region = 0;
        engine.ChunkSpan(c, &addr, &len, &region);
        const uintptr_t a = reinterpret_cast<uintptr_t>(addr) & mask;
        const uintptr_t e = (reinterpret_cast<uintptr_t>(addr) + len + page - 1) & mask;
        if (hi > lo && a <= hi) {
            hi = std::max(hi, e);
        } else {
            flush();
            lo = a;
            hi = e;
        }
    }
    flush();
    return Finish(engine, scratch_bits);
}

void RegionDirtyTracker::After(bool ok, u64 missed) {
    if (!ok || Generation() != gen_before) {
        invalid = true;
    }
    counters.missed_chunks += missed;
    if (missed != 0) {
        // The deltas of earlier hinted saves may lack this change already; never trust the hint
        // again (the caller logs it and reports it at the end).
        hint_off = true;
        invalid = true;
    }
}

RegionDirtyTracker::Fault RegionDirtyTracker::OnWriteFault(uintptr_t addr) {
    const uintptr_t pg = addr & ~(static_cast<uintptr_t>(page) - 1);
    arbiter.Lock();
    const Run* r = armed.load(std::memory_order_relaxed) ? FindLocked(addr) : nullptr;
    if (r == nullptr) {
        // Not armed (Disarm / Configure ran, or a write raced the first Arm), or not in the
        // current runs: a page of this tracker (current or previous list) that this client no
        // longer denies and nobody else denies faulted while its protection was being changed.
        // The OS call is re-issued so the retry cannot fault again on a stale protection.
        // Anything else is not ours (the GPU-mapped journal / the GPU page manager decide).
        const bool mine = FindLocked(pg) != nullptr || FindIn(retired_runs, pg, page) != nullptr;
        if (mine && (arbiter.AllowedLocked(ProtectionArbiter::SnapshotCpu, pg) & kAccessWrite) != 0 &&
            (arbiter.EffectiveLocked(pg) & kAccessWrite) != 0) {
            arbiter.ResyncLocked(pg, page);
            ++counters.late_faults;
            arbiter.Unlock();
            return Fault::Retry;
        }
        arbiter.Unlock();
        return Fault::NotOurs;
    }
    const u32 b = r->first_bit + static_cast<u32>((pg - r->start) / page);
    dirty[b >> 6].fetch_or(1ULL << (b & 63), std::memory_order_relaxed);
    arbiter.SetAllowedLocked(ProtectionArbiter::SnapshotCpu, pg, page, kAccessReadWrite);
    const bool writable = (arbiter.EffectiveLocked(addr) & kAccessWrite) != 0;
    arbiter.Unlock();
    faults.fetch_add(1, std::memory_order_relaxed);
    return writable ? Fault::Retry : Fault::PassOn;
}

void RegionDirtyTracker::MarkWritten(uintptr_t addr, size_t size) {
    if (size == 0 || !armed.load(std::memory_order_acquire)) {
        return;
    }
    const uintptr_t mask = ~(static_cast<uintptr_t>(page) - 1);
    const uintptr_t end = addr + size;
    arbiter.Lock();
    if (armed.load(std::memory_order_relaxed)) {
        for (uintptr_t a = addr & mask; a < end; a += page) {
            if (const Run* r = FindLocked(a)) {
                const u32 b = r->first_bit + static_cast<u32>((a - r->start) / page);
                dirty[b >> 6].fetch_or(1ULL << (b & 63), std::memory_order_relaxed);
                ++counters.marked_backing;
            }
        }
    }
    arbiter.Unlock();
}

// ---- process-wide hooks ---------------------------------------------------------------------

namespace Detail {
std::atomic<RegionDirtyTracker*> g_guest_cpu_tracker{nullptr};
} // namespace Detail

void SetGuestCpuTracker(RegionDirtyTracker* t) {
    Detail::g_guest_cpu_tracker.store(t, std::memory_order_release);
}

bool GuestSnapshotWriteFault(uintptr_t addr, bool other_writer) {
    const CowJournal::Fault j = GuestWriteFault(addr, other_writer);
    RegionDirtyTracker* t = Detail::g_guest_cpu_tracker.load(std::memory_order_acquire);
    if (t == nullptr) {
        return j == CowJournal::Fault::Retry;
    }
    const RegionDirtyTracker::Fault c = t->OnWriteFault(addr);
    if (c == RegionDirtyTracker::Fault::NotOurs) {
        return j == CowJournal::Fault::Retry;
    }
    // The tracker read the effective protection after both clients lifted theirs.
    return c == RegionDirtyTracker::Fault::Retry;
}

} // namespace JStars::Snapshot
