// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// no_pause.h -- online fights have no pause menu: while a linked match is in a fight, OPTIONS (pad bit 0x0008) is
// cleared from THIS PC's input before it is sent (game_link.cpp OnPadRead / LivePad). The input both PCs run is
// therefore already masked: the other PC gets it masked over the wire, this PC's game gets the same value back from
// the session, resim re-runs and the session replay (replay.jrp) use the recorded (masked) inputs. The decision below
// needs no agreement between the PCs: it only chooses what one PC sends.
//
// Setting: JSTARS_NETPLAY_NO_PAUSE (on unless "0"). The tester profile defaults it to 1 when unset
// (netplay_profile.cpp Defaults: the game process fills it in, so a value in the launcher's or a test's environment
// wins, launcher lobby starts included); "no_pause=1" is part of the handshake config text, so two PCs that disagree
// get "Match settings differ" and never link. Without netplay (offline, replay player) nothing is masked.
//
// Where OPTIONS is masked (guest state, per first-run boundary). The game uses OPTIONS outside fights (MENU_MAP.md:
// character select "Finish" and the slot popup, stage select "Finish" starts the battle), so it is not masked for the
// whole session; the battle scene decides:
//   - battle scene: the scene manager's key (current scene id << 32 | scene object vtable, the resim clock's
//     SceneKey) reads 0 from the end of the battle loader until the fight is left (runs 20261204-1755..1807); every
//     menu, character select, stage select and loader has a non-zero key. Before the first non-zero key (boot) a 0 is
//     not a battle.
//   - in the battle scene OPTIONS is masked, also when the fight clock owner T is NOT found (fight 2 and later in
//     lobby matches): an unknown fight state inside a battle masks.
//   - the one unmask inside a battle: T found (fight_root.h) and its timer ([T+0x80]+0x30, FIGHT_STATE_MAP.md) proven
//     counting, then still for kEndStill frames (KO / time up, fight_clock.h): the post-fight menu gets OPTIONS back.
//     Latched until the timer counts again (Restart), another owner shows, or the scene changes. Without a found
//     owner the post-fight menu stays masked (the post-fight menu is not known to use OPTIONS).
// Every non-battle scene: never masked.
// Pure, host-tested (tests/no_pause_test.cpp).
#pragma once

#include <cstdint>

#include "jstars/m0/fight_root.h"
#include "jstars/resim/fight_clock.h"

namespace JStars::Net::NoPause {

inline constexpr const char* kEnvVar = "JSTARS_NETPLAY_NO_PAUSE";
inline constexpr uint16_t kOptions = 0x0008; // OrbisPadButtonDataOffset::Options
/// A counting fight timer that stands still this long (5 s) means the fight ended (KO, time up).
inline constexpr uint64_t kEndStill = 150;
/// T's timer object and its elapsed-frame counter (fight_root.h kTimer, FIGHT_STATE_MAP.md "Timer").
inline constexpr uint64_t kTimerElapsed = 0x30;

/// The setting's value: on when set and not starting with '0'.
inline bool SettingOn(const char* v) {
    return v != nullptr && *v != '\0' && v[0] != '0';
}

/// One first-run boundary's guest facts.
struct Sample {
    uint64_t owner = 0;   // the fight clock owner T (0 = none valid)
    bool timer = false;   // the timer's elapsed-frame counter was read
    uint32_t elapsed = 0; // its value
    uint64_t scene = 0;   // scene key (scene id << 32 | scene object vtable offset), 0 = none
};

/// Reads one Sample through `read(addr, &u64) -> bool` (guest u64; false or 0: nothing there); `eboot` = eboot base.
/// `full` = false: outside the battle scene (scene key != 0) the fight clock owner is not searched (owner 0): the
/// gate's decision is the same, and the search is most of the sample's guest reads.
template <class Read>
Sample ReadSample(Read&& read, uint64_t eboot, bool full = true) {
    namespace FR = M0::FightRoot;
    Sample out;
    // the scene key as the resim fight clock logs it: current scene id << 32 | the scene object's vtable (eboot offset)
    if (const uint64_t mgr = FR::Ptr(read, eboot + FR::kSceneManager); mgr != 0) {
        uint64_t id = 0;
        read(mgr + FR::kSceneId, &id);
        const uint64_t vt = FR::Ptr(read, FR::Ptr(read, mgr + FR::kSceneObject));
        out.scene = ((id & 0xFFFFFFFFu) << 32) | (vt >= eboot && vt - eboot < 0x1000000 ? vt - eboot : 0);
    }
    if (out.scene != 0 && !full) {
        return out; // a menu, character select or loader: Gate::Update never looks at the owner there
    }
    FR::Result r;
    if (FR::Find(read, eboot, &r)) {
        if (const uint64_t timer = FR::Ptr(read, r.owner + FR::kTimer); timer != 0) {
            uint64_t v = 0;
            if (read(timer + kTimerElapsed, &v)) {
                out.owner = r.owner;
                out.timer = true;
                out.elapsed = static_cast<uint32_t>(v); // little-endian u32 at +0x30
            }
        }
    }
    return out;
}

class Gate {
public:
    void Update(const Sample& s) {
        if (s.scene != 0) {
            // a menu, character select, stage select or loader: never masked; any fight before it is over
            *this = Gate{};
            seen_scene_ = true;
            return;
        }
        if (!seen_scene_) {
            return; // boot: the scene manager has no scene yet
        }
        if (!battle_) {
            battle_ = true; // a new battle: one log line again
            logged_ = false;
        }
        Owner(s);
        in_fight_ = !ended_;
    }

