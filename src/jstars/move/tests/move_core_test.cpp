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

    { // dash cancel: only after a connect in the current action, never in hitstun
        Tuning t;
        FighterState s = Fresh(23);
        s.action_tick = 400;
        PreIn in = Idle(405, 23);
        in.r2 = {true, true};
        PreOut o = Pre(t, s, in);
        CHECK(o.request < 0, "no connect yet: no cancel");
        OnConnect(s, 406, 23);
        in.tick = 407;
        in.r2 = {false, false};
        o = Pre(t, s, in);
        CHECK(o.request == kActDash, "buffered R2 cancels after the connect");
        FighterState h = Fresh(56);
        OnConnect(h, 500, 56);
        PreIn hs = Idle(501, 56); // 56: hitstun (MOVEMENT_BASELINE.md)
        hs.r2 = {true, true};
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

    return Check::Finish("move_core_test");
}
