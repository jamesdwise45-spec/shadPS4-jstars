// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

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
    for (unsigned i = 1; i < threads; ++i) {
        helpers.emplace_back([this, i] { HelperMain(i); });
    }
}

WorkerPool::~WorkerPool() {
    quit.store(true, std::memory_order_release);
    generation.fetch_add(1, std::memory_order_acq_rel);
    signal.fetch_add(1, std::memory_order_acq_rel);
    signal.notify_all();
    for (std::thread& t : helpers) {
        t.join();
    }
}

void WorkerPool::Wake() {
    signal.fetch_add(1, std::memory_order_release);
    signal.notify_all();
}

void WorkerPool::Run(JobFn fn, void* ctx) {
    if (helpers.empty()) {
        fn(ctx, 0);
        return;
    }
    job_fn = fn;
    job_ctx = ctx;
    pending.store(static_cast<u32>(helpers.size()), std::memory_order_relaxed);
    generation.fetch_add(1, std::memory_order_release);
    signal.fetch_add(1, std::memory_order_release);
    signal.notify_all();
    fn(ctx, 0);
    while (pending.load(std::memory_order_acquire) != 0) {
        JSTARS_SNAPSHOT_PAUSE();
    }
}

void WorkerPool::HelperMain(unsigned index) {
    // Generation is 0 until the first Run(); a helper that starts late must still see that Run.
    u32 seen = 0;
    for (;;) {
        // Spin for spin_us, then block on `signal`; a Wake() (or a Run) restarts the spin.
        auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(spin_us);
        int polls = 0;
        for (;;) {
            const u32 g = generation.load(std::memory_order_acquire);
            if (g != seen) {
                seen = g;
                break;
            }
            JSTARS_SNAPSHOT_PAUSE();
            if ((++polls & 63) == 0 && std::chrono::steady_clock::now() > deadline) {
                const u32 s = signal.load(std::memory_order_acquire);
                if (generation.load(std::memory_order_acquire) == seen) {
                    signal.wait(s, std::memory_order_acquire);
                }
                deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(spin_us);
            }
        }
        if (quit.load(std::memory_order_acquire)) {
            return;
        }
        job_fn(job_ctx, index);
        pending.fetch_sub(1, std::memory_order_acq_rel);
    }
}

} // namespace JStars::Snapshot
