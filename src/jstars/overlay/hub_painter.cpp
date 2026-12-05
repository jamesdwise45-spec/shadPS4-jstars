// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// Keep in step with tools/assets/hub_preview.py (same layout keys, same layer order, same rules).

#include <algorithm>
#include <cmath>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <imgui.h>
#include <nlohmann/json.hpp>

#include "common/logging/log.h"
#include "core/debug_state.h"
#include "core/devtools/layer.h"
#include "jstars/overlay/hub_art.h"
#include "jstars/overlay/hub_painter.h"
#include "jstars/online/ping_meter.h"
#include "jstars/overlay/list_fit.h"

namespace JStars::Overlay::HubPainter {

namespace {

namespace H = Online::Hub;
using json = nlohmann::json;

constexpr float kW = 1920.0f, kH = 1080.0f;
constexpr float kPi = 3.14159265f;

struct Rect {
    float x = 0, y = 0, w = 0, h = 0;
    ImVec2 p0() const {
        return ImVec2(x, y);
    }
    ImVec2 p1() const {
        return ImVec2(x + w, y + h);
    }
};

ImU32 ParseColour(const std::string& s, ImU32 fallback) {
    if (s.size() < 7 || s[0] != '#') {
        return fallback;
    }
    const auto hex = [&](size_t i) { return std::stoi(s.substr(i, 2), nullptr, 16); };
    try {
        return IM_COL32(hex(1), hex(3), hex(5), s.size() >= 9 ? hex(7) : 255);
    } catch (const std::exception&) {
        return fallback;
    }
}

ImU32 WithAlpha(ImU32 c, float k) {
    const float a = static_cast<float>((c >> IM_COL32_A_SHIFT) & 0xFF) * std::clamp(k, 0.0f, 1.0f);
    return (c & ~IM_COL32_A_MASK) | (static_cast<ImU32>(a + 0.5f) << IM_COL32_A_SHIFT);
}

struct State {
    bool tried = false;
    bool loaded = false;
    json L;
    std::unordered_map<std::string, Art::TextStyle> styles;
    float ks = 1.5f;
    // animation
    double now = 0.0;
    double opened = -1.0;
    std::string page_key;
    double page_changed = -1.0;
    bool dialog_up = false;
    double dialog_changed = -1.0;
    // netplay (set from any thread)
    std::mutex net_mutex;
    NetplayView net;
    StatusLine status;
    int ping_ms = -1; // the in-match ping readout (-1 = hidden)
};

State& Get() {
    static State s;
    return s;
}

const json& L(const char* k) {
    static const json empty = json::object();
    const auto& s = Get();
    return s.L.contains(k) ? s.L.at(k) : empty;
}

float F(const json& j, const char* k, float d = 0.0f) {
    return j.contains(k) && j.at(k).is_number() ? j.at(k).get<float>() : d;
}

Rect R(const json& j, const char* k) {
    if (!j.contains(k) || !j.at(k).is_array() || j.at(k).size() < 4) {
        return {};
    }
    const auto& a = j.at(k);
    return Rect{a[0].get<float>(), a[1].get<float>(), a[2].get<float>(), a[3].get<float>()};
}

ImVec2 V2(const json& j, const char* k, ImVec2 d = {}) {
    if (!j.contains(k) || !j.at(k).is_array() || j.at(k).size() < 2) {
        return d;
    }
    return ImVec2(j.at(k)[0].get<float>(), j.at(k)[1].get<float>());
}

ImU32 C(const json& j, const char* k, ImU32 d = IM_COL32_WHITE) {
    return j.contains(k) && j.at(k).is_string() ? ParseColour(j.at(k).get<std::string>(), d) : d;
}

Art::TextStyle ParseStyle(const json& j) {
    Art::TextStyle t;
    t.size = F(j, "size", t.size);
    t.fill = C(j, "fill", IM_COL32_WHITE);
    t.fill2 = C(j, "fill2", t.fill);
    t.outline = C(j, "outline", 0);
    t.outline_px = F(j, "outline_px", 0.0f);
    t.bold = F(j, "bold", 0.0f);
    t.italic = F(j, "italic", 0.0f);
    t.shadow = C(j, "shadow", 0);
    t.shadow_off = V2(j, "shadow_off", ImVec2(2.0f, 2.0f));
    return t;
}

const Art::TextStyle& St(const std::string& name) {
    static const Art::TextStyle fallback;
    const auto& s = Get();
    const auto it = s.styles.find(name);
    return it != s.styles.end() ? it->second : fallback;
}

Art::TextStyle Scaled(const Art::TextStyle& st, float k) {
    Art::TextStyle t = st;
    t.size *= k;
    t.outline_px *= k;
    t.bold *= k;
    return t;
}

std::string Label(const json& guide, const char* key) {
    const auto& labels = guide.contains("labels") ? guide.at("labels") : json::object();
    return labels.contains(key) ? labels.at(key).get<std::string>() : std::string();
}

float Ease(double since, float ms) {
    if (since < 0.0 || ms <= 0.0f) {
        return 1.0f;
    }
    const float t = std::clamp(static_cast<float>(since * 1000.0 / ms), 0.0f, 1.0f);
    return 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t);
}

class Painter {
public:
    explicit Painter(ImDrawList* dl) : dl_(dl), s_(Get()), A_(L("anim")) {}

    void Paint(const H::View& v);

private:
    // drawing shorthands (design space)
    void Sprite(const char* n, Rect r, ImU32 tint = IM_COL32_WHITE) {
        Art::Sprite(dl_, n, r.p0(), r.p1(), tint);
    }
    void Nine(const char* n, Rect r, ImU32 tint = IM_COL32_WHITE, float bscale = 1.0f) {
        Art::Nine(dl_, n, r.p0(), r.p1(), tint, bscale);
    }
    void HNine(const char* n, Rect r, ImU32 tint = IM_COL32_WHITE) {
        Art::HNine(dl_, n, r.p0(), r.p1(), tint);
    }
    void Text(const std::string& t, float x, float cy, const Art::TextStyle& st, float align = 0.0f,
              float max_w = 0.0f) {
        Art::Text(dl_, t, ImVec2(x, cy), st, align, max_w);
    }
    float Pulse() const {
        const float hz = F(A_, "pulse_hz", 1.3f), lo = F(A_, "pulse_min", 0.7f);
        const float p = 0.5f + 0.5f * std::cos(static_cast<float>(s_.now) * 2.0f * kPi * hz);
        return lo + (1.0f - lo) * p;
    }
    float Bob() const {
        const float hz = F(A_, "pulse_hz", 1.3f);
        return F(A_, "arrow_bob_px", 7.0f) *
               (0.5f + 0.5f * std::sin(static_cast<float>(s_.now) * 2.0f * kPi * hz));
    }

