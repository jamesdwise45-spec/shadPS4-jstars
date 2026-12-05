// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "jstars/online/hub_model.h"

// Paints the J-Stars Online hub's pages in the game's own art and font (hub_art.h): the page
// background, title plate, top tabs (black spiky, yellow when active) with the L1/R1 icons, the
// Settings tabs, list rows on the game's plates with its yellow row cursor, the Play page's 2x2
// tiles, dialogs in the game's dialog window with its capsule buttons, the help band, the guide
// strip with the pad's button icons, the on-screen keyboard and the busy spinner.
//
// Positions, sizes, text styles and timings come from hub_layout.json in the art folder (written by
// jsassets.py hub-art; tools/assets/hub_preview.py paints the same layout without the game).
// Missing art draws nothing for that piece. Animation is time based (cursor pulse, page slide,
// dialog drop-in, spinner, caret).
namespace JStars::Overlay::HubPainter {

/// Loads hub_layout.json (once). True when the art manifest and the layout loaded (text appears
/// once the font atlas has decoded).
bool Ready();
/// Restarts the opening fade (call when the hub opens).
void Reset();
/// Paints the view over the whole screen. `now` is a clock in seconds (ImGui::GetTime()).
void Paint(const Online::Hub::View& view, double now);

// ---- netplay screens (filled by the netplay glue; drawn in the same art) -------------------------
// Fixed titles and labels come from hub_layout.json ("netplay" > "labels"); everything that
// depends on the session (code, reasons, file paths, button names) comes in these structs as plain,
// player-facing English.

struct NetplayButton {
    std::string label;
    bool focused = false;
};

struct NetplayView {
    enum class Screen : std::uint8_t {
        None,       // no netplay screen: the hub's own pages
        Host,       // shows the join code to give a friend
        Join,       // enter a join code on the on-screen keyboard
        Connecting, // handshake in progress
        Failed,     // could not connect; `detail` says why in plain words
        Ended,      // match ended or stopped (desync); support bundle notice
    };
    Screen screen = Screen::None;
    std::string code;                  // Host: the code; Join: what is typed so far
    std::string detail;                // Host: status line ("Waiting for your friend..."),
                                       // Connecting: the current step, Failed/Ended: the reason
    int step = 0, steps = 0;           // Connecting: step of steps (0 = not shown)
    bool copied = false;               // Host: the code was just copied
    bool desync = false;               // Ended: stopped because the two games went out of sync
    std::string bundle_path;           // Ended: where the support bundle was saved ("" = none)
    std::vector<NetplayButton> buttons; // Failed/Ended: e.g. Try again / Back
    Online::Hub::KeyboardView keyboard; // Join: the keyboard (rows, focus, text, length, max)
    std::string message;               // a one-line notice for the help band ("" = none)
};

/// The in-match status line: connection quality and sync state, in the game's own strip and
/// signal-bar art. Off by default; the glue turns it on for tester builds.
struct StatusLine {
    bool show = false;
    int quality = 0;        // lit signal bars, 0..5
    int ping_ms = -1;       // round trip; -1 = unknown (not shown)
    int delay_frames = -1;  // input delay; -1 = not shown
    std::string sync;       // e.g. "In sync"; plain words chosen by the glue
    bool warn = false;      // draw `sync` in the notice colour
};

/// Sets the netplay screen shown while the hub is open (Screen::None = the hub's pages). Any
/// thread.
void SetNetplay(const NetplayView& view);
/// Sets the in-match status line. Any thread.
void SetStatus(const StatusLine& status);
/// True while the status line is set to show (the overlay keeps drawing for it).
bool StatusVisible();
/// A copy of the status line as set (for a plain fallback when the art is missing).
StatusLine CurrentStatus();
/// "57 FPS" while the FPS counter is on (the status line shows it in place of the counter's own box), else "".
std::string FpsText();
/// True when a netplay screen is set.
bool NetplayActive();
/// Paints the current netplay screen over the whole screen.
void PaintNetplay(double now);
/// Paints the in-match status line (top right), if set to show.
void PaintStatus(double now);
/// The in-match ping readout ("Ping 42 ms", online/ping_meter.h): the 1 s average in ms, or -1 to hide it. Set by the
/// netplay glue only while a linked match's link runs; never offline. Any thread.
void SetPing(int ms);
/// The ping as set (-1 = hidden).
int CurrentPing();
/// Paints the ping readout (top left, above the team bars), if set.
void PaintPing(double now);
/// Paints a one-line hint in the game's gold strip (bottom right): the main menu's "Online lobby" hint.
void PaintHint(const std::string& text, double now);

// ---- plain pages (the launcher, drawn in the same art) -------------------------------------------
// Every string is plain, player-facing English chosen by the caller.

struct PageRow {
    std::string label;
    std::string value; // "" = no value column
    bool focused = false;
    bool enabled = true;
};

struct PageGuide {
    std::vector<std::string> icons; // sprite names, e.g. "pad_cross"
    std::string label;
};

struct PageView {
    std::string key;    // a new key slides the content in (page change)
    std::string title;
    std::string status; // right side of the title bar ("" = none)
    std::string body;   // an info panel above the rows ("" = none)
    std::vector<PageRow> rows;
    std::string help;   // the help band line ("" = none)
    bool notice = false; // draw `help` in the notice colour
    bool dialog = false;
    std::string dialog_title;
    std::vector<std::string> dialog_text; // paragraphs
    std::vector<NetplayButton> dialog_buttons;
    std::string busy;   // non-empty: the busy box with the spinner and this text
    std::vector<PageGuide> guide;
    bool overlay_only = false; // only the dialog and the busy box (over a page painted elsewhere)
};

/// Screen rectangles (x0, y0, x1, y1) of the rows and dialog buttons PaintPage drew, for the mouse.
struct PageHits {
    std::vector<std::array<float, 4>> rows;
    std::vector<std::array<float, 4>> buttons;
};

/// Paints a plain page over the whole screen. `hits` (optional) receives what can be clicked.
void PaintPage(const PageView& view, double now, PageHits* hits = nullptr);

} // namespace JStars::Overlay::HubPainter
