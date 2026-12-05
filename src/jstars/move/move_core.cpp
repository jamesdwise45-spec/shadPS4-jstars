// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// move_core.cpp -- see move_core.h.

#include "jstars/move/move_core.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include <nlohmann/json.hpp>

namespace JStars::Move {

namespace {

constexpr float kPi = 3.14159265358979f;
constexpr float kTick = 1.0f / 30.0f; // one game tick (s); the impulse decay is a80 *= 1 - decay * be4

float Rad(float deg) {
    return deg * (kPi / 180.0f);
}

float Wrap(float a) {
    while (a > kPi) {
        a -= 2 * kPi;
    }
    while (a <= -kPi) {
        a += 2 * kPi;
    }
    return a;
}

// "until" buffers: set to tick + n, valid while tick < until (n ticks including the press tick).
bool Live(std::uint32_t until, std::uint32_t tick) {
    return until != 0 && tick < until;
}

void Note(FighterState& s, Event e, std::uint32_t tick) {
    ++s.events;
    s.last_event = e;
    s.last_event_tick = tick;
}

bool Startable(int action) {
    return action == kActStand || action == kActGuard || action == kActTurn || action == kActRun ||
           action == kActStep;
}

template <class T>
void Fold(std::uint64_t& h, const T& v) {
    unsigned char b[sizeof(T)];
    std::memcpy(b, &v, sizeof(T));
    for (unsigned char c : b) {
        h = (h ^ c) * 0x100000001b3ull;
    }
}

// One table drives parse, dump and digest.
template <class F>
void ForEachField(Tuning& t, F&& f) {
    f("fast_fall", t.fast_fall);
    f("block_jump", t.block_jump);
    f("dash", t.dash);
    f("dash_cancel", t.dash_cancel);
    f("free_movement", t.free_movement);
    f("guard_slide", t.guard_slide);
    f("request_prio", t.request_prio);
    f("stick_deadzone", t.stick_deadzone);
    f("buffer_ticks", t.buffer_ticks);
    f("hitstun_lo", t.hitstun_lo);
    f("hitstun_hi", t.hitstun_hi);
    f("ff_hi", t.ff_hi);
    f("ff_lo", t.ff_lo);
    f("ff_flick_ticks", t.ff_flick_ticks);
    f("ff_gravity_scale", t.ff_gravity_scale);
    f("ff_t_kick", t.ff_t_kick);
    f("bj_window", t.bj_window);
    f("dash_burst_speed", t.dash_burst_speed);
    f("dash_run_speed", t.dash_run_speed);
    f("dash_burst_ticks", t.dash_burst_ticks);
    f("dash_rhythm_ticks", t.dash_rhythm_ticks);
    f("dash_turn_slow", t.dash_turn_slow);
    f("dash_turn_fast", t.dash_turn_fast);
    f("dash_skid_angle", t.dash_skid_angle);
    f("dash_skid_decel", t.dash_skid_decel);
    f("dash_reverse_angle", t.dash_reverse_angle);
    f("dash_early_factor", t.dash_early_factor);
    f("dash_redash_accel", t.dash_redash_accel);
    f("dash_settle_decel", t.dash_settle_decel);
    f("dash_stop_friction", t.dash_stop_friction);
    f("cancel_actions", t.cancel_actions);
    f("cancel_delay_hit", t.cancel_delay_hit);
    f("cancel_delay_block", t.cancel_delay_block);
    f("cancel_on_whiff", t.cancel_on_whiff);
    f("cancel_delay_whiff", t.cancel_delay_whiff);
    f("direct_dash_cancel", t.direct_dash_cancel);
    f("bc_move_delay_ticks", t.bc_move_delay_ticks);
    f("step_flick", t.step_flick);
    f("followup_attack", t.followup_attack);
    f("free_actions", t.free_actions);
    f("slide_friction", t.slide_friction);
    f("slide_min_speed", t.slide_min_speed);
    f("air_carry", t.air_carry);
    f("air_friction", t.air_friction);
    f("air_accel", t.air_accel);
    f("air_max_speed", t.air_max_speed);
    f("land_carry", t.land_carry);
    f("wavedash", t.wavedash);
    f("wd_window", t.wd_window);
    f("wd_height", t.wd_height);
    f("wd_speed", t.wd_speed);
    f("wd_friction", t.wd_friction);
    f("wd_fall_t", t.wd_fall_t);
    f("wd_step", t.wd_step);
    f("face_smooth_ticks", t.face_smooth_ticks);
    f("dash_start_drive", t.dash_start_drive);
    f("dash_in_skip", t.dash_in_skip);
    f("dash_rm_comp", t.dash_rm_comp);
    f("dash_in_anim_skip", t.dash_in_anim_skip);
    f("ls_hud_swap", t.ls_hud_swap);
    f("dash_in_seconds", t.dash_in_seconds);
    f("ls_suppress_l2", t.ls_suppress_l2);
    f("ls_experiment", t.ls_experiment);
    f("step_request_kind", t.step_request_kind);
    f("jump_request_kind", t.jump_request_kind);
    f("probe_queue", t.probe_queue);
    f("request_kind", t.request_kind);
    f("probe_phase_timer", t.probe_phase_timer);
    f("leader_switch", t.leader_switch);
    f("ls_window", t.ls_window);
    f("ls_flick_hi", t.ls_flick_hi);
    f("ls_flick_lo", t.ls_flick_lo);
    f("ls_buffer_ticks", t.ls_buffer_ticks);
    f("ls_cooldown_ticks", t.ls_cooldown_ticks);
    f("ls_slide_speed", t.ls_slide_speed);
    f("ls_slide_friction", t.ls_slide_friction);
    f("ls_slide_target", t.ls_slide_target);
}

} // namespace

float AngleDiff(float a, float b) {
    return Wrap(a - b);
}

bool Tuning::CancelAllowed(int action) const {
    if (cancel_actions.empty()) {
        // ground strings, dash attack and other attacks (23..46), finishers / specials (88..133); never hitstun /
        // reactions (47..82) or the charge (83). Ids above 97 are not individually confirmed (MOVEMENT_V1_RESULTS 8).
        return ((action >= 23 && action <= 46) || (action >= 88 && action <= 133)) && !InHitstun(action);
    }
    return std::find(cancel_actions.begin(), cancel_actions.end(), action) != cancel_actions.end();
}

bool Tuning::Free(int action) const {
    if (free_actions.empty()) {
        return action == kActJump || action == 9 || action == kActRun || action == kActDash || action == kActStep ||
               action == kActFreeFall;
    }
    return std::find(free_actions.begin(), free_actions.end(), action) != free_actions.end();
}

std::uint64_t Tuning::Digest() const {
    std::uint64_t h = 0xcbf29ce484222325ull;
    Tuning copy = *this;
    ForEachField(copy, [&](const char*, auto& v) {
        using V = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<V, std::vector<int>>) {
            Fold(h, static_cast<std::uint32_t>(v.size()));
            for (int x : v) {
                Fold(h, x);
            }
        } else if constexpr (std::is_same_v<V, bool>) {
            Fold(h, static_cast<std::uint8_t>(v ? 1 : 0));
        } else {
            Fold(h, v);
        }
    });
    return h;
}

