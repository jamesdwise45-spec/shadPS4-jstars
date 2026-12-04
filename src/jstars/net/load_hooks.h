// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// load_hooks.h -- the kernel side of the netplay load sync (load_sync.h). The HLE kernel calls these from thread start,
// every blocking wait (through M0::ScopedWait), file reads and sleeps. Off unless JSTARS_NETPLAY is set (delay-based,
// no JSTARS_NETPLAY_WINDOW) and JSTARS_NETPLAY_LOAD_SYNC is not 0; when off every hook is one relaxed atomic load.
// When on, only threads whose name matches the load-thread lists are tracked; for all others a hook is that load plus
// a thread_local test.
#pragma once

#include <atomic>
#include <cstdint>

namespace JStars::Net::LoadSync {

extern std::atomic<bool> g_hooks_on;

inline bool HooksOn() {
    return g_hooks_on.load(std::memory_order_relaxed);
}

/// A guest thread starts (on that thread, before its entry point). Tracks it if its name is on a list.
void HookThreadStart(const char* name);
/// The calling thread enters / leaves a blocking wait (`sleep`: a timed sleep, not a wait for another thread).
void HookWaitBegin(bool sleep);
void HookWaitEnd(bool sleep);
/// A guest file read starts / ends (`bytes` actually read).
void HookReadBegin();
void HookReadEnd(uint64_t bytes);
/// Sleep of a ticker thread: non-zero token when the caller is a tracked ticker (sleep in short slices and stop early
/// once HookTickerKicked(token) is true); 0 = sleep as usual.
uint64_t HookTickerSleepBegin();
bool HookTickerKicked(uint64_t token);

/// Brackets one guest file read.
class ReadGuard {
public:
    ReadGuard() : on_(HooksOn()) {
        if (on_) [[unlikely]] {
            HookReadBegin();
        }
    }
    ~ReadGuard() {
        if (on_) [[unlikely]] {
            HookReadEnd(bytes);
        }
    }
    ReadGuard(const ReadGuard&) = delete;
    ReadGuard& operator=(const ReadGuard&) = delete;
    uint64_t bytes = 0; // set to the bytes read before returning

private:
    bool on_;
};

} // namespace JStars::Net::LoadSync
