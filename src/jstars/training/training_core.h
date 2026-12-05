// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// training_core.h -- ENHANCEMENT (Enhanced mode, JSTARS_TRAINING=1; offline only): the Training rules, pure. No game or
// emulator calls, so tests/training_core_test.cpp runs it on the host. The glue (training_glue.cpp) reads the two
// fighters once per game frame (the pad-read boundary), calls Core::Step and writes back what it returns. Written new
// for the PS4 build (research/PORT_TRAINING_1V1_GHOST.md section 1).
//
// Fighter 0 is the player (P1 lead), fighter 1 the dummy (the player's lock target, a pad-2 fighter in the usual
// Free Battle 2 Players setup with the partners set to "Don't participate").
//
// Per frame, for each fighter:
//   - damage = the HP drop since the last frame (after our own writes); every drop is one hit;
//   - a combo runs while the fighter is in a reaction action (ids kReactLo..kReactHi: hitstun, knockdown, get-up) or
//     took a hit this frame; it ends on the first frame out of reaction without a hit;
//   - KO floor: HP is never left under ko_floor x max (the game KOs at 0; the floor is applied every frame);
//   - refill: refill_delay frames after a combo ended (and no new hit), HP and red HP go back to max;
//   - infinite stamina: stamina = its current max every frame.
// Frame advantage (approximate, from action ids only; the hit vs block field is not known yet): after a hit, the
// frame each fighter is first "free" again (an idle action: stand, guard, turn, run) is noted; once both are free,
// advantage = defender's free frame - attacker's free frame (positive: the attacker may act first). A new hit
// restarts the measurement; none after kAdvTimeout frames.
// Position actions (chord: L3 + R3 held, edge on the frame the chord completes; the d-pad picks the action):
//   none = both fighters to the start spots, Up = save the current spots, Down = the saved spots (start spots if none),
//   Left = dummy record on / off, Right = dummy playback on / off.
// Dummy record / playback: while recording, the player's pad sample goes to the dummy's pad (the player's own pad
// gets a neutral sample) and is stored per frame (at most kMaxRecord frames); playback loops the stored samples on
// the dummy's pad. Input history: the player's buttons and stick direction, one entry per change.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <string>
#include <vector>

namespace JStars::Training {

// Pad buttons (the PS4 pad layout, OrbisPadButtonDataOffset).
namespace Btn {
inline constexpr uint32_t L3 = 0x2, R3 = 0x4, Options = 0x8, Up = 0x10, Right = 0x20, Down = 0x40, Left = 0x80,
                          L2 = 0x100, R2 = 0x200, L1 = 0x400, R1 = 0x800, Triangle = 0x1000, Circle = 0x2000,
                          Cross = 0x4000, Square = 0x8000, TouchPad = 0x100000;
inline constexpr uint32_t DPad = Up | Right | Down | Left;
inline constexpr uint32_t Chord = L3 | R3;
} // namespace Btn

inline constexpr int32_t kReactLo = 47, kReactHi = 87; // MOVEMENT_BASELINE / MOVEMENT_CODE_MAP 2.3 (reactions)
inline constexpr int kAdvTimeout = 240;                 // frames
inline constexpr size_t kMaxRecord = 1800;              // 60 s at 30 frames a second
inline constexpr size_t kHistory = 14;

inline bool IsReaction(int32_t a) {
    return a >= kReactLo && a <= kReactHi;
}
// Free = the fighter can act: stand (0, also landing / dash end), guard (1), turn (4), run (10).
inline bool IsFree(int32_t a) {
    return a == 0 || a == 1 || a == 4 || a == 10;
}

struct Fighter {
    bool ok = false;
    int32_t hp = 0, red = 0, hp_max = 0;
    int32_t stamina = 0, stamina_max = 0;
    int32_t action = -1;
    float pos[3]{};
    float yaw = 0;
};

struct Spot {
    bool ok = false;
    float pos[2][3]{};
    float yaw[2]{};
};

struct PadSample {
    uint32_t buttons = 0;
    uint8_t lx = 128, ly = 128, rx = 128, ry = 128;
};

struct Config {
    bool refill = true;
    int refill_delay = 30; // frames (1 s)
    float ko_floor = 0.30f;
    bool infinite_stamina = true;
};

struct Writes {
    bool hp[2]{};
    int32_t hp_val[2]{}, red_val[2]{};
    bool stamina[2]{};
    int32_t stamina_val[2]{};
    bool place = false; // both fighters: pos + yaw
    float pos[2][3]{};
    float yaw[2]{};
};

enum class DummyMode : uint8_t { Idle, Recording, Playing };

struct Readout {
    int32_t last_damage = 0;  // the last hit on the dummy (game units / 100)
    int combo_hits = 0;       // current or last combo on the dummy
    int32_t combo_damage = 0;
    bool combo_live = false;
    int best_hits = 0;
    int32_t best_damage = 0;
    bool adv_ok = false;
    int adv = 0;              // frames, + = the player acts first (after the player's hit), from the player's side
    int32_t hp[2]{}, hp_max[2]{}, stamina[2]{};
    DummyMode dummy = DummyMode::Idle;
    size_t recorded = 0;      // frames stored
    std::string last_action;  // the last position action, for the key line
};

// Direction 1..9 (numpad notation, 5 = neutral) of a left stick sample (y grows downwards on the pad).
inline int StickDir(uint8_t lx, uint8_t ly) {
    const int x = int(lx) - 128, y = 128 - int(ly);
    const int t = 64; // half tilt
    const int h = x > t ? 1 : (x < -t ? -1 : 0);
    const int v = y > t ? 1 : (y < -t ? -1 : 0);
    return 5 + h + 3 * v;
}

struct HistoryEntry {
    int dir = 5;
    uint32_t buttons = 0;
    int frames = 1;
};

// "6 SQ+X" style text of one history entry (buttons of interest only).
inline std::string HistoryText(const HistoryEntry& e) {
    std::string s = std::to_string(e.dir);
    static const struct {
        uint32_t b;
        const char* n;
    } names[] = {{Btn::Square, "SQ"}, {Btn::Triangle, "TR"}, {Btn::Cross, "X"},   {Btn::Circle, "O"},
                 {Btn::L1, "L1"},     {Btn::R1, "R1"},       {Btn::L2, "L2"},     {Btn::R2, "R2"}};
    bool first = true;
    for (const auto& n : names) {
        if (e.buttons & n.b) {
            s += first ? " " : "+";
            s += n.n;
            first = false;
        }
    }
    s += "  " + std::to_string(e.frames);
    return s;
}

class Core {
public:
    explicit Core(Config c = {}) : cfg_(c) {}

