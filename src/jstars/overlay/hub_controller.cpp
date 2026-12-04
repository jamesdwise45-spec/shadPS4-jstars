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

#include <nlohmann/json.hpp>

#include "common/logging/log.h"
#include "common/path_util.h"
#include "common/scm_rev.h"
#include "jstars/overlay/hub_controller.h"
#include "jstars/overlay/lobby_controller.h"
#include "jstars/profile/profile_store.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace JStars::Overlay::HubController {

namespace {

namespace Hub = Online::Hub;
namespace fs = std::filesystem;

constexpr const char* kSavedFile = "online.json";
constexpr int kSavedVersion = 1;
constexpr int kConnectTimeoutMs = 3000;

// The reachability check's answer, written by its thread and read by Poll().
struct Reach {
    std::mutex m;
    std::optional<std::string> error; // set when done; empty string = reachable
};

struct State {
    bool ready = false;
    std::unique_ptr<Profile::Store> store;
    std::unique_ptr<Hub::Model> model;
    Saved saved;
    std::shared_ptr<Reach> reach;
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

// Tries a TCP connection to "host:port" within the timeout. Empty string on success.
std::string TryConnect(const std::string& server) {
    const auto colon = server.rfind(':');
    if (colon == std::string::npos || colon == 0) {
        return "No server is set.";
    }
    const std::string host = server.substr(0, colon), port = server.substr(colon + 1);
#ifdef _WIN32
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        return "Networking is not available.";
    }
#endif
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    std::string error = "The server's address could not be found.";
    if (getaddrinfo(host.c_str(), port.c_str(), &hints, &res) == 0) {
        error = "The server did not answer.";
        for (addrinfo* a = res; a != nullptr; a = a->ai_next) {
#ifdef _WIN32
            SOCKET s = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
            if (s == INVALID_SOCKET) {
                continue;
            }
            u_long nb = 1;
            ioctlsocket(s, FIONBIO, &nb);
            connect(s, a->ai_addr, static_cast<int>(a->ai_addrlen));
            fd_set wr, ex;
            FD_ZERO(&wr);
            FD_ZERO(&ex);
            FD_SET(s, &wr);
            FD_SET(s, &ex);
            timeval tv{kConnectTimeoutMs / 1000, (kConnectTimeoutMs % 1000) * 1000};
            const bool ok = select(0, nullptr, &wr, &ex, &tv) > 0 && FD_ISSET(s, &wr);
            closesocket(s);
#else
            int s = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
            if (s < 0) {
                continue;
            }
            fcntl(s, F_SETFL, fcntl(s, F_GETFL) | O_NONBLOCK);
            connect(s, a->ai_addr, a->ai_addrlen);
            pollfd p{s, POLLOUT, 0};
            int soerr = 1;
            socklen_t len = sizeof(soerr);
            const bool ok = poll(&p, 1, kConnectTimeoutMs) > 0 &&
                            getsockopt(s, SOL_SOCKET, SO_ERROR, &soerr, &len) == 0 && soerr == 0;
            close(s);
#endif
            if (ok) {
                error.clear();
                break;
            }
        }
        freeaddrinfo(res);
    }
#ifdef _WIN32
    WSACleanup();
#endif
    return error;
}

void StartReachCheck(const std::string& server) {
    auto& s = Get();
    auto reach = std::make_shared<Reach>();
    s.reach = reach;
    std::thread([reach, server] {
        std::string error = TryConnect(server);
        std::scoped_lock lock{reach->m};
        reach->error = std::move(error);
    }).detach();
}

void Persist() {
    auto& s = Get();
    if (!WriteSaved(Root() / kSavedFile, s.saved)) {
        LOG_ERROR(Lib_Pad, "jstars hub: could not write {}", (Root() / kSavedFile).string());
    }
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
    case Hub::ActionKind::EnableOnline:
        if (a.settings.server.empty()) {
            // the lobby service (no hub server of its own): the player's Yes turns online on. online.json is the one
            // online switch (owner 2026-12-04: online lives only in the game); the launcher reads it before every
            // start and hand-off (it asks the firewall question there, before a linked match, when one is due).
            s.saved.online = true;
            Persist();
            s.model->set_online(true);
            LOG_INFO(Lib_Pad, "jstars hub: online on (lobby service)");
            break;
        }
        LOG_INFO(Lib_Pad, "jstars hub: checking server {}", a.settings.server);
        StartReachCheck(a.settings.server);
        break;
    case Hub::ActionKind::DisableOnline:
        LobbyController::Shutdown(); // leave a room / give a search back first
        s.saved.online = false;
        Persist();
        s.model->set_online(false);
        LOG_INFO(Lib_Pad, "jstars hub: online off");
        break;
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
        out.online = j.value("online", false);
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
        {"version", kSavedVersion}, {"online", saved.online},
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

    Hub::Config c;
    c.online = s.saved.online;
    c.saved = s.saved.settings;
    c.profiles = ProfileList(*s.store);
    c.bindings = s.store->Bindings();
    c.pads_connected = 1;
    c.build = std::string(Common::g_scm_branch) + " " + Common::g_scm_desc;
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
    c.lobby_quick_in_base = LobbyController::QuickInBase();
    c.lobby_launcher = LobbyController::Launcher();
    s.model = std::make_unique<Hub::Model>(std::move(c));
    LOG_INFO(Lib_Pad, "jstars hub: {} profiles, online {}", ProfileList(*s.store).size(),
             s.saved.online ? "on" : "off");
}

bool Feed(Bridge::Input input) {
    Init();
    const auto in = ToHub(input);
    if (!in) {
        return false;
    }
    const auto action = Get().model->input(*in);
    Handle(action);
    return action.kind == Hub::ActionKind::Close;
}

void Poll() {
    auto& s = Get();
    if (!s.reach) {
        return;
    }
    std::optional<std::string> error;
    {
        std::scoped_lock lock{s.reach->m};
        error = s.reach->error;
    }
    if (!error) {
        return;
    }
    s.reach.reset();
    if (error->empty()) {
        s.saved.online = true;
        Persist();
        s.model->set_online(true);
        LOG_INFO(Lib_Pad, "jstars hub: online on");
    } else {
        s.model->server_unreachable(*error);
        LOG_INFO(Lib_Pad, "jstars hub: server unreachable: {}", *error);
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