    void Background();
    void Title(const H::View& v);
    void TitleText(const std::string& title, const std::string& status);
    void Tabs(const std::vector<H::TabView>& tabs, const json& Lt, bool bumpers);
    void Content(const H::View& v);
    float Body(H::Text body, float y, bool centred);
    float BodyText(const std::string& text, float y, bool centred);
    void Rows(const std::vector<H::ItemView>& items, float y);
    void RowsCore(const std::vector<PageRow>& rows, float y, std::vector<Rect>* hits);
    void Tiles(const std::vector<H::ItemView>& items);
    using GuideItems = std::vector<std::pair<std::vector<const char*>, std::string>>;
    using Buttons = std::vector<std::pair<std::string, bool>>;

    void HelpBand(const H::View& v);
    void HelpLine(const std::string& line, const char* style);
    GuideItems HubGuide(const H::View& v) const;
    GuideItems KeyboardGuide() const;
    void Guide(const GuideItems& items);
    void Window(Rect r);
    void DialogCore(const std::string& title, const std::vector<std::string>& paragraphs,
                    const Buttons& buttons, std::vector<Rect>* hits = nullptr);
    void DialogBox(const H::DialogView& d);
    void HelpCard(const H::View& v);
    void BusyBox(const std::string& text, const std::string& counter = {});
    void Keyboard(const H::KeyboardView& kb, const std::string& title);

public:
    void PaintNetplay(const NetplayView& nv);
    void PaintStatus(const StatusLine& st);
    void PaintPing(int ms);
    void PaintHint(const std::string& text);
    void PaintPage(const PageView& pv, PageHits* hits);

private:
    void Begin(const std::string& page_key, bool dialog_up);
    void Fade();
    void CodePanel(const NetplayView& nv);
    void SignalBars(const Rect& frame, int quality);

    ImDrawList* dl_;
    State& s_;
    const json& A_;
    float ox_ = 0.0f;       // page slide offset (content only)
    float drop_ = 0.0f;     // dialog drop-in offset
    float dim_k_ = 1.0f;    // dialog dim fade
};

void Painter::Background() {
    const json& B = L("background");
    const auto cover = [&](const char* n, ImU32 tint) {
        const ImVec2 sz = Art::Size(n);
        if (sz.x <= 0.0f || sz.y <= 0.0f) {
            return;
        }
        const float s = std::max(kW / sz.x, kH / sz.y);
        const float u = (kW / s) / sz.x, v = (kH / s) / sz.y;
        Art::SpriteUV(dl_, n, ImVec2(0, 0), ImVec2(kW, kH), ImVec2((1 - u) / 2, (1 - v) / 2),
                      ImVec2((1 + u) / 2, (1 + v) / 2), tint);
    };
    cover("bg_map", C(B, "map_tint"));
    cover("bg_grid", C(B, "grid_tint"));
    const float vh = F(B, "vignette_h", 150.0f);
    const ImU32 vt = C(B, "vignette_tint", IM_COL32(0, 0, 0, 200));
    Sprite("bg_mask", Rect{-40.0f, -vh * 0.35f, kW + 80.0f, vh}, vt);
    Sprite("bg_mask", Rect{-40.0f, kH - vh * 0.65f, kW + 80.0f, vh}, vt);
}

void Painter::Title(const H::View& v) {
    TitleText(H::text(v.title), v.status != H::Text::None ? H::text(v.status) : "");
}

void Painter::TitleText(const std::string& title, const std::string& status) {
    const json& T = L("title");
    const Rect bar = R(T, "bar");
    HNine("title_bar", bar);
    const float tx = F(T, "text_x");
    Text(title, tx, F(T, "text_y"), St("title"), 0.0f, bar.w - tx - 160.0f);
    if (!status.empty()) {
        Text(status, F(T, "status_x"), F(T, "status_y"), St("status"), 1.0f);
    }
}

void Painter::Tabs(const std::vector<H::TabView>& tabs, const json& Lt, bool bumpers) {
    const int n = static_cast<int>(tabs.size());
    if (n == 0) {
        return;
    }
    const float w = F(Lt, "w"), h = F(Lt, "h"), y = F(Lt, "y"), ov = F(Lt, "overlap");
    const float k = F(Lt, "style_scale", 1.0f), dy = F(Lt, "text_dy");
    const float total = n * w - (n - 1) * ov;
    const float x0 = (kW - total) / 2.0f;
    const ImU32 inactive = C(L("tabs"), "inactive_tint");
    // inactive tabs first, the active one on top
    for (int pass = 0; pass < 2; ++pass) {
        for (int i = 0; i < n; ++i) {
            const auto& tb = tabs[i];
            if (tb.active != (pass == 1)) {
                continue;
            }
            const Rect r{x0 + i * (w - ov), y, w, h};
            const char* style;
            if (tb.active) {
                HNine(i % 2 == 0 ? "tab_on" : "tab_on_alt", r);
                style = "tab_on";
            } else {
                HNine(i % 2 == 0 ? "tab_off" : "tab_off_alt", r, inactive);
                style = tb.enabled ? "tab" : "tab_off";
            }
            Text(H::text(tb.label), r.x + r.w / 2, r.y + r.h / 2 + dy, Scaled(St(style), k), 0.5f,
                 r.w - 90.0f * k);
        }
    }
    if (bumpers) {
        Sprite("pad_l1", R(Lt, "l1"));
        Sprite("pad_r1", R(Lt, "r1"));
    }
}

void Painter::Content(const H::View& v) {
    if (v.cols == 2) {
        Tiles(v.items);
        return;
    }
    const json& Cn = L("content");
    float y = !v.sub_tabs.empty() ? F(Cn, "top_sub") : !v.tabs.empty() ? F(Cn, "top") : F(Cn, "top_body");
    if (v.body != H::Text::None) {
        y = Body(v.body, y, v.items.empty());
    }
    if (!v.items.empty()) {
        Rows(v.items, y);
    }
}

float Painter::Body(H::Text body, float y, bool centred) {
    return BodyText(H::text(body), y, centred);
}

float Painter::BodyText(const std::string& text, float y, bool centred) {
    const json& Bd = L("body");
    const Rect p = R(Bd, "panel");
    const float pad = F(Bd, "pad", 60.0f);
    const auto& st = St("body");
    const auto lines = Art::Wrap(text, st, p.w - 2 * pad);
    const float lh = st.size * F(Bd, "line", 1.25f);
    const float h = std::max(p.h, lines.size() * lh + 2 * pad + 30.0f);
    const Rect r{p.x + ox_, y, p.w, h};
    Nine("info_alt", r, IM_COL32_WHITE, 1.0f);
    const float y0 = y + 30.0f + (h - 30.0f) / 2 - (static_cast<float>(lines.size()) - 1) * lh / 2;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (centred) {
            Text(lines[i], r.x + r.w / 2, y0 + i * lh, st, 0.5f);
        } else {
            Text(lines[i], r.x + pad, y0 + i * lh, st);
        }
    }
    return y + h + F(Bd, "rows_gap", 36.0f);
}