bool ParseTuning(std::string_view text, Tuning* t, std::string* note) {
    const nlohmann::json j = nlohmann::json::parse(text.begin(), text.end(), nullptr, false);
    if (!j.is_object()) {
        if (note) {
            *note = "not a JSON object";
        }
        return false;
    }
    std::string bad;
    std::vector<std::string> known;
    ForEachField(*t, [&](const char* key, auto& v) {
        known.emplace_back(key);
        const auto it = j.find(key);
        if (it == j.end()) {
            return;
        }
        using V = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<V, bool>) {
            if (it->is_boolean()) {
                v = it->template get<bool>();
            } else if (it->is_number()) {
                v = it->template get<double>() != 0;
            } else {
                bad += std::string(" ") + key;
            }
        } else if constexpr (std::is_same_v<V, int>) {
            if (it->is_number()) {
                v = static_cast<int>(it->template get<double>());
            } else {
                bad += std::string(" ") + key;
            }
        } else if constexpr (std::is_same_v<V, float>) {
            if (it->is_number()) {
                v = static_cast<float>(it->template get<double>());
            } else {
                bad += std::string(" ") + key;
            }
        } else {
            if (it->is_array()) {
                V out;
                for (const auto& x : *it) {
                    if (x.is_number_integer()) {
                        out.push_back(x.template get<int>());
                    }
                }
                v = out;
            } else {
                bad += std::string(" ") + key;
            }
        }
    });
    std::string unknown;
    for (auto it = j.begin(); it != j.end(); ++it) {
        if (std::find(known.begin(), known.end(), it.key()) == known.end() && it.key().rfind("_", 0) != 0) {
            unknown += " " + it.key();
        }
    }
    if (note) {
        note->clear();
        if (!bad.empty()) {
            *note += "bad values:" + bad + ";";
        }
        if (!unknown.empty()) {
            *note += " unknown keys:" + unknown + ";";
        }
    }
    return true;
}

std::string TuningJson(const Tuning& t) {
    nlohmann::ordered_json j;
    Tuning copy = t;
    ForEachField(copy, [&](const char* key, auto& v) { j[key] = v; });
    return j.dump(2);
}

void OnConnect(FighterState& s, std::uint32_t tick, int action) {
    s.hit_tick = tick + 1;
    s.hit_action = action;
}

