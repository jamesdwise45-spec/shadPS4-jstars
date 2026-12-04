// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// det_time.h -- frame-derived process time for the game's main thread under netplay. Off by default; on only with
// JSTARS_NETPLAY set and JSTARS_NETPLAY_DET_TIME=1 (game_link.cpp calls Configure).
//
// Why: the main game thread reads sceKernelGetProcessTime once per frame (M0 probes). Two frame-locked copies wait for
// each other's inputs, so the real time between two boundaries differs between them; if the game turns that read into
// a time step or a random value, the copies drift with identical inputs. With this on, the main thread (the thread
// that reads the pad at the frame boundary) sees
//     process time = base + frame x period + calls since the boundary (1 us each for the first 32, then 250 us each;
//                    strictly increasing, so a loop polling for a deadline still reaches it, quickly)
// and sceKernelReadTsc / sceKernelGetProcessTimeCounter on that thread move by the same amount in TSC ticks (anchored
// at the process-start TSC, so only deltas are equal between copies). Every other thread keeps the real clock (audio,
// streaming, the GPU thread pace themselves with it). Before the first boundary the main thread is not known yet and
// sees real time too. The value never goes backwards on the main thread: if the real time read there before the first
// boundary was already past `base`, base moves up to the next multiple of 60 s and BaseMoves() rises (then
// the absolute values differ between the copies, the deltas still match).
//
// Pure and fmt-free: the kernel time functions call ProcessTimeUs / Tsc; tests drive Clock directly.
#pragma once

#include <cstdint>

