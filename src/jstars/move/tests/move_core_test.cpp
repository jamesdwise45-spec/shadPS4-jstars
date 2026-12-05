// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// move_core_test.cpp -- the movement v1 rules without the game: tuning parse, fast fall flick and buffer, block jump
// window, dash start / burst / rhythm / reversal / stop, dash cancel gating, guard-slide carry, free stamina.

#include <cmath>
#include <cstdio>
#include <cstring>

#include "jstars/move/move_core.h"
#include "jstars/netcore/tests/check.h"

using namespace JStars::Move;

namespace {

FighterState Fresh(int action = kActStand) {
    FighterState s;
    std::memset(&s, 0, sizeof s);
    s.magic = kStateMagic;
    s.prev_action = action;
    return s;
}

PreIn Idle(std::uint32_t tick, int action = kActStand) {
    PreIn in;
    in.tick = tick;
    in.action = action;
    return in;
}

PostIn After(std::uint32_t tick, int action) {
    PostIn in;
    in.tick = tick;
    in.action = action;
    return in;
}

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    const float pi = 3.14159265f;

    { // tuning
        Tuning t;
        std::string note;
        CHECK(ParseTuning(R"({"ff_gravity_scale": 5, "dash": false, "cancel_actions": [23, 24], "bogus": 1})", &t,
                          &note),
              "parse");
        CHECK(t.ff_gravity_scale == 5.0f && !t.dash && t.CancelAllowed(23) && !t.CancelAllowed(25), "values");
        CHECK(note.find("bogus") != std::string::npos, "unknown key noted: %s", note.c_str());
        CHECK(!ParseTuning("[1]", &t, &note), "not an object");
        Tuning d;
        CHECK(d.Digest() != t.Digest(), "digest differs");
        CHECK(d.CancelAllowed(25) && d.CancelAllowed(88) && !d.CancelAllowed(60) && d.Free(11) && !d.Free(83),
              "default lists");
        Tuning back;
        CHECK(ParseTuning(TuningJson(t), &back, &note) && back.Digest() == t.Digest(), "json round trip");
    }

    { // fast fall: flick down while airborne; a flick 2 ticks before takeoff is buffered
        Tuning t;
        FighterState s = Fresh(kActJump);
        PreIn in = Idle(10, kActJump);
        in.grounded = false;
        PreOut o = Pre(t, s, in);
        CHECK(!o.set_gravity_scale, "no flick no fast fall");
        in.tick = 11;
        in.ry = 0.5f;
        Pre(t, s, in);
        in.tick = 12;
        in.ry = 0.9f;
        o = Pre(t, s, in);
        CHECK(o.set_gravity_scale && o.gravity_scale == t.ff_gravity_scale, "flick within 2 ticks");
        in.tick = 13;
        o = Pre(t, s, in);
        CHECK(o.set_gravity_scale, "stays on (rewritten every tick)");
        in.tick = 14;
        in.grounded = true;
        o = Pre(t, s, in);
        CHECK(!o.set_gravity_scale && (s.flags & kFlagFastFall) == 0, "landing ends it");

        FighterState h = Fresh();
        PreIn g = Idle(20, kActJump);
        g.ry = 0.95f; // flick on the ground
        Pre(t, h, g);
        g.tick = 22;
        g.grounded = false;
        o = Pre(t, h, g);
        CHECK(o.set_gravity_scale, "buffered flick applies on the first airborne tick");

        FighterState slow = Fresh();
        PreIn q = Idle(30, kActJump);
        q.grounded = false;
        const float ramp[] = {0.1f, 0.4f, 0.6f, 0.8f};
        for (int k = 0; k < 4; ++k) {
            q.tick = 30 + k;
            q.ry = ramp[k];
            o = Pre(t, slow, q);
        }
        CHECK(!o.set_gravity_scale, "slow push is not a flick");
    }

