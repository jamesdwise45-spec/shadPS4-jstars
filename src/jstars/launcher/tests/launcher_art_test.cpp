// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// launcher_art_test.cpp -- the launcher main page's layout (overlay/launcher_layout.h) at every
// window size from the minimum up: everything inside the window, the grid's alignments, nothing
// overlapping the menu text, labels and values fitting their columns, the description fitting its
// plate, and every row a separate mouse target. Text is measured with a deliberately wide estimate
// of the game font; with JSTARS_FONT_METRICS=<font_metrics.json from the art folder> the real
// metrics are used as well. No game data is needed.

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "jstars/netcore/tests/check.h"
#include "jstars/overlay/launcher_layout.h"

namespace L = JStars::Overlay::LauncherLayout;

namespace {

// wider than the game font (Segoe UI with the menus' bold and outline) for every character
float Wide(std::string_view t, float size) {
    return static_cast<float>(t.size()) * size * 0.62f + 0.2f * size;
}

L::Measure RealMetrics() {
    const char* p = std::getenv("JSTARS_FONT_METRICS");
    if (p == nullptr || *p == '\0') {
        return nullptr;
    }
    std::ifstream in(p);
    if (!in) {
        return nullptr;
    }
    const auto j = nlohmann::json::parse(in);
    const float base = j.at("size").get<float>();
    std::vector<float> adv(128, 0.0f);
    for (const auto& [key, g] : j.at("glyphs").items()) {
        const unsigned long cp = std::stoul(key, nullptr, 16);
        if (cp < adv.size()) {
            adv[cp] = g.at("advance").get<float>();
        }
    }
    return [adv, base](std::string_view t, float size) {
        float w = 0;
        for (const char c : t) {
            const auto u = static_cast<unsigned char>(c);
            w += u < adv.size() ? adv[u] : base * 0.6f;
        }
        return w * size / base + 0.1f * size; // + bold and outline
    };
}

const std::vector<std::string> kLabels = {"Play", "Mode", "Game folder", "Settings", "Make a support bundle", "Quit"};
const std::vector<std::string> kHelp = {
    "Start J-Stars Victory VS+ in the mode below.",
    "Enhanced turns on every improvement. Base is the stock game. Left or Right to change.",
    "Where your copy of the game is. Confirm to choose another folder.",
    "Frame timing, full screen, rebuild the menu art and Check this PC.",
    "Saves your logs and settings into one file to send with a bug report.",
    "Close the launcher.",
};

L::Input Page(float w, float h, int focus, const std::string& mode, const std::string& folder) {
    L::Input in;
    in.window_w = w;
    in.window_h = h;
    in.labels = kLabels;
    in.values = {"", mode, folder, "", "", ""};
    in.path_value = {false, false, true, false, false, false};
    in.help = kHelp[static_cast<std::size_t>(focus)];
    in.chip = mode;
    in.guide = {{{1.0f, 1.0f}, "Select"}, {{1.0f}, "Confirm"}};
    if (focus == 1) {
        in.guide.push_back({{1.0f, 1.0f}, "Change"});
    }
    in.guide.push_back({{1.0f}, "Back"});
    in.logo_aspect = 843.0f / 473.0f;  // the logo's drawn part
    in.picture_aspect = 994.0f / 336.0f;
    in.cut_aspect = focus % 2 ? 553.0f / 336.0f : 485.0f / 323.0f; // a wide and a tall cut-in
    in.sfx_aspect = 512.0f / 328.0f;
    return in;
}

void CheckPage(const L::Input& in, const L::Measure& m, const char* what) {
    const L::Grid& g = L::kGrid;
    const L::Output o = L::Compute(in, m);
    const float W = in.window_w, H = in.window_h;
    const L::Rect design{0, 0, 1920, 1080};
    const L::Rect left{g.left_x0, 0, g.left_x1 - g.left_x0, 1080};
    const L::Rect right{g.right_x0, 0, g.right_x1 - g.right_x0, 1080};
    const auto inside = [&](const L::Rect& r) { return o.window.Contains(r) && design.Contains(r); };

    CHECK(o.scale > 0 && std::abs(o.window.w * o.scale - W) < 0.5f && std::abs(o.window.h * o.scale - H) < 0.5f,
          "%s: window in design units", what);
    CHECK(o.window.Contains(design, 0.5f), "%s: the design box is inside the window", what);
    // left column
    CHECK(left.Contains(o.logo) && inside(o.logo), "%s: logo in the left column", what);
    CHECK(o.rows.size() == in.labels.size(), "%s: a box per row", what);
    for (std::size_t i = 0; i < o.rows.size(); ++i) {
        const auto& r = o.rows[i];
        CHECK(inside(r.plate) && left.Contains(r.plate), "%s row %zu: plate inside the left column", what, i);
        CHECK(o.logo.Bottom() < r.plate.y, "%s row %zu: below the logo", what, i);
        CHECK(r.label_size >= g.label_size * g.min_scale - 0.01f, "%s row %zu: label at %.1f", what, i, r.label_size);
        CHECK(r.label_size * o.scale >= 16.0f, "%s row %zu: label %.1f px on screen", what, i, r.label_size * o.scale);
        CHECK(r.label_right <= g.value_r + 0.01f, "%s row %zu: label ends at %.1f", what, i, r.label_right);
        if (!in.values[i].empty()) {
            const float vw = m(r.value, r.value_size);
            const float gap = in.path_value[i] ? g.path_gap : g.label_value_gap;
            CHECK(r.value_right - vw >= r.label_right + gap - 0.5f,
                  "%s row %zu: value '%s' (%.1f wide) clear of the label (ends %.1f)", what, i, r.value.c_str(), vw,
                  r.label_right);
            CHECK(r.value_right <= g.left_x1, "%s row %zu: value inside the column", what, i);
            CHECK(r.value_size * o.scale >= 12.0f, "%s row %zu: value %.1f px on screen", what, i, r.value_size * o.scale);
        }
        for (std::size_t k = i + 1; k < o.rows.size(); ++k) {
            CHECK(!r.plate.Overlaps(o.rows[k].plate), "%s: rows %zu and %zu apart", what, i, k);
        }
        // every row is its own mouse target
        const auto hit = L::ToWindow(o, r.plate);
        const float cx = (hit[0] + hit[2]) / 2, cy = (hit[1] + hit[3]) / 2;
        int found = 0;
        for (const auto& other : o.rows) {
            const auto h = L::ToWindow(o, other.plate);
            found += cx >= h[0] && cx < h[2] && cy >= h[1] && cy < h[3];
        }
        CHECK(found == 1 && cx >= 0 && cx < W && cy >= 0 && cy < H, "%s row %zu: one mouse target in the window",
              what, i);
    }
    // right column
    CHECK(inside(o.panel) && right.Contains(o.panel), "%s: picture in the right column", what);
    CHECK(inside(o.plate) && right.Contains(o.plate), "%s: plate in the right column", what);
    CHECK(o.plate.x == o.panel.x && o.plate.w == o.panel.w, "%s: plate as wide as the picture", what);
    CHECK(std::abs(o.plate.y - o.panel.Bottom() - g.plate_gap) < 0.01f, "%s: plate right under the picture", what);
    CHECK(std::abs(o.plate.Bottom() - o.rows.back().plate.Bottom()) < 0.01f, "%s: plate ends with the last row",
          what);
    CHECK(std::abs(o.chip.Right() - g.right_x1) < 0.01f && inside(o.chip), "%s: chip on the right margin", what);
    CHECK(std::abs(o.chip.y - o.logo.y) < 0.01f, "%s: chip on the logo's top line", what);
    CHECK(inside(o.cut) && o.cut.Right() <= g.right_x1, "%s: cut-in inside the right column", what);
    CHECK(o.cut.y >= o.chip.Bottom() + g.cut_clear - 0.01f, "%s: cut-in clear of the chip", what);
    CHECK(o.cut.Bottom() > o.panel.y && o.cut.Bottom() < o.panel.Bottom(), "%s: cut-in stands behind the picture",
          what);
    CHECK(inside(o.sfx) && o.sfx.x >= g.left_x1 && std::abs(o.sfx.x - g.right_x0) < 0.01f,
          "%s: sound effect on the right column's edge", what);
    CHECK(!o.sfx.Overlaps(o.cut) || o.sfx.Right() <= o.cut.x + o.cut.w * 0.25f, "%s: sound effect beside the cut-in",
          what);
    for (const auto& r : o.rows) {
        for (const L::Rect& art : {o.panel, o.plate, o.cut, o.sfx, o.chip, o.logo}) {
            CHECK(!art.Overlaps(r.plate), "%s: art clear of the menu", what);
        }
    }
    // description
    CHECK(!o.help_lines.empty() && o.help_lines.size() <= 2, "%s: %zu description lines", what, o.help_lines.size());
    for (const auto& line : o.help_lines) {
        CHECK(m(line, o.help_size) <= o.plate.w - 2 * g.plate_pad + 0.5f, "%s: description line fits", what);
    }
    CHECK(o.help_size * o.scale >= 12.0f, "%s: description %.1f px on screen", what, o.help_size * o.scale);
    // guide and strips
    CHECK(std::abs(o.guide.x + o.guide.w / 2 - 960) < 0.01f, "%s: guide centred", what);
    CHECK(o.window.Contains(o.guide) && o.guide.y >= o.plate.Bottom(), "%s: guide inside the window, under the page",
          what);
    CHECK(o.guide.x >= 0 && o.guide.Right() <= 1920, "%s: guide inside the design box", what);
    CHECK(o.strip_top.Bottom() <= o.logo.y && o.strip_top.Bottom() <= o.chip.y, "%s: top strip clear", what);
    CHECK(o.strip_bottom.y >= o.plate.Bottom(), "%s: bottom strip under the page", what);
}

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    const std::vector<std::pair<float, float>> sizes = {
        {960, 540}, {1024, 576}, {1280, 720}, {1296, 759}, {1366, 768}, {1600, 900}, {1920, 1080},
        {1920, 1200}, {2560, 1080}, {3440, 1440}, {3840, 2160}, {1080, 1920}, {960, 1200}};
    const std::string long_path = "C:\\Users\\Someone With A Long Name\\Documents\\Games\\PlayStation 4\\Dumps\\"
                                  "J-Stars Victory VS+ (CUSA01593) v1.02 backup copy\\CUSA01593";
    std::vector<std::pair<const char*, L::Measure>> measures = {{"wide estimate", Wide}};
    if (auto real = RealMetrics()) {
        measures.emplace_back("game font", real);
        RESULT("font_metrics", "%s", "real game font metrics used too");
    }
    int pages = 0;
    for (const auto& [mname, m] : measures) {
        for (const auto& [w, h] : sizes) {
            for (int focus = 0; focus < 6; ++focus) {
                for (const std::string mode : {"Enhanced", "Base"}) {
                    for (const std::string& folder : {std::string("D:\\Games\\CUSA01593"), long_path}) {
                        char what[160];
                        std::snprintf(what, sizeof(what), "%s %gx%g focus %d %s %s", mname, w, h, focus, mode.c_str(),
                                      folder.size() > 40 ? "long path" : "short path");
                        CheckPage(Page(w, h, focus, mode, folder), m, what);
                        ++pages;
                    }
                }
            }
        }
    }
    RESULT("layout_pages", "%d", pages);

