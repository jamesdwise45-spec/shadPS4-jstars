// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdlib>
#include <deque>
#include <string>

#include <imgui.h>

#include "common/logging/log.h"
#include "imgui/imgui_layer.h"
#include "jstars/net/netplay_profile.h"
#include "jstars/overlay/hub_art.h"
#include "jstars/overlay/hub_bridge.h"
#include "jstars/overlay/hub_controller.h"
#include "jstars/overlay/hub_layer.h"
#include "jstars/overlay/hub_painter.h"
#include "jstars/overlay/lobby_controller.h"

namespace JStars::Overlay::Hub {

namespace {

class HubLayer final : public ImGui::Layer {
public:
    void Draw() override;
    bool ShouldKeepDrawing() override {
        return Bridge::IsOpen() || HubPainter::StatusVisible();
    }

private:
    std::deque<std::string> recent_;
    bool was_open_ = false;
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
    auto& io = ImGui::GetIO();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const ImVec2 sz = ImGui::CalcTextSize(text.c_str());
    const ImVec2 at(io.DisplaySize.x - sz.x - 24.0f, 16.0f);
    dl->AddRectFilled(ImVec2(at.x - 10.0f, at.y - 6.0f), ImVec2(at.x + sz.x + 10.0f, at.y + sz.y + 6.0f),
                      IM_COL32(0, 0, 0, 190), 4.0f);
    dl->AddText(at, st.warn ? IM_COL32(255, 200, 60, 255) : IM_COL32(255, 255, 255, 255), text.c_str());
}

void HubLayer::Draw() {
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
        ImGui::Text("%s  [%s]%s", H::text(v.title), v.online ? "online" : "offline",
                    v.busy ? "  (please wait)" : "");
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
    if (Bridge::Enabled() || Net::Profile::NetplayRole(std::getenv("JSTARS_NETPLAY"))) {
        ImGui::Layer::AddLayer(&g_layer);
    }
}

} // namespace JStars::Overlay::Hub
