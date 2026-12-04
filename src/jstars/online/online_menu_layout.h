// SPDX-FileCopyrightText: Copyright 2026 jamesdwise45-spec
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Ported unchanged in logic from the project's earlier port (see THIRD_PARTY_CODE.md). Its comments describe that port's room
// server (re-psn) and glue files; on PS4 the glue feeds it from our lobby server's SearchRoom reply (research ONLINE_MENUS_SPEC, OM2).
// online_menu_layout.h -- ENHANCEMENT (online menus, layout B; JSTARS_ONLINE_MENU_B=1, off by default): the geometry of the online pages,
// ported number for number from the round-3 reference renderer (the earlier port's round-3 design, not kept).
// Header only and pure (no Windows, toolkit or game calls); host-tested by src/jstars/online/tests/online_menu_test.cpp.
//
// Design space: 1920 x 1080 px (every number below), every position and size a multiple of 8 where the spec says so. A page of any output size
// maps it through Frame: s = min(height / 1080, width / 1920), and the 16:9 content box is centred (ultrawide: only the world layer, the manga
// page, the comic strips, the title slab and the help band, reaches the sides; a box narrower than 16:9 is centred vertically).
//
// The tab component (spec section 2): the game's brush plates match_tab pl_002 (active) / pl_000 (others), 530 x 92, drawn as a 9-slice whose
// solid core (alpha >= 200 on both textures: x 48..462, y 24..58 of the source) stretches to the label, the jagged fringe kept at a fixed size
// outside it (x scale 0.75, y scale 0.42: left 36, right 51, top 10, bottom 14 px). Core width = label ink width + 2 x 36, so the label always sits
// on solid ink (spec: >= 32 px of solid margin each side). Tabs are -8 px apart (the fringes overlap; the active plate is drawn last).
#ifndef JSTARS_ONLINE_MENU_LAYOUT_H
#define JSTARS_ONLINE_MENU_LAYOUT_H

#include <algorithm>
#include <cmath>
#include <vector>

