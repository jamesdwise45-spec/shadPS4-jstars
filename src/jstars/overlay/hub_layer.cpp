// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <deque>
#include <string>

#include <imgui.h>

#include "common/logging/log.h"
#include "imgui/imgui_layer.h"
#include "jstars/overlay/hub_art.h"
#include "jstars/overlay/hub_bridge.h"
#include "jstars/overlay/hub_controller.h"
#include "jstars/overlay/hub_layer.h"
#include "jstars/overlay/hub_painter.h"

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

void HubLayer::Draw() {
    const bool open = Bridge::IsOpen();
    if (open != was_open_) {
        was_open_ = open;
        recent_.clear();
        if (open) {
            HubPainter::Reset();
        }
    }
    if (!open) {
        // the in-match status line (tester builds), in the game's own art
        if (HubPainter::StatusVisible()) {
            Art::Load();
            HubPainter::PaintStatus(ImGui::GetTime());
        }
        return;
    }
    for (const auto input : Bridge::TakeInputs()) {
        LOG_INFO(Lib_Pad, "jstars hub: input {}", Bridge::InputName(input));
        recent_.push_back(Bridge::InputName(input));
        if (recent_.size() > 8) {
            recent_.pop_front();
        }
        if (HubController::Feed(input)) {
            Bridge::RequestClose();
        }
    }
    HubController::Poll();

    namespace H = Online::Hub;
    const H::View v = HubController::View();

    // The pages in the game's own art and font, once the art folder is prepared
    // (jsassets.py hub-art). Pieces whose art is missing draw nothing.
    Art::Load();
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
    if (Bridge::Enabled()) {
        ImGui::Layer::AddLayer(&g_layer);
    }
}

} // namespace JStars::Overlay::Hub
