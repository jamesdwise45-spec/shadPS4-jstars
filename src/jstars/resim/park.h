// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <string>
#include <vector>

#include "common/types.h"
#include "jstars/resim/wake_ledger.h"

namespace JStars::Snapshot {
class Quiescence;
}

// Guest-thread parking for the synctest (and later the resim path): the kernel side.
//
// Off unless the synctest turns it on (JSTARS_SYNCTEST with quiesce=1, the default); off, every
// hook below is one relaxed atomic load. On:
//   - every guest thread whose start routine is guest code registers itself with the session's
//     Quiescence at start (pthread RunThread) and unregisters at exit. HLE service threads (start
//     routine in the emulator, e.g. the Np dispatch threads) are not registered;
//   - every blocking HLE wait (the M0 ScopedWait sites: mutex, cond, event flag, semaphore,
//     equeue, sleep, plus yield and audio output) parks the thread on entry and unparks it on
//     exit. With the gate closed (the main thread is saving or restoring at the frame boundary)
//     the exit blocks until the gate opens, inside the HLE function, before guest code runs.
//     Nested waits (a cond wait re-locking its mutex) park once, at the outermost wait;
//   - kernel object creates/destroys, mappings and thread creation are counted, so a window in
//     which any happened is not rewound (the kernel-object journal, synctest form).
namespace JStars::Park {

extern std::atomic<bool> g_on;

/// Kernel events counted while parking is on (indices into EventCounts()).
enum class KEvent : u8 {
    ObjectCreate,  // mutex, cond, semaphore, event flag, equeue
    ObjectDestroy, // the same kinds
    Map,
    Unmap,
    Protect,
    ThreadCreate,
    FileRead,
    Count,
};

struct EventCounts {
    u64 n[static_cast<size_t>(KEvent::Count)]{};
};

void Bind(Snapshot::Quiescence* q);
Snapshot::Quiescence* Bound();

void ThreadStartSlow(const char* name, u64 start_routine, u64 stack_addr, u64 stack_size);
void ThreadExitSlow();
bool EnterSlow(u8 kind, const char* what, u64 frame, u64 out0, u64 len0, u64 out1, u64 len1);
void LeaveSlow();
void NoteSlow(KEvent ev);

inline void ThreadStart(const char* name, u64 start_routine, u64 stack_addr, u64 stack_size) {
    if (g_on.load(std::memory_order_relaxed)) [[unlikely]] {
        ThreadStartSlow(name, start_routine, stack_addr, stack_size);
    }
}
inline void ThreadExit() {
    if (g_on.load(std::memory_order_relaxed)) [[unlikely]] {
        ThreadExitSlow();
    }
}
inline void Note(KEvent ev) {
    if (g_on.load(std::memory_order_relaxed)) [[unlikely]] {
        NoteSlow(ev);
    }
}

/// Park-point kinds: 0..6 are JStars::M0::Wait (run, mutex, cond, evf, sema, equeue, sleep), the
/// waits that go through M0::ScopedWait; these two are park points of their own (ScopedPark).
inline constexpr u8 kParkYield = 7; // sched_yield / pthread_yield: spin loops park here
inline constexpr u8 kParkAudio = 8; // sceAudioOutOutput(s): blocks until the port takes the buffer

/// A park point that is not an M0 wait (no census, no load-sync hook): parks the thread for its
/// scope and holds it in the destructor while the boundary copies memory. Declare it first in the
/// HLE function's body.
class ScopedPark {
public:
#if defined(__clang__) || defined(__GNUC__)
    __attribute__((always_inline))
#endif
    explicit ScopedPark(u8 kind) {
        if (g_on.load(std::memory_order_relaxed)) [[unlikely]] {
#if defined(__clang__) || defined(__GNUC__)
            const u64 frame = reinterpret_cast<u64>(__builtin_frame_address(0));
#else
            const u64 frame = 0;
#endif
            parked = EnterSlow(kind, nullptr, frame, 0, 0, 0, 0);
        }
    }
    ~ScopedPark() {
        if (parked) {
            LeaveSlow();
        }
    }
    ScopedPark(const ScopedPark&) = delete;
    ScopedPark& operator=(const ScopedPark&) = delete;

private:
    bool parked = false;
};


/// Wait objects whose host-side state a rewind must put back (event flag bits, semaphore
/// tokens). The object registers itself while parking is on; the boundary saves every
/// registered object's value with each frame and writes it back on a load (wake_ledger.h).
class SyncObject {
public:
    /// The value to keep with a saved frame (called under no lock of the object).
    virtual s64 SaveSync() = 0;
    /// Puts the saved value back and wakes the waiters it satisfies (as a set / signal would).
    virtual void LoadSync(s64 value) = 0;

protected:
    ~SyncObject() = default;
};
/// Not covered yet (review of b3cc0ae, S4; none is on the job-kick path the c2 / pf4 hangs took):
///   - pthread mutex ownership: a lock granted after the loaded frame's save to a thread still
///     held at the load keeps the host mutex; the re-run then unlocks / locks it again (EPERM or
///     a different order);
///   - pthread cond: a void wake-up becomes a spurious wake-up (legal; safe while the predicate
///     lives in guest memory);
///   - equeue user events (sceKernelTriggerUserEvent) and POSIX semaphores (PthreadSem): no
///     stamp, not a SyncObject;
///   - timed-out / canceled / deleted results inside rewound frames are never void;
///   - objects created before parking was turned on are not registered.
/// The object's constructor / destructor (no-ops while parking is off).
void RegisterSync(SyncObject* obj);
void UnregisterSync(SyncObject* obj);

WakeStamp StampWakeSlow();
bool WakeVoidSlow(const WakeStamp& s);
void WakeReturnedSlow(WakeStamp& s);
/// Stamp for a wake-up the caller hands to a waiter now (set / signal / an immediate take). It
/// is in flight (no save while any is) until the waiter calls WakeReturned.
inline WakeStamp StampWake() {
    if (g_on.load(std::memory_order_relaxed)) [[unlikely]] {
        return StampWakeSlow();
    }
    return {};
}
/// The woken thread left its wait past the parking gate (the wrapper, after the ScopedWait
/// scope), or the wait object drops a grant its waiter will not take (error result). Every
/// stamp from StampWake must get exactly one call; no-op for an empty stamp.
inline void WakeReturned(WakeStamp& s) {
    if (s.counted) [[unlikely]] {
        WakeReturnedSlow(s);
    }
}
/// Wake-ups handed out whose thread has not left its wait yet (Session::SetWakesInFlight).
u64 WakesInFlight();
/// After the wait returned (and the gate let the thread go): true when a load since the wake-up
/// went back to before it. The wait must then wait again. Counted for the stats.
inline bool WakeVoid(const WakeStamp& s) {
    return s.tick != 0 && WakeVoidSlow(s);
}

/// Boundary side (gate closed, every guest thread parked).
/// Saves the registered objects' values with `frame` and advances the wake ledger.
void SyncSaved(s64 frame);
/// Whether `frame` was saved here (a load must refuse before memory changes if not).
bool SyncHas(s64 frame);
/// A load to `frame` (after memory went back, before the gate opens): wake-ups since its save
/// become void, the objects get their values back, later frames are forgotten. False if `frame`
/// was not saved here (nothing written then).
bool SyncLoaded(s64 frame, u32* objects_restored);
/// Frames before `frame` are no longer needed.
void SyncDiscardBefore(s64 frame);
struct SyncStats {
    u64 objects = 0;        // registered now
    u64 loads = 0;          // SyncLoaded calls that restored
    u64 restored = 0;       // object values written back
    u64 void_wakes = 0;     // waits that waited again
};
SyncStats GetSyncStats();

/// Boundary side (main thread) ---------------------------------------------------------------

EventCounts Events();
/// "mutex/cond/... create 2, unmap 1" for the counters that differ between a and b ("" if none).
std::string EventDiff(const EventCounts& a, const EventCounts& b, bool include_file_reads);

/// Quiescence id of the calling thread (-1 if not registered).
int SelfId();
/// One line about a registered thread: name, state, last wait (kind, object, guest call site),
/// and for a thread that is not parked where it is now (instruction pointer sampled with a
/// brief suspend: guest module + offset, or "emulator code").
std::string Describe(int id);
/// Hash of the thread's stack from its park frame (inside the HLE wait) to the stack top, or 0
/// if unknown. Only meaningful while the thread is parked (its frames there do not move).
u64 StackHash(int id);
/// The guest-owned part of a parked thread's stack: from the slot that holds the return address
/// of the guest call into the wait (the first qword equal to the call site above the park frame)
/// up to the stack top. Below it are the HLE wait's own frames, which must never be rewritten.
/// False if unknown (not parked, no such slot within 64 KiB, or more than 4 MiB).
bool GuestStack(int id, u64* lo, u64* hi, u64* site);
/// Registered guest threads now (id, name), for logs.
std::vector<std::pair<int, std::string>> Registered();
/// Guest threads the kernel knows minus the registered ones (HLE service threads, threads
/// started before parking was on), for logs.
std::vector<std::string> Unregistered();
/// Threads the kernel knows that run guest code (start routine not in emulator code) and are not
/// registered for parking, as "name (start routine)". The calling thread (the boundary) is left
/// out. `hle`, if given, receives the unregistered HLE service threads (start in emulator code).
/// Resim must not arm while this is non-empty: such a thread writes during the copies.
std::vector<std::string> UnparkedGuest(std::vector<std::string>* hle = nullptr);
/// Game threads that started but found no free parking slot, ever (a session armed before the
/// count moved must drain).
u64 UnparkedStarts();

} // namespace JStars::Park