    { // block jump: R1 held, Cross, Cross within 8 ticks
        Tuning t;
        FighterState s = Fresh(kActGuard);
        PreIn in = Idle(100, kActGuard);
        in.r1.held = true;
        in.cross = {true, true};
        PreOut o = Pre(t, s, in);
        CHECK(o.request < 0, "first Cross: stock charge");
        in.action = kActCharge;
        in.cross = {false, false};
        for (std::uint32_t k = 101; k < 106; ++k) {
            in.tick = k;
            Pre(t, s, in);
        }
        in.tick = 106;
        in.cross = {true, true};
        o = Pre(t, s, in);
        CHECK(o.request == kActJump, "second Cross in the window: jump");
        in.tick = 107;
        in.cross = {false, false};
        o = Pre(t, s, in);
        CHECK(o.request == kActJump, "buffered until the jump starts");
        in.tick = 108;
        in.action = kActJump;
        o = Pre(t, s, in);
        CHECK(o.request < 0, "done once jumping");

        FighterState late = Fresh(kActGuard);
        PreIn l = Idle(200, kActGuard);
        l.r1.held = true;
        l.cross = {true, true};
        Pre(t, late, l);
        l.tick = 210;
        o = Pre(t, late, l);
        CHECK(o.request < 0, "second Cross after 10 ticks: no jump");
    }

    { // dash: start, burst, stop on release, rhythm re-dash, reversal
        Tuning t;
        FighterState s = Fresh();
        PreIn in = Idle(300);
        in.r2 = {true, true};
        in.stick_yaw_ok = true;
        in.stick_yaw = 1.0f;
        PreOut o = Pre(t, s, in);
        CHECK(o.request == kActDash && o.set_yaw && o.yaw == 1.0f, "R2 from stand requests the dash, facing first");
        PostIn p = After(300, kActDash);
        p.stick_yaw_ok = true;
        p.stick_yaw = 1.0f;
        PostOut po = Post(t, s, p, kActStand);
        CHECK((s.flags & kFlagDash) && po.set_impulse, "dash starts this tick");
        CHECK(std::fabs(std::hypot(po.imp_x, po.imp_z) - t.dash_burst_speed) < 1e-3f, "burst speed at once");
        {
            FighterState k = Fresh();
            Pre(t, k, in);
            PostIn ps = p;
            ps.dash_in_skipped = true;
            const PostOut pk = Post(t, k, ps, kActStand);
            CHECK(std::fabs(std::hypot(pk.imp_x, pk.imp_z) - (t.dash_burst_speed - t.dash_start_drive)) < 1e-3f,
                  "H9 skip on the start tick: the loop drive it adds after the pick is subtracted");
        }
        // tap: R2 released, burst runs out, then stop
        int stop_tick = -1;
        for (std::uint32_t k = 301; k < 320; ++k) {
            PreIn d = Idle(k, kActDash);
            o = Pre(t, s, d);
            if (o.request == kActStand) {
                stop_tick = int(k);
                break;
            }
            Post(t, s, After(k, kActDash), kActDash);
        }
        CHECK(stop_tick == 300 + t.dash_burst_ticks, "tap = burst of %d ticks then stop (got %d)", t.dash_burst_ticks,
              stop_tick);
        po = Post(t, s, After(std::uint32_t(stop_tick), kActStand), kActDash);
        CHECK(po.set_impulse && po.decay == t.dash_stop_friction, "the stop keeps the speed as a skid");

        // rhythm: re-dash at age 4 (window 3..5) keeps burst speed with a new angle
        FighterState r = Fresh();
        Pre(t, r, in);
        Post(t, r, p, kActStand);
        for (std::uint32_t k = 301; k <= 304; ++k) {
            PreIn d = Idle(k, kActDash);
            d.r2.held = true;
            d.stick_yaw_ok = true;
            d.stick_yaw = 1.0f;
            if (k == 304) {
                d.r2.pressed = true;
                d.stick_yaw = 1.8f;
            }
            Pre(t, r, d);
            Post(t, r, After(k, kActDash), kActDash);
        }
        CHECK(r.last_event == kEvDashRhythm && r.dash_spd >= t.dash_burst_speed && r.dash_age == 0 &&
                  std::fabs(r.dash_yaw - 1.8f) < 1e-4f,
              "rhythm re-dash: event %d spd %.2f", r.last_event, r.dash_spd);

        // early re-dash (age 1, not a flip) loses speed
        FighterState e = Fresh();
        Pre(t, e, in);
        Post(t, e, p, kActStand);
        PreIn d = Idle(301, kActDash);
        d.r2 = {true, true};
        d.stick_yaw_ok = true;
        d.stick_yaw = 1.5f;
        Pre(t, e, d);
        CHECK(e.last_event == kEvDashEarly && e.dash_spd < t.dash_burst_speed, "early re-dash slower");

        // reversal: flip + R2 inside the burst
        FighterState v = Fresh();
        Pre(t, v, in);
        Post(t, v, p, kActStand);
        d.stick_yaw = 1.0f - pi;
        Pre(t, v, d);
        CHECK(v.last_event == kEvDashReverse && v.dash_spd == t.dash_burst_speed &&
                  std::fabs(AngleDiff(v.dash_yaw, 1.0f - pi)) < 1e-4f,
              "flip + R2 = instant reversal");

        // stick alone, hard: skid (speed drops, turn limited)
        FighterState k = Fresh();
        Pre(t, k, in);
        Post(t, k, p, kActStand);
        PreIn sk = Idle(301, kActDash);
        sk.r2.held = true;
        sk.stick_yaw_ok = true;
        sk.stick_yaw = 1.0f - pi + 0.1f;
        Pre(t, k, sk);
        CHECK(k.dash_spd < t.dash_burst_speed + 1e-3f && std::fabs(AngleDiff(k.dash_yaw, 1.0f)) <= 0.53f,
              "skid turn: yaw moved %.3f", AngleDiff(k.dash_yaw, 1.0f));
    }