namespace jomb {

// ---- the grid ------------------------------------------------------------------------------------------------------------------------
inline constexpr float kW = 1920, kH = 1080;
inline constexpr float kShear = 0.12f;              // one lean for every plate, band and gutter (about 7 degrees)
inline constexpr float kM = 40;                     // side margin of the content box
inline constexpr float kTitleY = 80, kTitleH = 120;
inline constexpr float kTabY = 208, kTabH = 88;     // tab row
inline constexpr float kRuleY = 304;                // gold rule under the tabs (drawn at y 302, 3 px)
inline constexpr float kTop = 320, kBot = 776;      // content plates
inline constexpr float kBandY = 800, kBandH = 80;   // help band
inline constexpr float kLegY = 904, kLegH = 56;     // legend capsule
inline constexpr float kLegX0 = 144, kLegX1 = kW - 144;

// ---- output frame -------------------------------------------------------------------------------------------------------------------
struct Frame {
    int w = 1920, h = 1080;   // the canvas
    float s = 1, ox = 0, oy = 0;   // design px -> canvas px: X = ox + x * s, Y = oy + y * s
    float X(float x) const { return ox + x * s; }
    float Y(float y) const { return oy + y * s; }
    float L(float v) const { return v * s; }
    bool wide() const { return float(w) > 1920.0f * s + 1.0f; }
};
inline Frame frame_for(int w, int h)
{
    Frame f; f.w = std::max(w, 1); f.h = std::max(h, 1);
    f.s = std::min(float(f.h) / kH, float(f.w) / kW);
    f.ox = (float(f.w) - kW * f.s) / 2; f.oy = (float(f.h) - kH * f.s) / 2;
    return f;
}

// ---- slanted plates -----------------------------------------------------------------------------------------------------------------
// A plate's box (x, y, w, h); its top edge is shifted right by kShear * h (ui.para_pts). edge_x: the left edge at height Y (screens.edge_x).
struct Para { float x = 0, y = 0, w = 0, h = 0; };
inline float edge_x(const Para& p, float Y) { return p.x + kShear * (p.y + p.h - Y); }
inline float right_x(const Para& p, float Y) { return p.x + p.w - kShear * (Y - p.y); }
// every text start inside a plate: the edge at its baseline + 40 (spec section 1.5)
inline float text_x(const Para& p, float base) { return edge_x(p, base) + 40; }

// ---- the tab component --------------------------------------------------------------------------------------------------------------
inline constexpr int kSrcW = 530, kSrcH = 92, kSrcL = 48, kSrcR = 68, kSrcT = 24, kSrcB = 34;   // solid core insets of the source plate
inline constexpr float kFX = 0.75f, kFY = 0.42f;
inline constexpr float kFL = 36, kFR = 51, kFT = 10, kFB = 14;   // round(kSrcL * kFX) ... (r3.py FL, FR, FT, FB)
inline constexpr float kTabLabel = 34;   // heavy italic, cap about 25 px
inline constexpr float kTabSide = 36;    // solid ink kept clear on each side of the label's ink
inline constexpr float kTabGap = -8;
inline constexpr float kGlyph = 64;
inline constexpr float kStatusH = 48, kStatusPad = 56, kStatusCap = 20;
inline constexpr float kNotchW = 28, kNotchH = 12;
inline float tab_w(float ink_w) { return std::round(std::max(ink_w, 0.0f)) + 2 * kTabSide + kFL + kFR; }
inline float core_l(float x) { return x + kFL; }
inline float core_r(float x, float w) { return x + w - kFR; }
inline float core_cy() { return kTabY + kFT + (kTabH - kFT - kFB) / 2; }
inline float ink_left(float x) { return x + kFL + kTabSide; }
// the 9-slice: source and destination column / row edges (r3.py slice9)
struct Slice9 { float sx[4], sy[4], dx[4], dy[4]; };
inline Slice9 slice9(float x, float y, float w, float h, int sw = kSrcW, int sh = kSrcH)
{
    // a source of another size keeps the same proportions of its insets
    const float kx = float(sw) / kSrcW, ky = float(sh) / kSrcH;
    return Slice9{ { 0, kSrcL * kx, float(sw) - kSrcR * kx, float(sw) }, { 0, kSrcT * ky, float(sh) - kSrcB * ky, float(sh) },
                   { x, x + kFL, x + w - kFR, x + w }, { y, y + kFT, y + h - kFB, y + h } };
}

enum TabState { TAB_INACTIVE = 0, TAB_ACTIVE = 1, TAB_FOCUSED = 2, TAB_DISABLED = 3 };
struct TabRow {
    float glyph_l_x = 0, glyph_y = 0, glyph_r_x = 0;   // L1 / R1 glyphs, kGlyph square
    std::vector<float> x, w;                           // the plates
    float row_end = 0;                                 // the right end of R1
    float status_x = -1, status_w = 0, status_y = 0;   // the status plate (status_x < 0: none)
    float rule_x = kM, rule_y = kRuleY - 2, rule_w = kW - 2 * kM;
    // the 28 x 12 notch under the active core's centre, pointing down from the rule
    float notch_cx(int i) const { return core_l(x[size_t(i)]) + (w[size_t(i)] - kFL - kFR) / 2; }
    // the gap between the row and the status plate (the spec keeps >= 116 px for the longest row)
    float gap() const { return status_x < 0 ? kW - kM - row_end : status_x - row_end; }
};
// ink_w: the label ink widths (heavy italic 34); status_w_text: the status text width at kStatusCap, < 0 for none
inline TabRow tab_row(const std::vector<float>& ink_w, float status_w_text)
{
    TabRow r;
    float x = kM;
    r.glyph_l_x = x; r.glyph_y = kTabY + (kTabH - kGlyph) / 2;
    x += kGlyph + 8;
    for (float iw : ink_w) { const float w = tab_w(iw); r.x.push_back(x); r.w.push_back(w); x += w + kTabGap; }
    x -= kTabGap;
    r.glyph_r_x = x + 8; r.row_end = x + 8 + kGlyph;
    if (status_w_text >= 0) {
        r.status_w = std::round(status_w_text) + kStatusPad; r.status_x = kW - kM - r.status_w; r.status_y = kTabY + (kTabH - kStatusH) / 2;
    }
    return r;
}

// ---- the hub's tiles (spec section 1.4: 568 x 216, 24 px gutters both ways; the lower row 28 px left of the upper, along the slant) ----
inline constexpr float kTileW = 568, kTileH = 216, kGap = 24;
inline Para tile(int k)
{
    const int r = k / 2, col = k % 2;
    return Para{ kM + float(col) * (kTileW + kGap) + float(int(kShear * (kTileH + kGap))) * float(1 - r), kTop + float(r) * (kTileH + kGap), kTileW, kTileH };
}
// the art window: the right 42 % of the tile, fading in over its first 40 % (r3.py tile)
inline Para tile_art(const Para& t) { return Para{ t.x + float(int(t.w * 0.58f)), t.y + 3, float(int(t.w * 0.42f)) - 4, t.h - 6 }; }
inline constexpr float kTileNameX = 56, kTileNameBase = 72, kTileName = 44, kTileSubX = 48, kTileSubBase = 128, kTileSubCap = 22;
inline constexpr float kTileSubW = 0.58f * kTileW - kTileSubX - 48;   // FIX (text review): the subtitle ends where the tile's art begins (about 22 characters)
inline constexpr float kStatusTextMax = 500;                          // FIX (text review): the status plate's text, clear of R1 (hub 538, Rooms page 506)

// ---- the hub's panels ----------------------------------------------------------------------------------------------------------------
inline Para recent_plate() { return Para{ 1232, kTop, kW - kM - 1232, kBot - kTop }; }
inline Para hub_rooms_plate() { return Para{ 632, kTop, kW - kM - 632, kBot - kTop }; }
inline constexpr float kRecentY0 = kTop + 120, kRecentPitch = 80;
inline constexpr int kRecentRows = 4;
// the Rooms tab's list: columns from the row's text start
struct RoomCols { float host, mode, players, ping; };
inline constexpr RoomCols kHubCols{ 360, 600, 728, 912 };
inline constexpr RoomCols kPageCols{ 336, 544, 712, 880 };
inline constexpr float kHubRoomsHead = kTop + 104, kHubRoomsY0 = kTop + 168, kRoomPitch = 64;
inline constexpr int kHubRoomRows = 4;
inline constexpr float kHubSweepW = 1160;

// ---- the Rooms page ------------------------------------------------------------------------------------------------------------------
inline Para rooms_list_plate() { return Para{ kM, kTop, 1160, kBot - kTop }; }
inline Para rooms_detail_plate() { return Para{ 1224, kTop, kW - kM - 1224, kBot - kTop }; }
inline constexpr float kPageHead = kTop + 48, kPageY0 = kTop + 112;
inline constexpr int kPageRows = 6;

// ---- Online Settings -----------------------------------------------------------------------------------------------------------------
inline Para settings_plate() { return Para{ kM, kTop, 1048, kBot - kTop }; }
inline Para settings_detail() { return Para{ 1112, kTop, kW - kM - 1112, kBot - kTop }; }
inline constexpr float kSetY0 = kTop + 72, kSetPitch = 64, kSetSweepW = 992, kSetLabel = 32, kSetValueCap = 22;
inline constexpr int kSetRows = 6;   // rows shown at once (72 + 5 x 64 = 392: the sixth baseline at y 712, above the plate's foot)
inline float set_value_right(float base) { const Para p = settings_plate(); return p.x + p.w - 96 - kShear * (base - kTop); }

// ---- dialogs (over the blurred hub) ----------------------------------------------------------------------------------------------------
inline Para dialog_box(float w, float h) { return Para{ std::floor((kW - w) / 2), 300, w, h }; }
inline constexpr float kLoadW = 880, kLoadH = 320, kErrW = 880, kErrH = 336;

// ---- rows inside a plate: the sweep box of the row whose baseline is `base` ---------------------------------------------------------
inline Para sweep_box(const Para& plate, float base, float w, float h = 56) { return Para{ edge_x(plate, base + 16) + 12, base - 42, w, h }; }

// a window of `visible` rows over `n` keeping `sel` in view (top row index)
inline int scroll_top(int top, int sel, int n, int visible)
{
    if (n <= visible) return 0;
    if (sel < top) top = sel;
    if (sel >= top + visible) top = sel - visible + 1;
    return std::clamp(top, 0, n - visible);
}

}  // namespace jomb

#endif
