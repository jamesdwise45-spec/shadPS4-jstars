// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// audio_gate.h -- guest audio on the netplay frame clock (INTRO_DESYNC_ANALYSIS.md design A+B). Pure and fmt-free
// (host-tested with simulated producer threads).
//
// Why: the game decides that a voice or BGM cue has ended from a CRI player status that the CRI threads derive from
// the samples consumed by sceAudioOutOutput. Stock shadPS4 paces those calls with a real-time timer per port, so the
// two PCs (and a frame and its re-run) see a cue end on different frames (soundlog pair 082246/082253: every PLAYEND
// 1-2 frames apart). With the gate on:
//   * Budget: port p may complete buffer number k (counted since the gate engaged) only while
//         k < allowed(p) = floor(units x sample_rate x period_us / (1e6 x buffer_frames(p)))
//     where `units` is the number of game frames the boundary has released (1600 samples per 30 Hz frame at 48 kHz,
//     ~6.25 buffers of 256). Beyond it the guest's audio thread blocks inside sceAudioOutOutput (Acquire).
//   * Boundary (Step, main thread, after the load gate, before the frame runs): raise the budget by the frame's units
//     and wait (bounded) until every live writer thread is blocked at the new budget. CRI's audio state is then
//     frozen for the whole frame, so every refresh of the status the game reads gives the same answer on both PCs.
//     TickerPass then lets the CRI server publish the result before the main thread goes on.
//   * Re-run frames (resim): the budget is consumed the same way, but those buffers are Mute (not sent to the host
//     ring); a rewind puts the budget and every port's count back to what they were at that frame's boundary.
//   * The host plays from an elastic ring per port (audio_ring.h); its rate can follow the netplay rate factor
//     (SetPlaybackRate).
//   * Safety valves: a writer that stops calling for idle_us during a wait is skipped (idle); with no boundary for
//     free_run_us while the main thread is not inside a boundary (BoundaryScope), writers run free (counted) so a
//     main thread that waits for the audio thread cannot deadlock; the boundary thread itself is never gated.
// Netplay only: on when JSTARS_NETPLAY is set unless JSTARS_NETPLAY_DET_AUDIO=0; game_link Configures and the first
// Step engages it. Not engaged, Acquire answers Off at once and the stock path runs unchanged.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>

namespace JStars::Net::LoadSync {
class Probe;
}

namespace JStars::Net::AudioGate {

// Pure parse (nullptr = unset): on with `netplay` set (not "0") unless `det_audio` starts with '0'.
bool ParseOn(const char* netplay, const char* det_audio);

struct Config {
    uint32_t sample_rate = 48000;
    uint64_t period_us = 33333;     // one game frame (30 Hz)
    int64_t max_wait_us = 50000;    // boundary wait cap
    int64_t idle_us = 20000;        // a writer silent this long during a wait is idle (skipped)
    int64_t free_run_us = 250000;   // no boundary this long (main thread outside a boundary): writers run free; 0 never
    int64_t slice_us = 5000;        // writer wait slice (re-checks the switch and the free-run clock)
};

// What Acquire grants.
enum class Take : uint8_t {
    Off,      // gate not engaged (or the caller is the boundary thread): use the stock path
    Play,     // buffer counted; send it to the host
    PlayJoin, // as Play, and the port's previous buffers were muted: smooth the join
    Mute,     // buffer counted (re-run frame's budget); do not send it to the host
    Closed,   // the port was closed while waiting
};

struct Stats {
    uint64_t steps = 0;         // boundaries
    uint64_t units = 0;         // game frames released (cumulative, rewinds included)
    uint64_t waits = 0;         // boundaries that had to wait for a writer
    uint64_t wait_us = 0;
    uint64_t max_wait_us = 0;
    uint64_t timeouts = 0;      // boundaries that gave up after max_wait_us
    uint64_t idle_marks = 0;    // writers found idle during a wait
    uint64_t rewinds = 0;       // Step with a frame at or before the last one: budget and counts restored
    uint64_t rewind_misses = 0; // ... but that frame was not in the history (left as is)
    uint64_t played = 0;        // buffers granted Play / PlayJoin
    uint64_t muted = 0;         // buffers granted Mute
    uint64_t free_run = 0;      // buffers granted by the free-run valve
    uint64_t bypassed = 0;      // calls from the boundary thread (never gated)
    uint64_t writers = 0;       // writer threads seen
};

struct StepResult {
    int64_t waited_us = 0;
    bool timed_out = false;
    bool rewound = false;
    int live = 0;               // live writers at the end of the wait
};

class Gate {
public:
    static constexpr int kPorts = 32;
    static constexpr int kWriters = 16;
    static constexpr int kHistory = 256;

    using NowFn = int64_t (*)();
    explicit Gate(const Config& cfg = {}, NowFn now = nullptr);

    void SetConfig(const Config& cfg);
    Config GetConfig() const;

