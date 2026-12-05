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
            Slot& s = slots[i];
            s.ready.store(false, std::memory_order_relaxed);
            s.name = std::move(name);
            s.leaving.store(false, std::memory_order_relaxed);
            s.held.store(false, std::memory_order_relaxed);
            s.depth = 0;
            s.idle_n.store(0, std::memory_order_relaxed); // a new thread: nothing learned
            s.seq.store(0, std::memory_order_release);
            s.ready.store(true, std::memory_order_release);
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
        slots[id].ready.store(false, std::memory_order_relaxed);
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

std::string Quiescence::Name(int id) const {
    if (id < 0 || static_cast<u32>(id) >= kMaxWorkers ||
        !slots[id].ready.load(std::memory_order_acquire)) {
        return {};
    }
    return slots[id].name;
}

Quiescence::SlotState Quiescence::State(int id) const {
    if (id < 0 || static_cast<u32>(id) >= kMaxWorkers || !slots[id].used.load()) {
        return SlotState::Free;
    }
    const Slot& s = slots[id];
    if (s.held.load()) {
        return SlotState::Held;
    }
    if (s.leaving.load()) {
        return SlotState::Leaving;
    }
    return (s.seq.load() & 1) ? SlotState::Parked : SlotState::Running;
}

ParkSite Quiescence::Site(int id) const {
    if (id < 0 || static_cast<u32>(id) >= kMaxWorkers) {
        return {};
    }
    return {slots[id].call_site.load(std::memory_order_relaxed),
            slots[id].rsp.load(std::memory_order_relaxed)};
}

bool Quiescence::Park(int id, u64 call_site, u64 rsp, const OutRange* outs, u32 out_count) {
    Slot& s = slots[id];
    if (s.depth++ > 0) {
        return false; // nested wait: already parked at the outer one
    }
    s.call_site.store(call_site, std::memory_order_relaxed);
    s.rsp.store(rsp, std::memory_order_relaxed);
    for (u32 k = 0; k < kMaxOut; ++k) {
        const bool have = outs != nullptr && k < out_count;
        s.outs[k * 2].store(have ? outs[k].addr : 0, std::memory_order_relaxed);
        s.outs[k * 2 + 1].store(have ? outs[k].size : 0, std::memory_order_relaxed);
    }
    const u64 q = s.seq.load(std::memory_order_relaxed);
    // -> odd. seq_cst: a boundary that reads "parked" also reads the site written above.
    s.seq.store((q | 1) == q ? q + 2 : q + 1, std::memory_order_seq_cst);
    return true;
}

void Quiescence::Unpark(int id) {
    Slot& s = slots[id];
    if (s.depth == 0 || --s.depth > 0) {
        return; // not parked, or leaving a nested wait (still inside the outer one)
    }
    u64 q = s.seq.load(std::memory_order_relaxed);
    if ((q & 1) == 0) {
        return;
    }
    if (!gate_on.load(std::memory_order_relaxed)) {
        s.seq.store(q + 1, std::memory_order_release); // -> even
        return;
    }
    // Dekker pair with Close(): this thread publishes "leaving" then reads the gate; the boundary
    // publishes "closed" then reads "leaving". At least one of them sees the other's store, so a
    // boundary that saw this slot parked and not leaving is sure the thread will be held here.
    for (;;) {
        s.leaving.store(true, std::memory_order_seq_cst);
        if (!closed.load(std::memory_order_seq_cst) ||
            closer.load(std::memory_order_relaxed) == id) {
            break;
        }
        // Held: still parked for the boundary (odd), but the counter moved: it woke.
        q += 2;
        s.seq.store(q, std::memory_order_seq_cst);
        s.held.store(true, std::memory_order_relaxed);
        s.leaving.store(false, std::memory_order_seq_cst);
        holds.fetch_add(1, std::memory_order_relaxed);
        {
            std::unique_lock lk{gate_mutex};
            gate_cv.wait(lk, [&] { return !closed.load(std::memory_order_seq_cst); });
        }
        s.held.store(false, std::memory_order_relaxed);
        // Loop: publish "leaving" again before the check, the gate may close again at once.
    }
    s.seq.store(q + 1, std::memory_order_seq_cst); // -> even: runs guest code from here
    s.leaving.store(false, std::memory_order_seq_cst);
}

void Quiescence::EnableGate(bool on) {
    gate_on.store(on, std::memory_order_seq_cst);
    if (!on) {
        Release();
    }
}

void Quiescence::Close(int self) {
    if (!gate_on.load(std::memory_order_relaxed)) {
        return;
    }
    std::scoped_lock lk{gate_mutex};
    closer.store(self, std::memory_order_relaxed);
    closed.store(true, std::memory_order_seq_cst);
}

void Quiescence::Release() {
    {
        std::scoped_lock lk{gate_mutex};
        if (!closed.load(std::memory_order_seq_cst)) {
            return;
        }
        closed.store(false, std::memory_order_seq_cst);
        closer.store(-1, std::memory_order_relaxed);
    }
    gate_cv.notify_all();
}