    const Config& config() const { return cfg_; }
    const Readout& readout() const { return ro_; }
    const std::deque<HistoryEntry>& history() const { return hist_; }
    DummyMode dummy_mode() const { return mode_; }
    const Spot& start_spot() const { return start_; }
    const Spot& saved_spot() const { return saved_; }
    uint64_t frames() const { return frame_; }

    // A new fight (the battle object changed): everything but the config and the best combo is forgotten.
    void NewFight() {
        const int bh = ro_.best_hits;
        const int32_t bd = ro_.best_damage;
        *this = Core(cfg_);
        ro_.best_hits = bh;
        ro_.best_damage = bd;
    }

    // One game frame. f[0] player, f[1] dummy; p1 = the player's raw pad sample this frame.
    Writes Step(const Fighter f[2], const PadSample& p1) {
        Writes w;
        ++frame_;
        if (!f[0].ok || !f[1].ok) {
            return w;
        }
        if (!start_.ok) {
            start_ = SpotOf(f);
        }
        History(p1);
        Chord(p1, f, w);
        for (int i = 0; i < 2; ++i) {
            Vitals(i, f, w);
        }
        Advantage(f);
        for (int i = 0; i < 2; ++i) {
            ro_.hp[i] = (w.hp[i] ? w.hp_val[i] : f[i].hp) / 100;
            ro_.hp_max[i] = f[i].hp_max / 100;
            ro_.stamina[i] = (w.stamina[i] ? w.stamina_val[i] : f[i].stamina) / 1000; // percent
        }
        const bool chord = (p1.buttons & Btn::Chord) == Btn::Chord; // chord frames are never recorded
        if (mode_ == DummyMode::Recording && rec_.size() < kMaxRecord) {
            if (!chord) {
                rec_.push_back(p1);
            }
        } else if (mode_ == DummyMode::Recording) {
            mode_ = DummyMode::Idle; // full: stop
            ro_.last_action = "Record full";
        }
        if (mode_ == DummyMode::Playing && !rec_.empty()) {
            play_ = (play_ + 1) % rec_.size();
        }
        ro_.dummy = mode_;
        ro_.recorded = rec_.size();
        return w;
    }

