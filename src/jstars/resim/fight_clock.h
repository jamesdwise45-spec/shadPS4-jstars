// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// fight_clock.h -- when a fight runs, from guest state only (so both netplay copies decide alike at the same frame).
//
// Inputs per first-run frame (not re-runs): the "timer" item's hash (0 = not resolvable), a "motion" hash over the
// fighter items (0 = no fighter resolves), and the scene key (scene manager: current scene id and the scene object's
// vtable, fight_root.h).
//
// The timer decides only once it is proven: it changed between two resolvable values since the last scene change.
// A timer found through a stale path (fight 1's freed objects) never moves, so until it does the fighters' motion
// decides instead. Fight 1 -> results -> character select -> fight 2 (run 20261204-165922) therefore re-arms:
//   running(n)      configure gate in lockstep: proven timer changed within n frames, else motion within n frames
//   stopped(n)      drain gate in resim: the same test negated
//   SceneChangedSince(mark)  any scene change since the configuration (another drain reason)
//
// Pure, host-tested (resim/tests/fight_clock_test.cpp).

#include <cstdint>

namespace JStars::Resim {

struct FightClock {
    static constexpr uint64_t kNever = ~uint64_t{0};

    uint64_t timer_hash = 0, motion_hash = 0, scene_key = 0;
    uint64_t timer_still = kNever;  // frames since the timer last changed (kNever: not resolvable)
    uint64_t motion_still = kNever; // frames since the fighters last changed (kNever: none resolves)
    bool timer_proven = false;      // the timer changed between two resolvable values since the last scene change
    uint64_t scene_changes = 0;
    bool started = false;

    void Update(uint64_t timer, uint64_t motion, uint64_t scene) {
        if (started && scene != scene_key) {
            ++scene_changes;
            timer_proven = false;
        }
        scene_key = scene;
        if (timer == 0) {
            timer_still = kNever;
        } else if (timer != timer_hash) {
            if (timer_hash != 0 && started) {
                timer_proven = true;
            }
            timer_still = 0;
        } else if (timer_still != kNever) {
            ++timer_still;
        }
        timer_hash = timer;
        if (motion == 0) {
            motion_still = kNever;
        } else if (motion != motion_hash) {
            motion_still = 0;
        } else if (motion_still != kNever) {
            ++motion_still;
        }
        motion_hash = motion;
        started = true;
    }

    /// The clock that decides now: the proven timer, else the motion.
    bool UsesTimer() const {
        return timer_proven && timer_still != kNever;
    }
    uint64_t Still() const {
        return UsesTimer() ? timer_still : motion_still;
    }
    bool Running(uint64_t n) const {
        return Still() < n;
    }
    bool Stopped(uint64_t n) const {
        return !Running(n);
    }
    bool SceneChangedSince(uint64_t mark) const {
        return scene_changes != mark;
    }
};

} // namespace JStars::Resim
