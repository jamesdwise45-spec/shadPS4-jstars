// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <memory>
#include <mutex>
#include <vector>
#include "jstars/snapshot/page_tracker.h"

// Rewinding guest memory that is mapped for GPU access (synctest gpu=1).
//
// GuestArbiter: the process-wide ProtectionArbiter over the guest address space (sparse, one byte
// per 4 KiB page, blocks allocated on first use). Two clients: Gpu (the GPU page manager's
// SignalImpl::Protect, which watches CPU writes for the buffer/texture caches) and Snapshot (the
// copy-on-write journal below). The page's OS protection is the AND of both.
//  - Gpu calls are pass-through: every Gpu call issues its OS protection call(s) for its whole
//    range, exactly as stock does. While no page is protected by the Snapshot client that is ONE
//    call with the Gpu's own permission (stock behaviour, bit for bit); otherwise the range is
//    split into runs of (Gpu permission AND Snapshot permission).
//  - Snapshot calls issue OS calls only for pages whose effective protection changes.
// The arbiter only exists when the synctest asks for it (JSTARS_SYNCTEST ... gpu=1) or resim netplay is
// on (GuestArbiterRequested); otherwise the
// page manager calls the OS exactly as before (one atomic load of a null pointer on its paths).
//
// CowJournal: copy-on-first-write pre-images of a set of ranges. Arm() write-protects the ranges
// (Snapshot client); the first write fault on a page copies the page as it was (the fault happens
// before the write) and lifts the Snapshot protection of that page; if the Gpu client still
// protects it the fault is passed on to the GPU handler, after which the write retries. Restore()
// lifts every Snapshot protection and writes the pre-images back through the normal guest address:
// a page the GPU caches watch faults into the GPU handler exactly like a game write, which
// invalidates the cached copy (re-upload on next use). Only pages written since Arm() cost memory.
namespace JStars::Snapshot {

class GuestArbiter final : public ProtectionArbiter {
public:
    using OsProtectFn = void (*)(uintptr_t addr, size_t size, u8 access);
    static constexpr unsigned kPageBits = 12;
    static constexpr size_t kPage = size_t{1} << kPageBits;

    explicit GuestArbiter(OsProtectFn os_protect, unsigned address_bits = 40);
    ~GuestArbiter() override;

    void SetAllowedLocked(Client c, uintptr_t addr, size_t size, u8 allowed) override;
    u8 EffectiveLocked(uintptr_t addr) const override;
    u8 AllowedLocked(Client c, uintptr_t addr) const override;
    bool Contains(uintptr_t addr) const override {
        return (addr >> address_bits) == 0;
    }
    void ResyncLocked(uintptr_t addr, size_t size) override;

    /// Pages the Snapshot client currently denies anything on.
    u64 SnapshotPages() const {
        return snapshot_pages;
    }
    /// Pages the SnapshotCpu client (resim region dirty tracker) currently denies anything on.
    u64 CpuPages() const {
        return cpu_pages;
    }
    u64 gpu_calls = 0;      // Gpu-client calls seen
    u64 gpu_split = 0;      // ... of them split because Snapshot protections were present

private:
    static constexpr unsigned kL2Bits = 16;
    u8* Block(uintptr_t page, bool create);
    const u8* Block(uintptr_t page) const;
    u8 Denied(uintptr_t page) const;
    void Os(uintptr_t first_page, uintptr_t pages, u8 access);

    OsProtectFn os_protect;
    unsigned address_bits;
    std::vector<std::unique_ptr<u8[]>> l1; // denied bits: 2 per client (bit set = denied)
    u64 snapshot_pages = 0;
    u64 cpu_pages = 0;
};

class CowJournal {
public:
    struct Range {
        uintptr_t start;
        uintptr_t end;
    };
    enum class Fault { NotOurs, Retry, PassOn };

    CowJournal(ProtectionArbiter& arbiter, size_t max_bytes, size_t page = 4096);
    ~CowJournal();
    CowJournal(const CowJournal&) = delete;
    CowJournal& operator=(const CowJournal&) = delete;

    /// Forgets the old journal, write-protects `ranges` (Snapshot client) and starts journaling.
    void Arm(std::vector<Range> ranges);
    /// Lifts every Snapshot protection; the journal is kept (Restore() still works).
    void Disarm();
    bool Armed() const {
        return armed.load(std::memory_order_acquire);
    }