bool Quiescence::ReadSlot(u32 i, u64* seq, ParkSite* site) const {
    const Slot& s = slots[i];
    if (s.leaving.load(std::memory_order_seq_cst)) {
        *seq = s.seq.load(std::memory_order_seq_cst);
        return false; // on its way out of the wait (held next, or back in guest code)
    }
    const u64 a = s.seq.load(std::memory_order_seq_cst);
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

Status Quiescence::Begin(u64 timeout_us, Token* token, int* offender, int self) {
    Close(self);
    const u64 start = Now();
    for (;;) {
        bool all = true;
        token->workers = high_water.load(std::memory_order_acquire);
        token->self = self;
        for (u32 i = 0; i < token->workers; ++i) {
            token->seq[i] = 0;
            token->site[i] = {};
            if (!slots[i].used.load(std::memory_order_acquire) || static_cast<int>(i) == self) {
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
            Release();
            return Status::WorkerNotParked;
        }
        Pause();
    }
}

void Quiescence::PauseFor(u64 us) const {
    const u64 t0 = Now();
    while (Now() - t0 < us) {
        Pause();
    }
}

Status Quiescence::SettleWakes(u64 (*busy)(), u64 timeout_us, u64 pause_us, Token* token, int* offender,
                               int self, u32* tries) {
    const u64 start = Now();
    u32 n = 0;
    while (busy() != 0) {
        if (Now() - start + pause_us >= timeout_us) {
            Release();
            if (tries) {
                *tries = n;
            }
            return Status::WorkerNotParked;
        }
        ++n;
        Release();
        PauseFor(pause_us);
        const u64 left = timeout_us - std::min(timeout_us, Now() - start);
        if (const Status st = Begin(left, token, offender, self); st != Status::Ok) {
            if (tries) {
                *tries = n;
            }
            return st;
        }
    }
    if (tries) {
        *tries = n;
    }
    return Status::Ok;
}

bool Quiescence::SameSites(const Token& a, const Token& b, int self, bool same_seq) {
    const u32 n = std::max(a.workers, b.workers);
    for (u32 i = 0; i < n; ++i) {
        if (static_cast<int>(i) == self) {
            continue;
        }
        const ParkSite x = i < a.workers ? a.site[i] : ParkSite{};
        const ParkSite y = i < b.workers ? b.site[i] : ParkSite{};
        if (!(x == y)) {
            return false;
        }
        const u64 sx = i < a.workers ? a.seq[i] : 0;
        const u64 sy = i < b.workers ? b.seq[i] : 0;
        if (same_seq && sx != sy) {
            return false;
        }
    }
    return true;
}

Status Quiescence::BeginSettled(u64 timeout_us, u64 settle_us, Token* token, int* offender,
                                int self, bool* settled) {
    if (settled) {
        *settled = false;
    }
    const u64 start = Now();
    if (const Status st = Begin(timeout_us, token, offender, self); st != Status::Ok) {
        return st;
    }
    if (!gate_on.load(std::memory_order_relaxed) || settle_us == 0) {
        return Status::Ok;
    }
    if (learn_idle && AtLearnedIdle(*token, self)) {
        ++fast_settles;
        if (settled) {
            *settled = true;
        }
        return Status::Ok;
    }
    Token prev = *token;
    for (;;) {
        const u64 spent = Now() - start;
        if (spent + settle_us >= timeout_us) {
            return Status::Ok; // parked (gate closed), not proven settled
        }
        Release();
        PauseFor(settle_us);
        const u64 left = timeout_us - std::min(timeout_us, Now() - start);
        if (const Status st = Begin(left, token, offender, self); st != Status::Ok) {
            return st;
        }
        if (SameSites(prev, *token, self, true)) {
            ++full_settles;
            if (learn_idle) {
                LearnIdle(*token, self);
            }
            if (settled) {
                *settled = true;
            }
            return Status::Ok;
        }
        prev = *token;
    }
}

bool Quiescence::AtLearnedIdle(const Token& token, int self) const {
    for (u32 i = 0; i < token.workers; ++i) {
        const Slot& s = slots[i];
        if (static_cast<int>(i) == self || !s.used.load(std::memory_order_acquire)) {
            continue;
        }
        // Woken during the gate and held: it has work to do, so not idle.
        if (s.held.load(std::memory_order_seq_cst) || s.leaving.load(std::memory_order_seq_cst)) {
            return false;
        }
        const u32 n = std::min<u32>(s.idle_n.load(std::memory_order_acquire), s.idle.size());
        bool known = false;
        for (u32 k = 0; k < n && !known; ++k) {
            known = s.idle[k] == token.site[i];
        }
        if (!known || token.site[i].call_site == 0) {
            return false;
        }
    }
    return true;
}

void Quiescence::LearnIdle(const Token& token, int self) {
    for (u32 i = 0; i < token.workers; ++i) {
        Slot& s = slots[i];
        if (static_cast<int>(i) == self || !s.used.load(std::memory_order_acquire) ||
            token.site[i].call_site == 0) {
            continue;
        }
        const u32 n = std::min<u32>(s.idle_n.load(std::memory_order_acquire), s.idle.size());
        bool known = false;
        for (u32 k = 0; k < n && !known; ++k) {
            known = s.idle[k] == token.site[i];
        }
        if (known) {
            continue;
        }
        if (n < s.idle.size()) {
            s.idle[n] = token.site[i];
            s.idle_n.store(n + 1, std::memory_order_release);
        } else {
            s.idle[s.idle_next] = token.site[i]; // full: replace round-robin
            s.idle_next = (s.idle_next + 1) % static_cast<u32>(s.idle.size());
        }
    }
}

Status Quiescence::End(const Token& token, int* offender, OverlapFn overlap, void* overlap_ctx,
                       u32* woke) const {
    const bool gated = gate_on.load(std::memory_order_relaxed) && Closed();
    u32 held_wakes = 0;
    Status result = Status::Ok;
    for (u32 i = 0; i < token.workers; ++i) {
        const Slot& s = slots[i];
        if (!s.used.load(std::memory_order_acquire) || static_cast<int>(i) == token.self) {
            continue;
        }
        const u64 now = s.seq.load(std::memory_order_seq_cst);
        if (now == token.seq[i]) {
            continue;
        }
        bool raced = true;
        if (gated && (now & 1) == 1 && (token.seq[i] & 1) == 1) {
            // Woke during the copy and is held: it ran no guest code. Its wait function may have
            // written its outputs before reaching the gate.
            ++held_wakes;
            raced = false;
            for (u32 k = 0; k < kMaxOut; ++k) {
                const u64 addr = s.outs[k * 2].load(std::memory_order_relaxed);
                const u64 size = s.outs[k * 2 + 1].load(std::memory_order_relaxed);
                if (addr != 0 && size != 0 &&
                    (overlap == nullptr || overlap(overlap_ctx, addr, size))) {
                    raced = true;
                }
            }
        }
        if (raced && result == Status::Ok) {
            result = Status::WorkerRaced;
            if (offender) {
                *offender = static_cast<int>(i);
            }
        }
    }
    if (woke) {
        *woke = held_wakes;
    }
    return result;
}

void Quiescence::RecordFrame(Frame frame, const Token& token) {
    while (!history.empty() && history.back().frame >= frame) {
        history.pop_back();
    }
    history.push_back(FrameSites{frame, token});
}

const Quiescence::Token* Quiescence::Recorded(Frame frame) const {
    for (const FrameSites& f : history) {
        if (f.frame == frame) {
            return &f.token;
        }
    }
    return nullptr;
}

bool Quiescence::SitesMatchNow(Frame frame, int self) const {
    const Token* at = Recorded(frame);
    if (!at) {
        return false;
    }
    const u32 n = std::max(high_water.load(std::memory_order_acquire), at->workers);
    for (u32 i = 0; i < n; ++i) {
        if (static_cast<int>(i) == self || i >= kMaxWorkers || !slots[i].used.load()) {
            continue;
        }
        const ParkSite then = i < at->workers ? at->site[i] : ParkSite{};
        if (!(Site(static_cast<int>(i)) == then)) {
            return false;
        }
    }
    return true;
}

Status Quiescence::CheckRestore(Frame frame, u64 timeout_us, Token* token, int* offender,
                                int self, u64 retry_us) {
    const Token* at = Recorded(frame);
    if (!at) {
        return Status::FrameNotSaved;
    }
    const u64 start = Now();
    last_restore_held = {};
    for (;;) {
        const u64 left = timeout_us - std::min(timeout_us, Now() - start);
        if (const Status st = Begin(left, token, offender, self); st != Status::Ok) {
            return st;
        }
        int mismatch = -1;
        const u32 n = std::max(token->workers, at->workers);
        for (u32 i = 0; i < n && mismatch < 0; ++i) {
            if (static_cast<int>(i) == self) {
                continue;
            }
            const bool used_now = i < token->workers && slots[i].used.load();
            const ParkSite now = i < token->workers ? token->site[i] : ParkSite{};
            const ParkSite then = i < at->workers ? at->site[i] : ParkSite{};
            if (used_now && !(now == then)) {
                mismatch = static_cast<int>(i);
            }
        }
        if (mismatch < 0) {
            u32 held = 0;
            for (u32 i = 0; i < token->workers; ++i) {
                if (static_cast<int>(i) != self && slots[i].used.load() &&
                    slots[i].held.load(std::memory_order_seq_cst)) {
                    ++held;
                }
            }
            last_restore_held.seen += held;
            const bool time_left = retry_us != 0 && Now() - start + retry_us < timeout_us;
            if (held == 0 || !restore_held_retry || !gate_on.load(std::memory_order_relaxed) ||
                !time_left) {
                last_restore_held.left = held;
                return Status::Ok;
            }
            // Woken while the gate was closed: let it finish that wake-up before memory goes back.
            ++last_restore_held.retries;
            Release();
            PauseFor(retry_us);
            continue;
        }
        Release();
        if (offender) {
            *offender = mismatch;
        }
        if (!gate_on.load(std::memory_order_relaxed) || retry_us == 0 ||
            Now() - start + retry_us >= timeout_us) {
            return Status::WorkerSiteMismatch;
        }
        PauseFor(retry_us); // let the threads finish their work and reach their waits again
    }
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
