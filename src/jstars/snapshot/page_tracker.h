// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <cstddef>
#include <memory>
#include <vector>
#include "jstars/snapshot/snapshot_types.h"

// Full-memory verification mode (synctest path): dirty-page tracking by write protection + fault.
//
// ProtectionArbiter: several trackers want to protect the same pages for different reasons (the
// GPU page manager watches CPU writes to GPU-cached memory; the snapshot tracker watches writes
// since the last save). Each client states what it ALLOWS on a page; the page's OS protection is
// the intersection (AND) of all clients. One client un-watching a page can therefore never
// unprotect a page another client still watches. All changes go through one lock, and OS calls
// are made only for pages whose effective protection changes, merged into runs.
//
// DirtyPageTracker: its own per-granule dirty bitmap (granule = 4 KiB or 16 KiB). Start() and
// CollectAndRearm() make every clean granule read-only for the Snapshot client; the first write
// faults, OnWriteFault() marks the granule dirty and lifts the Snapshot client's protection. If
// another client still protects the page, OnWriteFault() returns false so the next fault handler
// in the chain (the GPU one) handles it, after which the write retries and succeeds.
//
// No write is missed: CollectAndRearm() exchanges a batch of bitmap words and re-protects their
// granules under the arbiter lock, and OnWriteFault() marks + unprotects under the same lock. A
// write either lands before the re-protect (the caller copies the page after the call, so the
// copy sees it) or faults after it (and is recorded for the next collect).
namespace JStars::Snapshot {

enum Access : u8 { kAccessNone = 0, kAccessRead = 1, kAccessWrite = 2, kAccessReadWrite = 3 };

class ProtectionArbiter {
public:
    /// Snapshot: the GPU-mapped copy-on-write journal (gpu_cow.h) and the single-range tracker
    /// below. SnapshotCpu: the region dirty tracker of resim netplay (dirty_hint.h), so it never
    /// lifts or re-arms a protection the journal still needs.
    enum Client : u32 { Mapping = 0, Gpu = 1, Snapshot = 2, SnapshotCpu = 3, kClients = 4 };

    virtual ~ProtectionArbiter() = default;

    /// Client `c` allows `allowed` (Access bits) on the pages covering [addr, addr+size).
    void SetAllowed(Client c, uintptr_t addr, size_t size, u8 allowed) {
        Lock();
        SetAllowedLocked(c, addr, size, allowed);
        Unlock();
    }
    virtual void SetAllowedLocked(Client c, uintptr_t addr, size_t size, u8 allowed) = 0;
    /// Effective (intersected) access of the page containing addr.
    virtual u8 EffectiveLocked(uintptr_t addr) const = 0;
    /// What client `c` alone allows on the page containing addr.
    virtual u8 AllowedLocked(Client c, uintptr_t addr) const = 0;
    virtual bool Contains(uintptr_t addr) const = 0;
    /// Issues the OS protection call(s) for [addr, addr+size) with the effective access the
    /// arbiter holds, whether or not it believes the OS already has it. For a range whose OS
    /// protection may have been changed behind the arbiter's back (guest mprotect / map).
    virtual void ResyncLocked(uintptr_t addr, size_t size) = 0;

    void Lock() {
        while (lock_flag.test_and_set(std::memory_order_acquire)) {
            Relax();
        }
    }
    void Unlock() {
        lock_flag.clear(std::memory_order_release);
    }
    /// For diagnostics only (stall dumps): whether some thread holds the lock right now.
    bool LockedNow() const {
        return lock_flag.test(std::memory_order_relaxed);
    }

    u64 os_calls = 0;      // protect calls issued
    u64 os_pages = 0;      // pages whose protection changed

private:
    static void Relax();
    std::atomic_flag lock_flag = ATOMIC_FLAG_INIT;
};

/// Arbiter over one contiguous host range (the host tests, and the model for the fork's version
/// which keys the same per-page state by guest page in a multi-level table).
class RangeArbiter final : public ProtectionArbiter {
public:
    using OsProtectFn = bool (*)(void* addr, size_t size, u8 access);
    static bool DefaultOsProtect(void* addr, size_t size, u8 access);

    RangeArbiter(void* base, size_t size, size_t page_size = 4096,
                 OsProtectFn os_protect = &RangeArbiter::DefaultOsProtect);

    void SetAllowedLocked(Client c, uintptr_t addr, size_t size, u8 allowed) override;
    u8 EffectiveLocked(uintptr_t addr) const override;
    u8 AllowedLocked(Client c, uintptr_t addr) const override;
    bool Contains(uintptr_t addr) const override {
        return addr >= base && addr < base + size;
    }
    void ResyncLocked(uintptr_t addr, size_t size) override;
    size_t PageSize() const {
        return page_size;
    }

private:
    static u8 Intersect(u8 wishes);
    uintptr_t base;
    size_t size;
    size_t page_size;
    OsProtectFn os_protect;
    std::vector<u8> wish;      // 2 bits per client (4 clients); all-allowed initially
    std::vector<u8> effective; // last protection applied to the OS
};

class DirtyPageTracker {
public:
    DirtyPageTracker(ProtectionArbiter& arbiter, void* base, size_t size, size_t granule);

    /// Marks everything clean and write-protects it (Snapshot client).
    void Start();
    /// Lifts the Snapshot client's protection everywhere.
    void Stop();

    /// Fault entry (from the fault handler chain): true = retry the access now.
    bool OnWriteFault(void* addr);

    /// Appends the dirty granule indices to `out`, marks them clean and write-protects them.
    /// Returns how many were appended.
    size_t CollectAndRearm(std::vector<u32>* out);

    bool IsDirty(size_t granule) const;
    size_t Granules() const {
        return granules;
    }
    size_t Granule() const {
        return granule;
    }
    u8* GranuleAddr(size_t g) const {
        return reinterpret_cast<u8*>(base + g * granule);
    }
    u64 Faults() const {
        return faults.load(std::memory_order_relaxed);
    }

private:
    ProtectionArbiter& arbiter;
    uintptr_t base;
    size_t size;
    size_t granule;
    size_t granules;
    std::unique_ptr<std::atomic<u64>[]> dirty;
    size_t words;
    std::atomic<u64> faults{0};
};

/// Host-only helper: routes write faults of this process to `tracker` (Windows vectored
/// exception handler / POSIX SIGSEGV). The fork uses Core::Signals instead.
bool InstallHostFaultHandler(DirtyPageTracker* tracker);
/// Same, for any write-fault consumer: fn(ctx, addr) true = retry the access now.
using HostWriteFaultFn = bool (*)(void* ctx, void* addr);
bool InstallHostWriteFaultHook(HostWriteFaultFn fn, void* ctx);
void RemoveHostFaultHandler();

} // namespace JStars::Snapshot
