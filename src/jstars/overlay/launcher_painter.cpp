// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cmath>

#include <imgui.h>

#include "jstars/overlay/hub_art.h"
#include "jstars/overlay/launcher_layout.h"
#include "jstars/overlay/launcher_painter.h"

namespace JStars::Overlay::LauncherPainter {

namespace {

namespace L = LauncherLayout;
using L::Rect;

constexpr ImU32 kWhite = IM_COL32(255, 255, 255, 255);
constexpr ImU32 kBlack = IM_COL32(0, 0, 0, 255);
constexpr ImU32 kNearBlack = IM_COL32(20, 20, 20, 255);
constexpr ImU32 kGold = IM_COL32(255, 225, 74, 255);

ImU32 Alpha(float k) {
    return IM_COL32(255, 255, 255, static_cast<int>(std::clamp(k, 0.0f, 1.0f) * 255.0f + 0.5f));
}

Art::TextStyle Style(float size, ImU32 fill, ImU32 outline, float outline_px, float bold, float italic) {
    Art::TextStyle s;
    s.size = size;
    s.fill = s.fill2 = fill;
    s.outline = outline;
    s.outline_px = outline_px;
    s.bold = bold;
    s.italic = italic;
    return s;
}

// the main menu's lettering: white with a black outline; the focused row black with a white one
Art::TextStyle LabelStyle(float size, bool focused) {
    return focused ? Style(size, kNearBlack, kWhite, 3.0f, 2.0f, 0.22f)
                   : Style(size, kWhite, kBlack, 3.5f, 2.0f, 0.22f);
}

float Aspect(const char* name) {
    const ImVec2 s = Art::Size(name);
    return s.x > 0 && s.y > 0 && Art::Ready(name) ? s.x / s.y : 0.0f;
}

void Put(ImDrawList* dl, const std::string& name, const Rect& r, ImU32 tint = kWhite) {
    Art::Sprite(dl, name, ImVec2(r.x, r.y), ImVec2(r.Right(), r.Bottom()), tint);
}

// fills the rectangle, cropping the sprite to keep its aspect
void Cover(ImDrawList* dl, const char* name, const Rect& r, ImU32 tint = kWhite) {
    const ImVec2 sz = Art::Size(name);
    if (sz.x <= 0 || sz.y <= 0) {
        return;
    }
    const float s = std::max(r.w / sz.x, r.h / sz.y);
    const float u = (r.w / s) / sz.x, v = (r.h / s) / sz.y;
    Art::SpriteUV(dl, name, ImVec2(r.x, r.y), ImVec2(r.Right(), r.Bottom()),
                  ImVec2((1 - u) / 2, (1 - v) / 2), ImVec2((1 + u) / 2, (1 + v) / 2), tint);
}

struct Fade {
    std::string art;      // shown now
    std::string previous; // fading out
    double since = -1.0;
};

Fade& GetFade() {
    static Fade f;
    return f;
}

// the right column for one row's art, at `alpha`
void RightColumn(ImDrawList* dl, const L::RowArt& art, const L::Output& o, const std::string& chip,
                 float alpha) {
    const std::string pic(art.picture), cut(art.cut), sfx(art.sfx);
    L::Input in;
    in.chip = chip;
    in.picture_aspect = Aspect(pic.c_str()) > 0 ? Aspect(pic.c_str()) : in.picture_aspect;
    in.cut_aspect = Aspect(cut.c_str());
    in.sfx_aspect = Aspect(sfx.c_str());
    // only the art's own boxes depend on the art; the rest comes from the page's layout
    const L::Output a = L::Compute(in, [](std::string_view t, float s) {
        Art::TextStyle st;
        st.size = s;
        return Art::TextWidth(t, st);
    });
    const ImU32 tint = Alpha(alpha);
    if (in.cut_aspect > 0) {
        Put(dl, cut, a.cut, tint);
    }
    Put(dl, pic, Rect{o.panel.x, o.panel.Bottom() - a.panel.h, a.panel.w, a.panel.h}, tint);
    if (in.sfx_aspect > 0) {
        Put(dl, sfx, a.sfx, tint);
    }
}

} // namespace

bool Ready() {
    return Art::FontReady() && Art::AllReady(L::RequiredSprites());
}

void Paint(const View& v, double now, HubPainter::PageHits* hits) {
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const auto& io = ImGui::GetIO();
    const L::Grid& g = L::kGrid;
    const L::Measure measure = [](std::string_view t, float size) {
        Art::TextStyle st;
        st.size = size;
        return Art::TextWidth(t, st);
    };

    std::size_t focus = 0;
    L::Input in;
    in.window_w = io.DisplaySize.x;
    in.window_h = io.DisplaySize.y;
    for (std::size_t i = 0; i < v.rows.size(); ++i) {
        in.labels.push_back(v.rows[i].label);
        in.values.push_back(v.rows[i].value);
        in.path_value.push_back(v.rows[i].path);
        if (v.rows[i].focused) {
            focus = i;
        }
    }
    in.help = v.help;
    in.chip = v.chip;
    for (const auto& item : v.guide) {
        L::GuideItem gi;
        for (const auto& ic : item.icons) {
            const ImVec2 s = Art::Size(ic);
            gi.icon_aspects.push_back(s.y > 0 ? s.x / s.y : 1.0f);
        }
        gi.label = item.label;
        in.guide.push_back(std::move(gi));
    }
    in.logo_aspect = Aspect("ln_logo");
    const L::Output o = L::Compute(in, measure);

    // background: paper and panel linework over the whole window, vignette, manga strips
    Cover(dl, "ln_paper", o.window);
    Cover(dl, "ln_deco", o.window);
    Put(dl, "ln_shadow", o.window, IM_COL32(255, 255, 255, 110));
    Put(dl, "ln_strip_top", o.strip_top);
    Put(dl, "ln_strip_bottom", o.strip_bottom);

    // left column
    if (o.logo.w > 0) {
        Put(dl, "ln_logo", o.logo);
    } else {
        Art::TextStyle t = Style(70, IM_COL32(255, 228, 25, 255), IM_COL32(28, 16, 0, 255), 4.5f, 2.5f, 0.24f);
        t.fill2 = IM_COL32(255, 138, 0, 255);
        Art::Text(dl, "J-Stars Victory VS+", ImVec2(g.left_x0, g.logo_y + 60), t);
    }
    Put(dl, "ln_backdrop", o.backdrop, IM_COL32(255, 255, 255, 210));
    for (std::size_t i = 0; i < o.rows.size(); ++i) {
        const auto& r = o.rows[i];
        const auto& row = v.rows[i];
        for (int k = 0; k < 3; ++k) { // the faint plate, stacked as the game's menu does
            Put(dl, "ln_row", r.plate);
        }
        const float cy = r.plate.y + r.plate.h / 2;
        if (row.focused) {
            Put(dl, "ln_row_focus", Rect{r.plate.x - 8, r.plate.y - 4, r.plate.w + 16, r.plate.h + 8});
            Put(dl, "ln_cursor_fire", Rect{g.cursor_x - 24, cy - 40, 200, 80});
            Put(dl, "ln_cursor", Rect{g.cursor_x, cy - 31, 160, 62});
        }
        Art::Text(dl, row.label, ImVec2(g.text_x, cy), LabelStyle(r.label_size, row.focused));
        if (!r.value.empty()) {
            const bool arrows = row.focused && row.changeable && Art::Ready("arrow_right");
            const Art::TextStyle vs =
                Style(r.value_size, row.changeable ? kGold : kWhite, kBlack, 2.5f, 0.8f, 0.0f);
            float right = r.value_right;
            if (arrows) {
                const float aw = 22, ah = 32;
                Put(dl, "arrow_right", Rect{right - aw, cy - ah / 2, aw, ah});
                right -= aw + 8;
                const float left = right - Art::TextWidth(r.value, vs) - 8 - aw;
                Art::SpriteUV(dl, "arrow_right", ImVec2(left, cy - ah / 2), ImVec2(left + aw, cy + ah / 2),
                              ImVec2(1, 0), ImVec2(0, 1)); // pointing left
            }
            Art::Text(dl, r.value, ImVec2(right, cy), vs, 1.0f);
        }
    }

    // right column: chip, then the focused row's art (crossfaded), then the plate
    if (o.chip.w > 0) {
        Art::Three(dl, "guide_gold_left", "guide_gold_mid", "guide_gold_right", ImVec2(o.chip.x, o.chip.y),
                   ImVec2(o.chip.Right(), o.chip.Bottom()));
        Art::Text(dl, v.chip, ImVec2(o.chip.x + o.chip.w / 2, o.chip.y + o.chip.h / 2),
                  Style(g.chip_size, kWhite, kBlack, 2.2f, 0.6f, 0.0f), 0.5f);
    }
    auto& fade = GetFade();
    const std::string art = focus < v.rows.size() ? v.rows[focus].art : std::string();
    if (art != fade.art) {
        fade.previous = fade.since < 0 ? std::string() : fade.art;
        fade.art = art;
        fade.since = now;
    }
    const float t = std::clamp(static_cast<float>((now - fade.since) * 1000.0 / g.crossfade_ms), 0.0f, 1.0f);
    if (const auto* prev = L::FindRowArt(fade.previous); prev != nullptr && t < 1.0f) {
        RightColumn(dl, *prev, o, v.chip, 1.0f - t);
    }
    if (const auto* cur = L::FindRowArt(fade.art)) {
        RightColumn(dl, *cur, o, v.chip, fade.previous.empty() ? 1.0f : t);
    }
    Put(dl, "ln_plate", o.plate);
    const Art::TextStyle hs = Style(o.help_size, v.notice ? kGold : kWhite, kBlack, 2.2f, 0.5f, 0.0f);
    const float line = g.help_line * o.help_size / g.help_size;
    for (std::size_t i = 0; i < o.help_lines.size(); ++i) {
        Art::Text(dl, o.help_lines[i], ImVec2(o.help_x, o.help_y + i * line), hs);
    }

    // the button guide, centred
    Art::Three(dl, "guide_left", "guide_mid", "guide_right", ImVec2(o.guide.x, o.guide.y),
               ImVec2(o.guide.Right(), o.guide.Bottom()));
    const Art::TextStyle gs = Style(o.guide_text_size, IM_COL32(16, 16, 16, 255), kWhite, 2.5f, 1.0f, 0.0f);
    float x = o.guide.x + g.guide_pad;
    const float gcy = o.guide.y + o.guide.h / 2;
    for (std::size_t i = 0; i < in.guide.size(); ++i) {
        for (std::size_t k = 0; k < in.guide[i].icon_aspects.size(); ++k) {
            const float w = in.guide[i].icon_aspects[k] * g.guide_icon;
            Put(dl, v.guide[i].icons[k], Rect{x, gcy - g.guide_icon / 2, w, g.guide_icon});
            x += w + g.guide_icon_gap;
        }
        x += g.guide_label_gap;
        Art::Text(dl, in.guide[i].label, ImVec2(x, gcy - 1), gs);
        x += Art::TextWidth(in.guide[i].label, gs) + g.guide_item_gap;
    }

    if (hits != nullptr) {
        hits->rows.clear();
        hits->buttons.clear();
        for (const auto& r : o.rows) {
            hits->rows.push_back(L::ToWindow(o, r.plate));
        }
    }
}

} // namespace JStars::Overlay::LauncherPainter