namespace {

bool Airborne(int action) {
    return action == kActJump || action == 9 || action == kActFreeFall;
}

// Direction (rad) for a slide out of an attack / wavedash: the stick, else the current velocity, else the facing.
float SlideYaw(const Tuning& t, const FighterState& s, const PreIn& in) {
    if (in.stick_yaw_ok) {
        return in.stick_yaw;
    }
    if (std::hypot(in.vel_x, in.vel_z) >= t.slide_min_speed) {
        return std::atan2(in.vel_x, in.vel_z);
    }
    return in.yaw;
}

void Preset(FighterState& s, float yaw, float speed, float fric) {
    s.preset_x = std::sin(yaw) * speed;
    s.preset_z = std::cos(yaw) * speed;
    s.preset_fric = fric;
    s.flags |= kFlagPreset;
}

// Guard requested natively with the facing kept (no auto-turn): for the pick the facing points at the target.
void RequestGuard(PreOut& out, FighterState& s, const PreIn& in, float keep) {
    out.request = kActGuard;
    s.flags |= kFlagKeepYaw;
    s.keep_yaw = keep;
    if (in.target_ok) {
        out.set_yaw = true;
        out.yaw = in.target_yaw;
    }
}

// Turn the shown facing toward `want`, finishing a change over about face_smooth_ticks ticks (min 15 deg/tick).
float Smooth(const Tuning& t, float face, float want) {
    const float d = AngleDiff(want, face);
    const int n = std::max(1, t.face_smooth_ticks);
    const float step = std::max(std::fabs(d) / float(n), Rad(15.0f));
    return Wrap(face + std::clamp(d, -step, step));
}

} // namespace

