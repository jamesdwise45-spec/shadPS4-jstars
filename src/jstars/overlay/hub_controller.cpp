// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <chrono>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <thread>

#include <SDL3/SDL_keyboard.h>
#include <nlohmann/json.hpp>

#include "common/logging/log.h"
#include "common/path_util.h"
#include "jstars/launcher/firewall.h"
#include "jstars/net/glue/match_glue.h"
#include "jstars/overlay/hub_controller.h"
#include "jstars/overlay/lobby_controller.h"
#include "jstars/profile/profile_store.h"


namespace JStars::Overlay::HubController {

namespace {

namespace Hub = Online::Hub;
namespace fs = std::filesystem;

constexpr const char* kSavedFile = "online.json";
constexpr int kSavedVersion = 1;
// The firewall prompts already shown for this exe path (BRANCH_REVIEW 1): {"path": NormalPath, "asks": n}. Another path
// (a new build in a new folder) starts again at 0.
constexpr const char* kFirewallAskedFile = "firewall_asked.json";

// Windows Firewall (launcher/firewall.h): the status read when the hub first opens, and the elevated helper after Allow.
// Both run on detached threads holding only shared copies; Poll() picks the answers up on the render thread.
struct FwCheck {
    std::mutex m;
    bool done = false, due = false, blocked = false;
    int asked = 0; // prompts shown for this path before (kFirewallAskedFile)
};
struct FwAdd {
    std::mutex m;
    bool done = false, ok = false;
};

struct State {
    bool ready = false;
    std::unique_ptr<Profile::Store> store;
    std::unique_ptr<Hub::Model> model;
    Saved saved;
    std::shared_ptr<FwCheck> fw_check;
    std::shared_ptr<FwAdd> fw_add;
};

State& Get() {
    static State s;
    return s;
}

std::vector<Hub::ProfileEntry> ProfileList(Profile::Store& store) {
    std::vector<Hub::ProfileEntry> out;
    for (const auto& e : store.List()) {
        if (e.Usable()) {
            out.push_back({e.profile.id, e.profile.name});
        }
    }
    return out;
}

Hub::NameCheck ToNameCheck(Profile::NameError e) {
    switch (e) {
    case Profile::NameError::None:
        return Hub::NameCheck::Ok;
    case Profile::NameError::Empty:
        return Hub::NameCheck::Empty;
    case Profile::NameError::TooLong:
        return Hub::NameCheck::TooLong;
    case Profile::NameError::BadChar:
        return Hub::NameCheck::BadChar;
    case Profile::NameError::Duplicate:
        return Hub::NameCheck::Taken;
    }
    return Hub::NameCheck::BadChar;
}

// Keyboard players: the input config maps Enter to the pad's OPTIONS (the game's own menus need it), so on these pages
// Enter would open the help card instead of choosing. While the Enter key itself is down, an OPTIONS press means
// "choose" (Cross); a pad's OPTIONS button still opens the help card, and Enter still closes it / types on the
// on-screen keyboard as before.
bool EnterKeyDown() {
    const bool* keys = SDL_GetKeyboardState(nullptr);
    return keys != nullptr && (keys[SDL_SCANCODE_RETURN] || keys[SDL_SCANCODE_KP_ENTER]);
}

std::optional<Hub::Input> ToHub(Bridge::Input in) {
    switch (in) {
    case Bridge::Input::Up:
        return Hub::Input::Up;
    case Bridge::Input::Down:
        return Hub::Input::Down;
    case Bridge::Input::Left:
        return Hub::Input::Left;
    case Bridge::Input::Right:
        return Hub::Input::Right;
    case Bridge::Input::Cross:
        return Hub::Input::Cross;
    case Bridge::Input::Circle:
        return Hub::Input::Circle;
    case Bridge::Input::Square:
        return Hub::Input::Square;
    case Bridge::Input::Triangle:
        return Hub::Input::Triangle;
    case Bridge::Input::L1:
        return Hub::Input::L1;
    case Bridge::Input::R1:
        return Hub::Input::R1;
    case Bridge::Input::Options:
        return Hub::Input::Options;
    default:
        return std::nullopt;
    }
}

const char* RelayName(Hub::Relay r) {
    switch (r) {
    case Hub::Relay::Always:
        return "always";
    case Hub::Relay::Off:
        return "off";
    default:
        return "auto";
    }
}

Hub::Relay RelayFrom(const std::string& s) {
    if (s == "always") {
        return Hub::Relay::Always;
    }
    if (s == "off") {
        return Hub::Relay::Off;
    }
    return Hub::Relay::Auto;
}

// The lobby's player: the profile bound to controller 1 (its name), else "Player".
LobbyController::Player LobbyPlayer() {
    auto& s = Get();
    LobbyController::Player player;
    const auto bindings = s.store->Bindings();
    for (const auto& p : ProfileList(*s.store)) {
        if (!bindings[0].empty() && p.id == bindings[0]) {
            player.name = p.name;
        }
    }
    return player;
}

void Handle(const Hub::Action& a) {
    auto& s = Get();
    switch (a.kind) {
    case Hub::ActionKind::None:
    case Hub::ActionKind::Close:
        break;
    case Hub::ActionKind::AllowFirewall: {
        // always allow, minimal setup (owner 2026-12-04): no question of ours; Windows' own UAC prompt from this process
        // is the only one, never silent. Only the J-Stars allow rule is added or replaced, block rules are never touched
        // (Firewall::RuleScript). A lobby entry behind it opens now, beside the prompt.
        LOG_INFO(Lib_Pad, "jstars hub: firewall: rule due, the helper starts (the Windows prompt follows)");
        if (s.fw_add) {
            break; // one helper at a time (the model already keeps to this)
        }
        auto add = std::make_shared<FwAdd>();
        s.fw_add = add;
        {
            // kept before the prompt shows, so a game that ends meanwhile still counts it
            const nlohmann::json j = {{"path", Launcher::Firewall::Utf8(Launcher::Firewall::NormalPath(
                                                   Launcher::Firewall::SelfExe()))},
                                      {"asks", s.model->firewall_asks()}};
            std::error_code ec;
            fs::create_directories(Root(), ec);
            Profile::WriteFileAtomic(Root() / kFirewallAskedFile, j.dump() + "\n");
        }
        if (a.lobby >= 0) {
            LobbyController::Open(a.lobby, LobbyPlayer());
        }
        const auto exe8 = Launcher::Firewall::SelfExe().u8string();
        const std::string exe(exe8.begin(), exe8.end());
        std::thread([add, exe] {
            const bool ok = Launcher::Firewall::AddRule(exe);
            std::scoped_lock lock{add->m};
            add->ok = ok;
            add->done = true;
        }).detach();
        break;
    }
    case Hub::ActionKind::SaveSettings: {
        Saved next = s.saved;
        next.settings = a.settings;
        if (WriteSaved(Root() / kSavedFile, next)) {
            s.saved = next;
            s.model->save_result(true);
        } else {
            s.model->save_result(false, "The settings file could not be written.");
        }
        break;
    }
    case Hub::ActionKind::OpenLobby: {
        LOG_INFO(Lib_Pad, "jstars hub: lobby entry {}", a.lobby);
        LobbyController::Open(a.lobby, LobbyPlayer());
        break;
    }
    case Hub::ActionKind::OpenGameRankMatch:
        LOG_INFO(Lib_Pad, "jstars hub: Rank Match requested (not connected yet)");
        break;
    case Hub::ActionKind::CreateProfile: {
        const auto out = s.store->Create(a.name);
        if (out) {
            s.model->set_profiles(ProfileList(*s.store));
        }
        LOG_INFO(Lib_Pad, "jstars hub: create profile: {}", Profile::ToString(out.status));
        s.model->profile_result(static_cast<bool>(out));
        break;
    }
    case Hub::ActionKind::SelectProfile: {
        const auto out = s.store->Bind(a.pad, a.profile_id);
        const auto bindings = s.store->Bindings();
        for (int pad = 1; pad <= Hub::kPads; ++pad) {
            s.model->set_binding(pad, bindings[pad - 1]);
        }
        LOG_INFO(Lib_Pad, "jstars hub: controller {} -> {} ({})", a.pad,
                 a.profile_id.empty() ? "Guest" : a.profile_id, Profile::ToString(out.status));
        break;
    }
    }
}

} // namespace

fs::path Root() {
    return Common::FS::GetUserPath(Common::FS::PathType::UserDir) / "jstars";
}

Saved LoadSaved(const fs::path& file) {
    Saved out;
    std::ifstream in(file);
    if (!in) {
        return out;
    }
    try {
        const auto j = nlohmann::json::parse(in);
        if (j.value("version", 0) > kSavedVersion) {
            return out; // newer build's file: read nothing, write nothing over it until saved
        }
        auto& st = out.settings;
        st.server = j.value("server", std::string{});
        st.relay = RelayFrom(j.value("relay", std::string{"auto"}));
        st.udp_port = std::clamp(j.value("udp_port", 0), 0, 65535);
        st.upnp = j.value("upnp", false);
        st.input_delay =
            std::clamp(j.value("input_delay", Hub::kInputDelayDefault), 0, Hub::kInputDelayMax);
        st.default_profile = j.value("default_profile", std::string{});
    } catch (const std::exception& e) {
        LOG_WARNING(Lib_Pad, "jstars hub: {} unreadable ({}); using defaults", file.string(),
                    e.what());
        return Saved{};
    }
    return out;
}

bool WriteSaved(const fs::path& file, const Saved& saved) {
    const auto& st = saved.settings;
    const nlohmann::json j = {
        {"version", kSavedVersion},
        {"server", st.server},      {"relay", RelayName(st.relay)},
        {"udp_port", st.udp_port},  {"upnp", st.upnp},
        {"input_delay", st.input_delay}, {"default_profile", st.default_profile},
    };
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    return Profile::WriteFileAtomic(file, j.dump(2) + "\n");
}

void Init() {
    auto& s = Get();
    if (s.ready) {
        return;
    }
    s.ready = true;
    s.store = std::make_unique<Profile::Store>(Root());
    s.saved = LoadSaved(Root() / kSavedFile);

    Hub::Config c; // online is always on (owner 2026-12-04): the hub opens straight into the lobby home
    c.saved = s.saved.settings;
    c.profiles = ProfileList(*s.store);
    c.bindings = s.store->Bindings();
    c.pads_connected = 1;
    c.build = JStars::Net::Glue::BuildLabel(); // the launcher's build id (BUILD.json, tb1-xxxxxxx)
    c.hooks.check_name = [](const std::string& name) {
        return ToNameCheck(Get().store->CheckName(name));
    };
    c.hooks.name_char_ok = [](const std::string& ch) {
        std::u32string cps;
        return Profile::DecodeUtf8(ch, cps) && cps.size() == 1 &&
               (cps[0] == U' ' || Profile::IsNameChar(cps[0]));
    };
    c.hooks.name_max = Profile::kNameMaxChars;
    c.lobby_enhanced = LobbyController::Enhanced();
    c.lobby_server = LobbyController::ServerSet();
    c.server_status = c.lobby_server ? "Set by this build" : "Not set in this build";
    c.prerelease = true; // UX review A7: only Play and About until the other tabs do something
    c.lobby_quick_in_base = LobbyController::QuickInBase();
    c.lobby_launcher = LobbyController::Launcher();
    s.model = std::make_unique<Hub::Model>(std::move(c));
    LOG_INFO(Lib_Pad, "jstars hub: {} profiles", ProfileList(*s.store).size());
    // the firewall question's status: read once, on its own thread (COM walks every rule; netsh); local only, nothing
    // is sent anywhere. When due, the helper starts at once (Hub::Model::set_firewall).
    auto check = std::make_shared<FwCheck>();
    s.fw_check = check;
    std::thread([check] {
        namespace FW = Launcher::Firewall;
        const FW::Status st = FW::QueryWithin(FW::SelfExe(), 20000);
        int asked = 0;
        try {
            std::ifstream in(Root() / kFirewallAskedFile);
            if (in) {
                const auto j = nlohmann::json::parse(in);
                if (j.value("path", std::string{}) == FW::Utf8(FW::NormalPath(FW::SelfExe()))) {
                    asked = std::clamp(j.value("asks", 0), 0, 99);
                }
            }
        } catch (const std::exception&) {
            asked = 0;
        }
        // a rule must name this exe's own path (Query matches it): a new build in a new folder is due again (A11);
        // only when the query could not run, the rule's name stands in
        const bool rule = st.known ? st.rule : FW::RuleExists(FW::SelfExe());
        std::scoped_lock lock{check->m};
        check->blocked = st.known && st.enabled && st.blocked;
        // due: no rule names this exe yet and Windows would stop the traffic
        check->due = !rule && !check->blocked && !(st.known && !st.enabled);
        check->asked = asked;
        check->done = true;
    }).detach();
}

bool Feed(Bridge::Input input) {
    Init();
    auto in = ToHub(input);
    if (!in) {
        return false;
    }
    if (*in == Hub::Input::Options && EnterKeyDown()) {
        const Hub::View v = Get().model->view();
        if (!v.help && !v.keyboard.open) {
            in = Hub::Input::Cross; // Enter chooses the focused item
        }
    }
    const auto action = Get().model->input(*in);
    Handle(action);
    return action.kind == Hub::ActionKind::Close;
}

void Poll() {
    auto& s = Get();
    if (s.fw_check) {
        bool done = false, due = false, blocked = false;
        int asked = 0;
        {
            std::scoped_lock lock{s.fw_check->m};
            done = s.fw_check->done, due = s.fw_check->due, blocked = s.fw_check->blocked, asked = s.fw_check->asked;
        }
        if (done) {
            s.fw_check.reset();
            // a return relaunch (the hub opened by itself after a match): never a prompt on open (BRANCH_REVIEW 1)
            const char* ret = std::getenv("JSTARS_LOBBY_OPEN");
            const bool auto_ok = ret == nullptr || ret[0] != '1';
            LOG_INFO(Lib_Pad, "jstars hub: firewall: rule {}{}, asked {} time(s) before{}", due ? "due" : "not due",
                     blocked ? " (a block rule names the game)" : "", asked, auto_ok ? "" : ", return relaunch");
            Handle(s.model->set_firewall(due, blocked, asked, auto_ok));
        }
    }
    if (s.fw_add) {
        bool done = false, ok = false;
        {
            std::scoped_lock lock{s.fw_add->m};
            done = s.fw_add->done, ok = s.fw_add->ok;
        }
        if (done) {
            s.fw_add.reset();
            LOG_INFO(Lib_Pad, "jstars hub: firewall rule {}", ok ? "added" : "not added (no at the prompt, or failed)");
            s.model->firewall_result(ok);
        }
    }
}

void OpenLobbyRematch() {
    Init();
    LobbyController::OpenRematch(LobbyPlayer());
}

Online::Hub::View View() {
    Init();
    return Get().model->view();
}

} // namespace JStars::Overlay::HubController