    bool InFight() const {
        return in_fight_;
    }
    bool Ended() const {
        return ended_;
    }
    bool Battle() const {
        return battle_;
    }

    /// The buttons this PC sends: OPTIONS cleared while in a fight.
    uint16_t Mask(uint16_t buttons) const {
        return in_fight_ ? static_cast<uint16_t>(buttons & ~kOptions) : buttons;
    }

    /// True the first time per fight that a held OPTIONS was cleared (for the one log line).
    bool NoteBlocked(uint16_t buttons) {
        if (!in_fight_ || (buttons & kOptions) == 0 || logged_) {
            return false;
        }
        logged_ = true;
        return true;
    }

private:
    static constexpr uint32_t kGone = 30; // frames without an owner after which it is gone

    // The fight clock owner inside a battle: only its proven, then stopped timer unmasks (ended_).
    void Owner(const Sample& s) {
        if (s.owner == 0 || !s.timer) {
            // not found (fight 2+ in lobby matches) or one unresolvable frame: an ended fight stays ended while its
            // owner is briefly missing; a fight that did not end stays masked
            if (absent_ < kGone && ++absent_ == kGone) {
                clock_ = Resim::FightClock{};
            }
            return;
        }
        // the same owner back after a short gap continues; an ended fight stays ended while its timer shows the end
        // value; anything else is a new fight
        const bool same = owner_ == s.owner && absent_ < kGone && (!ended_ || s.elapsed == ended_elapsed_);
        if (!same) {
            if (ended_ || owner_ != 0) {
                logged_ = false; // Restart / another fight in the same scene
            }
            ended_ = false;
            owner_ = s.owner;
        }
        if (!same || absent_ != 0) {
            clock_ = Resim::FightClock{};
        }
        absent_ = 0;
        clock_.Update(uint64_t{s.elapsed} | (uint64_t{1} << 32), 0, s.scene);
        if (clock_.UsesTimer()) {
            if (clock_.Running(kEndStill)) {
                ended_ = false;
            } else if (!ended_) {
                ended_ = true;
                ended_elapsed_ = s.elapsed;
            }
        }
    }

    Resim::FightClock clock_{};
    uint64_t owner_ = 0;
    uint32_t absent_ = kGone;
    uint32_t ended_elapsed_ = 0;
    bool seen_scene_ = false;
    bool battle_ = false;
    bool ended_ = false;
    bool in_fight_ = false;
    bool logged_ = false;
};

} // namespace JStars::Net::NoPause
