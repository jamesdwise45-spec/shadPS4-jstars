// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// autostart_core.h -- the linked autostart's route: boot -> title -> save -> main menu -> Free Battle -> 2 Players ->
// character select, then the players take over. Pure (no game calls, no clock): the glue (net/glue/autostart_glue.cpp)
// feeds one Observation per frame boundary and ORs the returned buttons into the LOCAL pad read, before the netplay
// link takes that read as this PC's input. So every synthetic press travels in the linked input stream like a real
// one: both copies run the same presses on the same frames whatever each PC decided locally (no extra agreement
// needed, and a late or lost decision on one PC cannot split the games).
//
// Switch: JSTARS_NETPLAY_AUTOSTART=charsel (only with JSTARS_NETPLAY; set only by the lobby hand-off, off by default).
// Who presses: the host's pad is player 1 and does all the menu navigation; the joiner's pad is player 2 and only
// presses its "2P join" Cross on character select. While the route runs, the player's own pad is masked (neutral) on
// both PCs; it is handed back on character select (Done) or when the route gives up (Failed: the cover lifts and the
// players walk the rest themselves).
//
// Two modes:
//   * probe (MenuProbe configured): screen-driven. Every boundary reads which screen is up and whether it takes input;
//     a press is made only on a known screen that has read "ready" for `settle` boundaries in a row, and repeated after
//     `retry` boundaries if the screen did not change (a press the game dropped). Cursor screens (main menu, Free
//     Battle dialog) move the cursor by the probe's cursor index when mapped, else by counted moves. Before the first
//     known screen the host taps Cross every `boot_tap_every` boundaries (opening movie skip), but only once the game
//     has hidden its splash screen twice (the end of the logo phase; taps during the logos keep them up, 1155
//     boundaries instead of ~600 in pairs 20261204-133720 ff.) or `boot_quiet_cap` boundaries passed. A route stuck
//     on an unknown screen for `stall` boundaries presses Circle (back) up to `max_backs` times.
//   * timeline (no probe yet): the gated timeline of tests/pad/resim_pair_2p_fast_*.txt, which passes in linked pairs
//     today: the same segments with the same "quiet" gates as the pad-script engine (pad_script_core.h: a load
//     finished = a guest file read since arming, then Q boundaries without one; "max" fires anyway), the same
//     presses, and a press of a segment dropped once a later segment fired.
// Timing values are boundaries (under netplay every main-thread pad read is one: two per game frame in 2P).
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "jstars/net/menu_probe.h"