void Painter::Rows(const std::vector<H::ItemView>& items, float y) {
    std::vector<PageRow> rows;
    rows.reserve(items.size());
    for (const auto& it : items) {
        rows.push_back(PageRow{H::text(it.label), it.value, it.focused, it.enabled});
    }
    RowsCore(rows, y, nullptr);
}

void Painter::RowsCore(const std::vector<PageRow>& all, float y, std::vector<Rect>* hits) {
    const json& Ls = L("list");
    const float x = F(Ls, "x") + ox_, w = F(Ls, "w");
    const float label_x = F(Ls, "label_x"), value_x = F(Ls, "value_x");
    const ImU32 off_tint = C(Ls, "off_tint");
    // the list always fits between its top and the help line (list_fit.h): shorter rows, then a window that follows
    // the focus. The panel's bottom padding stays above the help band too.
    const bool panel = Ls.contains("panel") && Ls.at("panel").is_string();
    const float pad_bottom = panel ? Ls.at("panel_pad")[3].get<float>() : 0.0f;
    const json& Hb = L("help_band");
    const float help_top = Hb.contains("rect") ? R(Hb, "rect").y : kH;
    int focus = -1;
    for (size_t i = 0; i < all.size(); ++i) {
        if (all[i].focused) {
            focus = static_cast<int>(i);
        }
    }
    const ListFit::Fit fit = ListFit::Compute(static_cast<int>(all.size()), focus, y, help_top - pad_bottom - 6.0f,
                                              F(Ls, "row_h"), F(Ls, "gap"), F(Ls, "min_pitch", 50.0f));
    const float rh = fit.row_h, gap = fit.gap;
    if (hits != nullptr) {
        for (int i = 0; i < fit.first; ++i) {
            hits->push_back(Rect{0, 0, 0, 0}); // rows scrolled out: no mouse target, indices stay the model's
        }
    }
    const std::vector<PageRow> items(all.begin() + fit.first, all.begin() + fit.first + fit.count);
    if (panel) {
        const auto& pp = Ls.at("panel_pad");
        const float h = items.size() * (rh + gap) - gap;
        const float pl = pp[0].get<float>(), pt = pp[1].get<float>();
        const float pr = pp[2].get<float>(), pb = pp[3].get<float>();
        Nine(Ls.at("panel").get<std::string>().c_str(), Rect{x - pl, y - pt, w + pl + pr, h + pt + pb},
             IM_COL32_WHITE, 1.0f);
    }
    const int layers = static_cast<int>(F(Ls, "plate_layers", 1.0f));
    const Rect aw = R(Ls, "arrow");
    for (const auto& it : items) {
        const Rect r{x, y, w, rh};
        if (hits != nullptr) {
            hits->push_back(r);
        }
        const bool on = it.focused, off = !it.enabled;
        for (int k = 0; k < layers; ++k) {
            HNine("row", r, off ? off_tint : IM_COL32_WHITE);
        }
        if (on) {
            Rect fr = r;
            const ImVec2 fs = Art::Size("row_focus");
            if (Ls.value("focus_natural", false) && fs.y > 0.0f) {
                fr.w = std::min(r.w, fs.x * r.h / fs.y);
            }
            HNine("row_focus", fr, WithAlpha(IM_COL32_WHITE, Pulse()));
            Sprite("arrow_right", Rect{r.x + aw.x + Bob(), r.y + (r.h - aw.h) / 2 + aw.y, aw.w, aw.h});
        }
        const char* ls = on ? "row_on" : off ? "row_off" : "row";
        const bool has_val = !it.value.empty();
        Text(it.label, r.x + label_x, r.y + r.h / 2, St(ls), 0.0f,
             has_val ? value_x - label_x - 30.0f : r.w - label_x - 40.0f);
        if (has_val) {
            Text(it.value, r.x + value_x, r.y + r.h / 2, St(off ? "value_off" : "value"), 0.0f,
                 r.w - value_x - 40.0f);
        }
        y += rh + gap;
    }
    if (hits != nullptr) {
        for (size_t i = static_cast<size_t>(fit.first + fit.count); i < all.size(); ++i) {
            hits->push_back(Rect{0, 0, 0, 0});
        }
    }
}

void Painter::Tiles(const std::vector<H::ItemView>& items) {
    const json& Lt = L("tiles");
    const float w = F(Lt, "w"), h = F(Lt, "h");
    const ImU32 off_tint = C(Lt, "off_tint");
    const Rect aw = R(L("list"), "arrow");
    for (size_t i = 0; i < items.size(); ++i) {
        const auto& it = items[i];
        const float col = static_cast<float>(i % 2), row = static_cast<float>(i / 2);
        const Rect r{F(Lt, "x") + col * (w + F(Lt, "gap_x")) + ox_, F(Lt, "y") + row * (h + F(Lt, "gap_y")), w, h};
        const bool on = it.focused, off = !it.enabled;
        Nine("panel_s", r, off ? off_tint : IM_COL32_WHITE, 1.0f);
        const float cy = r.y + r.h / 2 + F(Lt, "label_dy");
        if (on) {
            const float bh = F(Lt, "focus_band_h", 76.0f);
            HNine("row_focus", Rect{r.x + 30, cy - bh / 2, r.w - 60, bh}, WithAlpha(IM_COL32_WHITE, Pulse()));
            Sprite("arrow_right", Rect{r.x - 50 + Bob(), cy - aw.h / 2, aw.w, aw.h});
        }
        Text(H::text(it.label), r.x + r.w / 2, cy, St(on ? "tile_on" : off ? "tile_off" : "tile"), 0.5f,
             r.w - 80);
        if (it.soon) {
            Text(it.value, r.x + r.w / 2, cy + F(Lt, "note_dy"), St("tile_note"), 0.5f);
        }
    }
}

