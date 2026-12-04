// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

// Where everything on the launcher's main page goes: the game's logo and the menu in the left
// column; the focused row's picture, the fighter cut-in, the sound effect and the description
// plate in the right column; the mode chip top right; the button guide centred at the bottom; the
// manga strips on the window's top and bottom edges. Pure arithmetic (no drawing, no ImGui), so
// unit tests can check that the page fits every window size.
//
// Units are the 1920 x 1080 design space the hub art draws in (scaled to fit the window and
// centred); the window itself may show more than that box, and the background, the strips and
// the guide follow the window's edges.
namespace JStars::Overlay::LauncherLayout {

struct Rect {
    float x = 0, y = 0, w = 0, h = 0;
    float Right() const {
        return x + w;
    }
    float Bottom() const {
        return y + h;
    }
    bool Contains(const Rect& o, float slack = 0.01f) const {
        return o.x >= x - slack && o.y >= y - slack && o.Right() <= Right() + slack &&
               o.Bottom() <= Bottom() + slack;
    }
    bool Overlaps(const Rect& o) const {
        return x < o.Right() && o.x < Right() && y < o.Bottom() && o.y < Bottom();
    }
};

struct Grid {
    float left_x0 = 96, left_x1 = 816;   // logo and menu
    float right_x0 = 880, right_x1 = 1824; // chip, cut-in, picture, plate
    float strip_h = 80;                    // manga strips on the window's edges
    float logo_y = 104, logo_w = 560, logo_max_h = 320;
    float chip_y = 104, chip_h = 54, chip_pad = 60, chip_size = 30;
    float rows_bottom = 962, row_h = 70, row_gap = 18;
    float text_x = 272, value_r = 792, cursor_x = 104;
    float label_size = 44, value_size = 30, path_size = 26, min_scale = 0.75f, label_value_gap = 40,
          path_gap = 24;
    float plate_gap = 16, plate_h = 112, plate_pad = 56, help_size = 32, help_line = 40;
    float cut_w = 600, cut_right = 1800, cut_sink = 80, cut_clear = 24;
    float sfx_w = 300, sfx_overlap = 32;
    float guide_h = 60, guide_bottom = 16, guide_pad = 72, guide_icon = 54, guide_icon_gap = 4,
          guide_label_gap = 8, guide_item_gap = 44, guide_size = 36;
    float backdrop_pad_x = 32, backdrop_pad_y = 24;
    float crossfade_ms = 150;
};
inline constexpr Grid kGrid{};

/// The art of each main-page row: the main menu's own mode picture, a fighter cut-in and a sound
/// effect. Rows name it by key.
struct RowArt {
    std::string_view key, picture, cut, sfx;
};
inline constexpr RowArt kRowArt[] = {
    {"play", "ln_pic_battle", "ln_cut_0", "ln_sfx_0"},
    {"mode", "ln_pic_arcade", "ln_cut_2", "ln_sfx_1"},
    {"folder", "ln_pic_gallery", "ln_cut_3", "ln_sfx_2"},
    {"settings", "ln_pic_options", "ln_cut_1", "ln_sfx_0"},
    {"bundle", "ln_pic_customize", "ln_cut_3", "ln_sfx_2"},
    {"quit", "ln_pic_adventure", "ln_cut_0", "ln_sfx_1"},
};
inline const RowArt* FindRowArt(std::string_view key) {
    for (const auto& a : kRowArt) {
        if (a.key == key) {
            return &a;
        }
    }
    return nullptr;
}

/// The pieces the page cannot do without (the rest is drawn when present); the caller paints its
/// plain page instead until all of them, and the game font, are ready.
inline const std::vector<std::string>& RequiredSprites() {
    static const std::vector<std::string> names = {"ln_paper", "ln_row", "ln_row_focus", "ln_plate",
                                                   "guide_left", "guide_mid", "guide_right"};
    return names;
}

/// Width of a line of text at a font size, in design pixels.
using Measure = std::function<float(std::string_view text, float size)>;

struct GuideItem {
    std::vector<float> icon_aspects; // width / height of each icon
    std::string label;
};

struct Input {
    float window_w = 1280, window_h = 720; // pixels
    std::vector<std::string> labels, values; // one per row ("" = no value)
    std::vector<bool> path_value;            // the value is a folder path (smaller, cut from the left)
    std::string help;                        // the focused row's description
    std::string chip;                        // "" = no chip
    std::vector<GuideItem> guide;
    float logo_aspect = 0;    // width / height of the drawn logo; 0 = no logo (title text instead)
    float picture_aspect = 994.0f / 336.0f;
    float cut_aspect = 0;     // 0 = no cut-in
    float sfx_aspect = 0;     // 0 = no sound effect
};

struct RowOut {
    Rect plate;                       // the row's plate (also its mouse target)
    float label_size = 0;             // fitted
    std::string value;                // fitted (a path loses its start: "...\folder")
    float value_size = 0, value_right = 0;
    float label_right = 0;            // where the label ends
};

struct Output {
    float scale = 1, offset_x = 0, offset_y = 0; // design -> window pixels
    Rect window;                                 // the window in design units
    Rect strip_top, strip_bottom;
    Rect logo, backdrop;
    std::vector<RowOut> rows;
    Rect chip, cut, sfx, panel, plate;
    std::vector<std::string> help_lines;
    float help_size = 0, help_x = 0, help_y = 0; // y: middle of the first line's capitals
    Rect guide;
    float guide_text_size = 0;
};

inline std::vector<std::string> Wrap(std::string_view text, float size, float max_w, const Measure& m) {
    std::vector<std::string> lines;
    std::string cur;
    std::size_t i = 0;
    while (i < text.size()) {
        while (i < text.size() && text[i] == ' ') {
            ++i;
        }
        const std::size_t j = std::min(text.find(' ', i), text.size());
        if (j == i) {
            break;
        }
        const std::string word(text.substr(i, j - i));
        const std::string next = cur.empty() ? word : cur + " " + word;
        if (!cur.empty() && m(next, size) > max_w) {
            lines.push_back(cur);
            cur = word;
        } else {
            cur = next;
        }
        i = j;
    }
    if (!cur.empty()) {
        lines.push_back(cur);
    }
    return lines;
}

/// The text shortened from the left with "..." until it fits (a folder keeps its last parts). It
/// is cut only where a UTF-8 character starts, and the cut is found by halving (a few measures).
inline std::string FitFromLeft(const std::string& text, float size, float max_w, const Measure& m) {
    if (m(text, size) <= max_w) {
        return text;
    }
    std::vector<std::size_t> starts; // where each character starts, then the end
    for (std::size_t i = 0; i < text.size(); ++i) {
        if ((static_cast<unsigned char>(text[i]) & 0xC0) != 0x80) {
            starts.push_back(i);
        }
    }
    starts.push_back(text.size());
    // the first start whose tail fits (the empty tail always counts as fitting)
    std::size_t lo = 0, hi = starts.size() - 1;
    while (lo < hi) {
        const std::size_t mid = (lo + hi) / 2;
        if (m("..." + text.substr(starts[mid]), size) <= max_w) {
            hi = mid;
        } else {
            lo = mid + 1;
        }
    }
    return "..." + text.substr(starts[lo]);
}

inline float GuideWidth(const std::vector<GuideItem>& items, float size, const Grid& g, const Measure& m) {
    float w = 0;
    for (std::size_t i = 0; i < items.size(); ++i) {
        for (const float a : items[i].icon_aspects) {
            w += a * g.guide_icon + g.guide_icon_gap;
        }
        w += g.guide_label_gap + m(items[i].label, size);
        if (i + 1 < items.size()) {
            w += g.guide_item_gap;
        }
    }
    return w + 2 * g.guide_pad;
}

inline Output Compute(const Input& in, const Measure& m, const Grid& g = kGrid) {
    Output o;
    if (!(in.window_w >= 1 && in.window_h >= 1)) { // minimised (0 x 0): nothing to place
        o.scale = 0;
        return o;
    }
    o.scale = std::min(in.window_w / 1920.0f, in.window_h / 1080.0f);
    o.offset_x = (in.window_w - 1920.0f * o.scale) / 2;
    o.offset_y = (in.window_h - 1080.0f * o.scale) / 2;
    o.window = {-o.offset_x / o.scale, -o.offset_y / o.scale, in.window_w / o.scale,
                in.window_h / o.scale};
    o.strip_top = {o.window.x, o.window.y, o.window.w, g.strip_h};
    o.strip_bottom = {o.window.x, o.window.Bottom() - g.strip_h, o.window.w, g.strip_h};

    // left column: logo, then the rows (their bottom is fixed; the plate lines up with it)
    const std::size_t n = in.labels.size();
    const float menu_h = n ? n * g.row_h + (n - 1) * g.row_gap : 0;
    const float rows_y = g.rows_bottom - menu_h;
    if (in.logo_aspect > 0) {
        float w = g.logo_w, h = w / in.logo_aspect;
        if (h > g.logo_max_h) {
            h = g.logo_max_h;
            w = h * in.logo_aspect;
        }
        o.logo = {g.left_x0, g.logo_y, w, h};
    }
    o.backdrop = {g.left_x0 - g.backdrop_pad_x, rows_y - g.backdrop_pad_y,
                  g.left_x1 - g.left_x0 + 2 * g.backdrop_pad_x, menu_h + 2 * g.backdrop_pad_y};
    for (std::size_t i = 0; i < n; ++i) {
        RowOut r;
        r.plate = {g.left_x0, rows_y + i * (g.row_h + g.row_gap), g.left_x1 - g.left_x0, g.row_h};
        const bool path = i < in.path_value.size() && in.path_value[i];
        const std::string& value = i < in.values.size() ? in.values[i] : std::string();
        // the label gets the room the value leaves (a short value) or at least 60 % of the row; a
        // folder path takes the label down to its smallest size first, so the path keeps its end
        const float full = g.value_r - g.text_x;
        float value_w = value.empty() ? 0 : m(value, path ? g.path_size : g.value_size);
        const float label_room = value.empty() ? full
                                 : path        ? std::max(0.0f, full - value_w - g.path_gap)
                                               : std::max(full * 0.6f, full - value_w - g.label_value_gap);
        r.label_size = g.label_size;
        const float lw = m(in.labels[i], g.label_size);
        if (lw > label_room) {
            r.label_size = std::max(g.label_size * g.min_scale, g.label_size * label_room / lw);
        }
        r.label_right = g.text_x + m(in.labels[i], r.label_size);
        if (!value.empty()) {
            r.value_size = path ? g.path_size : g.value_size;
            r.value_right = g.value_r;
            const float room = g.value_r - (r.label_right + (path ? g.path_gap : g.label_value_gap));
            r.value = path ? FitFromLeft(value, r.value_size, room, m) : value;
            if (!path && m(r.value, r.value_size) > room) {
                r.value_size = std::max(r.value_size * g.min_scale, r.value_size * room / m(r.value, r.value_size));
            }
        }
        o.rows.push_back(std::move(r));
    }

    // right column: chip, picture panel and plate (bottom on the rows' bottom), cut-in, sound effect
    const float pw = g.right_x1 - g.right_x0;
    if (!in.chip.empty()) {
        const float cw = m(in.chip, g.chip_size) + 2 * g.chip_pad;
        o.chip = {g.right_x1 - cw, g.chip_y, cw, g.chip_h};
    }
    o.plate = {g.right_x0, g.rows_bottom - g.plate_h, pw, g.plate_h};
    const float ph = pw / in.picture_aspect;
    o.panel = {g.right_x0, o.plate.y - g.plate_gap - ph, pw, ph};
    if (in.cut_aspect > 0) {
        float w = g.cut_w, h = w / in.cut_aspect;
        const float top_limit = (in.chip.empty() ? g.chip_y : o.chip.Bottom()) + g.cut_clear;
        const float max_h = o.panel.y + g.cut_sink - top_limit;
        if (h > max_h) {
            h = max_h;
            w = h * in.cut_aspect;
        }
        o.cut = {g.cut_right - w, o.panel.y + g.cut_sink - h, w, h};
    }
    if (in.sfx_aspect > 0) {
        const float h = g.sfx_w / in.sfx_aspect;
        o.sfx = {g.right_x0, o.panel.y + g.sfx_overlap - h, g.sfx_w, h};
    }
    // description: wrapped inside the plate, two lines at most (smaller text before a third line)
    const float text_w = pw - 2 * g.plate_pad;
    o.help_size = g.help_size;
    o.help_lines = Wrap(in.help, o.help_size, text_w, m);
    while (o.help_lines.size() > 2 && o.help_size > g.help_size * g.min_scale) {
        o.help_size -= 1;
        o.help_lines = Wrap(in.help, o.help_size, text_w, m);
    }
    if (o.help_lines.size() > 2) {
        o.help_lines.resize(2);
        o.help_lines[1] += "...";
    }
    const float line = g.help_line * o.help_size / g.help_size;
    o.help_x = o.plate.x + g.plate_pad;
    o.help_y = o.plate.y + g.plate_h / 2 - (o.help_lines.size() > 1 ? line / 2 : 0);

    // guide: centred on the window, above its bottom edge
    o.guide_text_size = g.guide_size;
    float gw = GuideWidth(in.guide, o.guide_text_size, g, m);
    const float max_gw = std::min(o.window.w, 1920.0f) - 2 * g.left_x0;
    while (gw > max_gw && o.guide_text_size > g.guide_size * g.min_scale) {
        o.guide_text_size -= 1;
        gw = GuideWidth(in.guide, o.guide_text_size, g, m);
    }
    o.guide = {960 - gw / 2, o.window.Bottom() - g.guide_bottom - g.guide_h, gw, g.guide_h};
    return o;
}

// ---- the opening ("Title Stage", research LAUNCHER_ART_REDESIGN.md direction A) ---------------
// Once per launcher start, before the main page: the title screen's sky and red wing come in, the
// fighter sweeps in from the right with the speed band, the logo drops in with its flare, then the
// whole stage fades out over the main page. Any input ends it at once.

inline constexpr float kIntroMs = 1200;    // the whole opening
inline constexpr float kIntroFadeMs = 350; // its last part: the stage fades out over the main page

/// The pieces the opening needs (plus the main page's own); the flare and the wing are drawn
/// when present.
inline const std::vector<std::string>& IntroSprites() {
    static const std::vector<std::string> names = {"ln_title_sky", "ln_title_chara", "ln_logo"};
    return names;
}

/// Whether the opening may play.
struct IntroGate {
    float window_w = 0, window_h = 0; // pixels
    bool pieces_ready = false;        // IntroSprites() and the main page are ready
    bool switched_off = false;        // JSTARS_LAUNCHER_NO_INTRO=1
    bool played = false;              // already decided this launcher start
};
inline bool IntroAllowed(const IntroGate& g) {
    return !g.switched_off && !g.played && g.pieces_ready && g.window_w >= 960 && g.window_h >= 540;
}

/// Where the opening is at `ms` after it started (0..1 values; offsets in design pixels).
struct IntroFrame {
    float sky = 0;        // the sky's opacity (from black)
    float side_dx = 0;    // the wing's offset from its place (slides in from the right)
    float chara_dx = 0;   // the fighter's offset (sweeps in from the right)
    float chara = 0;      // the fighter's opacity
    float speed = 0;      // the speed band's opacity
    float logo_dy = 0;    // the logo's offset (drops in from above)
    float logo = 0;       // the logo's opacity
    float flare = 0;      // the flare's opacity and scale
    float stage = 1;      // the whole stage's opacity over the main page (fades out at the end)
    bool done = false;
};

inline float IntroEase(float ms, float from, float len) {
    const float t = std::clamp((ms - from) / len, 0.0f, 1.0f);
    return 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t); // ease out
}

