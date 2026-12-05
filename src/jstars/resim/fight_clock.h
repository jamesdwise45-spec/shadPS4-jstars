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
// ArmAgreement: the arm decision both PCs share. TryAt on resim_link's boundary count was not shared: re-runs count
// as boundaries too, so after fight 1's resim the counts differ (lobby gate 6de5bf7: the fight-2 "no counting fight
// clock" line at boundary 11940 on the host, 12000 on the join). ArmAgreement is fed only with CONFIRMED frames, in
// netcore frame order, with the guest state each frame's last run left (timer/motion hashes, scene key, owner). Both
// PCs feed the same sequence, so they decide the same frames:
//   lockstep -> on a try frame f (f % every == 0) with the fight clock running and the owner found: arm at f + lead
//   armed    -> on a confirmed frame whose clock stopped (stop frames), whose scene changed or whose owner is gone:
//               agreed off (a PC drains then at the latest; it may drain earlier on its own, which is harmless)
// Each PC executes "arm" at the boundary before it runs frame f + lead, in lockstep (lead > window + delay, so both
// have confirmed f long before and have finished any drain). A PC that is not in lockstep then (still draining), whose
// configuration failed, or that drained for a reason of its own while the agreement stays armed (refused saves, a
// mapping change), re-joins at the next try frame (netcore frame % every == 0) while the agreement is armed.
// Owner gone is an agreed off only after kOffFrames confirmed frames in a row (a one-frame miss of a racy read is
// held at the last live values instead).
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

/// One confirmed frame's record (what its last run left; resim_link keeps a ring of them).
struct FrameRecord {
    uint64_t frame = ~uint64_t{0};
    uint64_t timer = 0, motion = 0, scene = 0, owner = 0;
};

struct ArmAgreement {
    static constexpr uint64_t kNone = ~uint64_t{0};
    uint64_t every = 30; // try frames
    uint64_t lead = 60;  // arm this many frames after the try frame that decided it (also: no try this soon after off)
    uint64_t stop = 60;  // agreed off after the clock is still this long (0: never by the clock)
    static constexpr uint64_t kOffFrames = 2; // owner gone this many confirmed frames in a row: agreed off

    FightClock clock;           // fed with confirmed frames only
    uint64_t next = kNone;      // next frame to feed (kNone: the first fed frame starts it)
    uint64_t arm_at = kNone;    // agreed arm frame, pending or current
    bool armed = false;         // agreed: resim on from arm_at
    uint64_t scene_mark = 0;    // clock.scene_changes when armed
    uint64_t arms = 0, offs = 0;
    uint64_t off_frame = 0;          // frame of the last agreed off
    uint64_t no_clock_scene = kNone; // scene_changes of the last "fighters move, no clock" note
    uint64_t dead = 0;               // confirmed frames in a row without the owner or the timer (while armed)
    uint64_t held_owner = 0, held_timer = 0; // the last live values (held over a short miss while armed)
    bool note_no_clock = false;      // set by Feed when that note is due (at note_frame); the caller clears it
    uint64_t note_frame = 0;

    /// Feeds confirmed frame `r.frame` (must be `next`, or the first). False: out of order (ignored).
    bool Feed(const FrameRecord& in) {
        if (next != kNone && in.frame != next) {
            return false;
        }
        next = in.frame + 1;
        FrameRecord r = in;
        bool live = r.owner != 0 && r.timer != 0;
        if (live) {
            dead = 0;
            held_owner = r.owner;
            held_timer = r.timer;
        } else if (armed && ++dead < kOffFrames) {
            // one confirmed frame without the owner: held (the timer reads still for it). `dead` counts only while
            // armed: a pending arm (arm_at set, not armed yet) is not turned off by owner gone (unchanged). A miss
            // on one PC only means the records already differ (it would show as a checksum difference); then a
            // one-frame longer timer_still on that PC could reach `stop` a frame early there (review N1).
            r.owner = held_owner;
            r.timer = held_timer;
            live = true;
        }
        clock.Update(r.owner != 0 ? r.timer : 0, r.motion, r.scene, r.owner);
        if (armed) {
            if (!live || clock.SceneChangedSince(scene_mark) || (stop != 0 && clock.Stopped(stop))) {
                armed = false;
                arm_at = kNone;
                off_frame = r.frame;
                ++offs;
            }
            return true;
        }
        if (arm_at != kNone) {
            if (r.frame + 1 >= arm_at) {
                // the frame before the arm frame is confirmed: from arm_at on the agreement is "armed"
                armed = true;
                scene_mark = clock.scene_changes;
                ++arms;
            }
            return true;
        }
        if (!FightClock::TryAt(r.frame, every) || (offs != 0 && r.frame < off_frame + lead)) {
            return true;
        }
        if (live && clock.Running(4)) {
            arm_at = r.frame + lead;
        } else if (clock.FightWithoutClock(4) && no_clock_scene != clock.scene_changes) {
            no_clock_scene = clock.scene_changes;
            note_no_clock = true;
            note_frame = r.frame;
        }
        return true;
    }
    /// The PC is about to run `frame`: true when that is the agreed arm frame.
    bool ArmNow(uint64_t frame) const {
        return arm_at != kNone && frame == arm_at;
    }
    /// A PC in lockstep while the agreement is armed (it drained on its own, missed or failed the arm frame) re-joins
    /// at the next try frame.
    bool RejoinNow(uint64_t frame) const {
        return armed && FightClock::TryAt(frame, every);
    }
};

} // namespace JStars::Resim
