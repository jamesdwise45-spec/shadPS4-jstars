// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <unordered_map>
#include <vector>
#include "jstars/snapshot/snapshot_types.h"

// Kernel-object journal.
//
// Kernel objects (mutex, condvar, event flag, semaphore...) are host heap objects whose pointers
// live in guest memory. Rewinding guest memory across a create or destroy would leave a dangling
// pointer (destroy rewound: guest holds a pointer to freed memory) or a leak (create rewound: the
// guest forgot an object that still exists).
//
// The journal tags every create/destroy with the frame it happens in (events between boundary F
// and boundary F+1 belong to frame F) and:
//   - defers destruction while the frame it happened in can still be rolled back (the object
//     stays allocated, the guest just stopped using it);
//   - on Restore(F): destroys for real every object created in frames >= F (the restored memory
//     never saw them) and cancels deferred destroys from frames >= F (the restored memory still
//     uses those objects);
//   - on DiscardBefore(F): frames < F are final, so their deferred destroys are executed.
// The host hook calls OnDestroy() instead of destroying; if it returns false (no session, or the
// object is not deferrable), the host destroys immediately as before.
//
// Sync-object STATE: the host objects also hold state the guest cannot see in its memory (event
// flag bit pattern, semaphore count, mutex owner and recursion, waiter counts). A restore that
// rewinds guest memory but not this state can wake or starve a worker. CaptureSync(F) at every
// save records each live object's state through a SyncObjectAccess; RestoreSync(F) after a load
// writes back the restorable fields and asserts the others (waiters are threads, they cannot be
// restored; with the quiescence rule they must be the same parked workers as at F).
namespace JStars::Snapshot {

enum class KObjKind : u8 { Mutex, Cond, EventFlag, Semaphore, Mapping, File, Other };

/// Kind-specific state. EventFlag: restore[0] = bit pattern, expect[0] = waiters.
/// Semaphore: restore[0] = count, expect[0] = waiters. Mutex: expect[0] = owner thread id
/// (0 = free), expect[1] = recursion count, restore = none. Cond: expect[0] = waiters.
struct SyncState {
    u64 restore[2] = {0, 0};
    u64 expect[2] = {0, 0};
    bool operator==(const SyncState& o) const {
        return restore[0] == o.restore[0] && restore[1] == o.restore[1] &&
               expect[0] == o.expect[0] && expect[1] == o.expect[1];
    }
};

/// Host side: reads / writes the state of the fork's sync objects (lock the object inside).
class SyncObjectAccess {
public:
    virtual ~SyncObjectAccess() = default;
    /// False if the object has no capturable state (mappings, files).
    virtual bool Capture(KObjKind kind, u64 handle, SyncState* out) = 0;
    virtual void Restore(KObjKind kind, u64 handle, const SyncState& state) = 0;
};

class KObjectJournal {
public:
    /// Performs the real destruction (the fork's existing delete path).
    using DestroyFn = void (*)(void* ctx, KObjKind kind, u64 handle);

    void SetDestroyer(DestroyFn fn, void* ctx) {
        destroy = fn;
        destroy_ctx = ctx;
    }

    /// Session on/off. Off: OnCreate ignores, OnDestroy returns false (destroy immediately).
    void SetActive(bool on);
    bool Active() const {
        return active;
    }

    /// The boundary of `frame` was reached: later events belong to `frame`.
    void BeginFrame(Frame frame) {
        current = frame;
    }

    /// An object that existed before the session started (so it is part of the live set).
    void Track(KObjKind kind, u64 handle);
    void OnCreate(KObjKind kind, u64 handle);
    /// Returns true if destruction is deferred (caller must not destroy).
    bool OnDestroy(KObjKind kind, u64 handle);

    /// Memory was restored to the boundary of `frame`.
    void Restore(Frame frame);
    /// Frames < `frame` can no longer be restored to.
    void DiscardBefore(Frame frame);
    /// Session end: execute every deferred destroy, forget the rest.
    void Flush();

    void SetSyncAccess(SyncObjectAccess* access) {
        sync = access;
    }
    /// At save of `frame` (after BeginFrame): records the state of every live object.
    void CaptureSync(Frame frame);
    /// After Restore(frame): writes back restorable fields, asserts the expected ones.
    /// Returns SyncStateMismatch (and the handle in *offender) on the first mismatch; every
    /// restorable field is written back regardless.
    Status RestoreSync(Frame frame, u64* offender = nullptr);
    size_t LiveObjects() const {
        return live.size();
    }

    struct Counters {
        u64 creates = 0, destroys = 0, deferred = 0, undo_destroys = 0, revived = 0;
        u64 sync_restored = 0, sync_mismatches = 0;
    };
    const Counters& Stats() const {
        return counters;
    }
    size_t PendingEvents() const {
        return events.size();
    }

private:
    struct Event {
        Frame frame;
        KObjKind kind;
        bool create; // false = deferred destroy
        u64 handle;
    };
    void Destroy(KObjKind kind, u64 handle);

    struct SyncEntry {
        u64 handle;
        KObjKind kind;
        SyncState state;
    };
    struct SyncFrame {
        Frame frame;
        std::vector<SyncEntry> entries;
    };
    std::vector<Event> events; // in order of occurrence
    std::unordered_map<u64, KObjKind> live; // allocated objects (deferred destroys included)
    std::vector<SyncFrame> sync_frames;
    SyncObjectAccess* sync = nullptr;
    Frame current = 0;
    bool active = false;
    DestroyFn destroy = nullptr;
    void* destroy_ctx = nullptr;
    Counters counters;
};

} // namespace JStars::Snapshot
