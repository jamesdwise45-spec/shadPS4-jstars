// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>

#include "common/logging/log.h"
#include "core/libraries/pad/pad.h"
#include "jstars/net/glue/autostart_glue.h"
#include "jstars/overlay/hub_bridge.h"
#include "jstars/overlay/lobby_controller.h"

namespace JStars::Overlay::Bridge {

namespace {

using Libraries::Pad::OrbisPadButtonDataOffset;

constexpr int kOpenHoldReads = 15;    // touchpad held this many pad reads (0.5 s at 30 Hz) opens
constexpr int kRepeatDelayReads = 12; // a held direction repeats after 0.4 s ...
constexpr int kRepeatEveryReads = 4;  // ... then every 0.13 s
constexpr size_t kMaxQueued = 64;
constexpr int kAutoOpenReads = 30;    // JSTARS_LOBBY_OPEN=1: the hub opens by itself after 1 s of pad reads

struct Map {
    OrbisPadButtonDataOffset bit;
    Input input;
    bool repeats;
};

constexpr std::array<Map, 12> kMap{{
    {OrbisPadButtonDataOffset::Up, Input::Up, true},
    {OrbisPadButtonDataOffset::Down, Input::Down, true},
    {OrbisPadButtonDataOffset::Left, Input::Left, true},
    {OrbisPadButtonDataOffset::Right, Input::Right, true},
    {OrbisPadButtonDataOffset::Cross, Input::Cross, false},
    {OrbisPadButtonDataOffset::Circle, Input::Circle, false},
    {OrbisPadButtonDataOffset::Square, Input::Square, false},
    {OrbisPadButtonDataOffset::Triangle, Input::Triangle, false},
    {OrbisPadButtonDataOffset::L1, Input::L1, false},
    {OrbisPadButtonDataOffset::R1, Input::R1, false},
    {OrbisPadButtonDataOffset::Options, Input::Options, false},
    {OrbisPadButtonDataOffset::TouchPad, Input::Touchpad, false},
}};

struct State {
    std::mutex mutex;
    bool open = false;
    bool close_requested = false;
    bool open_requested = false; // F2 (RequestOpen)
    bool wait_release = false; // after opening/closing, ignore buttons until all are released
    int touch_held = 0;
    int reads = 0;
    bool auto_open_done = false;
    bool refused_logged = false; // "not opened during an online match", once
    u32 prev = 0;
    std::array<int, kMap.size()> held{};
    std::vector<Input> queue;
};

bool LoadEnabled() {
    const char* v = std::getenv("JSTARS_HUB");
    const bool on = v != nullptr && std::strcmp(v, "1") == 0;
    if (on) {
        LOG_INFO(Lib_Pad, "jstars hub: enabled (hold TOUCHPAD to open)");
    }
    return on;
}

State& Get() {
    static State state;
    return state;
}

// A linked online match (JSTARS_NETPLAY set): the hub never opens over the fight. While it is open the game gets a
// neutral pad, so the other player would fight a standing opponent (tester walkthrough 2026-12-04, item 8).
bool InOnlineMatch() {
    static const bool linked = [] {
        const char* v = std::getenv("JSTARS_NETPLAY");
        return v != nullptr && v[0] != '\0';
    }();
    return linked;
}

bool LoadMenuEntry() {
    const char* v = std::getenv("JSTARS_ONLINE_MENU_ENTRY");
    const bool on = !(v != nullptr && v[0] == '0');
    LOG_INFO(Lib_Pad, "jstars online: Online Battle entry {}", on ? "on (Online Battle opens the online lobby)"
                                                                   : "off (JSTARS_ONLINE_MENU_ENTRY=0: the game's own Online Battle)");
    return on;
}

} // namespace

bool Enabled() {
    static const bool enabled = LoadEnabled();
    return enabled;
}

bool MenuEntryEnabled() {
    if (!Enabled()) {
        return false;
    }
    static const bool on = LoadMenuEntry();
    return on;
}

bool OnPadRead(u32 raw_buttons, u32 any_buttons) {
    if (!Enabled()) {
        return false;
    }
    raw_buttons &= ~static_cast<u32>(OrbisPadButtonDataOffset::Intercepted);
    any_buttons = (any_buttons | raw_buttons) & ~static_cast<u32>(OrbisPadButtonDataOffset::Intercepted);
    auto& s = Get();
    std::scoped_lock lock{s.mutex};

    if (s.close_requested) {
        s.close_requested = false;
        if (s.open) {
            s.open = false;
            s.wait_release = true;
            s.queue.clear();
            LOG_INFO(Lib_Pad, "jstars hub: closed");
        }
    }

    // Wait until every button is up after a transition, so the press that opened or closed the
    // hub never leaks into the hub or back into the game.
    if (s.wait_release) {
        if (raw_buttons != 0) {
            s.prev = raw_buttons;
            return true;
        }
        s.wait_release = false;
    }

    const u32 touch = static_cast<u32>(OrbisPadButtonDataOffset::TouchPad);
    if (s.reads == 0) {
        // a warning, so it reaches the log file at once: tells a game stuck before its first pad read from a hub
        // that did not open (lobby pair 20261204-173116: a lobby game killed after 95 s left no hub line)
        LOG_WARNING(Lib_Pad, "jstars hub: first pad read{}", LobbyController::AutoOpen() ? " (the lobby opens in 1 s)" : "");
    }
    // After a "return" relaunch (INGAME_LOBBY_DESIGN 1b) the hub opens once by itself, at the lobby home.
    if (!s.open && !s.auto_open_done && ++s.reads >= kAutoOpenReads) {
        s.auto_open_done = true;
        if (LobbyController::AutoOpen()) {
            s.open = true;
            s.wait_release = true;
            s.held.fill(0);
            s.queue.clear();
            LOG_WARNING(Lib_Pad, "jstars hub: opened for the lobby (JSTARS_LOBBY_OPEN)");
            return true;
        }
    }
    if (!s.open) {
        // The Online Battle entry: a new Cross on the main menu's Online Battle item is the hub's, not the game's
        // (the probe is read only on that press). The game stays on its main menu; its PSN flow never starts.
        const u32 cross = static_cast<u32>(OrbisPadButtonDataOffset::Cross);
        if ((any_buttons & cross) && !(s.prev & cross) && MenuEntryEnabled() && !InOnlineMatch() &&
            !Net::AutostartGlue::Enabled() && Net::AutostartGlue::OnOnlineBattleItem()) {
            s.touch_held = 0;
            s.open_requested = false;
            s.open = true;
            s.wait_release = true;
            s.held.fill(0);
            s.queue.clear();
            s.prev = raw_buttons;
            LOG_INFO(Lib_Pad, "jstars online: Online Battle opened the online lobby");
            return true;
        }
        s.touch_held = (raw_buttons & touch) ? s.touch_held + 1 : 0;
        const bool key = s.open_requested;
        s.open_requested = false;
        if ((s.touch_held >= kOpenHoldReads || key) && InOnlineMatch()) {
            s.touch_held = 0;   // not during an online match: the press stays the game's
            if (!s.refused_logged) {
                s.refused_logged = true;
                LOG_INFO(Lib_Pad, "jstars hub: not opened during an online match ({})", key ? "F2" : "touchpad");
            }
            s.prev = raw_buttons;
            return false;
        }
        if (s.touch_held >= kOpenHoldReads || key) {
            s.touch_held = 0;
            s.open = true;
            s.wait_release = true;
            s.held.fill(0);
            s.queue.clear();
            LOG_INFO(Lib_Pad, "jstars hub: opened ({})", key ? "F2" : "touchpad");
            return true;
        }
        s.prev = raw_buttons;
        return false;
    }

    for (size_t i = 0; i < kMap.size(); ++i) {
        const u32 bit = static_cast<u32>(kMap[i].bit);
        if (!(raw_buttons & bit)) {
            s.held[i] = 0;
            continue;
        }
        const int n = ++s.held[i];
        const bool press = n == 1;
        const bool repeat = kMap[i].repeats && n > kRepeatDelayReads &&
                            (n - kRepeatDelayReads) % kRepeatEveryReads == 0;
        if ((press || repeat) && s.queue.size() < kMaxQueued) {
            s.queue.push_back(kMap[i].input);
        }
    }
    s.prev = raw_buttons;
    return true;
}

bool IsOpen() {
    if (!Enabled()) {
        return false;
    }
    auto& s = Get();
    std::scoped_lock lock{s.mutex};
    return s.open;
}

std::vector<Input> TakeInputs() {
    auto& s = Get();
    std::scoped_lock lock{s.mutex};
    std::vector<Input> out;
    out.swap(s.queue);
    return out;
}

void RequestClose() {
    auto& s = Get();
    std::scoped_lock lock{s.mutex};
    s.close_requested = true;
}

void RequestOpen() {
    if (!Enabled()) {
        return;
    }
    auto& s = Get();
    std::scoped_lock lock{s.mutex};
    if (!s.open && !s.wait_release) {
        s.open_requested = true;
    }
}

const char* InputName(Input input) {
    switch (input) {
    case Input::Up:
        return "UP";
    case Input::Down:
        return "DOWN";
    case Input::Left:
        return "LEFT";
    case Input::Right:
        return "RIGHT";
    case Input::Cross:
        return "CROSS";
    case Input::Circle:
        return "CIRCLE";
    case Input::Square:
        return "SQUARE";
    case Input::Triangle:
        return "TRIANGLE";
    case Input::L1:
        return "L1";
    case Input::R1:
        return "R1";
    case Input::Options:
        return "OPTIONS";
    case Input::Touchpad:
        return "TOUCHPAD";
    }
    return "?";
}

} // namespace JStars::Overlay::Bridge
