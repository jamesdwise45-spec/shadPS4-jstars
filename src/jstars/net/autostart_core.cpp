// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "jstars/net/autostart_core.h"

#include <algorithm>
#include <string_view>
#include <utility>

namespace JStars::Net::Autostart {

using MenuProbe::Screen;

bool ParseTarget(const char* value, Target* out) {
    *out = Target::Off;
    if (value == nullptr) {
        return true;
    }
    const std::string_view v(value);
    if (v.empty() || v == "0" || v == "off") {
        return true;
    }
    if (v == "charsel") {
        *out = Target::Charsel;
        return true;
    }
    return false;
}

const char* PhaseName(Phase p) {
    switch (p) {
    case Phase::Boot:
        return "boot";
    case Phase::Route:
        return "route";
    case Phase::Charsel:
        return "charsel";
    case Phase::Done:
        return "done";
    case Phase::Failed:
        return "failed";
    }
    return "?";
}

const char* StepText(int step) {
    switch (step) {
    case 1:
        return "Starting the game";
    case 2:
        return "Opening the title screen";
    case 3:
        return "Loading save data";
    case 4:
        return "Opening Free Battle";
    case 5:
        return "Choosing 2 players";
    case 6:
        return "Opening character select";
    default:
        return "Connecting";
    }
}

namespace {

int StepOf(Screen s) {
    switch (s) {
    case Screen::Title:
    case Screen::Press:
        return 2;
    case Screen::Save:
        return 3;
    case Screen::Menu:
        return 4;
    case Screen::Fb:
        return 5;
    case Screen::Charsel:
        return 6;
    default:
        return 0;
    }
}

} // namespace

Route::Route(Role role, bool probe, const MenuProbe::Config& cfg, Tuning t)
    : role_(role), probe_(probe), cfg_(cfg), t_(t) {
    if (probe_) {
        return;
    }
    // Timeline mode: resim_pair_2p_fast_host/join.txt up to character select (values in boundaries, as there).
    // Segment i arms at frame arm_at_[i] of segment i-1 (the frame of the press that starts its load).
    segs_ = {TSeg{}};
    arm_at_ = {0};
    const auto seg = [&](int64_t arm_at, int quiet, int64_t max) {
        TSeg s;
        s.quiet = quiet;
        s.max = max;
        segs_.push_back(s);
        arm_at_.push_back(arm_at);
    };
    tsteps_ = {
        {0, 300, 12, true, kCross},  // logo skip tries
        {0, 480, 12, true, kCross},
        {1, 400, 12, true, kCross},  // title -> "Press any button"
        {2, 90, 12, true, kCross},   // -> save load
        {2, 330, 12, true, kCross},  // retry (dropped once segment 3 fired)
        {3, 380, 12, true, kLeft},   // "create save data?" (no save): the cursor starts on No; Left = Yes
        {3, 400, 12, true, kCross},  // OK on "Save data loaded successfully" (or Yes on the new-save prompt)
        {4, 120, 12, true, kDown},   // main menu: three DOWNs to Free Battle
        {4, 180, 12, true, kDown},
        {4, 240, 12, true, kDown},
        {4, 300, 12, true, kCross},
        {5, 120, 12, true, kDown},   // Free Battle dialog: 2 Players
        {5, 180, 12, true, kCross},
        {6, 90, 12, false, kCross},  // character select: P2 joins
    };
    seg(120, 30, 3000);  // 1: attract / title load finished
    seg(400, 240, 1800); // 2: "Press any button" loaded
    seg(90, 90, 1200);   // 3: save load finished
    seg(400, 60, 1200);  // 4: main menu
    seg(300, 40, 600);   // 5: Free Battle dialog
    seg(180, 40, 900);   // 6: character select
    hand_over_at_ = 240;
}

void Route::Press(uint64_t b, uint16_t buttons, Output& out, const char* why) {
    press_until_ = b + static_cast<uint64_t>(t_.tap);
    press_buttons_ = buttons;
    last_press_ = b;
    out.buttons = buttons;
    out.event = std::string("press ") + why + " on " + MenuProbe::ScreenName(screen_);
}

bool Route::FramesPassed(const Observation& obs, uint64_t since_b, uint64_t since_f, int frames) const {
    if (obs.flips > 0 && since_f > 0) {
        return obs.flips - since_f >= static_cast<uint64_t>(frames);
    }
    return obs.boundary - since_b >= 2 * static_cast<uint64_t>(frames); // 2 boundaries per frame (2P netplay)
}

void Route::Fail(const std::string& why, Output& out) {
    phase_ = Phase::Failed;
    fail_ = why;
    out.event = "gave up: " + why;
    out.buttons = 0;
    out.mask = false;
    out.phase = phase_;
}

Output Route::Step(const Observation& obs) {
    if (!started_) {
        started_ = true;
        start_ = obs.boundary;
    }
    if (Finished()) {
        Output o;
        o.phase = phase_;
        o.step = step_;
        return o;
    }
    Output o = probe_ ? StepProbe(obs) : StepTimeline(obs);
    if (!Finished() && static_cast<int64_t>(obs.boundary - start_) > t_.timeout) {
        Fail("character select not reached in time", o);
    }
    o.phase = phase_;
    o.step = step_;
    o.mask = !Finished();
    if (Finished()) {
        o.buttons = 0;
    }
    return o;
}

Output Route::StepProbe(const Observation& obs) {
    Output o;
    const uint64_t b = obs.boundary;
    const Screen s = obs.reading.screen;
    if (s != screen_) {
        o.event = std::string("screen ") + MenuProbe::ScreenName(screen_) + " -> " + MenuProbe::ScreenName(s);
        // With no save the save screen is the new-save prompt (Yes / No): Cross on No sends the game back to
        // "Press any button", which asks again. Yes is pressed for (Left before every Cross there); a prompt that
        // still comes back gives up early with the reason instead of looping until the timeout.
        if (s == Screen::Save) {
            saw_save_ = true;
        }
        after_save_ = s == Screen::Press && saw_save_;
        if (s == Screen::Press && std::exchange(saw_save_, false) && ++save_bounces_ >= t_.max_save_bounces) {
            screen_ = s;
            Fail("the game keeps asking to create save data (it went back to Press any button " +
                     std::to_string(save_bounces_) + " times)",
                 o);
            return o;
        }
        screen_ = s;
        screen_since_ = b;
        screen_flips_ = obs.flips;
        save_lefts_ = 0;
        ready_run_ = 0;
        press_until_ = 0; // a press never carries over to the next screen
        last_press_.reset();
        tries_ = 0;
        moves_ = 0;
        if (s != Screen::Unknown && s != Screen::Boot && phase_ == Phase::Boot) {
            phase_ = Phase::Route;
        }
        if (const int st = StepOf(s); st > step_) {
            step_ = st;
        }
    }
    const bool known = s != Screen::Unknown && s != Screen::Boot;
    ready_run_ = known && obs.reading.ready ? ready_run_ + 1 : 0;
    if (b < press_until_) {
        o.buttons = press_buttons_;
        return o;
    }
    const bool host = role_ == Role::Host;
    if (!known) {
        if (phase_ == Phase::Boot) {
            // No taps during the logos: they end by themselves (~300 frames); a tap there keeps them up.
            const bool logos_over =
                obs.splash_hides >= 2 || b - start_ >= static_cast<uint64_t>(std::max(t_.boot_quiet_cap, 0));
            if (host && logos_over &&
                (!last_press_ || b - *last_press_ >= static_cast<uint64_t>(t_.boot_tap_every))) {
                Press(b, kCross, o, "Cross (skip)");
            }
            return o;
        }
        // An unknown screen after the route started: a load, or a screen off the route.
        if (b - screen_since_ >= static_cast<uint64_t>(t_.stall) * static_cast<uint64_t>(backs_ + 1)) {
            if (backs_ >= t_.max_backs) {
                Fail("stuck on a screen off the route", o);
                return o;
            }
            ++backs_;
            if (host) {
                Press(b, kCircle, o, "Circle (back)");
            }
        }
        return o;
    }
    if (ready_run_ < t_.settle) {
        return o;
    }
    if (s == Screen::Charsel) {
        phase_ = Phase::Charsel;
        if (!charsel_at_) {
            charsel_at_ = b;
            o.event = "character select ready";
        }
        const bool mapped = obs.reading.joined.has_value();
        if (mapped && *obs.reading.joined) {
            phase_ = Phase::Done;
            o.event = "done: player 2 joined, the players take over on character select";
            return o;
        }
        if (!host && b >= *charsel_at_ + static_cast<uint64_t>(t_.join_after)) {
            // Mapped: repeat the join until the game shows it. Not mapped: once (a second Cross would pick).
            const bool again = mapped && last_press_ && b - *last_press_ >= static_cast<uint64_t>(t_.retry);
            if (!joined_ || again) {
                if (++tries_ > t_.max_tries) {
                    Fail("player 2 could not join on character select", o);
                    return o;
                }
                joined_ = true;
                Press(b, kCross, o, tries_ > 1 ? "Cross (2P join again)" : "Cross (2P join)");
                return o;
            }
        }
        if (!mapped && b >= *charsel_at_ + static_cast<uint64_t>(t_.hand_over)) {
            phase_ = Phase::Done;
            o.event = "done: the players take over on character select";
        }
        return o;
    }
    if (!host) {
        return o;
    }
    if (last_press_) {
        const uint64_t gap = static_cast<uint64_t>(last_was_move_       ? t_.move_gap
                                                   : s == Screen::Save ? t_.retry_save
                                                                       : t_.retry);
        if (b - *last_press_ < gap) {
            return o;
        }
    }
    const auto confirm = [&] {
        if (++tries_ > t_.max_tries) {
            Fail(std::string("no reaction on ") + MenuProbe::ScreenName(s), o);
            return;
        }
        last_was_move_ = false;
        Press(b, kCross, o, tries_ > 1 ? "Cross (again)" : "Cross");
    };
    const auto move = [&](uint16_t dir) {
        last_was_move_ = true;
        ++moves_;
        if (moves_ > 4 * (cfg_.target_menu + cfg_.target_fb + 4)) {
            Fail(std::string("cursor does not move on ") + MenuProbe::ScreenName(s), o);
            return;
        }
        Press(b, dir, o, dir == kDown ? "Down" : dir == kLeft ? "Left (Yes)" : "Up");
    };
    switch (s) {
    case Screen::Title:
        confirm();
        break;
    case Screen::Press:
        // straight after the save screen: wait for the new save to be written before moving on (save_settle_frames)
        if (!after_save_ || FramesPassed(obs, screen_since_, screen_flips_, t_.save_settle_frames)) {
            confirm();
        }
        break;
    case Screen::Save:
        // "Save data loaded successfully" (OK only: Left does nothing) or, with no save, "create save data?" whose
        // cursor starts on No (tests/pad/boot_to_menu.txt: LEFT, then CROSS). The probe cannot read that dialog's
        // cursor (press/save +0x60 is all it knows), so timing stands in: the Left only once the screen has been up
        // save_yes_frames game frames, a second Left save_yes_frames later (a first one the dialog was not taking yet), the
        // Cross save_yes_frames after that; the same again before a repeat.
        if (save_lefts_ == 0 ? FramesPassed(obs, screen_since_, screen_flips_, t_.save_yes_frames)
                             : FramesPassed(obs, left_at_, left_flips_, t_.save_yes_frames)) {
            if (save_lefts_ < 2) {
                ++save_lefts_;
                left_at_ = b, left_flips_ = obs.flips;
                move(kLeft);
            } else {
                save_lefts_ = 0;
                confirm();
            }
        }
        break;
    case Screen::Menu:
    case Screen::Fb: {
        const int target = s == Screen::Menu ? cfg_.target_menu : cfg_.target_fb;
        if (obs.reading.cursor) {
            if (*obs.reading.cursor < target) {
                move(kDown);
            } else if (*obs.reading.cursor > target) {
                move(kUp);
            } else {
                confirm();
            }
        } else if (moves_ < target) {
            move(kDown);
        } else {
            confirm();
        }
        break;
    }
    default:
        break;
    }
    return o;
}

std::optional<uint64_t> Route::FramesSince(int seg, uint64_t b) const {
    if (seg < 0 || seg >= static_cast<int>(segs_.size()) || !segs_[seg].fired || b < segs_[seg].zero) {
        return std::nullopt;
    }
    return b - segs_[seg].zero;
}

bool Route::Superseded(int seg) const {
    for (int j = seg + 1; j < static_cast<int>(segs_.size()); ++j) {
        if (segs_[j].fired) {
            return true;
        }
    }
    return false;
}

Output Route::StepTimeline(const Observation& obs) {
    Output o;
    const uint64_t b = obs.boundary;
    const int n = static_cast<int>(segs_.size());
    // Arm / poll the gates once per boundary (pad_script_core.cpp Arm / Poll, quiet gates only).
    for (int i = 0; i < n; ++i) {
        auto& sg = segs_[i];
        if (sg.fired) {
            continue;
        }
        if (!sg.armed) {
            bool arm = i == 0;
            if (i > 0) {
                const auto f = FramesSince(i - 1, b);
                arm = f && static_cast<int64_t>(*f) >= arm_at_[i];
            }
            if (!arm) {
                continue;
            }
            sg.armed = true;
            sg.armed_at = b;
            sg.last_reads = obs.file_reads;
            sg.last_read_at = b;
            if (sg.quiet == 0) {
                sg.fired = true;
                sg.zero = b;
                o.event = "segment " + std::to_string(i) + " now";
            }
            continue;
        }
        if (obs.file_reads != sg.last_reads) {
            sg.last_reads = obs.file_reads;
            sg.last_read_at = b;
            sg.read_seen = true;
        } else if (sg.read_seen && b >= sg.last_read_at + static_cast<uint64_t>(sg.quiet)) {
            sg.fired = true;
            sg.zero = b;
            o.event = "segment " + std::to_string(i) + " gate quiet " + std::to_string(sg.quiet) + " fired";
            continue;
        }
        if (sg.max >= 0 && b >= sg.armed_at + static_cast<uint64_t>(sg.max)) {
            sg.fired = true;
            sg.zero = b;
            o.event = "segment " + std::to_string(i) + " gate quiet " + std::to_string(sg.quiet) +
                      " TIMED OUT; going on";
        }
    }
    int newest = 0;
    for (int i = 0; i < n; ++i) {
        if (segs_[i].fired) {
            newest = i;
        }
    }
    static constexpr int kStepOfSeg[] = {1, 2, 2, 3, 4, 5, 6};
    if (newest < static_cast<int>(sizeof(kStepOfSeg) / sizeof(kStepOfSeg[0])) && kStepOfSeg[newest] > step_) {
        step_ = kStepOfSeg[newest];
    }
    if (newest >= 1 && phase_ == Phase::Boot) {
        phase_ = Phase::Route;
    }
    const bool host = role_ == Role::Host;
    for (const auto& st : tsteps_) {
        if (st.host != host) {
            continue;
        }
        const auto f = FramesSince(st.seg, b);
        if (!f || Superseded(st.seg)) {
            continue;
        }
        const int64_t fr = static_cast<int64_t>(*f);
        if (fr >= st.at && fr < st.at + st.len) {
            o.buttons |= st.buttons;
            if (fr == st.at && o.event.empty()) {
                o.event = "press " + std::to_string(st.buttons) + " (segment " + std::to_string(st.seg) + ")";
            }
        }
    }
    if (segs_[n - 1].fired) {
        phase_ = Phase::Charsel;
        if (const auto f = FramesSince(n - 1, b); f && static_cast<int64_t>(*f) >= hand_over_at_) {
            phase_ = Phase::Done;
            o.event = "done: the players take over on character select";
        }
    }
    return o;
}

} // namespace JStars::Net::Autostart