void Painter::HelpBand(const H::View& v) {
    if (v.busy) {
        return;
    }
    std::string line;
    const char* style = "help";
    if (v.keyboard.open && v.keyboard.message != H::Text::None) {
        line = H::text(v.keyboard.message), style = "notice";
    } else if (v.message != H::Text::None) {
        line = H::text(v.message), style = "notice";
    } else {
        for (const auto& it : v.items) {
            if (it.focused && it.desc != H::Text::None) {
                line = H::text(it.desc);
            }
        }
    }
    HelpLine(line, style);
}

void Painter::HelpLine(const std::string& line, const char* style) {
    if (line.empty()) {
        return;
    }
    const json& Hb = L("help_band");
    const Rect r = R(Hb, "rect");
    Nine("bg_mask", r, C(Hb, "tint"), r.h / 40.0f);
    const float tx = F(Hb, "text_x");
    Text(line, tx, F(Hb, "text_y"), St(style), 0.0f, kW - tx - 120.0f);
}

Painter::GuideItems Painter::KeyboardGuide() const {
    const json& G = L("guide");
    return {{{"pad_cross"}, Label(G, "type")},     {{"pad_square"}, Label(G, "delete")},
            {{"pad_triangle"}, Label(G, "space")}, {{"pad_l1", "pad_r1"}, Label(G, "keys")},
            {{"pad_circle"}, Label(G, "cancel")}};
}

Painter::GuideItems Painter::HubGuide(const H::View& v) const {
    const json& G = L("guide");
    GuideItems items;
    if (v.busy) {
        // nothing to press while waiting
    } else if (v.dialog.kind != H::Dialog::None) {
        items = {{{"pad_cross"}, Label(G, "confirm")}, {{"pad_circle"}, Label(G, "back")}};
    } else if (v.help) {
        items = {{{"pad_options"}, Label(G, "close")}};
    } else if (v.keyboard.open) {
        items = KeyboardGuide();
    } else {
        if (!v.tabs.empty() || !v.sub_tabs.empty()) {
            items.push_back({{"pad_l1", "pad_r1"}, Label(G, "tab")});
        }
        if (v.page == H::Page::Settings || v.page == H::Page::WhosPlaying) {
            items.push_back({{"pad_left", "pad_right"}, Label(G, "change")});
        }
        items.push_back({{"pad_cross"}, Label(G, "confirm")});
        items.push_back({{"pad_circle"}, Label(G, "back")});
        if (!v.tabs.empty()) {
            items.push_back({{"pad_options"}, Label(G, "help")});
        }
    }
    return items;
}

void Painter::Guide(const GuideItems& items) {
    const json& G = L("guide");
    const Rect r = R(G, "rect");
    Art::Three(dl_, "guide_left", "guide_mid", "guide_right", r.p0(), r.p1());
    float x = F(G, "x");
    const float cy = r.y + r.h / 2, icon = F(G, "icon", 54.0f);
    const auto& st = St("guide");
    for (const auto& [icons, label] : items) {
        for (const char* ic : icons) {
            const ImVec2 sz = Art::Size(ic);
            if (sz.y <= 0.0f) {
                continue;
            }
            const float w = icon * sz.x / sz.y;
            Sprite(ic, Rect{x, cy - icon / 2, w, icon});
            x += w + 2.0f;
        }
        x += F(G, "icon_gap", 10.0f);
        Text(label, x, cy + F(G, "text_dy"), st);
        x += Art::TextWidth(label, st) + F(G, "item_gap", 44.0f);
    }
}

void Painter::Window(Rect r) {
    const json& D = L("dialog");
    Art::Three(dl_, "dlg_left", "dlg_mid", "dlg_right", r.p0(), r.p1(), IM_COL32_WHITE, s_.ks);
    const ImVec2 hs = Art::Size("halftone");
    if (hs.x > 0.0f) {
        Sprite("halftone", Rect{r.x + r.w - hs.x * s_.ks - 30.0f, r.y + 24.0f * s_.ks, hs.x * s_.ks,
                                std::min(hs.y * s_.ks, r.h * 0.62f)},
               C(D, "halftone"));
    }
}

void Painter::DialogBox(const H::DialogView& d) {
    std::string body = H::text(d.body);
    if (!d.detail.empty()) {
        body = body.empty() ? d.detail : body + " " + d.detail;
    }
    Buttons buttons;
    for (const auto& b : d.buttons) {
        buttons.emplace_back(H::text(b.label), b.focused);
    }
    DialogCore(H::text(d.title), {body}, buttons);
}

void Painter::DialogCore(const std::string& title, const std::vector<std::string>& paragraphs,
                         const Buttons& buttons, std::vector<Rect>* hits) {
    const json& D = L("dialog");
    Sprite("dim", Rect{0, 0, kW, kH}, WithAlpha(C(D, "dim"), dim_k_));
    Rect r = R(D, "rect");
    r.y += drop_;
    Window(r);
    Text(title, r.x + r.w / 2, r.y + F(D, "title_y"), St("dlg_title"), 0.5f, r.w - 120.0f);
    Art::TextStyle st = St("dlg_body");
    const float bw = F(D, "body_w", 940.0f);
    const auto wrap_all = [&] {
        std::vector<std::string> out;
        for (const auto& p : paragraphs) {
            for (auto& l : Art::Wrap(p, st, bw)) {
                out.push_back(std::move(l));
            }
        }
        return out;
    };
    auto lines = wrap_all();
    while (lines.size() > 4 && st.size > 24.0f) {
        st.size -= 2.0f;
        lines = wrap_all();
    }
    const float lh = st.size * F(D, "line", 1.25f);
    for (size_t i = 0; i < lines.size(); ++i) {
        Text(lines[i], r.x + r.w / 2, r.y + F(D, "body_y") + i * lh, st, 0.5f, r.w - 100.0f);
    }
    const ImVec2 bs = V2(D, "button", ImVec2(300, 66));
    const float gap = F(D, "button_gap", 40.0f);
    const float n = static_cast<float>(buttons.size());
    float x = r.x + (r.w - (n * bs.x + (n - 1) * gap)) / 2;
    const float cy = r.y + F(D, "buttons_y");
    for (const auto& [label, focused] : buttons) {
        const Rect br{x, cy - bs.y / 2, bs.x, bs.y};
        if (hits != nullptr) {
            hits->push_back(br);
        }
        if (focused) {
            Sprite("btn_focus", br, WithAlpha(IM_COL32_WHITE, Pulse()));
        } else {
            Sprite("btn", br);
        }
        Text(label, x + bs.x / 2, cy, St(focused ? "btn_on" : "btn"), 0.5f, bs.x - 30.0f);
        x += bs.x + gap;
    }
}