PreOut Pre(const Tuning& t, FighterState& s, const PreIn& in) {
    PreOut out;
    const std::uint32_t tick = in.tick;
    s.done_tick = tick + 1;
    s.stamina_pre = in.stamina;
    const int buf = std::max(1, t.buffer_ticks);
    const bool hitstun = t.InHitstun(in.action);
    const bool our_dash = in.action == kActDash && (s.flags & kFlagDash) != 0;
    const bool wd_step = in.action == kActStep && (s.flags & kFlagWdStep) != 0;
    const bool sliding = (s.flags & kFlagSlide) != 0 &&
                         (in.action == kActStand || in.action == kActGuard || in.action == kActTurn || wd_step);

    // ---- input buffers ----------------------------------------------------------------------------------------------
    if (in.r2.pressed) {
        s.dash_until = tick + buf;
        s.cancel_until = tick + buf;
    }
    if (in.r1.pressed) {
        s.guard_until = tick + buf;
    }
    if (in.cross.pressed) {
        s.xjump_until = tick + buf;
    }
    if (in.square.pressed) {
        s.sq_until = tick + buf;
    }
    const float mag = std::hypot(in.lx, in.ly);
    if (mag >= t.step_flick && std::min(s.lmag1, s.lmag2) < t.stick_deadzone) {
        s.step_until = tick + buf;
    }
    s.lmag2 = s.lmag1;
    s.lmag1 = mag;

    // ---- 1. fast fall -------------------------------------------------------------------------------------------
    {
        const float lo_seen = t.ff_flick_ticks >= 2 ? std::min(s.ry1, s.ry2) : s.ry1;
        if (in.ry >= t.ff_hi && s.ry1 < t.ff_hi && lo_seen < t.ff_lo) {
            s.ff_tick = tick + 1;
        }
        s.ry2 = s.ry1;
        s.ry1 = in.ry;
        if (in.grounded || hitstun) {
            s.flags &= ~kFlagFastFall;
        } else if (t.fast_fall && (s.flags & kFlagFastFall) == 0 && s.ff_tick != 0 &&
                   tick + 1 - s.ff_tick < std::uint32_t(buf)) {
            s.flags |= kFlagFastFall;
            Note(s, kEvFastFall, tick);
            if (t.ff_t_kick > 0) {
                out.kick_gravity_t = true;
                out.gravity_t = t.ff_t_kick;
            }
        }
        if (s.flags & kFlagFastFall) {
            out.set_gravity_scale = true;
            out.gravity_scale = t.ff_gravity_scale;
        }
    }

    // ---- 2. block jump --------------------------------------------------------------------------------------------
    if (t.block_jump) {
        if (!in.r1.held) {
            s.cross_tick = 0;
        } else if (in.cross.pressed) {
            if (s.cross_tick != 0 && tick + 1 - s.cross_tick <= std::uint32_t(t.bj_window)) {
                s.jump_until = tick + buf;
                s.cross_tick = 0;
                s.flags |= kFlagBlockJumped;
                Note(s, kEvBlockJump, tick);
            } else {
                s.cross_tick = tick + 1;
            }
        }
        if (in.action == kActJump) {
            s.jump_until = 0;
        }
        if (Live(s.jump_until, tick) && in.grounded && !hitstun && !in.queue_full) {
            out.request = kActJump;
        }
    }

    // ---- 4. combo movement cancels (H6) ---------------------------------------------------------------------------
    // Window: after a connect (hit hook, cancel_delay_hit) or, with cancel_on_whiff, cancel_delay_whiff ticks after
    // the attack started; through the end of the action. Guarded hits: the hook does not tell hit from block, so they
    // use the hit delay when the hook fires and the whiff rule otherwise.
    const bool attack = t.dash_cancel && t.CancelAllowed(in.action) && !hitstun;
    const bool connected = s.hit_tick != 0 && s.hit_action == in.action && s.hit_tick - 1 >= s.action_tick;
    bool window = false;
    if (attack) {
        if (connected && tick + 1 >= s.hit_tick + std::uint32_t(std::max(0, t.cancel_delay_hit))) {
            window = true;
        }
        if (t.cancel_on_whiff && tick >= s.action_tick + std::uint32_t(std::max(0, t.cancel_delay_whiff))) {
            window = true;
        }
    }
    if (window && out.request < 0 && in.grounded && !in.queue_full) {
        if (t.direct_dash_cancel && Live(s.cancel_until, tick)) {
            out.request = kActDash;
            Note(s, kEvDashCancel, tick);
            if (in.stick_yaw_ok) {
                out.set_yaw = true;
                out.yaw = in.stick_yaw;
            } else if (in.target_ok) {
                out.set_yaw = true;
                out.yaw = in.target_yaw;
            }
            s.cancel_until = s.dash_until = 0;
        } else if (!in.r1.held && Live(s.xjump_until, tick)) {
            out.request = kActJump; // jump cancel: the momentum goes into the air (Post, H7)
            s.xjump_until = 0;
            Note(s, kEvCancelJump, tick);
        } else if (in.r1.held && Live(s.guard_until, tick)) {
            // block cancel: guard with the facing kept; a moving fighter slides with its current speed. R2 / a flick
            // stay buffered for the guard's first tick (attack -> R1 -> R2 is the combo extender).
            RequestGuard(out, s, in, in.yaw);
            s.flags |= kFlagBlockCancel;
            const float v = std::hypot(in.vel_x, in.vel_z);
            if (t.guard_slide && v >= t.slide_min_speed) {
                Preset(s, std::atan2(in.vel_x, in.vel_z), v, t.slide_friction);
            }
            s.guard_until = 0;
            Note(s, kEvCancelGuard, tick);
        }
    }
    const bool bc_guard = in.action == kActGuard && (s.flags & kFlagBlockCancel) != 0;
    const bool bc_ready = bc_guard && tick >= s.action_tick + std::uint32_t(std::max(0, t.bc_move_delay_ticks));

    // ---- 3. ground dash ---------------------------------------------------------------------------------------------
    if (t.dash && our_dash) {
        ++s.dash_age;
        const int b = std::max(1, t.dash_burst_ticks);
        const int w = std::clamp(t.dash_rhythm_ticks, 0, b);
        const float desired = in.stick_yaw_ok ? in.stick_yaw : s.dash_yaw;
        if (Live(s.dash_until, tick)) {
            s.dash_until = 0;
            const float d = std::fabs(AngleDiff(desired, s.dash_yaw));
            if (in.stick_yaw_ok && d >= Rad(t.dash_reverse_angle) && s.dash_age < b) {
                s.dash_spd = t.dash_burst_speed;
                Note(s, kEvDashReverse, tick);
            } else if (s.dash_age >= b - w && s.dash_age < b) {
                s.dash_spd = std::max(s.dash_spd, t.dash_burst_speed);
                Note(s, kEvDashRhythm, tick);
            } else if (s.dash_age < b - w) {
                s.dash_spd *= t.dash_early_factor;
                Note(s, kEvDashEarly, tick);
            } else {
                Note(s, kEvDashLate, tick); // keeps the skid speed, accelerates below
            }
            s.dash_yaw = desired;
            s.dash_age = 0;
            s.flags &= ~kFlagStopping;
        } else if (in.stick_yaw_ok) {
            const float diff = AngleDiff(desired, s.dash_yaw);
            const float frac = t.dash_burst_speed > 0 ? std::clamp(s.dash_spd / t.dash_burst_speed, 0.0f, 1.0f) : 1;
            const float rate = Rad(t.dash_turn_slow + (t.dash_turn_fast - t.dash_turn_slow) * frac);
            s.dash_yaw = Wrap(s.dash_yaw + std::clamp(diff, -rate, rate));
            if (std::fabs(diff) > Rad(t.dash_skid_angle)) {
                s.dash_spd = std::max(0.0f, s.dash_spd - t.dash_skid_decel);
            }
        }
        const float target = s.dash_age < b ? t.dash_burst_speed : (in.r2.held ? t.dash_run_speed : 0.0f);
        if (s.dash_spd < target) {
            s.dash_spd = std::min(target, s.dash_spd + t.dash_redash_accel);
        } else if (s.dash_spd > target && target > 0) {
            s.dash_spd = std::max(target, s.dash_spd - t.dash_settle_decel);
        }
        s.face_yaw = Smooth(t, s.face_yaw, s.dash_yaw);
        if (!in.r2.held && s.dash_age >= b && (s.flags & kFlagStopping) == 0 && out.request < 0 && !in.queue_full) {
            out.request = kActStand;
            s.flags |= kFlagStopping;
            Note(s, kEvDashStop, tick);
        }
        out.set_yaw = true;
        out.yaw = s.face_yaw;
    } else if (t.dash && out.request < 0 && Live(s.dash_until, tick) && in.grounded && !hitstun &&
               Startable(in.action) && (!bc_guard || bc_ready) && !in.queue_full) {
        out.request = kActDash;
        Note(s, kEvDashRequest, tick);
        // face the dash direction first, so the arbiter has no reason to insert a turn
        if (in.stick_yaw_ok) {
            out.set_yaw = true;
            out.yaw = in.stick_yaw;
        } else if (in.target_ok) {
            out.set_yaw = true;
            out.yaw = in.target_yaw;
        }
    }
    if (in.action == kActDash) {
        s.dash_until = 0;
    }

    // ---- moves out of a dash or a slide: jump (Cross), follow-up attack (Square), step (R1 + flick) ----------------
    if ((our_dash || sliding) && out.request < 0 && in.grounded && !in.queue_full) {
        if (!in.r1.held && Live(s.xjump_until, tick)) {
            out.request = kActJump;
            s.xjump_until = 0;
            Note(s, kEvMoveJump, tick);
        } else if (t.followup_attack >= 0 && Live(s.sq_until, tick)) {
            out.request = t.followup_attack;
            s.sq_until = 0;
            if (in.target_ok) {
                // face the target for the pick: else the arbiter inserts its auto-turn and the attack is lost
                // (run b bc_dash_5 / 7: Square in the skid after the dash -> turn 4 ticks -> stand)
                out.set_yaw = true;
                out.yaw = in.target_yaw;
            }
            Note(s, kEvFollowup, tick);
        }
    }
    // step: R1 held + a stick flick in a guard-slide or the block-cancel guard
    if (out.request < 0 && in.action == kActGuard && (sliding || bc_ready) && in.r1.held && Live(s.step_until, tick) &&
        in.grounded && !in.queue_full) {
        out.request = kActStep;
        s.step_until = 0;
        Note(s, kEvSlideStep, tick);
    }

    // wavedash step: the step pose lasts while our slide runs; below slide_min_speed it ends (guard with R1 held)
    if (wd_step && out.request < 0 && !in.queue_full && in.grounded &&
        ((s.flags & kFlagSlide) == 0 || std::hypot(s.slide_x, s.slide_z) < t.slide_min_speed)) {
        if (in.r1.held) {
            RequestGuard(out, s, in, in.yaw);
        } else {
            out.request = kActStand;
        }
        s.flags &= ~(kFlagWdStep | kFlagWdPos | kFlagSlide);
    }

    // ---- 6. guard-slide start (owner 12-05: skip the auto-turn) -------------------------------------------------------
    // R1 in a run, our dash or a skid goes straight into guard with the current facing. The arbiter inserts its
    // auto-turn (id 4) when the facing is far from the lock target, so for the pick the facing points at the target
    // (out.set_yaw) and Post puts the old facing back (kFlagKeepYaw).
    if (in.action == kActGuard) {
        s.guard_until = 0;
    }
    const bool moving = in.action == kActRun || our_dash ||
                        ((in.action == kActStand || in.action == kActTurn) && (s.flags & kFlagSlide) != 0);
    if (t.guard_slide && moving && Live(s.guard_until, tick) && in.r1.held && in.grounded && !hitstun &&
        out.request < 0 && !in.queue_full) {
        RequestGuard(out, s, in, our_dash ? s.face_yaw : in.yaw);
        Note(s, kEvGuardRequest, tick);
    }

    // ---- 8. wavedash: R1 + stick in the squat or low / early in the air --------------------------------------------
    const bool squat = in.action == kActJump && in.phase_kind == 0 && in.grounded;
    if (in.action == kActJump && !in.grounded) {
        ++s.air_ticks;
    }
    if (t.wavedash && (s.flags & kFlagWavedash) == 0 && !hitstun && in.stick_yaw_ok && in.r1.held &&
        (in.r1.pressed || Live(s.step_until, tick) || (s.flags & kFlagBlockJumped) != 0)) {
        const bool low = !in.grounded && Airborne(in.action) &&
                         (s.air_ticks <= t.wd_window || in.pos_y - s.takeoff_y < t.wd_height);
        if (squat || low) {
            const float norm = std::clamp((mag - t.stick_deadzone) / std::max(1e-3f, 1 - t.stick_deadzone), 0.f, 1.f);
            const float speed = t.wd_speed * (0.5f + 0.5f * norm);
            Preset(s, in.stick_yaw, speed, t.wd_friction);
            Note(s, kEvWavedash, tick);
            if (squat && !in.queue_full && (out.request < 0 || out.request == kActJump)) {
                if (t.wd_step) {
                    out.request = kActStep; // still on the ground: the step's look, our slide
                    s.flags |= kFlagWdStep;
                    s.flags &= ~kFlagWdPos;
                } else {
                    RequestGuard(out, s, in, in.yaw); // still on the ground: straight into the slide
                }
                s.jump_until = 0;
                s.flags &= ~(kFlagAir | kFlagBlockJumped);
            } else if (low) {
                s.flags |= kFlagWavedash; // down now; the slide starts on landing
                s.slide_x = s.preset_x;
                s.slide_z = s.preset_z;
            }
        }
    }
    if (s.flags & kFlagWavedash) {
        out.kick_gravity_t = true;
        out.gravity_t = t.wd_fall_t;
    }

    // ---- 7. air: carried speed + drift; landing keeps it ---------------------------------------------------------
    if ((s.flags & kFlagAir) != 0) {
        if (hitstun) {
            s.flags &= ~(kFlagAir | kFlagWavedash | kFlagBlockJumped);
        } else if (in.grounded && s.air_ticks == 0 && !Airborne(in.action)) {
            // the jump never left the ground (run b: native jump requests out of guard / charge / attacks) and is
            // over: drop the air state, else it stays set into later actions
            s.flags &= ~(kFlagAir | kFlagWavedash | kFlagBlockJumped);
        } else if (in.grounded && s.air_ticks > 0 && !(in.action == kActJump && in.phase_kind == 0)) {
            // landed (the landing action, or the jump's last tick on the ground). air_ticks > 0: a jump out of the
            // charge (block jump, run b 12-05) skips the squat and shows phase 4 while still grounded for a tick.
            const float vx = s.slide_x, vz = s.slide_z;
            const bool wd = (s.flags & kFlagWavedash) != 0;
            s.flags &= ~(kFlagAir | kFlagWavedash | kFlagBlockJumped);
            if (t.land_carry || wd) {
                if ((wd || in.r1.held) && t.guard_slide && !in.queue_full &&
                    (out.request < 0 || out.request == kActJump)) {
                    if (!wd) {
                        Preset(s, std::atan2(vx, vz), std::hypot(vx, vz), t.slide_friction);
                    }
                    if (wd && t.wd_step) {
                        out.request = kActStep;
                        s.flags |= kFlagWdStep;
                        s.flags &= ~kFlagWdPos;
                    } else {
                        RequestGuard(out, s, in, in.yaw);
                    }
                } else if (std::hypot(vx, vz) >= t.slide_min_speed) {
                    s.flags |= kFlagSlide; // skid in the landing (stand), dash stop friction
                    s.slide_x = vx;
                    s.slide_z = vz;
                    s.slide_fric = t.dash_stop_friction;
                }
                Note(s, kEvLand, tick);
            }
        } else if (!in.grounded && (s.flags & kFlagWavedash) == 0) {
            const float keep = std::max(0.0f, 1.0f - t.air_friction * kTick);
            float vx = s.slide_x * keep, vz = s.slide_z * keep;
            const float cap = std::max(t.air_max_speed, std::hypot(vx, vz));
            if (in.stick_yaw_ok) {
                const float a = t.air_accel * std::min(1.0f, mag);
                vx += std::sin(in.stick_yaw) * a;
                vz += std::cos(in.stick_yaw) * a;
            }
            const float sp = std::hypot(vx, vz);
            if (sp > cap && sp > 0) {
                vx *= cap / sp;
                vz *= cap / sp;
            }
            s.slide_x = vx;
            s.slide_z = vz;
        }
    }

    // ---- 11. leader switch (H11): L2 + right-stick flick within ls_window ticks; detection only -------------------
    {
        const float rmag = std::hypot(in.rx, in.ry);
        const bool rflick = rmag >= t.ls_flick_hi && std::min(s.rmag1, s.rmag2) < t.ls_flick_lo;
        s.rmag2 = s.rmag1;
        s.rmag1 = rmag;
        // a down flick while a fast fall is possible (airborne in a jump / free fall) stays the fast fall
        const bool ff_possible = t.fast_fall && !in.grounded && Airborne(in.action);
        const bool down = in.ry > 0 && in.ry >= std::fabs(in.rx);
        if (rflick && !(ff_possible && down)) {
            s.rflick_tick = tick + 1;
        }
        // the switch's L2 stays hidden from the game until released (else the cleared bit re-reads as a new press:
        // run d / ls1 gave a second switch and would call the support on the next tick)
        bool l2_pressed = in.l2.pressed;
        if (s.flags & kFlagL2Hold) {
            // (the incoming fighter of a partner switch gets the flag on the switch tick, when its controller still
            // holds the COM's bits: keep it until a tick after the switch shows L2 released)
            if (!in.l2.held && s.ls_tick != tick + 1) {
                s.flags &= ~kFlagL2Hold;
            } else {
                out.suppress_l2 = t.ls_suppress_l2;
                l2_pressed = false;
            }
        }
        if (l2_pressed) {
            s.l2_tick = tick + 1;
        }
        const std::uint32_t w = std::uint32_t(std::max(0, t.ls_window));
        const bool cool = s.ls_tick == 0 || tick + 1 >= s.ls_tick + std::uint32_t(std::max(0, t.ls_cooldown_ticks));
        if (t.leader_switch && !hitstun && cool && s.l2_tick != 0 && s.rflick_tick != 0 &&
            (s.l2_tick == tick + 1 || s.rflick_tick == tick + 1) && tick + 1 - s.l2_tick <= w &&
            tick + 1 - s.rflick_tick <= w && s.ls_tick != tick + 1) {
            s.ls_tick = tick + 1;
            s.l2_tick = s.rflick_tick = 0;
            out.leader_switch = true;
            out.suppress_l2 = t.ls_suppress_l2;
            if (in.l2.held) {
                s.flags |= kFlagL2Hold;
            }
            Note(s, kEvLeaderSwitch, tick);
        }
        // the switch buffer: what was pressed in the last ls_buffer_ticks (kept by the outgoing fighter)
        if (s.ls_tick == tick + 1) {
            const int n = std::clamp(t.ls_buffer_ticks, 1, 3);
            s.ls_mask = in.pressed_bits | (n >= 2 ? s.pressed1 : 0u) | (n >= 3 ? s.pressed2 : 0u);
        }
        s.pressed2 = s.pressed1;
        s.pressed1 = in.pressed_bits;
    }

    s.vel_x = in.vel_x;
    s.vel_z = in.vel_z;
    s.pos_y_pre = in.pos_y;
    return out;
}

