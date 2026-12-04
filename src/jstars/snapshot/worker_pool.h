// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <thread>
#include <vector>
#include "jstars/snapshot/snapshot_types.h"

// A small persistent fork-join pool for the save/restore compare. The calling thread is worker 0
// and does its share; helpers spin for a short while after each job (back-to-back saves during a
// resimulation burst find them awake) and then block on an atomic wait (no CPU burned between
// frames).
namespace JStars::Snapshot {

class WorkerPool {
public:
    using JobFn = void (*)(void* ctx, unsigned worker);

    /// `threads` = total including the caller (1 = no helper threads).
    explicit WorkerPool(unsigned threads, unsigned spin_us = 300);
    ~WorkerPool();
    WorkerPool(const WorkerPool&) = delete;
    WorkerPool& operator=(const WorkerPool&) = delete;

    unsigned Size() const {
        return static_cast<unsigned>(helpers.size()) + 1;
    }

    /// Runs fn(ctx, w) for w = 0..Size()-1 (w = 0 on the caller) and returns when all are done.
    void Run(JobFn fn, void* ctx);

    /// Wakes sleeping helpers so they spin (spin_us) waiting for the next Run(). Call it early in
    /// the frame boundary (before the quiescence check / input exchange) to hide the OS wake-up
    /// latency from the save.
    void Wake();

private:
    void HelperMain(unsigned index);

    std::vector<std::thread> helpers;
    std::atomic<u32> generation{0}; // bumped once per Run()
    std::atomic<u32> signal{0};     // bumped by Run() and Wake(); helpers block on it
    std::atomic<u32> pending{0};
    std::atomic<bool> quit{false};
    JobFn job_fn = nullptr;
    void* job_ctx = nullptr;
    unsigned spin_us;
};

} // namespace JStars::Snapshot
