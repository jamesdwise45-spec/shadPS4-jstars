// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// training_glue.cpp -- see training_glue.h. Addresses: research/MOVEMENT_CODE_MAP.md section 1 (fighter components),
// research/FIGHT_STATE_MAP.md section 2 (status, transform), research/MOVEMENT_BASELINE.md (action ids, lock target).

#include "jstars/training/training_glue.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "common/logging/log.h"
#include "common/types.h"
#include "core/libraries/pad/pad.h"
#include "jstars/m0/safe_copy.h"
#include "jstars/mode/mode.h"
#include "jstars/net/game_link.h"
#include "jstars/resim/rewind_common.h"
#include "jstars/training/training_core.h"

namespace JStars::Training {

namespace {

// ---- eboot v1.02 ----------------------------------------------------------------------------------------------------
constexpr u64 kBattleSlot = 0x7e5bb8;     // battle object; +0x90 fighter table
constexpr u64 kFighterTable = 0x90;
constexpr u64 kComponents = 0x18;         // fighter object -> component table
constexpr u64 kSlotTransform = 0, kSlotPlayer = 4, kSlotStatus = 6;
constexpr u64 kVtTransform = 0x7b1840, kVtStatus = 0x7b1620; // eboot-relative vtables (checked)
constexpr u64 kPlayerP = 0x28;            // action player wrapper -> P
constexpr u64 kPTarget = 0xc, kPAction = 0xb4;
constexpr u64 kTfPos = 0x90, kTfPrev = 0xa0, kTfYaw = 0xc4;
constexpr u64 kStHp = 0xac, kStRed = 0xb0, kStHpMax = 0xb4, kStStamina = 0xb8, kStStaminaMax = 0xbc;
constexpr int kMaxFighters = 9;

template <class T>
bool Rd(u64 a, T* v) {
    return a >= 0x10000 && M0::SafeCopy(v, reinterpret_cast<const void*>(a), sizeof(T));
}
template <class T>
T Rd(u64 a, T dflt = T{}) {
    T v{};
    return Rd(a, &v) ? v : dflt;
}
template <class T>
void Wr(u64 a, const T& v) {
    if (a >= 0x10000) {
        M0::SafeWrite(reinterpret_cast<void*>(a), &v, sizeof(T));
    }
}

int EnvInt(const char* name, int dflt) {
    const char* v = std::getenv(name);
    return v != nullptr && *v != '\0' ? std::atoi(v) : dflt;
}
bool EnvOff(const char* name) {
    const char* v = std::getenv(name);
    return v != nullptr && v[0] == '0' && v[1] == '\0';
}

struct Addr {
    u64 tf = 0, st = 0, p = 0;
};

struct State {
    bool init = false;
    bool on = false;
    u64 base = 0;
    u64 battle = 0;
    int forced_dummy = -1;
    int dummy = -1;
    bool panel = true;
    Core core;
    PadSample p1; // the player's newest raw sample
    u64 fight_frames = 0;
    u32 log_lines = 0;
    bool vt_warned = false;
    // what was last logged (one line per change)
    int logged_hits = -1;
    int32_t logged_damage = -1;
    int logged_adv = 0x7fffffff;
    std::string logged_action;
    DummyMode logged_mode = DummyMode::Idle;
    int32_t logged_dummy_action = -1;
};

State& S() {
    static State s;
    return s;
}

std::mutex g_panel_mutex;
std::vector<std::string> g_panel; // guarded by g_panel_mutex
std::atomic<bool> g_panel_up{false};

constexpr u32 kMaxLogLines = 3000;

void Init(State& s) {
    s.init = true;
    const char* v = std::getenv("JSTARS_TRAINING");
    const bool asked = v != nullptr && v[0] == '1';
    if (!asked) {
        return;
    }
    if (!JStars::Mode::Allows(JStars::Mode::Feature::GameplayChanges)) {
        LOG_INFO(Lib_Pad, "jstars training: JSTARS_TRAINING=1 ignored (Base mode: gameplay changes are Enhanced only)");
        return;
    }
    if (Net::GameLink::Enabled() || std::getenv("JSTARS_SYNCTEST") != nullptr) {
        LOG_INFO(Lib_Pad, "jstars training: off (netplay, replay or synctest: Training is offline only)");
        return;
    }
    Config c;
    c.refill = !EnvOff("JSTARS_TRAINING_REFILL");
    c.infinite_stamina = !EnvOff("JSTARS_TRAINING_STAMINA");
    const int floor = EnvInt("JSTARS_TRAINING_FLOOR", 30);
    c.ko_floor = float(std::clamp(floor, 1, 100)) / 100.0f;
    s.core = Core(c);
    s.forced_dummy = EnvInt("JSTARS_TRAINING_DUMMY", -1);
    s.panel = !EnvOff("JSTARS_TRAINING_PANEL");
    s.on = true;
    LOG_INFO(Lib_Pad,
             "jstars training: on (refill {}, delay {} frames, KO floor {}%, infinite stamina {}, dummy {}, panel {})",
             c.refill, c.refill_delay, floor, c.infinite_stamina, s.forced_dummy, s.panel);
}

bool Resolve(const State& s, int f, Addr* a) {
    if (f < 0 || f >= kMaxFighters) {
        return false;
    }
    const u64 table = Rd<u64>(s.battle + kFighterTable);
    const u64 fighter = Rd<u64>(table + 8 * u64(f));
    const u64 comps = Rd<u64>(fighter + kComponents);
    if (comps == 0) {
        return false;
    }
    a->tf = Rd<u64>(comps + 8 * kSlotTransform);
    a->st = Rd<u64>(comps + 8 * kSlotStatus);
    const u64 wrap = Rd<u64>(comps + 8 * kSlotPlayer);
    a->p = Rd<u64>(wrap + kPlayerP);
    if (a->tf == 0 || a->st == 0 || a->p == 0) {
        return false;
    }
    // the component vtables must be v1.02's (a wrong table or a stale fighter writes nothing)
    return Rd<u64>(a->tf) == s.base + kVtTransform && Rd<u64>(a->st) == s.base + kVtStatus;
}

bool ReadFighter(const Addr& a, Fighter* f) {
    Fighter r;
    bool ok = Rd(a.st + kStHp, &r.hp) && Rd(a.st + kStRed, &r.red) && Rd(a.st + kStHpMax, &r.hp_max) &&
              Rd(a.st + kStStamina, &r.stamina) && Rd(a.st + kStStaminaMax, &r.stamina_max) &&
              Rd(a.p + kPAction, &r.action) && Rd(a.tf + kTfYaw, &r.yaw);
    for (int k = 0; k < 3 && ok; ++k) {
        ok = Rd(a.tf + kTfPos + 4 * u64(k), &r.pos[k]);
    }
    // plausibility: HP within its max, a max like the game's (parameter x 100)
    ok = ok && r.hp_max > 0 && r.hp_max <= 10000000 && r.hp >= 0 && r.hp <= r.hp_max && r.stamina_max >= 0;
    r.ok = ok;
    *f = r;
    return ok;
}

void LogChanges(State& s, const Fighter f[2]) {
    const Readout& r = s.core.readout();
    // while the dummy records / plays: its action changes (shows that pad 2 drives it)
    if (r.dummy != DummyMode::Idle && f[1].action != s.logged_dummy_action && s.log_lines < kMaxLogLines) {
        ++s.log_lines;
        LOG_INFO(Lib_Pad, "jstars training: f{} dummy {} action {} -> {} ({})", s.fight_frames, s.dummy,
                 s.logged_dummy_action, f[1].action, r.dummy == DummyMode::Recording ? "recording" : "playing");
    }
    s.logged_dummy_action = f[1].action;
    const bool change = r.combo_hits != s.logged_hits || r.combo_damage != s.logged_damage ||
                        (r.adv_ok && r.adv != s.logged_adv) || r.last_action != s.logged_action ||
                        r.dummy != s.logged_mode;
    if (!change || s.log_lines >= kMaxLogLines) {
        return;
    }
    s.logged_hits = r.combo_hits;
    s.logged_damage = r.combo_damage;
    if (r.adv_ok) {
        s.logged_adv = r.adv;
    }
    s.logged_action = r.last_action;
    s.logged_mode = r.dummy;
    ++s.log_lines;
    const auto lines = ReadoutLines(r, s.core.history(), 0);
    LOG_INFO(Lib_Pad, "jstars training: f{} dummy {} | {} | {} | {} | {}", s.fight_frames, s.dummy, lines[0],
             lines[1], lines[2], lines[3]);
}

void PublishPanel(State& s, bool up) {
    if (!s.panel) {
        return;
    }
    if (!up) {
        g_panel_up.store(false, std::memory_order_relaxed);
        return;
    }
    auto lines = ReadoutLines(s.core.readout(), s.core.history(), 8);
    lines.emplace_back(KeyLine());
    {
        std::lock_guard lk(g_panel_mutex);
        g_panel = std::move(lines);
    }
    g_panel_up.store(true, std::memory_order_relaxed);
}

void Frame(State& s) {
    if (s.base == 0 && !Resim::Rewind::ModuleBase("eboot", &s.base)) {
        return;
    }
    const u64 battle = Rd<u64>(s.base + kBattleSlot);
    if (battle != s.battle) {
        if (s.battle != 0 && s.log_lines < kMaxLogLines) {
            ++s.log_lines;
            LOG_INFO(Lib_Pad, "jstars training: fight over after {} frames (best combo {} hits / {})", s.fight_frames,
                     s.core.readout().best_hits, s.core.readout().best_damage);
        }
        s.battle = battle;
        s.core.NewFight();
        s.dummy = -1;
        s.fight_frames = 0;
        PublishPanel(s, false);
    }
    if (battle == 0) {
        return;
    }
    Addr me{}, du{};
    Fighter f[2];
    if (!Resolve(s, 0, &me)) {
        if (!s.vt_warned && Rd<u64>(Rd<u64>(battle + kFighterTable)) != 0) {
            s.vt_warned = true;
            LOG_INFO(Lib_Pad, "jstars training: fighter 0 not resolvable yet (loading, or not the v1.02 layout)");
        }
        PublishPanel(s, false);
        return;
    }
    // the dummy: forced, else the player's lock target (kept while the lock is lost)
    int want = s.forced_dummy;
    if (want < 0) {
        const s32 t = Rd<s32>(me.p + kPTarget, -1);
        want = t > 0 && t < kMaxFighters ? t : s.dummy;
    }
    if (want != s.dummy && want > 0 && s.log_lines < kMaxLogLines) {
        ++s.log_lines;
        LOG_INFO(Lib_Pad, "jstars training: dummy is fighter {}", want);
    }
    if (want > 0) {
        s.dummy = want;
    }
    if (s.dummy <= 0 || !Resolve(s, s.dummy, &du) || !ReadFighter(me, &f[0]) || !ReadFighter(du, &f[1])) {
        PublishPanel(s, false);
        return;
    }
    ++s.fight_frames;
    const Writes w = s.core.Step(f, s.p1);
    const Addr* a[2] = {&me, &du};
    for (int i = 0; i < 2; ++i) {
        if (w.hp[i]) {
            Wr<s32>(a[i]->st + kStHp, w.hp_val[i]);
            Wr<s32>(a[i]->st + kStRed, w.red_val[i]);
        }
        if (w.stamina[i]) {
            Wr<s32>(a[i]->st + kStStamina, w.stamina_val[i]);
        }
        if (w.place) {
            for (int k = 0; k < 3; ++k) {
                Wr<float>(a[i]->tf + kTfPos + 4 * u64(k), w.pos[i][k]);
                Wr<float>(a[i]->tf + kTfPrev + 4 * u64(k), w.pos[i][k]);
            }
            Wr<float>(a[i]->tf + kTfYaw, w.yaw[i]);
        }
    }
    if (w.place && s.log_lines < kMaxLogLines) {
        ++s.log_lines;
        LOG_INFO(Lib_Pad, "jstars training: f{} placed: you ({:.2f}, {:.2f}, {:.2f}) from ({:.2f}, {:.2f}, {:.2f}), "
                          "dummy ({:.2f}, {:.2f}, {:.2f}) from ({:.2f}, {:.2f}, {:.2f})",
                 s.fight_frames, w.pos[0][0], w.pos[0][1], w.pos[0][2], f[0].pos[0], f[0].pos[1], f[0].pos[2],
                 w.pos[1][0], w.pos[1][1], w.pos[1][2], f[1].pos[0], f[1].pos[1], f[1].pos[2]);
    }
    LogChanges(s, f);
    PublishPanel(s, true);
}

PadSample FromPad(const Libraries::Pad::OrbisPadData& d) {
    PadSample p;
    p.buttons = static_cast<u32>(d.buttons);
    p.lx = d.leftStick.x;
    p.ly = d.leftStick.y;
    p.rx = d.rightStick.x;
    p.ry = d.rightStick.y;
    return p;
}

void ToPad(const PadSample& p, Libraries::Pad::OrbisPadData* d) {
    d->buttons = static_cast<Libraries::Pad::OrbisPadButtonDataOffset>(p.buttons);
    d->leftStick = {p.lx, p.ly};
    d->rightStick = {p.rx, p.ry};
    d->analogButtons = {};
}

} // namespace

bool On() {
    State& s = S();
    if (!s.init) {
        Init(s);
    }
    return s.on;
}

void OnPadRead(int pad_index, bool boundary, Libraries::Pad::OrbisPadData* data, int count) {
    if (!On()) {
        return;
    }
    State& s = S();
    if (boundary) {
        Frame(s);
    }
    if (data == nullptr || count <= 0 || s.battle == 0) {
        return;
    }
    if (pad_index == 0) {
        s.p1 = FromPad(data[count - 1]);
        for (int i = 0; i < count; ++i) {
            const PadSample in = FromPad(data[i]);
            const PadSample out = s.core.PlayerPad(in);
            if (out.buttons != in.buttons || out.lx != in.lx || out.ly != in.ly || out.rx != in.rx ||
                out.ry != in.ry) {
                ToPad(out, &data[i]); // only a changed sample is rewritten (the analog triggers stay otherwise)
            }
        }
    } else if (pad_index == 1) {
        PadSample d;
        if (s.core.DummyPad(s.p1, &d)) {
            for (int i = 0; i < count; ++i) {
                ToPad(d, &data[i]);
            }
        }
    }
}

bool PanelVisible() {
    return g_panel_up.load(std::memory_order_relaxed);
}

std::vector<std::string> PanelLines() {
    std::lock_guard lk(g_panel_mutex);
    return g_panel;
}

} // namespace JStars::Training
