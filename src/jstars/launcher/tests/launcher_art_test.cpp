// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// launcher_art_test.cpp -- the launcher main page's layout (overlay/launcher_layout.h) at every
// window size from the minimum up: everything inside the window, the grid's alignments, nothing
// overlapping the menu text, labels and values fitting their columns, the description fitting its
// plate, and every row a separate mouse target. Text is measured with a deliberately wide estimate
// of the game font; with JSTARS_FONT_METRICS=<font_metrics.json from the art folder> the real
// metrics are used as well. No game data is needed.

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <new>
#include <stdexcept>
#include <thread>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "jstars/launcher/launcher_model.h"
#include "jstars/netcore/tests/check.h"
#include "jstars/overlay/async_decoder.h"
#include "jstars/overlay/launcher_layout.h"

namespace L = JStars::Overlay::LauncherLayout;
using namespace JStars::Launcher;
namespace Mode = JStars::Mode;

namespace {

// wider than the game font (Segoe UI with the menus' bold and outline) for every character
float Wide(std::string_view t, float size) {
    return static_cast<float>(t.size()) * size * 0.62f + 0.2f * size;
}

// sentences: the game font averages 0.33 to 0.38 of its size per character over the launcher's
// descriptions (font_metrics.json); 0.45 leaves room for the bold and the outline
float Prose(std::string_view t, float size) {
    return static_cast<float>(t.size()) * size * 0.45f + 0.2f * size;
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
    "Base is the original game. Enhanced adds every improvement. Both players need the same mode to play each other.",
    "Where your copy of the game is. Confirm to choose another folder.",
    "Frame timing, full screen, rebuild the menu art and Check this PC.",
    "Saves your logs and settings into one file to send with a bug report.",
    "Close the launcher.",
};

L::Input MainPage(float w, float h, int focus, const std::string& mode, const std::string& folder) {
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
                        CheckPage(MainPage(w, h, focus, mode, folder), m, what);
                        ++pages;
                    }
                }
            }
        }
    }
    RESULT("layout_pages", "%d", pages);

    // a long path keeps its end; a short one is untouched
    {
        const L::Output o = L::Compute(MainPage(960, 540, 2, "Enhanced", long_path), Wide);
        const std::string& v = o.rows[2].value;
        // the folder's own name stays readable: "...\CUSA01593" at least
        CHECK(v.rfind("...", 0) == 0 && v.size() >= 13 && long_path.ends_with(v.substr(3)),
              "path cut from the left: %s", v.c_str());
        CHECK(o.rows[2].label_size >= L::kGrid.label_size * L::kGrid.min_scale - 0.01f, "label at its floor at most");
        const L::Output s = L::Compute(MainPage(960, 540, 2, "Enhanced", "D:\\Games"), Wide);
        CHECK(s.rows[2].label_size == L::kGrid.label_size, "a short path leaves the label alone");
        CHECK(L::Compute(MainPage(960, 540, 2, "Enhanced", "D:\\G"), Wide).rows[2].value == "D:\\G", "short path kept");
    }
    // a description too long for two lines is cut, never spills
    {
        L::Input in = MainPage(1280, 720, 0, "Enhanced", "D:\\G");
        in.help = std::string(600, 'x');
        for (std::size_t i = 0; i < in.help.size(); i += 7) {
            in.help[i] = ' ';
        }
        const L::Output o = L::Compute(in, Wide);
        CHECK(o.help_lines.size() == 2 && o.help_lines[1].ends_with("..."), "long description cut to 2 lines");
    }
    // without a logo, cut-in or sound effect the boxes are empty (the painter shows text / nothing)
    {
        L::Input in = MainPage(1280, 720, 0, "Enhanced", "D:\\G");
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

    // minimised (0 x 0, review item 9): nothing laid out, nothing NaN
    for (const auto& [w, h] : std::vector<std::pair<float, float>>{{0, 0}, {0, 540}, {960, 0}, {0.5f, 0.5f},
                                                                    {std::nanf(""), 540}}) {
        const L::Output o = L::Compute(MainPage(w, h, 1, "Enhanced", long_path), Wide);
        CHECK(o.rows.empty() && o.scale == 0 && o.help_lines.empty() && o.window.w == 0 && o.guide.w == 0,
              "%gx%g: nothing laid out", w, h);
    }
    CHECK(L::Compute(MainPage(1, 1, 1, "Enhanced", long_path), Wide).rows.size() == 6, "1x1 still laid out");

    // a path is cut only where a UTF-8 character starts (review item 11), keeping the longest tail that fits
    {
        // a 2, 3 and 4 byte character each: Zoe and Muller with accents, a katakana folder, an emoji
        const std::string p = "C:\\Users\\Zo\xC3\xAB M\xC3\xBCller\\\xE3\x82\xB2\xE3\x83\xBC\xE3\x83\xA0\\"
                              "\xF0\x9F\x8E\xAE J-Stars\\CUSA01593";
        int cuts = 0;
        bool good = true;
        for (float max_w = 0; max_w <= 1400; max_w += 3) {
            const std::string v = L::FitFromLeft(p, 26, max_w, Wide);
            if (v == p) {
                good = good && Wide(p, 26) <= max_w;
                continue;
            }
            ++cuts;
            const std::string tail = v.substr(3);
            const bool starts_char = tail.empty() || (static_cast<unsigned char>(tail[0]) & 0xC0) != 0x80;
            const bool suffix = v.rfind("...", 0) == 0 && p.ends_with(tail);
            const bool fits = tail.empty() || Wide(v, 26) <= max_w;
            // one more character would not fit
            std::size_t k = p.size() - tail.size();
            bool longest = k == 0;
            if (k > 0) {
                do {
                    --k;
                } while (k > 0 && (static_cast<unsigned char>(p[k]) & 0xC0) == 0x80);
                longest = Wide("..." + p.substr(k), 26) > max_w;
            }
            if (!(starts_char && suffix && fits && longest)) {
                good = false;
                std::printf("   cut at %.0f: '%s'\n", max_w, v.c_str());
            }
        }
        CHECK(good && cuts > 100, "UTF-8 path cuts (%d widths)", cuts);
    }

    // the image decoder (review item 8): a throw drops only that piece, a stop does not decode the rest
    {
        using D = JStars::Overlay::AsyncDecoder;
        const auto wait_for = [](D& d, std::size_t n) {
            std::vector<D::Done> got;
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
            while (got.size() < n && std::chrono::steady_clock::now() < until) {
                for (auto& x : d.Take(64)) {
                    got.push_back(std::move(x));
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            return got;
        };
        D d([](const std::filesystem::path& path, D::Done& out) {
            const std::string n = path.string();
            if (n == "huge") {
                throw std::bad_alloc();
            }
            if (n == "odd") {
                throw std::runtime_error("damaged");
            }
            if (n == "int") {
                throw 7;
            }
            out.w = out.h = 2;
            out.rgba.assign(n == "short" ? 5 : 16, 0xAB);
        });
        for (const char* f : {"a", "huge", "b", "odd", "int", "short", "c"}) {
            d.Queue(1, f, f);
        }
        const auto got = wait_for(d, 7);
        int good = 0, empty = 0;
        for (const auto& x : got) {
            const bool ok = x.file == "a" || x.file == "b" || x.file == "c";
            CHECK(ok ? x.rgba.size() == 16 && x.w == 2 : x.rgba.empty() && x.w == 0, "decoded %s", x.file.c_str());
            (ok ? good : empty) += 1;
        }
        CHECK(got.size() == 7 && good == 3 && empty == 4 && d.Pending() == 0,
              "every job comes back, the bad ones empty (%zu back)", got.size());
        d.Queue(2, "after", "d");
        CHECK(wait_for(d, 1).size() == 1, "the worker lives on after a throw");

        // closing during a long first-run decode: ends after the job in hand
        double close_ms = 0;
        {
            D slow([](const std::filesystem::path&, D::Done& out) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                out.w = out.h = 1;
                out.rgba.assign(4, 1);
            });
            for (int i = 0; i < 200; ++i) {
                slow.Queue(1, std::to_string(i), "x");
            }
            CHECK(wait_for(slow, 1).size() == 1, "slow decoder started");
            const auto t0 = std::chrono::steady_clock::now();
            slow.Stop();
            close_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            CHECK(slow.Pending() <= 3, "the queue is dropped (%d decoded, not taken)", slow.Pending());
        }
        CHECK(close_ms < 500, "stop took %.0f ms (the queue alone is 4 s)", close_ms);
        RESULT("decoder_stop_ms", "%.0f", close_ms);
    }

    // the opening: ends by 1.5 s, any input ends it, and it never plays when it should not
    {
        float end_ms = -1;
        bool sane = true;
        for (int ms = 0; ms <= 1500; ++ms) {
            const L::IntroFrame f = L::IntroAt(static_cast<float>(ms));
            for (const float v : {f.sky, f.chara, f.speed, f.logo, f.flare, f.stage}) {
                sane = sane && v >= 0.0f && v <= 1.0f;
            }
            if (f.done && end_ms < 0) {
                end_ms = static_cast<float>(ms);
                CHECK(f.stage == 0.0f, "the stage is gone when it ends");
            }
            if (ms <= 1200 - 350) { // before the fade-out the stage is fully there
                sane = sane && f.stage == 1.0f;
            }
        }
        CHECK(sane, "opening values in 0..1");
        CHECK(end_ms > 0 && end_ms <= 1500, "the opening ends at %.0f ms", end_ms);
        RESULT("intro_end_ms", "%.0f", end_ms);
        const L::IntroFrame settled = L::IntroAt(L::kIntroMs - L::kIntroFadeMs);
        CHECK(settled.logo > 0.99f && settled.chara > 0.99f && std::abs(settled.chara_dx) < 1.0f &&
                  std::abs(settled.logo_dy) < 1.0f && settled.sky > 0.99f,
              "everything in place before the fade-out");
        CHECK(L::IntroAt(0).stage == 1.0f && L::IntroAt(0).sky < 0.01f && L::IntroAt(0).chara_dx > 100.0f,
              "starts from black, the fighter off to the right");
        CHECK(L::IntroAt(std::nanf("")).done && L::IntroAt(-5).stage == 1.0f, "odd times handled");

        const L::IntroGate ok{960, 540, true, false, false};
        CHECK(L::IntroAllowed(ok), "plays at 960x540");
        CHECK(L::IntroAllowed(L::IntroGate{1080, 1920, true, false, false}), "plays in portrait");
        CHECK(!L::IntroAllowed(L::IntroGate{959, 540, true, false, false}) &&
                  !L::IntroAllowed(L::IntroGate{960, 539, true, false, false}),
              "never under 960x540");
        CHECK(!L::IntroAllowed(L::IntroGate{1920, 1080, false, false, false}), "never with a piece missing");
        CHECK(!L::IntroAllowed(L::IntroGate{1920, 1080, true, true, false}), "JSTARS_LAUNCHER_NO_INTRO");
        CHECK(!L::IntroAllowed(L::IntroGate{1920, 1080, true, false, true}), "never twice");

        // the clock: plays, any input ends it at once, and only once per start
        L::IntroClock c;
        CHECK(c.Start(ok, 10.0) && c.Playing(), "starts");
        CHECK(!c.Frame(10.3, false).done && c.Playing(), "still playing at 300 ms");
        const L::IntroFrame skipped = c.Frame(10.31, true);
        CHECK(skipped.done && skipped.stage == 0.0f && !c.Playing(), "input skips it at once");
        CHECK(c.Frame(10.32, false).done && !c.Start(ok, 11.0), "stays over; no second start");
        L::IntroClock c2;
        CHECK(c2.Start(ok, 0.0), "starts");
        bool over = false;
        double t = 0;
        for (; t < 2.0 && !over; t += 1.0 / 60) {
            over = c2.Frame(t, false).done;
        }
        CHECK(over && t <= 1.5 + 1.0 / 60, "ends by itself at %.3f s", t);
        // missing pieces: the page shows at once, now and later
        L::IntroClock c3;
        CHECK(!c3.Start(L::IntroGate{1920, 1080, false, false, false}, 0.0) && c3.Frame(0.0, false).done &&
                  c3.Frame(0.5, false).stage == 0.0f && !c3.Start(ok, 1.0),
              "fallback: no opening, the main page straight away");
        L::IntroClock c4;
        CHECK(!c4.Start(L::IntroGate{1920, 1080, true, true, false}, 0.0) && c4.Frame(0.1, false).done,
              "switched off: the main page straight away");
        for (const auto& n : L::IntroSprites()) {
            CHECK(n.starts_with("ln_"), "opening sprite %s is a launcher sprite", n.c_str());
        }
    }

    // the real main page (launcher_model): its rows are the ones laid out above, and every one is
    // reached by pad / keyboard (Up, Down) and by the mouse at the window sizes the layout allows
    {
        Settings st;
        st.game_dir = "D:\\Games\\CUSA01593";
        Model m(st, ModelConfig{true, {}, {}, "tb1-test"});
        View v = m.BuildView();
        CHECK(v.page == Page::Main && v.rows.size() == kLabels.size(), "main page: %zu rows", v.rows.size());
        for (std::size_t i = 0; i < v.rows.size() && i < kLabels.size(); ++i) {
            CHECK(v.rows[i].label == kLabels[i], "row %zu is %s", i, v.rows[i].label.c_str());
            CHECK(!v.rows[i].desc.empty(), "row %zu has a description", i);
            // the real descriptions fit the plate whole (no "...") at the smallest window, both modes
            for (const bool enh : {false, true}) {
                Settings sm = st;
                sm.mode = enh ? Mode::Mode::Enhanced : Mode::Mode::Base;
                Model mm(sm, ModelConfig{true, {}, {}, "tb1-test"});
                mm.Point(static_cast<int>(i));
                const View dv = mm.BuildView();
                std::vector<std::pair<const char*, L::Measure>> prose = {{"prose estimate", Prose}};
                if (measures.size() > 1) {
                    prose.push_back(measures[1]);
                }
                for (const auto& [mname, meas] : prose) {
                    L::Input in = MainPage(960, 540, static_cast<int>(i), dv.rows[1].value, dv.rows[2].value);
                    in.help = dv.help;
                    const L::Output o = L::Compute(in, meas);
                    CHECK(dv.help == dv.rows[i].desc && !o.help_lines.empty() && o.help_lines.size() <= 2 &&
                              !o.help_lines.back().ends_with("..."),
                          "%s: row %zu's description fits whole: %s", mname, i, dv.help.c_str());
                }
            }
        }
        {
            Model mm(st, ModelConfig{true, {}, {}, "tb1-test"});
            mm.Point(1);
            const std::string d = mm.BuildView().help;
            CHECK(d.find("Both players need the same mode") != std::string::npos, "mode row: both players, same mode");
        }
        const auto focused = [&m]() {
            const View fv = m.BuildView();
            int f = -1, n = 0;
            for (std::size_t i = 0; i < fv.rows.size(); ++i) {
                if (fv.rows[i].focused) {
                    f = static_cast<int>(i);
                    ++n;
                }
            }
            return n == 1 ? f : -1;
        };
        CHECK(focused() == 0, "Play focused first");
        for (int i = 1; i < 6; ++i) {
            m.Feed(Input::Down);
            CHECK(focused() == i, "Down reaches row %d", i);
        }
        for (int i = 4; i >= 0; --i) {
            m.Feed(Input::Up);
            CHECK(focused() == i, "Up reaches row %d", i);
        }
        int clicks = 0;
        for (const auto& [w, h] : sizes) {
            v = m.BuildView();
            L::Input in = MainPage(w, h, 0, v.rows[1].value, v.rows[2].value);
            const L::Output o = L::Compute(in, Wide);
            for (std::size_t i = 0; i < o.rows.size(); ++i) {
                const auto r = L::ToWindow(o, o.rows[i].plate);
                const float cx = (r[0] + r[2]) / 2, cy = (r[1] + r[3]) / 2;
                int row = -1;
                for (std::size_t k = 0; k < o.rows.size(); ++k) { // what the app's mouse code does
                    const auto hk = L::ToWindow(o, o.rows[k].plate);
                    if (cx >= hk[0] && cx < hk[2] && cy >= hk[1] && cy < hk[3]) {
                        row = static_cast<int>(k);
                    }
                }
                if (row < 0) {
                    CHECK(false, "%gx%g: row %zu has no mouse target", w, h, i);
                    continue;
                }
                Model mm(st, ModelConfig{true, {}, {}, "tb1-test"});
                mm.Point(row);
                const View pv = mm.BuildView();
                CHECK(row == static_cast<int>(i) && pv.rows[i].focused, "%gx%g: the mouse points at row %zu", w, h, i);
                const Mode::Mode before = mm.GetSettings().mode;
                const Action a = mm.Click(row);
                bool did = false;
                switch (pv.rows[i].id) {
                case RowId::Play:
                    did = a == Action::Play;
                    break;
                case RowId::Enhanced:
                    did = a == Action::SaveSettings && mm.GetSettings().mode != before;
                    break;
                case RowId::GameFolder:
                    did = a == Action::PickFolder;
                    break;
                case RowId::OpenSettings:
                    did = mm.GetPage() == Page::Settings;
                    break;
                case RowId::Bundle:
                    did = a == Action::MakeBundle;
                    break;
                case RowId::Quit:
                    did = a == Action::Quit;
                    break;
                default:
                    break;
                }
                CHECK(did, "%gx%g: a click on %s does it", w, h, pv.rows[i].label.c_str());
                ++clicks;
            }
        }
        RESULT("mouse_clicks", "%d", clicks);
        // Left / Right change the mode on its row, and only there
        Model mk(st, ModelConfig{true, {}, {}, "tb1-test"});
        mk.Feed(Input::Down);
        const Mode::Mode before = mk.GetSettings().mode;
        CHECK(mk.BuildView().rows[1].toggle && mk.Feed(Input::Right) == Action::SaveSettings &&
                  mk.GetSettings().mode != before,
              "Right changes the mode");
        CHECK(!mk.BuildView().rows[0].toggle && !mk.BuildView().rows[2].toggle, "only the mode row changes");
    }
    CHECK(L::RequiredSprites().size() == 7, "required sprites listed");
    return Check::Finish("launcher_art_test");
}