    // a long path keeps its end; a short one is untouched
    {
        const L::Output o = L::Compute(Page(960, 540, 2, "Enhanced", long_path), Wide);
        const std::string& v = o.rows[2].value;
        // the folder's own name stays readable: "...\CUSA01593" at least
        CHECK(v.rfind("...", 0) == 0 && v.size() >= 13 && long_path.ends_with(v.substr(3)),
              "path cut from the left: %s", v.c_str());
        CHECK(o.rows[2].label_size >= L::kGrid.label_size * L::kGrid.min_scale - 0.01f, "label at its floor at most");
        const L::Output s = L::Compute(Page(960, 540, 2, "Enhanced", "D:\\Games"), Wide);
        CHECK(s.rows[2].label_size == L::kGrid.label_size, "a short path leaves the label alone");
        CHECK(L::Compute(Page(960, 540, 2, "Enhanced", "D:\\G"), Wide).rows[2].value == "D:\\G", "short path kept");
    }
    // a description too long for two lines is cut, never spills
    {
        L::Input in = Page(1280, 720, 0, "Enhanced", "D:\\G");
        in.help = std::string(600, 'x');
        for (std::size_t i = 0; i < in.help.size(); i += 7) {
            in.help[i] = ' ';
        }
        const L::Output o = L::Compute(in, Wide);
        CHECK(o.help_lines.size() == 2 && o.help_lines[1].ends_with("..."), "long description cut to 2 lines");
    }
    // without a logo, cut-in or sound effect the boxes are empty (the painter shows text / nothing)
    {
        L::Input in = Page(1280, 720, 0, "Enhanced", "D:\\G");
        in.logo_aspect = in.cut_aspect = in.sfx_aspect = 0;
        const L::Output o = L::Compute(in, Wide);
        CHECK(o.logo.w == 0 && o.cut.w == 0 && o.sfx.w == 0, "missing art leaves no box");
        CHECK(o.rows.size() == 6 && o.panel.w > 0, "the rest still laid out");
    }
    // every row has its art, and the art names are launcher sprites
    for (const auto key : {"play", "mode", "folder", "settings", "bundle", "quit"}) {
        const L::RowArt* a = L::FindRowArt(key);
        CHECK(a != nullptr && a->picture.starts_with("ln_pic_") && a->cut.starts_with("ln_cut_") &&
                  a->sfx.starts_with("ln_sfx_"),
              "art for %s", key);
    }
    CHECK(L::FindRowArt("unknown") == nullptr, "no art for unknown rows");
    CHECK(L::RequiredSprites().size() == 7, "required sprites listed");
    return Check::Finish("launcher_art_test");
}