    // What the player's own pad gives the game this frame (neutral while recording; the chord bits are kept off).
    PadSample PlayerPad(const PadSample& raw) const {
        PadSample out = raw;
        if ((raw.buttons & Btn::Chord) == Btn::Chord) {
            out.buttons &= ~(Btn::Chord | Btn::DPad);
        }
        if (mode_ == DummyMode::Recording) {
            out = PadSample{};
        }
        return out;
    }
    // The dummy's pad this frame: the player's sample while recording, the recording while playing, else `own`.
    bool DummyPad(const PadSample& p1_raw, PadSample* out) const {
        if (mode_ == DummyMode::Recording) {
            *out = p1_raw;
            if ((p1_raw.buttons & Btn::Chord) == Btn::Chord) {
                out->buttons &= ~(Btn::Chord | Btn::DPad); // the chord that stops the recording is not played back
            }
            return true;
        }
        if (mode_ == DummyMode::Playing && !rec_.empty()) {
            *out = rec_[play_ % rec_.size()];
            return true;
        }
        return false;
    }

private:
    static Spot SpotOf(const Fighter f[2]) {
        Spot s;
        s.ok = true;
        for (int i = 0; i < 2; ++i) {
            std::copy(f[i].pos, f[i].pos + 3, s.pos[i]);
            s.yaw[i] = f[i].yaw;
        }
        return s;
    }
    static void Place(const Spot& s, Writes& w) {
        w.place = true;
        for (int i = 0; i < 2; ++i) {
            std::copy(s.pos[i], s.pos[i] + 3, w.pos[i]);
            w.yaw[i] = s.yaw[i];
        }
    }

    void History(const PadSample& p) {
        const uint32_t b = p.buttons & ~(Btn::Chord | Btn::Options | Btn::TouchPad);
        const int d = StickDir(p.lx, p.ly);
        if (!hist_.empty() && hist_.front().dir == d && hist_.front().buttons == b) {
            hist_.front().frames = std::min(hist_.front().frames + 1, 999);
            return;
        }
        hist_.push_front(HistoryEntry{d, b, 1});
        while (hist_.size() > kHistory) {
            hist_.pop_back();
        }
    }

    void Chord(const PadSample& p, const Fighter f[2], Writes& w) {
        const bool held = (p.buttons & Btn::Chord) == Btn::Chord;
        const bool edge = held && !chord_held_;
        chord_held_ = held;
        if (!edge) {
            return;
        }
        const uint32_t d = p.buttons & Btn::DPad;
        if (d == Btn::Up) {
            saved_ = SpotOf(f);
            ro_.last_action = "Spot saved";
        } else if (d == Btn::Down) {
            Place(saved_.ok ? saved_ : start_, w);
            ro_.last_action = saved_.ok ? "Saved spot" : "Start spots";
            Settle();
        } else if (d == Btn::Left) {
            if (mode_ == DummyMode::Recording) {
                mode_ = DummyMode::Idle;
                ro_.last_action = "Recorded " + std::to_string(rec_.size()) + " frames";
            } else {
                mode_ = DummyMode::Recording;
                rec_.clear();
                play_ = 0;
                ro_.last_action = "Recording dummy";
            }
        } else if (d == Btn::Right) {
            if (mode_ == DummyMode::Playing) {
                mode_ = DummyMode::Idle;
                ro_.last_action = "Playback off";
            } else if (!rec_.empty()) {
                mode_ = DummyMode::Playing;
                play_ = rec_.size() - 1; // the next Step moves it to 0
                ro_.last_action = "Playback on";
            } else {
                ro_.last_action = "Nothing recorded";
            }
        } else if (d == 0) {
            Place(start_, w);
            ro_.last_action = "Start spots";
            Settle();
        }
    }

    // After a placement: no combo / advantage carries over, HP refills at once.
    void Settle() {
        for (auto& c : combo_) {
            c = Combo{};
            c.refill_in = 1;
        }
        adv_live_ = false;
    }

    struct Combo {
        bool live = false;
        int hits = 0;
        int32_t damage = 0;
        int refill_in = 0; // frames until the refill; 0 = none pending
        int32_t prev_hp = -1;
    };