void Painter::HelpCard(const H::View& v) {
    const json& D = L("dialog");
    Sprite("dim", Rect{0, 0, kW, kH}, WithAlpha(C(D, "dim"), dim_k_));
    Rect r = R(D, "rect");
    r.y += drop_;
    Window(r);
    const auto& st = St("dlg_body");
    const auto lines = Art::Wrap(H::text(v.help_text), st, F(D, "body_w", 940.0f));
    const float lh = st.size * F(D, "line", 1.25f);
    const float y0 = r.y + r.h * 0.40f - (static_cast<float>(lines.size()) - 1) * lh / 2;
    for (size_t i = 0; i < lines.size(); ++i) {
        Text(lines[i], r.x + r.w / 2, y0 + i * lh, st, 0.5f);
    }
}

std::string Ellipsize(const std::string& text, const Art::TextStyle& st, float max_w);

void Painter::BusyBox(const std::string& text, const std::string& counter) {
    const json& Bz = L("busy");
    Sprite("dim", Rect{0, 0, kW, kH}, C(L("dialog"), "dim"));
    const Rect r = R(Bz, "rect");
    Art::Three(dl_, "conn_left", "conn_mid", "conn_right", r.p0(), r.p1(), IM_COL32_WHITE, s_.ks);
    const float ang = static_cast<float>(s_.now) * 2.0f * kPi * F(A_, "spinner_rps", 0.8f);
    Art::SpriteRotated(dl_, "spinner", ImVec2(r.x + F(Bz, "spinner_x"), r.y + r.h / 2),
                       F(Bz, "spinner", 96.0f), ang);
    // The step counter ("2 / 6") has its own right-aligned column; the text is cut with "..." to end before it.
    const float right = r.x + r.w - 50.0f;
    float text_end = r.x + r.w - 60.0f;
    if (!counter.empty()) {
        const auto& cst = St("value");
        Text(counter, right, r.y + r.h / 2, cst, 1.0f);
        text_end = right - Art::TextWidth(counter, cst) - 32.0f;
    }
    const auto& st = St("body");
    const float x = r.x + F(Bz, "text_x");
    Text(Ellipsize(text, st, text_end - x), x, r.y + r.h / 2, st, 0.0f, text_end - x);
}

// Cuts `text` (UTF-8) and adds "..." until it is at most max_w wide at its own size.
std::string Ellipsize(const std::string& text, const Art::TextStyle& st, float max_w) {
    if (max_w <= 0.0f || Art::TextWidth(text, st) <= max_w) {
        return text;
    }
    std::string t = text;
    while (!t.empty()) {
        size_t cut = t.size() - 1;
        while (cut > 0 && (static_cast<unsigned char>(t[cut]) & 0xC0) == 0x80) {
            --cut;
        }
        t.erase(cut);
        while (!t.empty() && t.back() == ' ') {
            t.pop_back();
        }
        if (Art::TextWidth(t + "...", st) <= max_w) {
            return t + "...";
        }
    }
    return "...";
}

void Painter::Keyboard(const H::KeyboardView& kb, const std::string& title) {
    const json& K = L("keyboard");
    const Rect r = R(K, "rect");
    Nine("panel", r, IM_COL32_WHITE, 1.0f);
    Text(title, r.x + r.w / 2, r.y + F(K, "title_y"), St("dlg_title"), 0.5f, r.w - 200.0f);
    // the text field
    const Rect f = R(K, "field");
    const Rect fr{r.x + f.x, r.y + f.y, f.w, f.h};
    HNine("pager", fr);
    const auto& st = St("field");
    const float cy = fr.y + fr.h / 2, tx = fr.x + F(K, "field_text_x");
    const float count_x = F(K, "count_x");
    std::string shown = kb.text;
    const float maxw = count_x - F(K, "field_text_x") - 160.0f;
    while (!shown.empty() && Art::TextWidth(shown, st) > maxw) {
        size_t cut = 1;
        while (cut < shown.size() && (static_cast<unsigned char>(shown[cut]) & 0xC0) == 0x80) {
            ++cut;
        }
        shown.erase(0, cut);
    }
    Text(shown, tx, cy, st);
    if (std::fmod(s_.now * F(A_, "caret_hz", 1.0f), 1.0) < 0.6) {
        Text("_", tx + Art::TextWidth(shown, st) + 2.0f, cy, st);
    }
    Text(std::to_string(kb.length) + "/" + std::to_string(kb.max), fr.x + count_x, cy, St("value"), 1.0f);
    // key pages
    const int np = static_cast<int>(kb.pages.size());
    const float pw = F(K, "page_w"), ph = F(K, "page_h"), pov = F(K, "page_overlap");
    const float px0 = r.x + (r.w - (np * pw - (np - 1) * pov)) / 2;
    const int active = static_cast<int>(kb.page);
    for (int pass = 0; pass < 2; ++pass) {
        for (int i = 0; i < np; ++i) {
            const bool on = i == active;
            if (on != (pass == 1)) {
                continue;
            }
            const Rect pr{px0 + i * (pw - pov), r.y + F(K, "pages_y"), pw, ph};
            HNine(on ? "tab_on" : "tab_off", pr);
            Text(H::text(kb.pages[i]), pr.x + pr.w / 2, pr.y + pr.h / 2 - 2.0f,
                 Scaled(St(on ? "tab_on" : "tab"), 0.75f), 0.5f, pr.w - 60.0f);
        }
    }
    // keys; the last row is Page / Space / Delete / Done
    const ImVec2 ksz = V2(K, "key", ImVec2(92, 56)), kgap = V2(K, "key_gap", ImVec2(8, 8));
    float y = r.y + F(K, "keys_y");
    for (size_t ri = 0; ri < kb.rows.size(); ++ri) {
        const auto& row = kb.rows[ri];
        const bool special = ri + 1 == kb.rows.size();
        const float kw = special ? F(K, "special_w", 300.0f) : ksz.x;
        const float gap = special ? F(K, "special_gap", 16.0f) : kgap.x;
        float x = r.x + (r.w - (row.size() * kw + (row.size() - 1) * gap)) / 2;
        for (const auto& key : row) {
            const Rect kr{x, y, kw, ksz.y};
            const bool on = key.focused, off = !key.enabled;
            if (on) {
                Sprite("btn_focus", kr, WithAlpha(IM_COL32_WHITE, Pulse()));
            } else {
                Sprite("btn", kr, off ? IM_COL32(255, 255, 255, 140) : IM_COL32_WHITE);
            }
            const std::string label = key.kind == H::KeyKind::Char ? key.glyph : std::string(H::text(key.label));
            Text(label, x + kw / 2, y + ksz.y / 2, St(on ? "key_on" : off ? "key_off" : "key"), 0.5f, kw - 16.0f);
            x += kw + gap;
        }
        y += ksz.y + kgap.y;
    }
}

