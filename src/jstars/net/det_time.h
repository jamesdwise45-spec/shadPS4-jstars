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
//     process time = base + frame x period + calls since the boundary (1 us each; strictly increasing, so a loop
//                    polling for a deadline still reaches it)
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
// Called at every frame boundary on the main thread (marks this thread as the main thread). `frame` = boundaries so
// far (FrameClock::Frame()).
void OnBoundary(uint64_t frame);
// The boundary's frame time on the main thread's clock (base + frame x period); 0 when off. For pad timestamps.
uint64_t FrameTimeUs();
// Kernel hooks: true when the caller is the main thread and the switch is on; `out` is then the value to return.
// `real_us` is what the real clock says now (kept as the floor before the clock takes over).
bool ProcessTimeUs(uint64_t real_us, uint64_t& out);
bool Tsc(uint64_t initial_tsc, uint64_t tsc_freq, uint64_t& out);
uint64_t DeterministicReads(); // reads answered from the frame clock (all kinds)
uint32_t BaseMoves();

} // namespace JStars::Net::DetTime
