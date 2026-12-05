// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <memory>
#include <thread>
#include <vector>
#include "jstars/snapshot/snapshot_types.h"

// A small persistent fork-join pool for the save/restore compare. The calling thread is worker 0
// and does its share. Each job names its width (how many workers take part, caller included):
// only helpers 1..width-1 are signalled, every other helper stays blocked. After a job a helper
// spins for the job's spin time (0 = none) so a back-to-back job finds it awake, then blocks on
// its own wait word (an OS wait, no CPU burned between frames). Wake() lets the first helpers spin
// ahead of a job to hide the OS wake-up latency.
namespace JStars::Snapshot {

/// True on a WorkerPool helper thread (diagnostics: the hang diag's write watch exempts them).
bool IsPoolHelperThread();

class WorkerPool {
public:
    using JobFn = void (*)(void* ctx, unsigned worker);
    static constexpr unsigned kDefaultSpin = ~0u; // the constructor's spin_us

    /// `threads` = total including the caller (1 = no helper threads). `spin_us`: spin after a job
    /// and after a Wake() when the call does not name one.
    explicit WorkerPool(unsigned threads, unsigned spin_us = 300);
    ~WorkerPool();
    WorkerPool(const WorkerPool&) = delete;
    WorkerPool& operator=(const WorkerPool&) = delete;

    unsigned Size() const {
        return static_cast<unsigned>(helpers.size()) + 1;
    }

    /// Runs fn(ctx, w) for w = 0..width-1 (w = 0 on the caller; width 0 = Size(), clamped to
    /// Size()) and returns when all are done. The helpers that ran spin `spin_after_us`
    /// afterwards, then block.
    void Run(JobFn fn, void* ctx, unsigned width = 0, unsigned spin_after_us = kDefaultSpin);

    /// Wakes helpers 1..width-1 (0 = all) so they spin for `spin_us` waiting for the next Run().
    /// Call it early in the frame boundary (before the quiescence check / input exchange) to hide
    /// the OS wake-up latency from the save.
    void Wake(unsigned width = 0, unsigned spin_us = kDefaultSpin);

private:
    struct alignas(64) Slot {
        std::atomic<u32> job{0};       // bumped by Run() for a helper that takes part
        std::atomic<u32> signal{0};    // bumped by Run() and Wake(); the helper blocks on it
        std::atomic<u32> wake_spin{0}; // spin asked for by the last Wake()
        std::atomic<bool> sleeping{false};
    };
    void HelperMain(unsigned index);
    void Signal(Slot& s);

    std::vector<std::thread> helpers;
    std::unique_ptr<Slot[]> slots; // index = worker (slot 0 unused)
    std::atomic<u32> pending{0};
    std::atomic<bool> quit{false};
    JobFn job_fn = nullptr;
    void* job_ctx = nullptr;
    unsigned job_spin = 0;
    unsigned spin_us;
};

} // namespace JStars::Snapshot