PostOut Post(const Tuning& t, FighterState& s, const PostIn& in, int pre_action) {
    PostOut out;
    const std::uint32_t tick = in.tick;
    const bool changed = in.action != pre_action;
    if (in.action != s.prev_action) {
        s.action_tick = tick;
    }

    // ---- 5. movement is free ----------------------------------------------------------------------------------------
    if (t.free_movement && t.Free(in.action)) {
        out.zero_costs = true;
        if (changed && in.stamina < s.stamina_pre) {
            out.set_stamina = true;
            out.stamina = s.stamina_pre;
            Note(s, kEvStaminaKept, tick);
        }
    }

    // ---- 6. momentum out of a dash, run, slide or attack cancel -------------------------------------------------------
    if (changed) {
        const bool from_dash = pre_action == kActDash && (s.flags & kFlagDash) != 0;
        const bool from_run = pre_action == kActRun;
        const bool from_skid = (pre_action == kActStand || pre_action == kActTurn || pre_action == kActGuard ||
                                pre_action == t.followup_attack || pre_action == kActStep) &&
                               (s.flags & kFlagSlide) != 0;
        float vx = s.vel_x, vz = s.vel_z;
        if (from_dash) {
            vx = std::sin(s.dash_yaw) * s.dash_spd;
            vz = std::cos(s.dash_yaw) * s.dash_spd;
        } else if (from_skid) {
            vx = s.slide_x;
            vz = s.slide_z;
        }
        const float speed = std::hypot(vx, vz);
        float fric = -1;
        const bool wd_step = in.action == kActStep && (s.flags & kFlagWdStep) != 0;
        if ((in.action == kActGuard || wd_step) && (s.flags & kFlagPreset) != 0) {
            vx = s.preset_x; // attack cancel or wavedash: the preset slide
            vz = s.preset_z;
            fric = s.preset_fric;
            Note(s, kEvSlide, tick);
        } else if (in.action == kActGuard && t.guard_slide && (from_dash || from_run || from_skid) &&
                   speed >= t.slide_min_speed) {
            fric = t.slide_friction;
            Note(s, kEvSlide, tick);
        } else if (in.action == kActStand && from_dash && (s.flags & kFlagStopping) != 0) {
            fric = t.dash_stop_friction;
        } else if (in.action == kActStand && (s.flags & kFlagSlide) != 0 && pre_action != kActStand) {
            fric = s.slide_fric; // landing skid (set in Pre)
            vx = s.slide_x;
            vz = s.slide_z;
        } else if (in.action == kActTurn && t.guard_slide && (from_dash || from_run || from_skid) &&
                   speed >= t.slide_min_speed) {
            fric = t.slide_friction; // fallback if the arbiter still inserts its auto-turn
        } else if (in.action == t.followup_attack && (from_dash || from_skid) && speed >= t.slide_min_speed) {
            fric = t.slide_friction; // a moving attack that keeps the slide
        }
        if (in.action != kActGuard) {
            s.flags &= ~(kFlagPreset | kFlagBlockCancel);
        }
        if (in.action != kActStep) {
            s.flags &= ~(kFlagWdStep | kFlagWdPos);
        }
        if (fric >= 0) {
            out.set_impulse = true;
            out.imp_x = vx - (wd_step ? in.a70_x : 0.0f); // the step's own drive is cancelled: the slide is ours
            out.imp_z = vz - (wd_step ? in.a70_z : 0.0f);
            out.decay = fric;
            out.hold = 0;
            s.flags |= kFlagSlide;
            s.flags &= ~kFlagPreset;
            const float keep = std::max(0.0f, 1.0f - fric * kTick);
            s.slide_x = vx * keep;
            s.slide_z = vz * keep;
            s.slide_fric = fric;
        } else {
            s.flags &= ~kFlagSlide;
        }
        // jump start: the ground speed goes into the air (H7)
        if (in.action == kActJump && t.air_carry) {
            s.flags |= kFlagAir;
            s.air_ticks = 0;
            s.takeoff_y = s.pos_y_pre;
            s.slide_x = vx;
            s.slide_z = vz;
            Note(s, kEvAirCarry, tick);
        }
    } else if ((s.flags & kFlagSlide) != 0 && in.action == kActStep && (s.flags & kFlagWdStep) != 0) {
        // wavedash step: our slide every tick, the step's drive cancelled. Run b: the step's phases override the
        // velocity (stock step: drive 7.5 + impulse 10.75 but 0 u/tick after its first tick). If last tick moved
        // much less than the slide asked, move the position ourselves for the rest of this step.
        const float want = std::hypot(s.slide_x, s.slide_z);
        const float keep = std::max(0.0f, 1.0f - s.slide_fric * kTick);
        if ((s.flags & kFlagWdPos) == 0 && want >= t.slide_min_speed &&
            std::hypot(s.vel_x, s.vel_z) < 0.3f * want / std::max(keep, 1e-3f)) {
            s.flags |= kFlagWdPos;
        }
        out.set_impulse = true;
        out.decay = 0;
        out.hold = 0;
        if (s.flags & kFlagWdPos) {
            out.imp_x = -in.a70_x;
            out.imp_z = -in.a70_z;
            out.add_pos = true;
            out.pos_dx = s.slide_x * kTick;
            out.pos_dz = s.slide_z * kTick;
        } else {
            out.imp_x = s.slide_x - in.a70_x;
            out.imp_z = s.slide_z - in.a70_z;
        }
        s.slide_x *= keep;
        s.slide_z *= keep;
    } else if ((s.flags & kFlagSlide) != 0 &&
               (in.action == kActStand || in.action == kActGuard || in.action == kActTurn ||
                in.action == t.followup_attack)) {
        // The game resets the impulse on the action's next phase (measured 12-05: the stand after a dash zeroes
        // P+0xa80 one tick after the stop), so the slide is ours: rewrite it each tick and apply the friction here.
        if (std::hypot(s.slide_x, s.slide_z) < t.slide_min_speed) {
            s.flags &= ~kFlagSlide;
        } else {
            out.set_impulse = true;
            out.imp_x = s.slide_x;
            out.imp_z = s.slide_z;
            out.decay = 0;
            out.hold = 0;
            const float keep = std::max(0.0f, 1.0f - s.slide_fric * kTick);
            s.slide_x *= keep;
            s.slide_z *= keep;
        }
    }

    // ---- 7. air velocity (carried + drift), written every airborne tick (also the squat: no dead stop) -------------
    if ((s.flags & kFlagAir) != 0 && Airborne(in.action)) {
        out.set_impulse = true;
        out.imp_x = s.slide_x - in.a70_x;
        out.imp_z = s.slide_z - in.a70_z;
        out.decay = 0;
        out.hold = 0;
    } else if ((s.flags & kFlagAir) != 0 && !Airborne(in.action) && in.action != kActGuard) {
        // the jump did not happen or ended without a landing seen in Pre
        if (changed && pre_action == kActJump) {
            s.flags &= ~(kFlagAir | kFlagWavedash | kFlagBlockJumped);
        }
    }

    // ---- 3. ground dash: start and per-tick velocity ----------------------------------------------------------------
    if (t.dash && in.action == kActDash && (changed || (s.flags & kFlagDash) == 0)) {
        s.flags |= kFlagDash;
        s.flags &= ~kFlagStopping;
        s.dash_age = 0;
        s.dash_until = 0; // the press that started it is used up
        s.cancel_until = 0;
        s.dash_spd = t.dash_burst_speed;
        s.dash_yaw = in.stick_yaw_ok ? in.stick_yaw : in.target_ok ? in.target_yaw : in.yaw;
        s.face_yaw = s.dash_yaw; // the start snaps (the arbiter saw this facing); later changes are smoothed
        Note(s, kEvDashStart, tick);
    }
    if (in.action != kActDash) {
        s.flags &= ~(kFlagDash | kFlagStopping);
    } else if (s.flags & kFlagDash) {
        const float dx = std::sin(s.dash_yaw), dz = std::cos(s.dash_yaw);
        out.set_yaw = true;
        out.yaw = s.face_yaw;
        out.set_impulse = true;
        // the game adds its own drive speed (stock loop: 14 along the facing); the impulse makes up the rest
        float ax = in.a70_x, az = in.a70_z;
        if (in.dash_in_skipped && std::hypot(ax, az) < 1e-3f) {
            // H9 moved the dash to its loop phase this tick: the loop sets its drive after the pick (run c: 1.86
            // u/tick on that tick = our impulse plus the drive), so subtract the drive it is about to add
            ax = dx * t.dash_start_drive;
            az = dz * t.dash_start_drive;
        } else if (t.dash_rm_comp && in.phase_kind == 1 && std::hypot(ax, az) < 1e-3f && s.dash_age > 1) {
            // start phase: the dash-in moves the fighter by its animation on top of our impulse. Last tick's speed
            // along the dash minus the impulse we had set = the animation's share; take it off this tick's impulse
            const float along = s.vel_x * dx + s.vel_z * dz;
            const float rm = along - (in.a80_x * dx + in.a80_z * dz);
            if (rm > 0) {
                ax = dx * rm;
                az = dz * rm;
            }
        }
        out.imp_x = dx * s.dash_spd - ax;
        out.imp_z = dz * s.dash_spd - az;
        out.decay = 0;
        out.hold = 0;
        out.set_turn_rate = true; // our steering only: the stock loop clamp would pull toward the stick
        out.turn_rate = 0;
    }

    // ---- 6. guard-slide start: the facing the fighter had before the pick ------------------------------------------
    if (s.flags & kFlagKeepYaw) {
        if (in.action == kActGuard || in.action == pre_action) {
            out.set_yaw = true;
            out.yaw = s.keep_yaw;
        }
        s.flags &= ~kFlagKeepYaw; // one pick only (Pre sets it again while the request is buffered)
    }

    // ---- 1. fast fall: the pick may have written the new phase's gravity scale --------------------------------------
    if (s.flags & kFlagFastFall) {
        out.set_gravity_scale = true;
        out.gravity_scale = t.ff_gravity_scale;
    }
    s.prev_action = in.action;
    return out;
}

} // namespace JStars::Move
