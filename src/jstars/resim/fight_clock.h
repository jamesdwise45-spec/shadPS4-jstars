// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// fight_clock.h -- when a fight runs, from guest state only (so both netplay copies decide alike at the same frame).
//
// Inputs per first-run frame (not re-runs): the "timer" item's hash (0 = not resolvable), a "motion" hash over the
// fighter items (0 = no fighter resolves; logging only), the scene key (scene manager: current scene id and the
// scene object's vtable, fight_root.h) and the fight clock owner T (fight_root.h; 0 = not found).
//
// Only the timer decides, and only once it is proven: it changed between two resolvable values since the last
// scene change and since the last owner change. A timer found through a stale path (fight 1's freed objects) never
// moves, and an owner that is not found has no timer: either way the fight stays in lockstep (no resim) on both
// PCs. The fighters' motion no longer stands in for the timer: run 20261204-1816 (fight 2 by Pause -> Re-select,
// owner not found) armed resim through the motion at boundary 9643 on the host and 9641 on the join, and again at
// 9751 / 9741, outside any proof that a fight ran (FIGHT2_REFIND_REVIEW.md B1).
//   Running(n)      configure gate in lockstep: proven timer changed within n frames
//   Stopped(n)      drain gate in resim: the same test negated
//   SceneChangedSince(mark)  any scene change since the configuration (another drain reason)
//   TryAt(boundary, every)   the lockstep tries: only at frames that are multiples of `every`, so both PCs evaluate
//                            the (guest-state-only) gate at the same simulated frames
//
// Pure, host-tested (resim/tests/fight2_sequence_test.cpp).

#include <cstdint>

namespace JStars::Resim {

struct FightClock {
    static constexpr uint64_t kNever = ~uint64_t{0};

    uint64_t timer_hash = 0, motion_hash = 0, scene_key = 0, owner = 0;
    uint64_t timer_still = kNever;  // frames since the timer last changed (kNever: not resolvable)
    uint64_t motion_still = kNever; // frames since the fighters last changed (kNever: none resolves); logging only
    bool timer_proven = false;      // the timer changed between two resolvable values of one owner in one scene
    uint64_t scene_changes = 0;
    uint64_t owner_changes = 0;
    bool started = false;

    void Update(uint64_t timer, uint64_t motion, uint64_t scene, uint64_t owner_now = 0) {
        if (started && scene != scene_key) {
            ++scene_changes;
            timer_proven = false;
        }
        scene_key = scene;
        bool fresh = false;
        if (started && owner_now != owner) {
            // another owner object (or none): its timer has to count again before it decides; a switch from a
            // stale owner to a new one is not a "change" of the timer
            ++owner_changes;
            timer_proven = false;
            fresh = true;
        }
        owner = owner_now;
        if (timer == 0) {
            timer_still = kNever;
        } else if (timer != timer_hash) {
            if (timer_hash != 0 && started && !fresh) {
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

    /// The timer decides when it is proven; without it nothing runs (lockstep).
    bool UsesTimer() const {
        return timer_proven && timer_still != kNever;
    }
    uint64_t Still() const {
        return UsesTimer() ? timer_still : kNever;
    }
    bool Running(uint64_t n) const {
        return Still() < n;
    }
    bool Stopped(uint64_t n) const {
        return !Running(n);
    }
    /// The fighters move but no owner (or no proven timer) is there: a fight that stays in lockstep (logged once).
    bool FightWithoutClock(uint64_t n) const {
        return !UsesTimer() && motion_still < n;
    }
    static bool TryAt(uint64_t boundary, uint64_t every) {
        return every == 0 || boundary % every == 0;
    }
    bool SceneChangedSince(uint64_t mark) const {
        return scene_changes != mark;
    }
};

} // namespace JStars::Resim