    { // H6 (owner revision 12-05): R2 straight out of an attack does not cancel; direct_dash_cancel brings it back
        Tuning t;
        FighterState s = Fresh(23);
        s.action_tick = 400;
        OnConnect(s, 402, 23);
        PreIn in = Idle(405, 23);
        in.r2 = {true, true};
        CHECK(Pre(t, s, in).request < 0, "R2 out of an attack: no cancel");
        Tuning d;
        d.direct_dash_cancel = true;
        d.cancel_on_whiff = false;
        FighterState e = Fresh(23);
        e.action_tick = 400;
        PreIn ei = Idle(401, 23);
        ei.r2 = {true, true};
        CHECK(Pre(d, e, ei).request < 0, "direct (comparison switch): no connect yet");
        OnConnect(e, 402, 23);
        ei.tick = 403;
        ei.r2 = {false, false};
        CHECK(Pre(d, e, ei).request == kActDash, "direct (comparison switch): buffered R2 after the connect");
        FighterState h = Fresh(56);
        OnConnect(h, 500, 56);
        PreIn hs = Idle(501, 56); // 56: hitstun (MOVEMENT_BASELINE.md)
        hs.r1 = {true, true};
        hs.cross = {true, true};
        CHECK(Pre(t, h, hs).request < 0, "never in hitstun");
    }

    { // guard-slide from a run; free stamina
        Tuning t;
        FighterState s = Fresh(kActRun);
        PreIn in = Idle(600, kActRun);
        in.vel_x = 6.0f;
        in.stamina = 90000;
        Pre(t, s, in);
        PostIn p = After(600, kActGuard);
        PostOut o = Post(t, s, p, kActRun);
        CHECK(o.set_impulse && o.imp_x == 6.0f && o.decay == t.slide_friction, "run -> guard keeps the speed");
        Pre(t, s, Idle(601, kActGuard));
        o = Post(t, s, After(601, kActGuard), kActGuard);
        CHECK(o.set_impulse && o.decay == 0 && std::fabs(o.imp_x - 6.0f * (1 - t.slide_friction / 30)) < 1e-4f,
              "the slide is rewritten the next tick with our friction");
        int n = 0;
        for (std::uint32_t k = 602; k < 900 && (s.flags & kFlagSlide); ++k, ++n) {
            Pre(t, s, Idle(k, kActGuard));
            Post(t, s, After(k, kActGuard), kActGuard);
        }
        CHECK((s.flags & kFlagSlide) == 0 && n > 5 && n < 60, "the slide ends below the minimum speed");
        FighterState f = Fresh();
        PreIn st = Idle(700);
        st.stamina = 50000;
        Pre(t, f, st);
        PostIn q = After(700, kActStep);
        q.stamina = 42000;
        o = Post(t, f, q, kActStand);
        CHECK(o.set_stamina && o.stamina == 50000 && o.zero_costs, "step costs nothing");
        q.action = kActCharge;
        o = Post(t, f, q, kActStand);
        CHECK(!o.set_stamina && !o.zero_costs, "charge untouched");
    }

