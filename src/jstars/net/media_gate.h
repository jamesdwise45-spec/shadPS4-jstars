// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// media_gate.h -- movie playback (HLE AvPlayer) on the netplay frame clock. Pure and fmt-free (host-tested).
//
// Why (pair run 20261204-011454): the opening movie plays through AvPlayer from about frame 620 to 1210. The HLE
// player hands the game a video frame once the host clock since Start passes the frame's timestamp, reports
// "active" while decoded frames are queued, and its controller thread sends the game's event callback the
// Ready / Play / Buffering / Stop events whenever it gets round to them (a 5 ms polling loop). All of that follows
// the host's real time and decoder speed, so the two copies see the movie advance, end and change state on
// different frames although every input is identical; the first game-logic difference (a sceRtc read on frame 878 in
// one copy, 879 in the other, then the title loads 888 vs 889) falls inside the movie.
//
// With the gate on (JSTARS_NETPLAY set, delay-based, unless JSTARS_NETPLAY_DET_MOVIE=0):
//   * movie time = (netplay frames since Start - frames paused) x frame period; a frame that is due but not decoded
//     yet is waited for (bounded) instead of skipped; "active" = movie time below the duration.
//   * controller work (queued events, end-of-file / buffering checks, i.e. every event callback the controller
//     sends) runs only inside a window the main thread opens at each frame boundary, and the boundary waits until
//     every live controller has finished its pass (bounded). So an event reaches the game between the same two
//     frames on both copies.
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>

namespace JStars::Net::MediaGate {

// Pure parse (nullptr = unset): on with `netplay` set (not "0") unless `det_movie` starts with '0'.
bool ParseOn(const char* netplay, const char* det_movie);
// Process-wide switch: decided from JSTARS_NETPLAY / JSTARS_NETPLAY_DET_MOVIE on first use unless Configure ran.
// game_link turns it off for resim mode (JSTARS_NETPLAY_WINDOW > 0), which has no boundary window.
void Configure(bool on);
bool On();

// Movie time in ms after `frames` netplay frames of `period_us` each.
uint64_t FramesToMs(uint64_t frames, uint64_t period_us);

// Controller windows. Slots are claimed by controller threads; the main thread opens one window per boundary.
class Gate {
public:
    static constexpr int kMaxSlots = 16;

    // Claims a slot for the calling controller (-1 if all are taken: that controller then runs ungated).
    int Register();
    void Unregister(int slot);
    // Controller: true once a window newer than the last one this slot served is open (`gen` = that window); waits
    // at most `slice_us` (so the caller can check its stop flag). Call Done(slot, gen) after the pass.
    bool WaitWindow(int slot, uint64_t& gen, uint64_t slice_us);
    void Done(int slot, uint64_t gen);
    // Main thread at the boundary: opens a window and waits until every registered slot has served it, at most
    // `max_wait_us`. Returns false on timeout. No registered slot: returns at once.
    bool Open(uint64_t max_wait_us);
    uint64_t Windows() const { return gen_.load(); }
    uint64_t Timeouts() const { return timeouts_.load(); }
    int Live() const;

private:
    struct Slot {
        std::atomic<bool> used{false};
        std::atomic<uint64_t> served{0};
    };
    Slot slots_[kMaxSlots];
    std::atomic<uint64_t> gen_{0};
    std::atomic<uint64_t> timeouts_{0};
    std::mutex m_;
};

Gate& Global();

// The netplay frame (set at each boundary before the frame runs) and its period, for the movie clock.
void SetFrame(uint64_t frame, uint64_t period_us);
uint64_t Frame();
uint64_t PeriodUs();

// Counters for the end-of-match log line.
struct Stats {
    std::atomic<uint64_t> decode_waits{0};    // GetVideoData waited for a due frame
    std::atomic<uint64_t> decode_wait_us{0};
    std::atomic<uint64_t> decode_timeouts{0}; // ... and gave up
    std::atomic<uint64_t> movies{0};          // Start calls on the frame clock
};
Stats& GlobalStats();

} // namespace JStars::Net::MediaGate
