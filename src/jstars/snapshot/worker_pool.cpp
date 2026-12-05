// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <chrono>
#include "jstars/snapshot/worker_pool.h"

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#define JSTARS_SNAPSHOT_PAUSE() _mm_pause()
#else
#define JSTARS_SNAPSHOT_PAUSE() std::this_thread::yield()
#endif

namespace JStars::Snapshot {

WorkerPool::WorkerPool(unsigned threads, unsigned spin_us_) : spin_us(spin_us_) {
    if (threads == 0) {
        threads = 1;
    }
    slots.reset(new Slot[threads]);
    for (unsigned i = 1; i < threads; ++i) {
        helpers.emplace_back([this, i] { HelperMain(i); });
    }
}

WorkerPool::~WorkerPool() {
    quit.store(true, std::memory_order_seq_cst);
    for (unsigned i = 1; i < Size(); ++i) {
        slots[i].job.fetch_add(1, std::memory_order_seq_cst);
        slots[i].signal.fetch_add(1, std::memory_order_seq_cst);
        slots[i].signal.notify_all();
    }
    for (std::thread& t : helpers) {
        t.join();
    }
}

// The signal bump and the sleeping check are seq_cst, as are the helper's sleeping store and its
// re-check of the signal: either the helper sees the new signal before it waits, or this sees it
// sleeping and issues the OS wake. A spinning helper costs no system call.
void WorkerPool::Signal(Slot& s) {
    s.signal.fetch_add(1, std::memory_order_seq_cst);
    if (s.sleeping.load(std::memory_order_seq_cst)) {
        s.signal.notify_one();
    }
}

void WorkerPool::Wake(unsigned width, unsigned spin) {
    width = width == 0 ? Size() : std::min(width, Size());
    const unsigned s = spin == kDefaultSpin ? spin_us : spin;
    for (unsigned i = 1; i < width; ++i) {
        slots[i].wake_spin.store(s, std::memory_order_relaxed);
        Signal(slots[i]);
    }
}

void WorkerPool::Run(JobFn fn, void* ctx, unsigned width, unsigned spin_after) {
    width = width == 0 ? Size() : std::min(width, Size());
    if (width <= 1) {
        fn(ctx, 0);
        return;
    }
    job_fn = fn;
    job_ctx = ctx;
    job_spin = spin_after == kDefaultSpin ? spin_us : spin_after;
    pending.store(width - 1, std::memory_order_relaxed);
    for (unsigned i = 1; i < width; ++i) {
        slots[i].job.fetch_add(1, std::memory_order_release);
        Signal(slots[i]);
    }
    fn(ctx, 0);
    while (pending.load(std::memory_order_acquire) != 0) {
        JSTARS_SNAPSHOT_PAUSE();
    }
}

namespace {
thread_local bool t_pool_helper = false;
}
bool IsPoolHelperThread() {
    return t_pool_helper;
}

void WorkerPool::HelperMain(unsigned index) {
    t_pool_helper = true;
    using Clock = std::chrono::steady_clock;
    Slot& slot = slots[index];
    // Job is 0 until the first Run() that names this helper; a helper that starts late still sees
    // that Run.
    u32 seen_job = 0;
    u32 seen_signal = 0;
    unsigned spin = 0; // block at once until the first signal
    for (;;) {
        auto deadline = Clock::now() + std::chrono::microseconds(spin);
        int polls = 0;
        for (;;) {
            const u32 j = slot.job.load(std::memory_order_acquire);
            if (j != seen_job) {
                seen_job = j;
                seen_signal = slot.signal.load(std::memory_order_acquire); // the Run's own bump
                break;
            }
            if (const u32 sig = slot.signal.load(std::memory_order_acquire); sig != seen_signal) {
                // A Wake(): spin for the time it asked for, from now.
                seen_signal = sig;
                deadline = Clock::now() +
                           std::chrono::microseconds(slot.wake_spin.load(std::memory_order_relaxed));
                continue;
            }
            JSTARS_SNAPSHOT_PAUSE();
            if ((++polls & 63) != 0 || Clock::now() < deadline) {
                continue;
            }
            // Spin time over: block until the next signal.
            slot.sleeping.store(true, std::memory_order_seq_cst);
            if (slot.signal.load(std::memory_order_seq_cst) == seen_signal) {
                slot.signal.wait(seen_signal, std::memory_order_seq_cst);
            }
            slot.sleeping.store(false, std::memory_order_relaxed);
            deadline = Clock::now(); // woken without a Wake spin (or spuriously): block again
        }
        if (quit.load(std::memory_order_acquire)) {
            return;
        }
        // Read before `pending` is released: the next Run may change it.
        const unsigned after = job_spin;
        job_fn(job_ctx, index);
        pending.fetch_sub(1, std::memory_order_acq_rel);
        spin = after;
    }
}

} // namespace JStars::Snapshot
