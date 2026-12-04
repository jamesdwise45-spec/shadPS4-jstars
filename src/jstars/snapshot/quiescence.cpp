// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <chrono>
#include <thread>
#include "jstars/snapshot/quiescence.h"

namespace JStars::Snapshot {

Quiescence::Quiescence() = default;

int Quiescence::Register(std::string name) {
    for (u32 i = 0; i < kMaxWorkers; ++i) {
        bool expected = false;
        if (!slots[i].used.load() && slots[i].used.compare_exchange_strong(expected, true)) {
            slots[i].name = std::move(name);
            slots[i].seq.store(0, std::memory_order_release);
            u32 hw = high_water.load();
            while (hw < i + 1 && !high_water.compare_exchange_weak(hw, i + 1)) {
            }
            return static_cast<int>(i);
        }
    }
    return -1;
}

void Quiescence::Unregister(int id) {
    if (id >= 0 && static_cast<u32>(id) < kMaxWorkers) {
        slots[id].used.store(false, std::memory_order_release);
    }
}

u32 Quiescence::WorkerCount() const {
    u32 n = 0;
    for (u32 i = 0; i < high_water.load(); ++i) {
        n += slots[i].used.load() ? 1 : 0;
    }
    return n;
}

void Quiescence::Park(int id, u64 call_site, u64 rsp) {
    Slot& s = slots[id];
    s.call_site.store(call_site, std::memory_order_relaxed);
    s.rsp.store(rsp, std::memory_order_relaxed);
    const u64 q = s.seq.load(std::memory_order_relaxed);
    s.seq.store((q | 1) == q ? q + 2 : q + 1, std::memory_order_release); // -> odd
}

void Quiescence::Unpark(int id) {
    Slot& s = slots[id];
    const u64 q = s.seq.load(std::memory_order_relaxed);
    if (q & 1) {
        s.seq.store(q + 1, std::memory_order_release); // -> even
    }
}

bool Quiescence::ReadSlot(u32 i, u64* seq, ParkSite* site) const {
    const Slot& s = slots[i];
    const u64 a = s.seq.load(std::memory_order_acquire);
    if ((a & 1) == 0) {
        *seq = a;
        return false;
    }
    site->call_site = s.call_site.load(std::memory_order_relaxed);
    site->rsp = s.rsp.load(std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_acquire);
    const u64 b = s.seq.load(std::memory_order_relaxed);
    *seq = a;
    return a == b;
}

u64 Quiescence::Now() const {
    if (clock.now_us) {
        return clock.now_us(clock.ctx);
    }
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count());
}

void Quiescence::Pause() const {
    if (clock.pause) {
        clock.pause(clock.ctx);
    } else {
        std::this_thread::yield();
    }
}

Status Quiescence::Begin(u64 timeout_us, Token* token, int* offender) const {
    const u64 start = Now();
    for (;;) {
        bool all = true;
        token->workers = high_water.load(std::memory_order_acquire);
        for (u32 i = 0; i < token->workers; ++i) {
            token->seq[i] = 0;
            token->site[i] = {};
            if (!slots[i].used.load(std::memory_order_acquire)) {
                continue;
            }
            if (!ReadSlot(i, &token->seq[i], &token->site[i])) {
                all = false;
                if (offender) {
                    *offender = static_cast<int>(i);
                }
                break;
            }
        }
        if (all) {
            return Status::Ok;
        }
        if (Now() - start >= timeout_us) {
            return Status::WorkerNotParked;
        }
        Pause();
    }
}

Status Quiescence::End(const Token& token, int* offender) const {
    for (u32 i = 0; i < token.workers; ++i) {
        if (!slots[i].used.load(std::memory_order_acquire)) {
            continue;
        }
        if (slots[i].seq.load(std::memory_order_acquire) != token.seq[i]) {
            if (offender) {
                *offender = static_cast<int>(i);
            }
            return Status::WorkerRaced;
        }
    }
    return Status::Ok;
}

void Quiescence::RecordFrame(Frame frame, const Token& token) {
    history.push_back(FrameSites{frame, token});
}

Status Quiescence::CheckRestore(Frame frame, u64 timeout_us, Token* token, int* offender) const {
    const FrameSites* at = nullptr;
    for (const FrameSites& f : history) {
        if (f.frame == frame) {
            at = &f;
        }
    }
    if (!at) {
        return Status::FrameNotSaved;
    }
    if (const Status st = Begin(timeout_us, token, offender); st != Status::Ok) {
        return st;
    }
    const u32 n = std::max(token->workers, at->token.workers);
    for (u32 i = 0; i < n; ++i) {
        const bool used_now = i < token->workers && slots[i].used.load();
        const ParkSite now = i < token->workers ? token->site[i] : ParkSite{};
        const ParkSite then = i < at->token.workers ? at->token.site[i] : ParkSite{};
        if (used_now && !(now == then)) {
            if (offender) {
                *offender = static_cast<int>(i);
            }
            return Status::WorkerSiteMismatch;
        }
    }
    return Status::Ok;
}

void Quiescence::DiscardBefore(Frame frame) {
    // Keep the newest record even if older than `frame` (the engine keeps its newest frame too).
    size_t keep_from = 0;
    while (keep_from + 1 < history.size() && history[keep_from].frame < frame) {
        ++keep_from;
    }
    history.erase(history.begin(), history.begin() + keep_from);
}

void Quiescence::DropAfter(Frame frame) {
    while (!history.empty() && history.back().frame > frame) {
        history.pop_back();
    }
}

} // namespace JStars::Snapshot