namespace JStars::Net::Autostart {

enum class Target : uint8_t { Off, Charsel };
// nullptr / "" / "0" / "off" -> Off (true). "charsel" -> Charsel (true). Anything else -> Off (false: log it).
bool ParseTarget(const char* value, Target* out);

enum class Role : uint8_t { Host, Join };

// PS4 pad digital bits (OrbisPadButtonDataOffset).
constexpr uint16_t kCross = 0x4000, kCircle = 0x2000, kUp = 0x0010, kDown = 0x0040, kLeft = 0x0080;

struct Tuning {
    int tap = 12;              // press length
    int boot_tap_every = 60;   // probe mode, before the first known screen: one Cross tap this often (host)
    int boot_quiet_cap = 900;  // ... but none before the second HideSplashScreen, or this long into the route
    int settle = 20;           // ready boundaries in a row before a press
    int retry = 150;           // confirm press repeated after this long on an unchanged screen
    // ... on the save screen (its first press often comes before the "loaded" dialog takes input; a press that is
    // taken leaves the screen within ~35 boundaries (pair 20261204-123010), and the menu after it needs 48 more plus
    // settle, so a repeat at 60 cannot reach the menu)
    int retry_save = 60;
    int move_gap = 20;         // between cursor moves (tap 12 + the cursor read; the cursor probe checks every move)
    int max_tries = 6;         // confirm presses per screen visit before giving up
    int stall = 900;           // unknown screen this long after the route started -> Circle (back)
    int max_backs = 3;
    int max_save_bounces = 2;
    // the new-save prompt ("create save data?", cursor on No): Left only after the screen has been up this many game
    // frames, Cross only this many frames after the Left (tests/pad/boot_to_menu.txt: prompt, ~1 s, LEFT, ~1 s, CROSS;
    // 20 boundaries after the Left was too soon, pair 9155107). Without a flip count: 2 boundaries per frame (2P).
    int save_yes_frames = 32;  // save screen -> "Press any button" this often (No on the new-save prompt): give up
    // Yes on the new-save prompt shows "Press any button" again while a job thread writes the new save (about 2-5 s,
    // pair 20261204-153602); a Cross there before the save exists sends the game back to the prompt, so the route
    // leaves that screen alone this many game frames after a save screen.
    int save_settle_frames = 240;
    int join_after = 30;       // character select: the joiner's join press this long after it read ready
    int hand_over = 120;       // character select without a "joined" probe: both PCs hand the pads back this long
                               // after it read ready (with the probe: as soon as player 2 has joined)
    int64_t timeout = 12000;   // the whole route; then Failed (cover lifts, players take over)
};

enum class Phase : uint8_t { Boot, Route, Charsel, Done, Failed };
const char* PhaseName(Phase p);

struct Observation {
    uint64_t boundary = 0;                 // frame clock (monotonic)
    uint64_t file_reads = 0;               // guest file reads so far (timeline mode's quiet gates)
    uint64_t flips = 0;                    // game frames shown so far (FrameClock::Flips); 0 = unknown
    uint32_t splash_hides = 0;             // sceSystemServiceHideSplashScreen calls so far (2 = the logos are over)
    MenuProbe::Reading reading;            // probe mode
};

struct Output {
    uint16_t buttons = 0;  // OR into the local pad (the pad itself is masked while `mask`)
    bool mask = false;     // the player's own pad is neutral this read
    Phase phase = Phase::Boot;
    int step = 0, steps = 6; // cover progress
    std::string event;     // non-empty: one log line for this boundary (state change, press, give-up)
};

// The cover's line for a progress step (plain words).
const char* StepText(int step);

class Route {
public:
    Route(Role role, bool probe, const MenuProbe::Config& cfg, Tuning t = {});
    Output Step(const Observation& obs);
    Phase GetPhase() const { return phase_; }
    bool Finished() const { return phase_ == Phase::Done || phase_ == Phase::Failed; }
    const std::string& FailReason() const { return fail_; }

private:
    Output StepProbe(const Observation& obs);
    Output StepTimeline(const Observation& obs);
    void Press(uint64_t b, uint16_t buttons, Output& out, const char* why);
    void Fail(const std::string& why, Output& out);

    Role role_;
    bool probe_;
    MenuProbe::Config cfg_;
    Tuning t_;
    Phase phase_ = Phase::Boot;
    std::string fail_;
    bool started_ = false;
    uint64_t start_ = 0;
    int step_ = 1;
    // probe mode
    MenuProbe::Screen screen_ = MenuProbe::Screen::Unknown;
    uint64_t screen_since_ = 0;
    int ready_run_ = 0;
    uint64_t press_until_ = 0;
    uint16_t press_buttons_ = 0;
    std::optional<uint64_t> last_press_;
    bool last_was_move_ = false;
    int tries_ = 0;   // confirm presses this visit
    int moves_ = 0;   // counted cursor moves this visit (no cursor probe)
    int backs_ = 0;
    int save_bounces_ = 0; // the game went from the save screen back to "Press any button"
    bool saw_save_ = false;
    bool after_save_ = false; // this "Press any button" came straight after a save screen (save_settle_frames)
    uint64_t screen_flips_ = 0, left_at_ = 0, left_flips_ = 0;   // the save screen's last Left (game frames)
    int save_lefts_ = 0;                                          // Lefts since the last Cross on this visit
    bool FramesPassed(const Observation& obs, uint64_t since_b, uint64_t since_f, int frames) const; // the save screen came up since the last "Press any button"
    bool joined_ = false;
    std::optional<uint64_t> charsel_at_;
    // timeline mode
    struct TStep { int seg; int64_t at; int len; bool host; uint16_t buttons; };
    struct TSeg {
        int quiet = 0;          // 0 = fires when armed (segment 0)
        int64_t max = -1;
        bool armed = false, fired = false, read_seen = false;
        uint64_t armed_at = 0, zero = 0, last_reads = 0, last_read_at = 0;
    };
    std::optional<uint64_t> FramesSince(int seg, uint64_t b) const;
    bool Superseded(int seg) const;
    std::vector<TSeg> segs_;
    std::vector<int64_t> arm_at_;   // segment i arms at frame arm_at_[i] of segment i-1 (seg 0: at the start)
    std::vector<TStep> tsteps_;
    int64_t hand_over_at_ = 0;      // frame of the last segment
};

} // namespace JStars::Net::Autostart