    { // guard-slide start skips the auto-turn (owner 12-05): R1 in a run with the target behind
        Tuning t;
        FighterState s = Fresh(kActRun);
        PreIn in = Idle(800, kActRun);
        in.yaw = 0.5f;
        in.vel_x = 6.0f;
        in.r1 = {true, true};
        in.target_ok = true;
        in.target_yaw = 0.5f - pi;
        PreOut po = Pre(t, s, in);
        CHECK(po.request == kActGuard && po.set_yaw && po.yaw == in.target_yaw,
              "R1 in a run requests guard, facing the target for the pick");
        PostIn p = After(800, kActGuard);
        p.yaw = in.target_yaw;
        PostOut o = Post(t, s, p, kActRun);
        CHECK(o.set_yaw && o.yaw == 0.5f && o.set_impulse && o.imp_x == 6.0f,
              "guard starts with the old facing and the run's speed");
        CHECK((s.flags & kFlagKeepYaw) == 0, "facing kept for the start tick only");
        PreIn g = Idle(801, kActGuard);
        g.r1 = {true, false};
        CHECK(Pre(t, s, g).request < 0, "no request once guarding");
        FighterState n = Fresh(kActStand);
        PreIn st = Idle(810, kActStand);
        st.r1 = {true, true};
        st.target_ok = true;
        CHECK(Pre(t, n, st).request < 0, "standing R1 stays the game's own guard");
    }

    { // H6: block cancel (R1) on a whiff -> guard; R2 buffered on that tick dashes on the guard's first tick
        Tuning t;
        FighterState s = Fresh(23);
        s.action_tick = 900;
        PreIn w = Idle(902, 23);
        w.r1 = {true, true};
        CHECK(Pre(t, s, w).request < 0, "whiff: not before cancel_delay_whiff");
        PreIn in = Idle(904, 23);
        in.r1 = {true, false};
        in.r2 = {true, true};
        in.vel_x = 5.0f;
        in.target_ok = true;
        PreOut o = Pre(t, s, in);
        CHECK(o.request == kActGuard && (s.flags & kFlagBlockCancel) && (s.flags & kFlagPreset),
              "R1 (buffered) cancels the attack into guard, moving = slide");
        PostOut po = Post(t, s, After(904, kActGuard), 23);
        CHECK(po.set_impulse && std::fabs(po.imp_x - 5.0f) < 1e-3f, "the guard slides with the current speed");
        PreIn g = Idle(905, kActGuard);
        g.r1 = {true, false};
        o = Pre(t, s, g);
        CHECK(o.request == kActDash, "R2 from the block-cancel guard on its first tick");
        Post(t, s, After(905, kActDash), kActGuard);
        CHECK((s.flags & kFlagBlockCancel) == 0 && s.dash_spd == t.dash_burst_speed, "dash at full burst speed");
        FighterState f = Fresh(23);
        f.action_tick = 900;
        PreIn fi = Idle(904, 23);
        fi.r1 = {true, true};
        Pre(t, f, fi);
        Post(t, f, After(904, kActGuard), 23);
        PreIn fl = Idle(905, kActGuard);
        fl.r1 = {true, false};
        fl.lx = 1.0f;
        CHECK(Pre(t, f, fl).request == kActStep, "R1 + flick from the block-cancel guard = step");
        FighterState j = Fresh(24);
        j.action_tick = 950;
        PreIn ji = Idle(960, 24);
        ji.cross = {true, true};
        CHECK(Pre(t, j, ji).request == kActJump, "Cross cancels into a jump");
        FighterState m = Fresh(kActDash);
        m.flags |= kFlagDash;
        m.dash_yaw = 0;
        m.dash_spd = 16;
        m.flags |= kFlagSlide;
        m.slide_z = 12;
        m.slide_fric = 3;
        PreIn sq = Idle(970, kActGuard);
        sq.square = {true, true};
        sq.target_ok = true;
        sq.target_yaw = 2.0f;
        const PreOut fo = Pre(t, m, sq);
        CHECK(fo.request == t.followup_attack, "Square out of a guard-slide = follow-up attack");
        CHECK(fo.set_yaw && fo.yaw == 2.0f, "the follow-up faces the target for the pick (no auto-turn)");
        po = Post(t, m, After(970, t.followup_attack), kActGuard);
        CHECK(po.set_impulse && po.imp_z > 10.0f, "the follow-up attack keeps the slide");
    }