    void Vitals(int i, const Fighter f[2], Writes& w) {
        const Fighter& me = f[i];
        Combo& c = combo_[i];
        if (me.hp_max <= 0) {
            return;
        }
        int32_t hp = me.hp, red = me.red;
        const int32_t dmg = c.prev_hp >= 0 && hp < c.prev_hp ? c.prev_hp - hp : 0;
        const bool react = IsReaction(me.action);
        if (dmg > 0) {
            if (!c.live) {
                c.live = true;
                c.hits = 0;
                c.damage = 0;
            }
            ++c.hits;
            c.damage += dmg;
            c.refill_in = 0;
            hit_frame_[i] = frame_;
            if (i == 1) {
                ro_.last_damage = dmg / 100;
            }
            // advantage restarts: fighter i was hit by the other one
            adv_live_ = true;
            adv_def_ = i;
            adv_free_[0] = adv_free_[1] = 0;
            adv_busy_[0] = adv_busy_[1] = false;
            adv_start_ = frame_;
        } else if (c.live && !react) {
            c.live = false;
            c.refill_in = cfg_.refill_delay;
            if (i == 1 && (c.hits > ro_.best_hits || (c.hits == ro_.best_hits && c.damage > ro_.best_damage * 100))) {
                ro_.best_hits = c.hits;
                ro_.best_damage = c.damage / 100;
            }
        }
        if (i == 1) {
            ro_.combo_live = c.live;
            if (c.hits > 0) {
                ro_.combo_hits = c.hits;
                ro_.combo_damage = c.damage / 100;
            }
        }
        // KO floor
        const int32_t floor = static_cast<int32_t>(std::lround(double(me.hp_max) * cfg_.ko_floor));
        if (hp < floor) {
            hp = floor;
            red = std::max(red, floor);
            w.hp[i] = true;
        }
        // refill
        if (cfg_.refill && c.refill_in > 0 && !c.live) {
            if (--c.refill_in == 0 && (hp < me.hp_max || red < me.hp_max)) {
                hp = red = me.hp_max;
                w.hp[i] = true;
            }
        } else if (cfg_.refill && !c.live && c.refill_in == 0 && !react && hp < me.hp_max && dmg == 0 &&
                   frame_ - hit_frame_[i] > uint64_t(cfg_.refill_delay)) {
            // damage that never made a combo (e.g. chip): refill after the same delay
            hp = red = me.hp_max;
            w.hp[i] = true;
        }
        if (w.hp[i]) {
            w.hp_val[i] = hp;
            w.red_val[i] = red;
        }
        c.prev_hp = hp;
        if (cfg_.infinite_stamina && me.stamina_max > 0 && me.stamina < me.stamina_max) {
            w.stamina[i] = true;
            w.stamina_val[i] = me.stamina_max;
        }
    }

    void Advantage(const Fighter f[2]) {
        if (!adv_live_) {
            return;
        }
        if (frame_ - adv_start_ > uint64_t(kAdvTimeout)) {
            adv_live_ = false;
            return;
        }
        for (int i = 0; i < 2; ++i) {
            // a fighter counts as free again only after it was seen busy (the hit frame may still show the old action)
            if (!IsFree(f[i].action)) {
                adv_busy_[i] = true;
            } else if (adv_free_[i] == 0 && adv_busy_[i]) {
                adv_free_[i] = frame_;
            }
        }
        if (adv_free_[0] && adv_free_[1]) {
            const int atk = 1 - adv_def_;
            const int adv_atk = int(int64_t(adv_free_[adv_def_]) - int64_t(adv_free_[atk]));
            ro_.adv = atk == 0 ? adv_atk : -adv_atk; // from the player's side
            ro_.adv_ok = true;
            adv_live_ = false;
        }
    }

    Config cfg_;
    Readout ro_;
    uint64_t frame_ = 0;
    Spot start_, saved_;
    bool chord_held_ = false;
    std::array<Combo, 2> combo_{};
    uint64_t hit_frame_[2]{};
    bool adv_live_ = false;
    int adv_def_ = 1;
    uint64_t adv_free_[2]{};
    bool adv_busy_[2]{};
    uint64_t adv_start_ = 0;
    DummyMode mode_ = DummyMode::Idle;
    std::vector<PadSample> rec_;
    size_t play_ = 0;
    std::deque<HistoryEntry> hist_;
};

// The readout's text lines (overlay panel and log).
inline std::vector<std::string> ReadoutLines(const Readout& r, const std::deque<HistoryEntry>& h, size_t history_lines) {
    std::vector<std::string> out;
    char b[160];
    std::snprintf(b, sizeof b, "Damage %d   Combo %d hits / %d%s", r.last_damage, r.combo_hits, r.combo_damage,
                  r.combo_live ? " ..." : "");
    out.emplace_back(b);
    const std::string adv = !r.adv_ok ? "-" : (r.adv > 0 ? "+" : "") + std::to_string(r.adv);
    std::snprintf(b, sizeof b, "Best %d hits / %d   Advantage %s", r.best_hits, r.best_damage, adv.c_str());
    out.emplace_back(b);
    std::snprintf(b, sizeof b, "You HP %d/%d ST %d%%   Dummy HP %d/%d ST %d%%", r.hp[0], r.hp_max[0], r.stamina[0],
                  r.hp[1], r.hp_max[1], r.stamina[1]);
    out.emplace_back(b);
    const char* dm = r.dummy == DummyMode::Recording ? "REC" : (r.dummy == DummyMode::Playing ? "PLAY" : "idle");
    std::snprintf(b, sizeof b, "Dummy %s (%zu f)%s%s", dm, r.recorded, r.last_action.empty() ? "" : "   ",
                  r.last_action.c_str());
    out.emplace_back(b);
    for (size_t i = 0; i < h.size() && i < history_lines; ++i) {
        out.push_back(HistoryText(h[i]));
    }
    return out;
}

inline const char* KeyLine() {
    return "L3+R3: start spots   +Up save   +Down load   +Left record dummy   +Right play dummy";
}

} // namespace JStars::Training
