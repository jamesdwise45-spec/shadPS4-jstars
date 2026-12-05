// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <string>
#include <string_view>
#include <vector>

#include <imgui.h>

#include "common/logging/log.h"
#include "imgui/imgui_layer.h"
#include "jstars/net/glue/autostart_glue.h"
#include "jstars/net/netplay_profile.h"
#include "jstars/online/ping_meter.h"
#include "jstars/overlay/hub_art.h"
#include "jstars/overlay/hub_bridge.h"
#include "jstars/overlay/hub_controller.h"
#include "jstars/overlay/hub_layer.h"
#include "jstars/overlay/hub_painter.h"
#include "jstars/overlay/lobby_controller.h"
#include "jstars/training/training_glue.h"

namespace JStars::Overlay::Hub {

namespace {

class HubLayer final : public ImGui::Layer {
public:
    void Draw() override;
    bool ShouldKeepDrawing() override {
        return Bridge::IsOpen() || Training::PanelVisible() || HubPainter::StatusVisible() ||
               HubPainter::CurrentPing() >= 0 || cover_up_ ||
               Net::AutostartGlue::MaskingLocalPad();
    }

private:
    bool PaintCover();
    void LogCover(const Net::AutostartGlue::Cover& cv, bool art, double now);
    void PaintMenuHint();
    std::deque<std::string> recent_;
    bool was_open_ = false;
    // the main menu's "Online lobby" hint (hub closed): the menu probe is read twice a second
    bool on_menu_ = false;
    double menu_checked_at_ = -1.0;
    bool cover_up_ = false;
    // cover check for test runs (game-only screenshots do not show the overlay): one log line a second while it is up
    uint64_t cover_draws_ = 0;
    uint64_t cover_draws_logged_ = 0;
    double cover_logged_at_ = -1.0;
};

HubLayer g_layer;

// Netplay status / end line without the game's art (art folder missing): plain text, top right.
void PaintPlainStatus() {
    const HubPainter::StatusLine st = HubPainter::CurrentStatus();
    if (!st.show) {
        return;
    }
    std::string text = st.sync;
    if (st.ping_ms >= 0) {
        text += "  -  " + std::to_string(st.ping_ms) + " ms";
    }
    if (st.delay_frames >= 0) {
        text += "  -  delay " + std::to_string(st.delay_frames);
    }
    if (const std::string fps = HubPainter::FpsText(); !fps.empty()) {
        text += "  -  " + fps; // the FPS counter's own box is hidden under the status line
    }
    auto& io = ImGui::GetIO();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const ImVec2 sz = ImGui::CalcTextSize(text.c_str());
    const ImVec2 at(io.DisplaySize.x - sz.x - 24.0f, 16.0f);
    dl->AddRectFilled(ImVec2(at.x - 10.0f, at.y - 6.0f), ImVec2(at.x + sz.x + 10.0f, at.y + sz.y + 6.0f),
                      IM_COL32(0, 0, 0, 190), 4.0f);
    dl->AddText(at, st.warn ? IM_COL32(255, 200, 60, 255) : IM_COL32(255, 255, 255, 255), text.c_str());
}

// The Training readout (training_glue.h): plain text on a dark box, left side under the health bars. A version in
// the game's own art (the earlier port's Training skin) is a later step.
void PaintTrainingPanel() {
    if (!Training::PanelVisible()) {
        return;
    }
    const std::vector<std::string> lines = Training::PanelLines();
    if (lines.empty()) {
        return;
    }
    auto& io = ImGui::GetIO();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const float lh = ImGui::GetTextLineHeightWithSpacing();
    float w = 0.0f;
    for (const auto& l : lines) {
        w = std::max(w, ImGui::CalcTextSize(l.c_str()).x);
    }
    const ImVec2 at(24.0f, io.DisplaySize.y * 0.22f);
    const float h = lh * float(lines.size());
    dl->AddRectFilled(ImVec2(at.x - 10.0f, at.y - 8.0f), ImVec2(at.x + w + 10.0f, at.y + h + 6.0f),
                      IM_COL32(0, 0, 0, 160), 4.0f);
    for (size_t i = 0; i < lines.size(); ++i) {
        const bool key = i + 1 == lines.size();
        const ImU32 col = i < 4 ? IM_COL32(255, 255, 255, 255)
                                : (key ? IM_COL32(255, 200, 60, 255) : IM_COL32(170, 220, 255, 255));
        dl->AddText(ImVec2(at.x, at.y + lh * float(i)), col, lines[i].c_str());
    }
}

// The in-match ping readout without the game's art (art folder missing): plain text in the tier colour, top left.
void PaintPlainPing() {
    namespace P = Online::Ping;
    const int ms = HubPainter::CurrentPing();
    if (ms < 0) {
        return;
    }
    const std::string text = P::Text(ms);
    const unsigned rgb = P::ColourFor(P::TierFor(ms));
    auto& io = ImGui::GetIO();
    const P::Box b = P::ToScreen(P::StripBox(0.0f), io.DisplaySize.x, io.DisplaySize.y);
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const ImVec2 sz = ImGui::CalcTextSize(text.c_str());
    const ImVec2 at(b.x + 10.0f, b.y + (b.h - sz.y) * 0.5f);
    dl->AddRectFilled(ImVec2(at.x - 10.0f, at.y - 6.0f), ImVec2(at.x + sz.x + 10.0f, at.y + sz.y + 6.0f),
                      IM_COL32(0, 0, 0, 190), 4.0f);
    dl->AddText(at, IM_COL32((rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF, 255), text.c_str());
}

// The linked autostart's "Connecting..." cover (lobby sessions): the hub painter's Connecting screen in the game's own
// art over the boot and the menus, on an opaque black base so nothing of the game shows through while the art
// decodes. True while it is up (the hub and the status line wait underneath).
bool HubLayer::PaintCover() {
    const Net::AutostartGlue::Cover cv = Net::AutostartGlue::GetCover();
    if (!cv.show) {
        if (cover_up_) {
            cover_up_ = false;
            HubPainter::SetNetplay(HubPainter::NetplayView{}); // back to the hub's own pages
            LOG_INFO(Lib_Pad, "jstars autostart: cover down after {} drawn frames", cover_draws_);
        }
        return false;
    }
    if (!cover_up_) {
        cover_up_ = true;
        HubPainter::Reset();
        cover_draws_ = cover_draws_logged_ = 0;
        cover_logged_at_ = -1.0;
    }
    ++cover_draws_;
    auto& io = ImGui::GetIO();
    ImDrawList* bg = ImGui::GetForegroundDrawList();
    bg->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(0, 0, 0, 255));
    HubPainter::NetplayView v;
    v.screen = HubPainter::NetplayView::Screen::Connecting;
    v.detail = cv.title + "  " + cv.detail;
    v.step = cv.step;
    v.steps = cv.steps;
    const int m = cv.elapsed_s / 60, s = cv.elapsed_s % 60;
    v.message = cv.message + "  -  " + std::to_string(m) + ":" + (s < 10 ? "0" : "") + std::to_string(s);
    if (const int ping = HubPainter::CurrentPing(); ping >= 0) {
        v.message += "  -  " + Online::Ping::Text(ping); // the link is up: its measured ping
    }
    Art::Load();
    if (HubPainter::Ready()) {
        HubPainter::SetNetplay(v);
        HubPainter::PaintNetplay(ImGui::GetTime());
        LogCover(cv, true, ImGui::GetTime());
        return true;
    }
    // No art folder: plain text, centred.
    const std::string lines[] = {cv.title, cv.detail + " (" + std::to_string(cv.step) + "/" +
                                               std::to_string(cv.steps) + ")",
                                 v.message};
    float y = io.DisplaySize.y * 0.42f;
    for (const auto& line : lines) {
        const ImVec2 sz = ImGui::CalcTextSize(line.c_str());
        bg->AddText(ImVec2((io.DisplaySize.x - sz.x) * 0.5f, y), IM_COL32(255, 255, 255, 255), line.c_str());
        y += sz.y + 10.0f;
    }
    LogCover(cv, false, ImGui::GetTime());
    return true;
}

// The hub closed, the game's main menu up and taking input: one line says how to open the online lobby (always: online
// is always on and lives only in the game, owner 2026-12-04). Never in a linked match's game (its autostart owns the menus).
void HubLayer::PaintMenuHint() {
    // With the Online Battle entry on, the game's own Online Battle item is the way in, as in any game: no hotkey hint.
    if (Bridge::MenuEntryEnabled() || Net::AutostartGlue::Enabled() || HubPainter::StatusVisible()) {
        return;
    }
    const double now = ImGui::GetTime();
    if (menu_checked_at_ < 0.0 || now - menu_checked_at_ >= 0.5) {
        menu_checked_at_ = now;
        const auto v = Net::AutostartGlue::ScreenValue("menu");
        on_menu_ = v.has_value() && *v >= 1.0;
    }
    if (!on_menu_) {
        return;
    }
    static const std::string kHint = "Online lobby: hold the touchpad / View button (or press F2)";
    Art::Load();
    if (HubPainter::Ready()) {
        HubPainter::PaintHint(kHint, now);
        return;
    }
    auto& io = ImGui::GetIO();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const ImVec2 sz = ImGui::CalcTextSize(kHint.c_str());
    const ImVec2 at(io.DisplaySize.x - sz.x - 24.0f, io.DisplaySize.y - sz.y - 24.0f);
    dl->AddRectFilled(ImVec2(at.x - 10.0f, at.y - 6.0f), ImVec2(at.x + sz.x + 10.0f, at.y + sz.y + 6.0f),
                      IM_COL32(0, 0, 0, 190), 4.0f);
    dl->AddText(at, IM_COL32(255, 255, 255, 255), kHint.c_str());
}

void HubLayer::LogCover(const Net::AutostartGlue::Cover& cv, bool art, double now) {
    if (cover_logged_at_ >= 0.0 && now - cover_logged_at_ < 1.0) {
        return;
    }
    LOG_INFO(Lib_Pad,
             "jstars autostart: cover up ({}): {} frames drawn ({} in the last second), step {}/{} \"{}\", "
             "\"{}\", link \"{}\", {} s",
             art ? "game art" : "plain text", cover_draws_, cover_draws_ - cover_draws_logged_, cv.step, cv.steps,
             cv.detail, cv.title, cv.message, cv.elapsed_s);
    cover_draws_logged_ = cover_draws_;
    cover_logged_at_ = now;
}

void HubLayer::Draw() {
    if (PaintCover()) {
        return;
    }
    const bool open = Bridge::IsOpen();
    if (open != was_open_) {
        was_open_ = open;
        recent_.clear();
        if (open) {
            HubPainter::Reset();
            HubController::OpenLobbyRematch(); // only after a return relaunch that asked for it
        } else {
            LobbyController::Shutdown(); // the hub closed: leave the room / give the search back
        }
    }
    if (!open) {
        PaintMenuHint();
        PaintTrainingPanel(); // Training readout (Enhanced + JSTARS_TRAINING=1 only)
        // the ping readout (every online match, both PCs; the netplay glue sets it only while the link runs)
        if (HubPainter::CurrentPing() >= 0) {
            Art::Load();
            if (HubPainter::Ready()) {
                HubPainter::PaintPing(ImGui::GetTime());
            } else {
                PaintPlainPing();
            }
        }
        // the in-match status line (tester builds), in the game's own art
        if (HubPainter::StatusVisible()) {
            Art::Load();
            if (HubPainter::Ready()) {
                HubPainter::PaintStatus(ImGui::GetTime());
            } else {
                PaintPlainStatus(); // the art folder is not built: the line must still be seen
            }
        }
        return;
    }
    for (const auto input : Bridge::TakeInputs()) {
        LOG_INFO(Lib_Pad, "jstars hub: input {}", Bridge::InputName(input));
        recent_.push_back(Bridge::InputName(input));
        if (recent_.size() > 8) {
            recent_.pop_front();
        }
        if (LobbyController::Active()) {
            LobbyController::Feed(input); // the lobby's screens own the pad until the flow closes
        } else if (HubController::Feed(input)) {
            Bridge::RequestClose();
        }
    }
    HubController::Poll();
    LobbyController::AutopilotTick(); // TEST ONLY: nothing unless JSTARS_LOBBY_AUTOPILOT is set
    LobbyController::Poll();

    namespace H = Online::Hub;
    const H::View v = HubController::View();

    // The pages in the game's own art and font, once the art folder is prepared
    // (jsassets.py hub-art). Pieces whose art is missing draw nothing.
    Art::Load();
    if (LobbyController::Paint(ImGui::GetTime())) {
        return;
    }
    if (HubPainter::Ready()) {
        if (HubPainter::NetplayActive()) {
            HubPainter::PaintNetplay(ImGui::GetTime());
        } else {
            HubPainter::Paint(v, ImGui::GetTime());
        }
        return;
    }

    // Development view (no art manifest yet): shows the page model as text.
    auto& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f),
                            ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowBgAlpha(0.9f);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav |
                                   ImGuiWindowFlags_AlwaysAutoResize;
    if (ImGui::Begin("##jstars_hub", nullptr, flags)) {
        ImGui::Text("%s%s", H::text(v.title), v.busy ? "  (please wait)" : "");
        std::string tabs;
        for (const auto& t : v.tabs) {
            tabs += t.active ? std::string("[") + H::text(t.label) + "] "
                             : std::string(H::text(t.label)) + " ";
        }
        for (const auto& t : v.sub_tabs) {
            tabs += t.active ? std::string("<") + H::text(t.label) + "> "
                             : std::string(H::text(t.label)) + " ";
        }
        if (!tabs.empty()) {
            ImGui::TextUnformatted(tabs.c_str());
        }
        ImGui::Separator();
        if (v.body != H::Text::None) {
            ImGui::TextWrapped("%s", H::text(v.body));
        }
        for (const auto& it : v.items) {
            ImGui::Text("%s %s%s%s%s", it.focused ? ">" : " ", H::text(it.label),
                        it.value.empty() ? "" : ": ", it.value.c_str(),
                        it.soon ? " (soon)" : (it.enabled ? "" : " (off)"));
        }
        if (v.message != H::Text::None) {
            ImGui::TextUnformatted(H::text(v.message));
        }
        if (v.dialog.kind != H::Dialog::None) {
            ImGui::Separator();
            ImGui::Text("%s", H::text(v.dialog.title));
            ImGui::TextWrapped("%s %s", H::text(v.dialog.body), v.dialog.detail.c_str());
            for (const auto& b : v.dialog.buttons) {
                ImGui::Text("%s %s", b.focused ? ">" : " ", H::text(b.label));
            }
        }
        if (v.keyboard.open) {
            ImGui::Separator();
            ImGui::Text("%s: %s_ (%d/%d)", H::text(v.keyboard.title), v.keyboard.text.c_str(),
                        v.keyboard.length, v.keyboard.max);
            for (const auto& row : v.keyboard.rows) {
                std::string line;
                for (const auto& k : row) {
                    const std::string g = k.kind == H::KeyKind::Char ? k.glyph : H::text(k.label);
                    line += k.focused ? "[" + g + "]" : " " + g + " ";
                }
                ImGui::TextUnformatted(line.c_str());
            }
        }
        if (v.help && v.help_text != H::Text::None) {
            ImGui::Separator();
            ImGui::TextWrapped("%s", H::text(v.help_text));
        }
        ImGui::Separator();
        ImGui::TextDisabled("Inputs: ");
        for (const auto& s : recent_) {
            ImGui::SameLine();
            ImGui::TextDisabled("%s", s.c_str());
        }
    }
    ImGui::End();
}

} // namespace

void Register() {
    // Netplay also needs the layer (status and end line), with or without the hub.
    // (The variable only: GameLink::Enabled() would parse the netplay options here, on the render thread.)
    const char* np = std::getenv("JSTARS_NETPLAY");
    // Training's readout panel (JSTARS_TRAINING=1; the glue itself decides Enhanced / offline, the panel stays empty
    // otherwise).
    const char* tr = std::getenv("JSTARS_TRAINING");
    const bool training = tr != nullptr && tr[0] == '1';
    if (Bridge::Enabled() || training || Net::Profile::NetplayRole(np) ||
        (np != nullptr && std::string_view(np) == "replay")) {
        ImGui::Layer::AddLayer(&g_layer);
    }
}

} // namespace JStars::Overlay::Hub