void Painter::Begin(const std::string& key, bool dialog_up) {
    // animation clocks: page slide on a page or tab change, dialog drop-in
    if (key != s_.page_key) {
        if (!s_.page_key.empty()) {
            s_.page_changed = s_.now;
        }
        s_.page_key = key;
    }
    if (dialog_up != s_.dialog_up) {
        s_.dialog_up = dialog_up;
        s_.dialog_changed = dialog_up ? s_.now : -1.0;
    }
    const float slide = Ease(s_.page_changed < 0 ? -1.0 : s_.now - s_.page_changed, F(A_, "slide_ms", 180.0f));
    ox_ = (1.0f - slide) * F(A_, "slide_px", 70.0f);
    const float drop = Ease(s_.dialog_changed < 0 ? -1.0 : s_.now - s_.dialog_changed, F(A_, "dialog_ms", 160.0f));
    drop_ = (1.0f - drop) * -24.0f;
    dim_k_ = drop;
}

void Painter::Paint(const H::View& v) {
    std::string key = std::to_string(static_cast<int>(v.page)) + ":" + std::to_string(v.cols);
    for (size_t i = 0; i < v.sub_tabs.size(); ++i) {
        if (v.sub_tabs[i].active) {
            key += ":" + std::to_string(i);
        }
    }
    Begin(key, v.dialog.kind != H::Dialog::None || v.help);

    Background();
    Title(v);
    if (!v.tabs.empty()) {
        Tabs(v.tabs, L("tabs"), true);
    }
    if (!v.sub_tabs.empty()) {
        Tabs(v.sub_tabs, L("subtabs"), false);
    }
    if (v.keyboard.open) {
        Keyboard(v.keyboard, H::text(v.keyboard.title));
    } else {
        Content(v);
    }
    HelpBand(v);
    if (v.dialog.kind != H::Dialog::None) {
        DialogBox(v.dialog);
    } else if (v.help) {
        HelpCard(v);
    }
    if (v.busy) {
        BusyBox(H::text(v.message != H::Text::None ? v.message : H::Text::MsgWorking));
    }
    Guide(HubGuide(v));
    Fade();
}

void Painter::CodePanel(const NetplayView& nv) {
    const json& N = L("netplay");
    const Rect p = R(N, "code_panel");
    const Rect r{p.x + ox_, p.y, p.w, p.h};
    Nine("panel", r, IM_COL32_WHITE, 1.0f);
    Text(Label(N, "code_label"), r.x + r.w / 2, r.y + F(N, "code_label_y"), St("dlg_title"), 0.5f,
         r.w - 200.0f);
    const Rect f = R(N, "code_field");
    const Rect fr{r.x + f.x, r.y + f.y, f.w, f.h};
    HNine("pager", fr);
    Text(nv.code, fr.x + fr.w / 2, fr.y + fr.h / 2, St("code"), 0.5f, fr.w - 80.0f);
    if (!nv.detail.empty()) {
        Text(nv.detail, r.x + r.w / 2, r.y + F(N, "detail_y"), St("body"), 0.5f, r.w - 120.0f);
    }
}

void Painter::PaintNetplay(const NetplayView& nv) {
    using S = NetplayView::Screen;
    const json& N = L("netplay");
    const json& G = L("guide");
    const bool boxed = nv.screen == S::Failed || nv.screen == S::Ended;
    Begin("net:" + std::to_string(static_cast<int>(nv.screen)), boxed);
    Background();
    const char* title_key = nv.screen == S::Host         ? "host_title"
                            : nv.screen == S::Join       ? "join_title"
                            : nv.screen == S::Connecting ? "connecting_title"
                            : nv.screen == S::Failed     ? "failed_title"
                            : nv.desync                  ? "desync_title"
                                                         : "ended_title";
    TitleText(Label(N, title_key), "");
    Buttons buttons;
    for (const auto& b : nv.buttons) {
        buttons.emplace_back(b.label, b.focused);
    }
    GuideItems guide;
    switch (nv.screen) {
    case S::Host:
        CodePanel(nv);
        if (nv.copied) {
            HelpLine(Label(N, "copied"), "notice");
        } else {
            HelpLine(nv.message, "help");
        }
        guide = {{{"pad_cross"}, Label(G, "copy")}, {{"pad_circle"}, Label(G, "back")}};
        break;
    case S::Join: {
        Keyboard(nv.keyboard, Label(N, "join_prompt"));
        const bool kb_msg = nv.keyboard.message != H::Text::None;
        HelpLine(kb_msg ? std::string(H::text(nv.keyboard.message)) : nv.message, "notice");
        guide = KeyboardGuide();
        break;
    }
    case S::Connecting: {
        HelpLine(nv.message, "help");
        BusyBox(nv.detail.empty() ? Label(N, "connecting_title") : nv.detail,
                nv.steps > 0 ? std::to_string(nv.step) + " / " + std::to_string(nv.steps) : std::string());
        guide = {{{"pad_circle"}, Label(G, "cancel")}};
        break;
    }
    case S::Failed:
        DialogCore(Label(N, "failed_title"), {nv.detail}, buttons);
        guide = {{{"pad_cross"}, Label(G, "confirm")}, {{"pad_circle"}, Label(G, "back")}};
        break;
    case S::Ended: {
        std::vector<std::string> paras{nv.detail};
        if (!nv.bundle_path.empty()) {
            paras.push_back(Label(N, "bundle"));
            paras.push_back(nv.bundle_path);
        }
        DialogCore(Label(N, nv.desync ? "desync_title" : "ended_title"), paras, buttons);
        guide = {{{"pad_cross"}, Label(G, "confirm")}, {{"pad_circle"}, Label(G, "back")}};
        break;
    }
    default:
        break;
    }
    Guide(guide);
    Fade();
}