    /// Fault entry. `other_writer`: the faulting thread is not game code (GPU command processor):
    /// its page is journaled but flagged, and Restore() skips it unless asked.
    Fault OnWriteFault(uintptr_t addr, bool other_writer);

    /// The other writer (GPU thread) finished a packet: the pages its faults made writable since are
    /// write-protected again, so a later game write to them faults and keeps its own pre-image.
    /// RestoreToEpoch then keeps what the GPU thread wrote and puts back what the game wrote.
    void OnOtherWritesDone();
    bool OtherPending() const {
        return other_pending.load(std::memory_order_relaxed);
    }

    /// GPU-side write of [addr, addr+len): the GPU command thread (labels, fences, semaphores,
    /// DMA), or a fence / download through the backing alias (no fault). `data` is what was
    /// written. Per-frame epochs only: a rewind puts the game's bytes back and then these writes
    /// again, in order (the GPU does not run the frames again). Any thread; never takes the
    /// arbiter lock.
    void NoteGpuWrite(uintptr_t addr, const void* data, size_t len);

    struct RestoreResult {
        u64 restored = 0;
        u64 skipped_other = 0; // pages with GPU-thread writes: those bytes kept, the rest put back
        u64 gpu_writes = 0;    // noted GPU writes laid over the restored pages
        u64 unnoted_other = 0; // GPU-thread fault with no noted write: old byte-diff merge used
        uintptr_t unnoted_addr = 0; // the first such fault address (diagnostics)
    };
    /// Disarm(), then writes every journaled pre-image back (outside the arbiter lock).
    RestoreResult Restore(bool include_other);

    size_t Pages() const {
        return entries.size();
    }
    uintptr_t PageAddr(size_t i) const {
        return entries[i].page;
    }
    bool PageByOther(size_t i) const {
        return entries[i].other;
    }
    size_t PageSize() const {
        return page;
    }

    // ---- per-frame epochs (resim netplay: rewind to any of the last saved frames) ----
    /// Arm() and start epoch `tag` (a frame number).
    void ArmEpochs(std::vector<Range> ranges, u64 tag);
    /// A frame was saved: starts epoch `tag`. The pages written since the previous epoch began are
    /// write-protected again, so their next write keeps a pre-image for this epoch. A tag equal to
    /// the newest epoch's is a no-op (nothing ran in between).
    void NewEpoch(u64 tag);
    /// Puts back every page written since epoch `tag` began (newest epoch first, so the oldest
    /// pre-image of a page wins), forgets the later epochs and empties `tag`'s; the restored pages
    /// are write-protected again. False (nothing written) when there is no epoch `tag` or a
    /// pre-image was dropped since it began (store full). GPU-thread pages only if include_other.
    bool RestoreToEpoch(u64 tag, bool include_other, RestoreResult* out);
    /// True when RestoreToEpoch(tag) would succeed now (armed, epoch there, nothing dropped since).
    /// Lets a caller refuse a rewind before it writes anything else.
    bool CanRestore(u64 tag) const;
    /// The epochs before `tag` are no longer needed; their store is reused (compacted when half full).
    void DiscardEpochsBefore(u64 tag);
    size_t EpochCount() const {
        return epochs.size();
    }
    /// Pages journaled since epoch `tag` began (0 if there is no such epoch).
    size_t PagesSince(u64 tag) const;

    // Counters of the current arm (reset by Arm()).
    u64 armed_pages = 0;  // pages write-protected at Arm()
    u64 faults = 0;       // write faults inside the armed ranges
    u64 passed_on = 0;    // ... handed to the next handler (GPU still protects / not readable)
    u64 other_faults = 0; // faults from the other writer (GPU thread)
    u64 other_pages = 0;  // pages whose first write came from the other writer
    u64 dropped = 0;      // pages not journaled because the store was full
    std::atomic<u64> gpu_noted{0}; // GPU writes noted (NoteGpuWrite)
    bool Overflow() const {
        return dropped != 0;
    }

private:
    struct Entry {
        uintptr_t page;
        bool other;
        uintptr_t fault_addr; // the faulting write's address
    };
    struct Epoch {
        u64 tag;
        size_t start;     // first entry index of this epoch
        u64 dropped;      // `dropped` when the epoch began
        size_t gpu_start; // first gpu_log index of this epoch
    };
    static constexpr size_t kGpuSmall = 64; // larger writes (downloads): their bytes at the rewind
    struct GpuWrite {
        uintptr_t addr;
        size_t len;
        std::array<u8, kGpuSmall> data; // the written bytes when len <= kGpuSmall
    };
    bool InRanges(uintptr_t addr) const;
    void Compact();     // arbiter lock held
    u8* SlabFor(size_t index); // commits on demand; null = full

