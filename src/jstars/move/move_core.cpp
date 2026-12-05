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
    f("free_actions", t.free_actions);
    f("slide_friction", t.slide_friction);
    f("slide_min_speed", t.slide_min_speed);
}

} // namespace

float AngleDiff(float a, float b) {
    return Wrap(a - b);
}

bool Tuning::CancelAllowed(int action) const {
    if (cancel_actions.empty()) {
        return (action >= 23 && action <= 46) || (action >= 88 && action <= 97);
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

PreOut Pre(const Tuning& t, FighterState& s, const PreIn& in) {
    PreOut out;
    const std::uint32_t tick = in.tick;
    s.done_tick = tick + 1;
    s.stamina_pre = in.stamina;
    const int buf = std::max(1, t.buffer_ticks);
    const bool hitstun = t.InHitstun(in.action);
    if (in.r2.pressed) {
        s.dash_until = tick + buf;
        s.cancel_until = tick + buf;
    }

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

    // ---- 4. dash cancel ---------------------------------------------------------------------------------------------
    if (t.dash_cancel && out.request < 0 && Live(s.cancel_until, tick) && !hitstun && t.CancelAllowed(in.action) &&
        s.hit_tick != 0 && s.hit_action == in.action && s.hit_tick - 1 >= s.action_tick && !in.queue_full) {
        out.request = kActDash;
        s.cancel_until = 0;
        s.dash_until = 0;
        Note(s, kEvDashCancel, tick);
        if (in.stick_yaw_ok) {
            out.set_yaw = true;
            out.yaw = in.stick_yaw;
        }
    }

    // ---- 3. ground dash ---------------------------------------------------------------------------------------------
    if (t.dash && in.action == kActDash && (s.flags & kFlagDash) != 0) {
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
        if (!in.r2.held && s.dash_age >= b && (s.flags & kFlagStopping) == 0 && out.request < 0 && !in.queue_full) {
            out.request = kActStand;
            s.flags |= kFlagStopping;
            Note(s, kEvDashStop, tick);
        }
        out.set_yaw = true;
        out.yaw = s.dash_yaw;
    } else if (t.dash && out.request < 0 && Live(s.dash_until, tick) && in.grounded && !hitstun &&
               Startable(in.action) && !in.queue_full) {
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

    // ---- 6. guard-slide start (owner 12-05: skip the auto-turn) -------------------------------------------------------
    // R1 in a run, our dash or a skid goes straight into guard with the current facing. The arbiter inserts its
    // auto-turn (id 4) when the facing is far from the lock target, so for the pick the facing points at the target
    // (out.set_yaw) and Post puts the old facing back (kFlagKeepYaw).
    if (in.r1.pressed) {
        s.guard_until = tick + buf;
    }
    if (in.action == kActGuard) {
        s.guard_until = 0;
    }
    const bool moving = in.action == kActRun || (in.action == kActDash && (s.flags & kFlagDash) != 0) ||
                        ((in.action == kActStand || in.action == kActTurn) && (s.flags & kFlagSlide) != 0);
    if (t.guard_slide && moving && Live(s.guard_until, tick) && in.r1.held && in.grounded && !hitstun &&
        out.request < 0 && !in.queue_full) {
        out.request = kActGuard;
        s.flags |= kFlagKeepYaw;
        s.keep_yaw = in.action == kActDash && (s.flags & kFlagDash) != 0 ? s.dash_yaw : in.yaw;
        if (in.target_ok) {
            out.set_yaw = true;
            out.yaw = in.target_yaw;
        }
        Note(s, kEvGuardRequest, tick);
    }

    s.vel_x = in.vel_x;
    s.vel_z = in.vel_z;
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

    // ---- 6. momentum out of a dash or run -----------------------------------------------------------------------------
    if (changed) {
        const bool from_dash = pre_action == kActDash && (s.flags & kFlagDash) != 0;
        const bool from_run = pre_action == kActRun;
        const bool from_skid = (pre_action == kActStand || pre_action == kActTurn) && (s.flags & kFlagSlide) != 0;
        float vx = s.vel_x, vz = s.vel_z;
        if (from_dash) {
            vx = std::sin(s.dash_yaw) * s.dash_spd;
            vz = std::cos(s.dash_yaw) * s.dash_spd;
        }
        const float speed = std::hypot(vx, vz);
        float fric = -1;
        if (in.action == kActGuard && t.guard_slide && (from_dash || from_run || from_skid) &&
            speed >= t.slide_min_speed) {
            fric = t.slide_friction;
            Note(s, kEvSlide, tick);
        } else if (in.action == kActStand && from_dash && (s.flags & kFlagStopping) != 0) {
            fric = t.dash_stop_friction;
        } else if (in.action == kActTurn && t.guard_slide && (from_dash || from_run || from_skid) &&
                   speed >= t.slide_min_speed) {
            // R1 while running toward a target behind: the arbiter inserts its auto-turn (id 4, 3 ticks) before the
            // guard (measured 12-05); the momentum rides through the turn into the guard-slide
            fric = t.slide_friction;
        }
        if (fric >= 0) {
            out.set_impulse = true;
            out.imp_x = vx;
            out.imp_z = vz;
            out.decay = fric;
            out.hold = 0;
            s.flags |= kFlagSlide;
            const float keep = std::max(0.0f, 1.0f - fric * kTick);
            s.slide_x = vx * keep;
            s.slide_z = vz * keep;
            s.slide_fric = fric;
        } else {
            s.flags &= ~kFlagSlide;
        }
    } else if ((s.flags & kFlagSlide) != 0 &&
               (in.action == kActStand || in.action == kActGuard || in.action == kActTurn)) {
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

    // ---- 3. ground dash: start and per-tick velocity ----------------------------------------------------------------
    if (t.dash && in.action == kActDash && (changed || (s.flags & kFlagDash) == 0)) {
        s.flags |= kFlagDash;
        s.flags &= ~kFlagStopping;
        s.dash_age = 0;
        s.dash_until = 0; // the press that started it is used up
        s.cancel_until = 0;
        s.dash_spd = t.dash_burst_speed;
        s.dash_yaw = in.stick_yaw_ok ? in.stick_yaw : in.target_ok ? in.target_yaw : in.yaw;
        Note(s, kEvDashStart, tick);
    }
    if (in.action != kActDash) {
        s.flags &= ~(kFlagDash | kFlagStopping);
    } else if (s.flags & kFlagDash) {
        const float dx = std::sin(s.dash_yaw), dz = std::cos(s.dash_yaw);
        out.set_yaw = true;
        out.yaw = s.dash_yaw;
        out.set_impulse = true;
        // the game adds its own drive speed (stock loop: 14 along the facing); the impulse makes up the rest
        out.imp_x = dx * s.dash_spd - in.a70_x;
        out.imp_z = dz * s.dash_spd - in.a70_z;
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
