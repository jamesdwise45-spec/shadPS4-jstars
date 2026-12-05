// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// menu_probe.h -- which front-end screen the game shows, and whether it takes input yet, read from guest memory.
// Pure: the reads go through a callback (the glue resolves M0 specs, jstars/m0/m0.h ReadWatchValue), so host tests
// drive it with a fake memory (tests/menu_probe_test.cpp).
//
// Used by the linked autostart (autostart_core.h: boot -> Free Battle 2P character select under
// JSTARS_NETPLAY_AUTOSTART=charsel) and by pad scripts ("<t> FRAMEZERO screen <name> [max <N>]", pad_script_core.h).
//
// Config text (JSTARS_MENU_PROBE overrides the built-in kDefaultConfig; entries split by ';', blanks ignored):
//   <screen>=<conds>             the game is on <screen> when <conds> hold; screens: boot title press save menu fb
//                                charsel (see Screen). The first screen (in the order above) whose conds hold wins.
//   ready=<conds>                the screen takes input (fade-in over); unset = always ready
//   ready.<screen>=<conds>       a screen's own ready conds (replace "ready" for that screen)
//   cursor.<screen>=<spec>:<type>[:rev<k>]   the screen's cursor index (menu: main menu item, fb: player-count row);
//                                "rev<k>": the value counts the other way, index = k - value
//   joined=<conds>               character select: player 2 has joined
//   target.menu=<n>, target.fb=<n>  the cursor index of "Free Battle" on the main menu and of "2 Players" (default 3, 1)
//   target.online=<n>            the cursor index of "Online Battle" on the main menu (default 4; the Online Battle entry,
//                                jstars/overlay/hub_bridge.h, opens the online lobby on a Cross there)
// <conds> = <cond>[&<cond>...] (all must hold); <cond> = <spec>:<type>:<op>:<value>, e.g.
// eboot+0x7e7060->0x218->0x64:u32:==:3 ; <spec> is an M0 spec (eboot+0x..->off..), type u8|u16|u32|s32|f32, or eoff
// (a u64 pointer read as an offset into eboot.bin, for vtables: run-independent although the eboot base moves), op
// == != < > <= >=, value decimal or 0x hex. A spec that does not resolve (null pointer on the way) makes its cond false.
//
// The built-in map (kDefaultConfig), from the dumps of tests/pad/menu_state_dumps.txt (runs 20261204-113732 and
// -114025, v1.02, identical in both): [eboot+0x7e7060] is the scene manager; +0x210/+0x214 requested/current scene
// id (title 6, press/save 1, menu 3, character select 5); +0x218 points to the current scene object, whose vtable
// names the screen (title 0x7c6a00, press/save 0x7ca750, main menu 0x7c1490, character select 0x7be340; 0x7da4f0 is
// the loader between Free Battle and character select). On the scene object: press/save +0x60 (3 = "Press any
// button" waits, 6 = after the press: save load and "Save data loaded successfully"); main menu +0x64 = cursor item,
// +0x5f4 = 3 list takes input (5 leaving, 0 dialog up), +0xa14 = 0 no dialog (2 opening, 3 Free Battle dialog up);
// Free Battle dialog +0xb4 = 1 on "1 Player", 0 on "2 Players"; character select +0xac = 1 once player 2 joined.
// No fade-in flag was found for title / press / character select (fade-in and settled dumps are identical there):
// the route waits `settle` boundaries and repeats a press that changed nothing.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace JStars::Net::MenuProbe {

enum class Screen : int8_t {
    Unknown = -1, // no cond holds (logos, movies, loading screens, anything else)
    Boot = 0,     // optional: logos / opening movie (cond may stay unset)
    Title,        // the title (attract) screen: a press opens "Press any button"
    Press,        // "Press any button": a press loads the save
    Save,         // "Save data loaded successfully" dialog
    Menu,         // main menu
    Fb,           // Free Battle player-count dialog
    Charsel,      // character select
    Count,
};
const char* ScreenName(Screen s);
std::optional<Screen> ScreenFromName(const std::string& name);

struct Cond {
    bool set = false;
    std::string spec, type, op;
    double value = 0;
};
// All of `all` must hold; empty = unset.
struct Conds {
    std::vector<Cond> all;
    bool set() const { return !all.empty(); }
};
struct Cursor {
    bool set = false;
    std::string spec, type;
    int rev = -1; // >= 0: index = rev - value
};

struct Config {
    std::array<Conds, static_cast<size_t>(Screen::Count)> screen{};
    Conds ready;
    std::array<Conds, static_cast<size_t>(Screen::Count)> ready_for{};
    std::array<Cursor, static_cast<size_t>(Screen::Count)> cursor{};
    Conds joined; // character select: player 2 joined
    int target_menu = 3; // main menu: Free Battle is the 4th item (three DOWNs from the top)
    int target_fb = 1;   // Free Battle dialog: "2 Players" is the second row
    int target_online = 4; // main menu: Online Battle is the 5th item (J-Adventure, Victory Road, Arcade, Free Battle, Online Battle)
    bool Configured() const; // at least one screen cond set
};

// The built-in probe (v1.02; see above).
inline constexpr const char* kDefaultConfig =
    "title=eboot+0x7e7060->0x218->0x0:eoff:==:0x7c6a00;"
    "press=eboot+0x7e7060->0x218->0x0:eoff:==:0x7ca750&eboot+0x7e7060->0x218->0x60:u32:==:3;"
    "save=eboot+0x7e7060->0x218->0x0:eoff:==:0x7ca750&eboot+0x7e7060->0x218->0x60:u32:==:6;"
    "menu=eboot+0x7e7060->0x218->0x0:eoff:==:0x7c1490&eboot+0x7e7060->0x218->0xa14:u32:==:0;"
    "fb=eboot+0x7e7060->0x218->0x0:eoff:==:0x7c1490&eboot+0x7e7060->0x218->0xa14:u32:==:3;"
    "charsel=eboot+0x7e7060->0x218->0x0:eoff:==:0x7be340;"
    "ready.menu=eboot+0x7e7060->0x218->0x5f4:u32:==:3;"
    "cursor.menu=eboot+0x7e7060->0x218->0x64:u32;"
    "cursor.fb=eboot+0x7e7060->0x218->0xb4:u32:rev1;"
    "joined=eboot+0x7e7060->0x218->0xac:u32:==:1;"
    "target.menu=3;target.fb=1";

bool ParseCond(const std::string& text, Cond* out);
bool ParseConds(const std::string& text, Conds* out); // "<cond>&<cond>..."
// False (and *error) on a malformed entry; the entries before it are kept.
bool ParseConfig(const std::string& text, Config* out, std::string* error);

// Reads a value: (spec, type) -> value, or nullopt when the spec does not resolve.
using ReadFn = std::function<std::optional<double>(const std::string& spec, const std::string& type)>;

struct Reading {
    Screen screen = Screen::Unknown;
    bool ready = false;         // the screen's ready cond (true when none is set)
    std::optional<int> cursor; // the screen's cursor index, when mapped and resolved
    std::optional<bool> joined; // character select: player 2 joined (when mapped)
};
bool Holds(const Cond& c, const ReadFn& read);
bool Holds(const Conds& c, const ReadFn& read); // false when unset
Reading Read(const Config& cfg, const ReadFn& read);
/// The main menu's list takes input and its cursor is on item `item` (no dialog up: the "menu" screen's own conds).
bool OnMenuItem(const Reading& r, int item);

} // namespace JStars::Net::MenuProbe