    ProtectionArbiter& arbiter;
    size_t page;
    size_t max_pages;
    std::atomic<bool> armed{false};
    std::vector<Range> ranges;
    std::vector<Entry> entries;
    std::vector<Epoch> epochs;
    size_t live_start = 0; // entries before this belong to discarded epochs
    // Pages made writable without a pre-image (store full): write-protected again at the next
    // epoch, so later epochs journal them (the epochs they were dropped in cannot be restored).
    std::vector<uintptr_t> dropped_pages;
    // Pages the other writer's faults made writable since its last OnOtherWritesDone().
    std::vector<uintptr_t> other_lifted;
    std::atomic<bool> other_pending{false};
    // GPU write log (own lock: written from the GPU and scheduler threads; order arbiter -> gpu_mtx)
    std::mutex gpu_mtx;
    std::vector<GpuWrite> gpu_log;
    bool gpu_logging = false; // per-frame epochs armed (guarded by gpu_mtx, like `ranges` for Note)
    bool restoring = false; // RestoreToEpoch is copying outside the lock: no Compact()
    u8* slab = nullptr;
    size_t slab_committed = 0;
    size_t slab_reserved = 0;
};

/// Whether JSTARS_SYNCTEST asks for gpu=1, or resim netplay is on (JSTARS_NETPLAY with
/// JSTARS_NETPLAY_WINDOW > 0, unless JSTARS_NETPLAY_RESIM_GPU=0). Read once.
bool GuestArbiterRequested();
/// The resim-netplay half of GuestArbiterRequested() from the variables' values: JSTARS_NETPLAY
/// as GameLink accepts it (host, host:<port>, join:<code>, replay), WINDOW > 0, RESIM_GPU not "0", a
/// fight-state list (JSTARS_FIGHTSTATE; without it the link never leaves lockstep).
bool ResimArbiterWanted(const char* netplay, const char* window, const char* resim_gpu, const char* fightstate);
/// Creates the process-wide arbiter (page manager, before any protection call). Idempotent.
GuestArbiter* EnableGuestArbiter(GuestArbiter::OsProtectFn os_protect);

namespace Detail {
extern std::atomic<GuestArbiter*> g_guest_arbiter;
extern std::atomic<CowJournal*> g_guest_journal;
} // namespace Detail

/// Null unless EnableGuestArbiter() ran.
inline GuestArbiter* ActiveGuestArbiter() {
    return Detail::g_guest_arbiter.load(std::memory_order_acquire);
}
/// The journal the page manager's write-fault handler consults first (null = none).
inline void SetGuestJournal(CowJournal* j) {
    Detail::g_guest_journal.store(j, std::memory_order_release);
}
inline CowJournal::Fault GuestWriteFault(uintptr_t addr, bool other_writer) {
    CowJournal* j = Detail::g_guest_journal.load(std::memory_order_acquire);
    if (j == nullptr || !j->Armed()) {
        return CowJournal::Fault::NotOurs;
    }
    return j->OnWriteFault(addr, other_writer);
}
/// The GPU command processor finished a packet (liverpool.cpp): see CowJournal::OnOtherWritesDone.
/// One atomic load when nothing is pending.
/// GPU-side write to guest memory (see CowJournal::NoteGpuWrite); data null = read [addr, len).
inline void GuestGpuWrote(const void* addr, size_t len, const void* data = nullptr) {
    CowJournal* j = Detail::g_guest_journal.load(std::memory_order_acquire);
    if (j != nullptr && j->Armed()) [[unlikely]] {
        j->NoteGpuWrite(reinterpret_cast<uintptr_t>(addr), data != nullptr ? data : addr, len);
    }
}
inline void GuestGpuWritesDone() {
    CowJournal* j = Detail::g_guest_journal.load(std::memory_order_acquire);
    if (j != nullptr && j->OtherPending()) [[unlikely]] {
        j->OnOtherWritesDone();
    }
}

} // namespace JStars::Snapshot