void Painter::PaintHint(const std::string& text) {
    const auto& ts = St("status_line");
    const float w = Art::TextWidth(text, ts) + 64.0f, h = 56.0f;
    const Rect r{kW - w - 48.0f, kH - h - 40.0f, w, h};
    Art::Three(dl_, "guide_gold_left", "guide_gold_mid", "guide_gold_right", r.p0(), r.p1());
    Text(text, r.x + 32.0f, r.y + r.h / 2, ts);
}

void Painter::PaintPing(int ms) {
    namespace P = Online::Ping;
    const std::string text = P::Text(ms);
    const P::Tier tier = P::TierFor(ms);
    Art::TextStyle ts = St("status_line");
    const float k = ts.size > 0.0f ? P::kTextSize / ts.size : 1.0f;
    ts = Scaled(ts, k);
    const unsigned rgb = P::ColourFor(tier);
    ts.fill = ts.fill2 = IM_COL32((rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF, 255);
    const P::Box b = P::StripBox(Art::TextWidth(text, ts));
    const Rect r{b.x, b.y, b.w, b.h};
    Art::Three(dl_, "guide_gold_left", "guide_gold_mid", "guide_gold_right", r.p0(), r.p1());
    SignalBars(Rect{r.x + P::kBarsFrame.x, r.y + P::kBarsFrame.y, P::kBarsFrame.w, P::kBarsFrame.h},
               P::BarsFor(tier));
    Text(text, r.x + P::kTextX, r.y + r.h / 2, ts, 0.0f, P::kMaxTextW);
}

void Painter::PaintStatus(const StatusLine& st) {
    const json& Sl = L("status");
    Rect r = R(Sl, "rect");
    const auto& ts = St("status_line");
    const float gap = F(Sl, "gap", 26.0f);
    // The FPS counter, when on, joins the strip (its own box would sit under it, same corner): the strip grows left.
    const std::string fps = FpsText();
    if (!fps.empty()) {
        const float grow = Art::TextWidth(fps, ts) + gap;
        r.x -= grow;
        r.w += grow;
    }
    Art::Three(dl_, "guide_gold_left", "guide_gold_mid", "guide_gold_right", r.p0(), r.p1());
    const Rect pf = R(Sl, "ping");
    SignalBars(Rect{r.x + pf.x, r.y + pf.y, pf.w, pf.h}, st.quality);
    const json& N = L("netplay");
    float x = r.x + F(Sl, "text_x");
    const float cy = r.y + r.h / 2 + F(Sl, "text_dy");
    const auto put = [&](const std::string& t, const Art::TextStyle& style) {
        if (t.empty()) {
            return;
        }
        Text(t, x, cy, style);
        x += Art::TextWidth(t, style) + gap;
    };
    if (st.ping_ms >= 0) {
        put(std::to_string(st.ping_ms) + " " + Label(N, "ms"), ts);
    }
    if (st.delay_frames >= 0) {
        put(Label(N, "delay") + " " + std::to_string(st.delay_frames), ts);
    }
    put(st.sync, st.warn ? St("status_warn") : ts);
    put(fps, ts);
}

// The game's signal-bar art: the frame, then `quality` (0..5) lit bars in the colour of that quality.
void Painter::SignalBars(const Rect& fr, int quality) {
    const json& Sl = L("status");
    Sprite("ping_frame", fr);
    const ImVec2 fsz = Art::Size("ping_frame");
    const int q = std::clamp(quality, 0, 5);
    if (q > 0 && fsz.x > 0.0f && Sl.contains("ping_slots") && Sl.contains("bar_uv")) {
        const float kx = fr.w / fsz.x, ky = fr.h / fsz.y;
        const auto& uv = Sl.at("bar_uv");
        const ImVec2 bsz = Art::Size("ping_bar_0");
        const std::string bar = "ping_bar_" + std::to_string(q - 1);
        const auto& slots = Sl.at("ping_slots");
        for (int i = 0; i < q && i < static_cast<int>(slots.size()); ++i) {
            const auto& sl = slots[i];
            const float sx = sl[0].get<float>(), sy = sl[1].get<float>();
            const float sw = sl[2].get<float>(), sh = sl[3].get<float>();
            if (bsz.x <= 0.0f) {
                break;
            }
            Art::SpriteUV(dl_, bar, ImVec2(fr.x + sx * kx, fr.y + sy * ky),
                          ImVec2(fr.x + (sx + sw) * kx, fr.y + (sy + sh) * ky),
                          ImVec2(uv[0].get<float>() / bsz.x, uv[1].get<float>() / bsz.y),
                          ImVec2(uv[2].get<float>() / bsz.x, uv[3].get<float>() / bsz.y));
        }
    }
}

void Painter::PaintPage(const PageView& pv, PageHits* hits) {
    Begin("page:" + pv.key, pv.dialog);
    std::vector<Rect> row_rects, button_rects;
    if (!pv.overlay_only) {
        Background();
        TitleText(pv.title, pv.status);
        float y = F(L("content"), "top_body");
        if (!pv.body.empty()) {
            y = BodyText(pv.body, y, pv.rows.empty());
        }
        if (!pv.rows.empty()) {
            RowsCore(pv.rows, y, &row_rects);
        }
        HelpLine(pv.help, pv.notice ? "notice" : "help");
    }
    if (pv.dialog) {
        Buttons buttons;
        for (const auto& b : pv.dialog_buttons) {
            buttons.emplace_back(b.label, b.focused);
        }
        DialogCore(pv.dialog_title, pv.dialog_text, buttons, &button_rects);
    }
    if (!pv.busy.empty()) {
        BusyBox(pv.busy);
    }
    GuideItems guide;
    for (const auto& g : pv.guide) {
        std::vector<const char*> icons;
        for (const auto& ic : g.icons) {
            icons.push_back(ic.c_str());
        }
        guide.emplace_back(std::move(icons), g.label);
    }
    if (!pv.overlay_only) {
        Guide(guide);
        Fade();
    }
    if (hits != nullptr) {
        const auto out = [](const std::vector<Rect>& in, std::vector<std::array<float, 4>>& to) {
            to.clear();
            for (const auto& r : in) {
                const ImVec2 a = Art::ToScreen(r.p0()), b = Art::ToScreen(r.p1());
                to.push_back({a.x, a.y, b.x, b.y});
            }
        };
        // while a dialog is up only its buttons take the mouse
        if (!pv.overlay_only || pv.dialog) {
            out(pv.dialog ? std::vector<Rect>{} : row_rects, hits->rows);
        }
        out(button_rects, hits->buttons);
    }
}

void Painter::Fade() {
    // opening fade: the game's own black plate fading out
    const float fade = Ease(s_.opened < 0 ? -1.0 : s_.now - s_.opened, F(A_, "fade_in_ms", 200.0f));
    if (fade < 1.0f) {
        Sprite("dim", Rect{0, 0, kW, kH}, WithAlpha(IM_COL32(0, 0, 0, 255), 1.0f - fade));
    }
}

void LoadLayout() {
    auto& s = Get();
    if (s.tried || !Art::HasManifest()) {
        return;
    }
    s.tried = true;
    const auto path = Art::Dir() / "hub_layout.json";
    std::ifstream in(path);
    if (!in) {
        LOG_WARNING(Lib_Pad, "jstars hub: no layout at {}", path.string());
        return;
    }
    try {
        s.L = json::parse(in);
        s.ks = F(s.L, "art_scale", 1.5f);
        if (s.L.contains("styles")) {
            for (const auto& [name, st] : s.L.at("styles").items()) {
                s.styles.emplace(name, ParseStyle(st));
            }
        }
        s.loaded = true;
        LOG_INFO(Lib_Pad, "jstars hub: layout {} ({} text styles)", path.string(), s.styles.size());
    } catch (const std::exception& e) {
        s.L = json();
        s.styles.clear();
        LOG_ERROR(Lib_Pad, "jstars hub: bad layout {}: {}", path.string(), e.what());
    }
}

} // namespace

