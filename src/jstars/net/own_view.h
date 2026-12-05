// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// own_view.h -- "own screen" for online fights: PRESENTATION ONLY. The 2-player versus fight is a vertical split
// screen (player 1, red, the left half of the 1280 x 720 frame; player 2, blue, the right half; each half has its own
// HUD). In a linked match, while the battle scene's fight runs, each PC shows only its own player's half, scaled to
// the window (aspect kept, never stretched; the rest of the width stays black). The game still renders the whole
// frame into its own buffers; only the source rectangle of the final present draw (vk_presenter.cpp, the
// "Display##game_display" image) changes, so the simulation and its timing are untouched (R-GFX-01).
//
// Which half: from the game pad slot this PC's own pad actually feeds, not from a role name. The session takes this
// PC's pad as input LocalPlayer() (host_loop.h: host 0, joiner 1), and the read of the game's pad p returns session
// input p on both PCs (game_link.cpp Apply(s.current[player]), resim_link.cpp ApplyInput(r.inputs[reader])). Game pad
// 1 is player 1 (red team, left half), pad 2 player 2 (blue team, right half). So slot 0 -> left, slot 1 -> right,
// and the half shown is the fighter this PC's pad drives (host test: own_view_test TestPairOwnership; lane A checks
// it in game).
//
// What is cropped (measured on a PS4 2P fight capture, 1280 x 720, 2026-12-04 074424): each half is NOT one clean
// picture: a top HUD box (team gauges, y 0..127), the 3D view (about 637 x 354, y ~130..483, gold rules at 127/486),
// the bottom HUD box (portraits, life bars, map, "TIME", y 488..720), and a full-height white divider at x 637..640
// with a red/blue glow ~630..645. Choice (a): the whole half with its own HUD, minus the divider (kSeam px of a
// 1280-wide frame each side of the centre), fitted to the window height and pillarboxed. Not (b) (3D strip scaled to
// the full width): that drops or has to re-composite the half's HUD (life bars, timer, map), i.e. several rectangles
// and HUD placement of our own; (a) keeps the game's own HUD readable as drawn, with one source rectangle.
//
// When: the no-pause fight gate (no_pause.h Gate, first-run boundaries, guest reads through GuestRead only) says
// "in fight": the scene key is 0 after a non-zero key was seen (battle scene) and the fight did not end (KO / time up
// detected through the fight clock owner: the post-fight menu shows the whole frame again). Menus, character select,
// stage select and loaders have a non-zero key: whole frame. Not linked (offline, connecting, ended, the replay
// player): whole frame.
//
// Setting: JSTARS_NETPLAY_OWN_VIEW (on unless "0"; unset = off). The tester profile defaults it to 1 (netplay_profile.cpp
// Defaults, so launcher starts and lobby starts get it; a value in the environment wins). Display only: NOT part of
// the handshake config text, two PCs may differ. Pure, host-tested (tests/own_view_test.cpp).
#pragma once

#include <algorithm>
#include <cstdint>

namespace JStars::Net::OwnView {

inline constexpr const char* kEnvVar = "JSTARS_NETPLAY_OWN_VIEW";

/// The setting's value: on when set and not starting with '0'.
inline bool SettingOn(const char* v) {
    return v != nullptr && *v != '\0' && v[0] != '0';
}

enum class Side : int { Full = -1, Left = 0, Right = 1 };

/// The half this PC shows: its own player's (host = player 1 = left, joiner = player 2 = right).
inline Side SideFor(bool host) {
    return host ? Side::Left : Side::Right;
}

/// The half of game pad slot `slot` (0 = pad 1 = left, 1 = pad 2 = right); anything else: the whole frame.
inline Side SideForSlot(int slot) {
    return slot == 0 ? Side::Left : slot == 1 ? Side::Right : Side::Full;
}

/// What the present pass shows now: the own half only with the setting on, a linked match and a running fight.
inline Side Choose(bool setting, bool linked, bool in_fight, bool host) {
    return setting && linked && in_fight ? SideFor(host) : Side::Full;
}
/// The same with this PC's game pad slot (the session's local player index).
inline Side ChooseSlot(bool setting, bool linked, bool in_fight, int slot) {
    return setting && linked && in_fight ? SideForSlot(slot) : Side::Full;
}

/// The divider between the halves: px of a 1280-wide frame left out on each side of the centre (white line 637..640,
/// glow to ~645).
inline constexpr float kSeam = 6.0f;
inline constexpr float kDesignFrameW = 1280.0f;

struct Rect {
    float x = 0, y = 0, w = 0, h = 0;
    float x1() const {
        return x + w;
    }
    float y1() const {
        return y + h;
    }
};

/// The present draw: the part of the game frame shown (`uv0`..`uv1`, 0..1) and where it goes in the display area
/// (`dst`, display px, relative to the area's top left). Everything outside `dst` stays black.
struct Layout {
    float u0 = 0, v0 = 0, u1 = 1, v1 = 1;
    Rect dst;
};

/// The largest rectangle of `src_w` x `src_h`'s aspect inside `area_w` x `area_h`, centred (fills the height when the
/// area is wider, the width when it is narrower). Never stretched.
inline Rect Fit(float src_w, float src_h, float area_w, float area_h) {
    if (!(src_w > 0 && src_h > 0 && area_w > 0 && area_h > 0)) {
        return {};
    }
    const float s = std::min(area_w / src_w, area_h / src_h);
    const float w = src_w * s, h = src_h * s;
    return Rect{(area_w - w) * 0.5f, (area_h - h) * 0.5f, w, h};
}

/// The present layout of a `frame_w` x `frame_h` game frame in an `area_w` x `area_h` display area. Full: the whole
/// frame fitted (the stock path); Left / Right: that half without the divider (frame_w / 2 - seam wide, full height)
/// fitted. The seam scales with the frame (an HD buffer has the same layout).
inline Layout Compute(Side side, float frame_w, float frame_h, float area_w, float area_h) {
    Layout l;
    if (side == Side::Full || !(frame_w >= 2 * kDesignFrameW / 64)) {
        l.dst = Fit(frame_w, frame_h, area_w, area_h);
        return l;
    }
    const float seam_u = kSeam / kDesignFrameW; // in 0..1 of the frame width
    l.u0 = side == Side::Left ? 0.0f : 0.5f + seam_u;
    l.u1 = side == Side::Left ? 0.5f - seam_u : 1.0f;
    l.dst = Fit(frame_w * (l.u1 - l.u0), frame_h, area_w, area_h);
    return l;
}

/// The black bars left and right of `l.dst` in an `area_w` x `area_h` area (zero width when there are none).
inline Rect LeftBar(const Layout& l, float area_h) {
    return Rect{0, 0, std::max(0.0f, l.dst.x), area_h};
}
inline Rect RightBar(const Layout& l, float area_w, float area_h) {
    const float x = std::min(area_w, l.dst.x1());
    return Rect{x, 0, std::max(0.0f, area_w - x), area_h};
}

/// True when `box` (display px) lies wholly inside `outer`.
inline bool Inside(const Rect& box, const Rect& outer) {
    return box.x >= outer.x && box.y >= outer.y && box.x1() <= outer.x1() && box.y1() <= outer.y1();
}

/// True when `box` covers none of the game picture `l.dst` (an overlay sitting in a black bar).
inline bool ClearOfPicture(const Rect& box, const Layout& l) {
    return box.x1() <= l.dst.x || box.x >= l.dst.x1() || box.y1() <= l.dst.y || box.y >= l.dst.y1();
}

} // namespace JStars::Net::OwnView
