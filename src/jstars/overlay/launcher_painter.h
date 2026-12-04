// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <vector>

#include "jstars/overlay/hub_painter.h"

// Paints the launcher's main page in the game's own art (hub_art.h, "launcher" sprites): the
// manga page background, the VS+ logo, the menu on the main menu's plates with its gold bar and
// flame cursor, and for the focused row the main menu's mode picture with a fighter cut-in, a
// sound effect and a description plate; the mode chip and the button guide. Where things go:
// launcher_layout.h. A focus change crossfades the right column (150 ms). Before the first page,
// once per start, the title screen's opening (LauncherLayout::IntroAt).
namespace JStars::Overlay::LauncherPainter {

struct Row {
    std::string label;
    std::string value;    // "" = none
    std::string art;      // LauncherLayout::kRowArt key ("play", "mode", ...)
    bool focused = false;
    bool path = false;    // the value is a folder path
    bool changeable = false; // Left/Right change the value: arrows when focused
};

struct View {
    std::vector<Row> rows;
    std::string help;  // the focused row's description
    bool notice = false; // `help` is a one-off notice (gold)
    std::string chip;  // e.g. "Enhanced"; "" = none
    std::vector<HubPainter::PageGuide> guide;
};

/// True when the art the page needs (and the game font) is ready; otherwise paint the plain page.
bool Ready();
/// Paints the page over the whole window. `hits` (optional) receives the rows' screen rectangles.
void Paint(const View& view, double now, HubPainter::PageHits* hits = nullptr);

/// The opening ("Title Stage", about 1.2 s) plays once per launcher start on the first Paint,
/// unless the window is under 960x540, a piece is missing or JSTARS_LAUNCHER_NO_INTRO=1. Any key,
/// pad button, click or wheel ends it at once (Paint sees them through ImGui). The app may also
/// swallow the input that skips it: `if (IntroPlaying()) { SkipIntro(); return; }`.
bool IntroPlaying();
void SkipIntro();

} // namespace JStars::Overlay::LauncherPainter