namespace JStars::Net::DetTime {

inline constexpr int64_t kDefaultPeriodUs = 33333;      // one 30 Hz frame
inline constexpr uint64_t kDefaultBaseUs = 60'000'000;  // 60 s

// The deterministic clock of one thread.
// Reads of one frame: the first kExactCalls advance 1 us each, later ones kFastStepUs each (see Clock::Now).
inline constexpr uint64_t kExactCalls = 32;
inline constexpr uint64_t kFastStepUs = 250;

class Clock {
public:
    Clock(int64_t period_us = kDefaultPeriodUs, uint64_t base_us = kDefaultBaseUs)
        : period_(period_us > 0 ? uint64_t(period_us) : uint64_t(kDefaultPeriodUs)), base_(base_us) {}
    // Time for a read during frame `frame` (boundaries seen so far). `floor_us`: the newest real value this thread
    // was given before the clock took over (0 if none).
    uint64_t Now(uint64_t frame, uint64_t floor_us = 0);
    uint64_t Base() const { return base_; }
    uint64_t Period() const { return period_; }
    uint32_t BaseMoves() const { return base_moves_; }
    // The whole clock state, for a resim that rewinds to a frame boundary and must see the same values again.
    struct State {
        uint64_t base, frame, calls, last;
        bool started, started_twice;
        uint32_t base_moves;
    };
    State Save() const { return {base_, frame_, calls_, last_, started_, started_twice_, base_moves_}; }
    void Restore(const State& st) {
        base_ = st.base;
        frame_ = st.frame;
        calls_ = st.calls;
        last_ = st.last;
        started_ = st.started;
        started_twice_ = st.started_twice;
        base_moves_ = st.base_moves;
    }

private:
    uint64_t period_;
    uint64_t base_;
    uint64_t frame_ = UINT64_MAX;
    uint64_t calls_ = 0;
    uint64_t last_ = 0;
    bool started_ = false;
    bool started_twice_ = false;
    uint32_t base_moves_ = 0;
};

// Microseconds -> TSC ticks at `freq` Hz without overflow.
uint64_t UsToTicks(uint64_t us, uint64_t freq);

// ---- process-wide switch ----
void Configure(bool on, int64_t period_us, uint64_t base_us);
bool On();
// Called at every frame boundary on the main thread (marks this thread as the main thread for the process time and
// the wall clock). `frame` = boundaries so
// far (FrameClock::Frame()).
void OnBoundary(uint64_t frame);
// The boundary's frame time on the main thread's clock (base + frame x period); 0 when off. For pad timestamps.
uint64_t FrameTimeUs();
// Kernel hooks: true when the caller is the main thread and the switch is on; `out` is then the value to return.
// `real_us` is what the real clock says now (kept as the floor before the clock takes over).
bool ProcessTimeUs(uint64_t real_us, uint64_t& out);
bool Tsc(uint64_t initial_tsc, uint64_t tsc_freq, uint64_t& out);
uint64_t DeterministicReads(); // reads answered from the frame clock (all kinds)
/// Main-thread monotonic/uptime clock_gettime reads (answered with real time, not the frame clock):
/// a resim re-run would see other values than its first run. Counted to see whether the game reads it.
void NoteRealMonotonicRead();
uint64_t RealMonotonicReads();
uint64_t LastRealMonotonicFrame(); // frame counter at the newest such read
uint32_t BaseMoves();

// ---- wall clock (date and time of day) under netplay ----
// Why: the main thread reads the RTC / realtime clock at boot and again in the attract sequence (M0 pair run
// 20261204-011454: sceRtc + clock_gettime on the main thread at frame 878 on one copy, 879 on the other, at frames
// 1577/1581 for the save); a date or tick that differs between the copies (another second, another PC's clock or
// time zone) can seed a random pick or a timer. With JSTARS_NETPLAY set (unless JSTARS_NETPLAY_DET_WALL=0) every
// realtime read (clock_gettime REALTIME / SECOND / network clocks, gettimeofday, so every sceRtc "current" call) is
//     main thread:            epoch + frame x period + calls since the boundary (1 us each; strictly increasing)
//     before the first boundary (boot): epoch + 1 ms per read so far (boot reads come from the main thread)
//     other threads:          epoch + real process uptime (they pace themselves with it; not equal between copies)
// and the time zone reads as UTC with no daylight saving. epoch = JSTARS_NETPLAY_EPOCH (Unix seconds; give both
// copies the same value), else 2026-01-01 00:00:00 UTC. Save files then carry that date.
inline constexpr uint64_t kDefaultEpochS = 1'767'225'600; // 2026-01-01 00:00:00 UTC

class WallClock {
public:
    explicit WallClock(uint64_t epoch_us = kDefaultEpochS * 1'000'000ull, int64_t period_us = kDefaultPeriodUs)
        : epoch_(epoch_us), period_(period_us > 0 ? uint64_t(period_us) : uint64_t(kDefaultPeriodUs)) {}
    uint64_t Main(uint64_t frame);
    uint64_t Early();
    uint64_t Other(uint64_t real_uptime_us) const { return epoch_ + real_uptime_us; }
    uint64_t Epoch() const { return epoch_; }
    // Resim: the clock's state at a boundary (put back at a rewind so re-run frames read the same dates).
    struct State {
        uint64_t frame, calls, early, last;
        bool any;
    };
    State Save() const { return {frame_, calls_, early_, last_, any_}; }
    void Restore(const State& st) {
        frame_ = st.frame;
        calls_ = st.calls;
        early_ = st.early;
        last_ = st.last;
        any_ = st.any;
    }

private:
    uint64_t Bump(uint64_t t);
    uint64_t epoch_;
    uint64_t period_;
    uint64_t frame_ = UINT64_MAX;
    uint64_t calls_ = 0;
    uint64_t early_ = 0;
    uint64_t last_ = 0;
    bool any_ = false;
};

// Resim (synctest dettime=1): the main thread's clock at a boundary, and putting it back at a rewind to that
// boundary (also sets the current frame). Main thread only. Includes the wall clock's main-thread state.
struct MainState {
    Clock::State clock;
    uint64_t frame;
    bool has_wall = false; // the netplay wall clock (main-thread reads), when on
    WallClock::State wall{};
};
MainState SaveMain();
void RestoreMain(const MainState& st);

struct WallOptions {
    bool on = false;
    uint64_t epoch_us = kDefaultEpochS * 1'000'000ull;
};
// Pure parse (nullptr = unset): on with `netplay` set (not "0") unless `det_wall` starts with '0'.
WallOptions ParseWall(const char* netplay, const char* det_wall, const char* epoch_s);
// Explicit switch (tests); without it the first WallOn() reads JSTARS_NETPLAY / _DET_WALL / _EPOCH.
void ConfigureWall(bool on, uint64_t epoch_us);
bool WallOn();
uint64_t WallEpochUs();
// The realtime value in microseconds since 1970 for the calling thread (WallOn() must be true).
uint64_t WallUs(uint64_t real_uptime_us);
uint64_t WallReads();

} // namespace JStars::Net::DetTime