    { // H7: a dash jump carries the speed; drift bends it with limited acceleration; landing keeps it
        Tuning t;
        FighterState s = Fresh(kActDash);
        s.flags |= kFlagDash;
        s.dash_yaw = 0;
        s.dash_spd = 16;
        PreIn in = Idle(1000, kActDash);
        Pre(t, s, in);
        PostOut po = Post(t, s, After(1000, kActJump), kActDash);
        CHECK((s.flags & kFlagAir) && std::fabs(s.slide_z - 16) < 1e-3f && po.set_impulse, "jump carries the dash");
        PreIn a = Idle(1001, kActJump);
        a.grounded = false;
        a.phase_kind = 4;
        a.stick_yaw_ok = true;
        a.stick_yaw = pi / 2;
        a.lx = 1;
        Pre(t, s, a);
        CHECK(s.slide_x > 1.0f && s.slide_x <= t.air_accel + 1e-3f && s.slide_z < 16 && s.slide_z > 15,
              "drift adds air_accel sideways, friction slows the carry");
        Post(t, s, After(1001, kActJump), kActJump);
        PreIn l = Idle(1030, kActJump);
        l.phase_kind = 5;
        l.r1 = {true, false};
        PreOut lo = Pre(t, s, l);
        CHECK(lo.request == kActGuard && (s.flags & kFlagPreset) && !(s.flags & kFlagAir),
              "landing with R1 held = guard-slide with the air speed");
    }

    { // run b 12-05: a block jump out of the charge shows phase 4 while still grounded; that is not a landing
        Tuning t;
        FighterState s = Fresh(kActStand);
        Post(t, s, After(1300, kActJump), 83);
        CHECK((s.flags & kFlagAir) != 0, "jump start owns the air speed");
        PreIn g = Idle(1301, kActJump);
        g.phase_kind = 4;
        g.r1 = {true, false};
        PreOut o = Pre(t, s, g);
        CHECK(o.request != kActGuard && (s.flags & kFlagAir), "grounded phase-4 tick before takeoff: no landing guard");
        Pre(t, s, Idle(1302, kActGuard));
        CHECK((s.flags & (kFlagAir | kFlagBlockJumped)) == 0, "a jump that never left the ground drops the air state");
    }

    { // H8: wavedash in the squat = straight into a guard-slide at wd speed; airborne = forced down first
        Tuning t;
        FighterState s = Fresh(kActStand);
        Post(t, s, After(1100, kActJump), kActStand);
        PreIn q = Idle(1101, kActJump);
        q.phase_kind = 0;
        q.r1 = {true, true};
        q.stick_yaw_ok = true;
        q.stick_yaw = 0;
        q.ly = 1;
        PreOut o = Pre(t, s, q);
        CHECK(o.request == kActStep && (s.flags & kFlagWdStep) && std::fabs(s.preset_z - t.wd_speed) < 1e-3f,
              "squat wavedash requests the step (its look), our slide preset");
        { // the step starts: our slide minus the step's drive; then per tick; position mode if the step stood still
            FighterState w = s;
            PostIn st = After(1102, kActStep);
            st.a70_z = 7.5f;
            PostOut po = Post(t, w, st, kActJump);
            CHECK(po.set_impulse && std::fabs(po.imp_z - (t.wd_speed - 7.5f)) < 1e-3f && (w.flags & kFlagSlide),
                  "wavedash step: slide minus the step's drive");
            w.vel_x = w.vel_z = 0; // the step overrode the velocity
            po = Post(t, w, After(1103, kActStep), kActStep);
            CHECK(po.add_pos && po.pos_dz > 0 && (w.flags & kFlagWdPos), "step ignored the impulse: position moves");
            w.slide_x = w.slide_z = 0.5f;
            PreIn e = Idle(1104, kActStep);
            PreOut eo = Pre(t, w, e);
            CHECK(eo.request == kActStand && (w.flags & kFlagWdStep) == 0, "slide spent: the step ends in stand");
        }
        FighterState a = Fresh(kActStand);
        Post(t, a, After(1200, kActJump), kActStand);
        PreIn air = q;
        air.tick = 1203;
        air.grounded = false;
        air.phase_kind = 4;
        o = Pre(t, a, air);
        CHECK(o.request < 0 && o.kick_gravity_t && (a.flags & kFlagWavedash), "airborne wavedash goes down first");
        PreIn land = Idle(1204, kActJump);
        land.phase_kind = 5;
        o = Pre(t, a, land);
        CHECK(o.request == kActStep && (a.flags & kFlagPreset) && (a.flags & kFlagWdStep),
              "and slides on landing (as the step)");
    }