inline IntroFrame IntroAt(float ms) {
    IntroFrame f;
    if (!(ms < kIntroMs)) { // also NaN
        f.sky = f.chara = f.logo = 1;
        f.stage = 0;
        f.done = true;
        return f;
    }
    ms = std::max(ms, 0.0f);
    f.sky = IntroEase(ms, 0, 250);
    f.side_dx = (1.0f - IntroEase(ms, 0, 350)) * 600.0f;
    const float c = IntroEase(ms, 120, 420);
    f.chara_dx = (1.0f - c) * 900.0f;
    f.chara = std::min(1.0f, c * 2.0f);
    f.speed = IntroEase(ms, 120, 200) * (1.0f - IntroEase(ms, 520, 330));
    const float l = IntroEase(ms, 300, 350);
    f.logo_dy = (1.0f - l) * -60.0f;
    f.logo = l;
    f.flare = ms < 560 ? 0.0f : std::max(0.0f, std::sin(std::min(1.0f, (ms - 560) / 300.0f) * 3.14159265f));
    f.stage = 1.0f - std::clamp((ms - (kIntroMs - kIntroFadeMs)) / kIntroFadeMs, 0.0f, 1.0f);
    return f;
}

/// The opening's clock: Start once, then Frame every paint; any input skips to the end.
class IntroClock {
public:
    /// Decides once per launcher start; returns whether it plays.
    bool Start(const IntroGate& g, double now) {
        if (decided_) {
            return playing_;
        }
        decided_ = true;
        playing_ = IntroAllowed(g);
        start_ = now;
        return playing_;
    }
    bool Decided() const {
        return decided_;
    }
    bool Playing() const {
        return playing_;
    }
    void Skip() {
        decided_ = true;
        playing_ = false;
    }
    IntroFrame Frame(double now, bool input) {
        if (input) {
            Skip();
        }
        if (!playing_) {
            return IntroAt(kIntroMs);
        }
        IntroFrame f = IntroAt(static_cast<float>((now - start_) * 1000.0));
        if (f.done) {
            playing_ = false;
        }
        return f;
    }

private:
    bool decided_ = false;
    bool playing_ = false;
    double start_ = 0;
};

/// Design rectangle -> window pixels {x0, y0, x1, y1}.
inline std::array<float, 4> ToWindow(const Output& o, const Rect& r) {
    return {o.offset_x + r.x * o.scale, o.offset_y + r.y * o.scale, o.offset_x + r.Right() * o.scale,
            o.offset_y + r.Bottom() * o.scale};
}

} // namespace JStars::Overlay::LauncherLayout