bool Ready() {
    LoadLayout();
    return Art::HasManifest() && Get().loaded;
}

void Reset() {
    auto& s = Get();
    s.opened = -1.0;
    s.page_key.clear();
    s.page_changed = -1.0;
    s.dialog_up = false;
    s.dialog_changed = -1.0;
}

void Paint(const Online::Hub::View& view, double now) {
    if (!Ready()) {
        return;
    }
    auto& s = Get();
    s.now = now;
    if (s.opened < 0.0) {
        s.opened = now;
    }
    Painter p(ImGui::GetForegroundDrawList());
    p.Paint(view);
}

void SetNetplay(const NetplayView& view) {
    auto& s = Get();
    std::scoped_lock lk{s.net_mutex};
    s.net = view;
}

void SetStatus(const StatusLine& status) {
    auto& s = Get();
    std::scoped_lock lk{s.net_mutex};
    s.status = status;
}

bool StatusVisible() {
    auto& s = Get();
    std::scoped_lock lk{s.net_mutex};
    return s.status.show;
}

std::string FpsText() {
    if (!::Overlay::SimpleFpsShown()) {
        return {};
    }
    const float fps = DebugState.Framerate;
    return std::to_string(fps > 0.0f ? static_cast<int>(std::lround(fps)) : 0) + " FPS";
}

StatusLine CurrentStatus() {
    auto& s = Get();
    std::scoped_lock lk{s.net_mutex};
    return s.status;
}

bool NetplayActive() {
    auto& s = Get();
    std::scoped_lock lk{s.net_mutex};
    return s.net.screen != NetplayView::Screen::None;
}

void PaintNetplay(double now) {
    if (!Ready()) {
        return;
    }
    auto& s = Get();
    NetplayView view;
    {
        std::scoped_lock lk{s.net_mutex};
        view = s.net;
    }
    if (view.screen == NetplayView::Screen::None) {
        return;
    }
    s.now = now;
    if (s.opened < 0.0) {
        s.opened = now;
    }
    Painter p(ImGui::GetForegroundDrawList());
    p.PaintNetplay(view);
}

void PaintPage(const PageView& view, double now, PageHits* hits) {
    if (!Ready()) {
        return;
    }
    auto& s = Get();
    s.now = now;
    if (s.opened < 0.0) {
        s.opened = now;
    }
    Painter p(ImGui::GetForegroundDrawList());
    p.PaintPage(view, hits);
}

void PaintStatus(double now) {
    if (!Ready()) {
        return;
    }
    auto& s = Get();
    StatusLine st;
    {
        std::scoped_lock lk{s.net_mutex};
        st = s.status;
    }
    if (!st.show) {
        return;
    }
    s.now = now;
    Painter p(ImGui::GetForegroundDrawList());
    p.PaintStatus(st);
}

void SetPing(int ms) {
    auto& s = Get();
    std::scoped_lock lk{s.net_mutex};
    s.ping_ms = ms;
}

int CurrentPing() {
    auto& s = Get();
    std::scoped_lock lk{s.net_mutex};
    return s.ping_ms;
}

void PaintPing(double now) {
    const int ms = CurrentPing();
    if (!Ready() || ms < 0) {
        return;
    }
    Get().now = now;
    Painter p(ImGui::GetForegroundDrawList());
    p.PaintPing(ms);
}

void PaintHint(const std::string& text, double now) {
    if (!Ready() || text.empty()) {
        return;
    }
    Get().now = now;
    Painter p(ImGui::GetForegroundDrawList());
    p.PaintHint(text);
}

} // namespace JStars::Overlay::HubPainter
