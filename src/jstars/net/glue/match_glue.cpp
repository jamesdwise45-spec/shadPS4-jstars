// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "jstars/net/glue/match_glue.h"

#include <atomic>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <thread>
#include <vector>

#include <SDL3/SDL.h>

#include "common/logging/log.h"
#include "common/path_util.h"
#include "common/scm_rev.h"
#include "common/singleton.h"
#include "core/emulator_settings.h"
#include "core/linker.h"
#include "core/user_settings.h"
#include "jstars/ghost/sha256.h"
#include "jstars/net/netplay_profile.h"
#include "jstars/overlay/hub_painter.h"

namespace JStars::Net::Glue {

namespace fs = std::filesystem;

bool EbootSha256(std::array<u8, 32>& out) {
    auto* linker = Common::Singleton<Core::Linker>::Instance();
    fs::path file;
    for (s32 i = 0;; ++i) {
        Core::Module* m = linker->GetModule(i);
        if (m == nullptr) {
            break;
        }
        if (m->file.filename().string() == "eboot.bin") {
            file = m->file;
            break;
        }
    }
    if (file.empty()) {
        return false;
    }
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        return false;
    }
    JStars::Sha256 h;
    std::vector<char> buf(1 << 20);
    while (in) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const auto got = in.gcount();
        if (got > 0) {
            h.update(reinterpret_cast<const u8*>(buf.data()), static_cast<size_t>(got));
        }
    }
    out = h.finish();
    return true;
}

// BUILD.json next to the exe (not the working directory: a shortcut with another "Start in" must not change the label).
std::string BuildLabel() {
    const char* base = SDL_GetBasePath(); // the exe's folder, UTF-8, owned by SDL
    return Profile::BuildLabelInDir(base != nullptr ? std::string(base) : std::string(), Common::g_scm_rev);
}

std::string UserDir() {
    const auto u8 = Common::FS::GetUserPath(Common::FS::PathType::UserDir).u8string();
    return std::string(u8.begin(), u8.end());
}

std::string HomeDir() {
    const auto u8 = EmulatorSettings.GetHomeDir().u8string();
    return std::string(u8.begin(), u8.end());
}

int LoggedInUsers() {
    int n = 0;
    for (const User* u : UserManagement.GetLoggedInUsers()) {
        n += u != nullptr && u->logged_in ? 1 : 0;
    }
    return n;
}

std::string LocalStamp() {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char b[32];
    std::strftime(b, sizeof b, "%Y%m%d-%H%M%S", &tm);
    return b;
}

void ShowLinkStatus(int ping_ms, int delay_frames, bool interrupted) {
    Overlay::HubPainter::StatusLine st;
    st.show = true;
    st.ping_ms = ping_ms;
    st.delay_frames = delay_frames;
    st.quality = interrupted ? 0 : ping_ms < 0 ? 3 : ping_ms < 40 ? 5 : ping_ms < 70 ? 4 : ping_ms < 110 ? 3 : ping_ms < 160 ? 2 : 1;
    st.sync = interrupted ? "Connection interrupted" : "In sync";
    st.warn = interrupted;
    Overlay::HubPainter::SetStatus(st);
}

void ShowPing(int ms) {
    Overlay::HubPainter::SetPing(ms);
}

void ShowEnd(const std::string& text, bool warn) {
    Overlay::HubPainter::SetPing(-1); // the match is over: no ping under the end line
    Overlay::HubPainter::StatusLine st;
    st.show = true;
    st.quality = 0;
    st.sync = text;
    st.warn = warn;
    Overlay::HubPainter::SetStatus(st);
}

void CloseGameAfter(int seconds) {
    static std::atomic<bool> once{false};
    if (seconds <= 0 || once.exchange(true)) {
        return;
    }
    LOG_INFO(Lib_Pad, "jstars netplay: the game closes in {} s (the match is over)", seconds);
    std::thread([seconds] {
        std::this_thread::sleep_for(std::chrono::seconds(seconds));
        LOG_INFO(Lib_Pad, "jstars netplay: closing the game after the match");
        SDL_Event event;
        SDL_memset(&event, 0, sizeof(event));
        event.type = SDL_EVENT_QUIT;
        SDL_PushEvent(&event);
    }).detach();
}

} // namespace JStars::Net::Glue