    { // H10: a reversal changes the velocity at once, the facing over face_smooth_ticks
        Tuning t;
        FighterState s = Fresh(kActDash);
        s.flags |= kFlagDash;
        s.dash_yaw = s.face_yaw = 0;
        s.dash_spd = 16;
        s.dash_age = 1;
        PreIn in = Idle(1300, kActDash);
        in.r2 = {true, true};
        in.stick_yaw_ok = true;
        in.stick_yaw = pi;
        PreOut o = Pre(t, s, in);
        CHECK(std::fabs(std::fabs(s.dash_yaw) - pi) < 1e-3f && std::fabs(o.yaw) > 0.9f && std::fabs(o.yaw) < 1.2f,
              "reversal: dash yaw flips, facing turns a third (%.2f)", o.yaw);
    }

    { // H11: L2 + right-stick flick = leader switch event; down flick in the air stays the fast fall
        Tuning t;
        t.leader_switch = true;
        FighterState s = Fresh(kActStand);
        PreIn a = Idle(1400);
        a.l2 = {true, true};
        a.pressed_bits = 1u << 4; // Square on the same tick: buffered for the outgoing fighter
        CHECK(!Pre(t, s, a).leader_switch, "L2 alone: no switch");
        PreIn b = Idle(1401);
        b.rx = 1.0f;
        CHECK(Pre(t, s, b).leader_switch && (s.ls_mask & (1u << 4)), "flick 1 tick after L2: switch, Square kept");
        FighterState f = Fresh(kActJump);
        PreIn c = Idle(1500, kActJump);
        c.grounded = false;
        c.phase_kind = 4;
        c.l2 = {true, true};
        Pre(t, f, c);
        PreIn d = c;
        d.tick = 1501;
        d.l2 = {true, false};
        d.ry = 1.0f; // down
        PreOut o = Pre(t, f, d);
        CHECK(!o.leader_switch && (f.flags & kFlagFastFall), "airborne down flick with L2 = fast fall, no switch");
        FighterState g = Fresh(kActJump);
        Pre(t, g, c);
        PreIn e = c;
        e.tick = 1501;
        e.l2 = {true, false};
        e.rx = -1.0f; // side
        CHECK(Pre(t, g, e).leader_switch, "airborne side flick with L2 = switch");
        {
            // the switch's L2, still held, is hidden until released and never re-reads as a new press
            FighterState m = Fresh(kActStand);
            PreIn p1 = Idle(1600);
            p1.l2 = {true, true};
            p1.rx = 1.0f;
            Pre(t, m, Idle(1599));
            PreOut q = Pre(t, m, p1);
            CHECK(q.leader_switch && q.suppress_l2, "L2 + flick on one tick: switch, L2 hidden");
            PreIn p2 = Idle(1601);
            p2.l2 = {true, true}; // the cleared bit re-reads as a press
            p2.rx = 1.0f;
            q = Pre(t, m, p2);
            CHECK(!q.leader_switch && q.suppress_l2, "held L2 after the switch: no second switch, still hidden");
            q = Pre(t, m, Idle(1602));
            CHECK(!q.suppress_l2 && !(m.flags & kFlagL2Hold), "released: L2 is the game's again");
        }
        CHECK(Tuning{}.leader_switch, "on by default (owner 12-05: partner switch)");
        Tuning off;
        off.leader_switch = false;
        FighterState h = Fresh(kActStand);
        Pre(off, h, a);
        CHECK(!Pre(off, h, b).leader_switch, "leader_switch false: off");
        FighterState k = Fresh(kActStand);
        PreIn late = Idle(1600);
        late.rx = 1.0f;
        Pre(t, k, late);
        PreIn l2l = Idle(1605);
        l2l.l2 = {true, true};
        CHECK(!Pre(t, k, l2l).leader_switch, "L2 5 ticks after the flick: outside ls_window");
    }

    return Check::Finish("move_core_test");
}