    bool Engaged() const { return engaged_.load(std::memory_order_acquire); }
    // Wakes every waiting writer; Acquire answers Off from now on until the next Step. Budget state is kept.
    void Disengage();
    // Forget everything (new match).
    void Reset();

    // ---- writer side (guest audio threads, inside sceAudioOutOutput)
    // Blocks until `port` may complete one more buffer of `buffer_frames` frames. With `consume` false (a null-buffer
    // call: "wait until the port can take a buffer") nothing is counted and Play is returned.
    Take Acquire(int port, uint32_t buffer_frames, bool consume = true);
    // The port was closed: its waiters return Closed, its count is dropped.
    void ClosePort(int port);

    // ---- boundary side (main thread)
    // Before frame `frame` runs: rewinds the budget if `frame` was stepped before, records the frame, adds `units`
    // game frames of budget (Mute budget if `rerun`), then waits up to max_wait_us until every live writer is blocked
    // at the new budget. Engages the gate on first use.
    StepResult Step(int64_t frame, bool rerun, uint32_t units);
    // While a scope is open the main thread waits inside the boundary (network, load gate): no free run.
    void EnterBoundary();
    void LeaveBoundary();

    // ---- queries (tests, logs)
    uint64_t Allowed(int port) const;   // buffers port may have completed
    uint64_t Done(int port) const;      // buffers port has completed
    uint64_t Units() const;
    int LiveWriters() const;
    Stats GetStats() const;

private:
    struct Writer {
        bool used = false;
        bool waiting = false;     // blocked in Acquire with no budget
        bool idle = false;
        uint64_t wait_gen = 0;    // raise generation it last saw while blocked
        int64_t last_us = 0;      // last Acquire entry / grant / re-block
        std::thread::id tid{};
    };
    struct Port {
        bool seen = false;
        uint32_t buffer_frames = 0;
        uint64_t done = 0;
        bool after_mute = false;
        uint64_t closed_gen = 0;
    };
    struct Entry {
        int64_t frame = INT64_MIN;
        uint64_t units = 0;
        uint64_t seen_mask = 0;   // ports that had a count at that boundary
        uint64_t done[kPorts]{};
    };

    int64_t Now() const;
    uint64_t AllowedLocked(int port) const;
    int WriterLocked();
    bool FreeRunLocked(int64_t now) const;

    Config cfg_;
    NowFn now_;
    mutable std::mutex m_;
    std::condition_variable writers_cv_; // writers wait for budget
    std::condition_variable main_cv_;    // the boundary waits for writers
    std::atomic<bool> engaged_{false};
    uint64_t units_ = 0;
    uint64_t gen_ = 0;          // raise generation
    bool mute_ = false;
    int64_t last_frame_ = INT64_MIN;
    int64_t last_raise_us_ = 0;
    int in_boundary_ = 0;
    std::thread::id main_tid_{};
    Port ports_[kPorts];
    Writer writers_[kWriters];
    Entry history_[kHistory];
    Stats st_;
};

// ---- process-wide instance and switches (game_link configures; audioout and pad use them)
Gate& Global();
void Configure(bool on, const Config& cfg);
bool On();
// Host playback rate factor (1.0 = real time). The netplay time sync may set it (e.g. 0.99 while this PC slows down
// to let the other catch up); the rings resample by it.
void SetPlaybackRate(double rate);
double PlaybackRate();
// Host ring latency (frames at 48 kHz); 0 = default (50 ms).
void SetRingLatency(uint32_t frames);
uint32_t RingLatency();

struct BoundaryScope {
    BoundaryScope() {
        if (On()) {
            Global().EnterBoundary();
            on = true;
        }
    }
    ~BoundaryScope() {
        if (on) {
            Global().LeaveBoundary();
        }
    }
    BoundaryScope(const BoundaryScope&) = delete;
    BoundaryScope& operator=(const BoundaryScope&) = delete;
    bool on = false;
};

// ---- CRI server pass after the audio is parked (LoadSync's ticker, "CRI Server Manager")
struct TickerPassResult {
    bool ran = false;       // there was a ticker to kick
    bool done = false;      // every ticker finished a pass that started after the kick
    bool blocked = false;   // a ticker sat in a non-sleep wait for settle_us mid-pass: given up
    bool timed_out = false;
    int64_t waited_us = 0;
};
struct TickerPassConfig {
    int64_t max_wait_us = 20000;
    int64_t settle_us = 1000;
    int64_t kick_every_us = 500;
    int64_t poll_us = 50;
};
using SleepFn = void (*)(int64_t us);
TickerPassResult TickerPass(LoadSync::Probe& probe, const TickerPassConfig& cfg, int64_t (*now)(), SleepFn sleep);

struct TickerStats {
    std::atomic<uint64_t> passes{0}, blocked{0}, timeouts{0}, wait_us{0};
};
TickerStats& GlobalTickerStats();

} // namespace JStars::Net::AudioGate
