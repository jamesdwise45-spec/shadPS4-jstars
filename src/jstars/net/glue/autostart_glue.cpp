// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "jstars/net/glue/autostart_glue.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

#include <SDL3/SDL_events.h>

#include "common/logging/log.h"
#include "common/singleton.h"
#include "core/libraries/pad/pad.h"
#include "input/controller.h"
#include "jstars/frame_clock.h"
#include "jstars/m0/m0.h"
#include "jstars/net/autostart_core.h"
#include "jstars/net/game_link.h"
#include "jstars/net/glue/match_glue.h"
#include "jstars/net/host_loop.h"
#include "jstars/net/menu_probe.h"
#include "jstars/net/netplay_profile.h"

#include "jstars/online/lobby_autopilot.h"
#include "jstars/online/lobby_handoff.h"

namespace JStars::Net::AutostartGlue {

namespace {

using Clock = std::chrono::steady_clock;
using Libraries::Pad::OrbisPadButtonDataOffset;

constexpr u32 kCircleBit = 0x2000;
constexpr auto kCircleHold = std::chrono::milliseconds(2000);
// The fight timer's elapsed-frame counter (pad_script_core.h kFightSpec): a fight ran since the route ended.
constexpr const char* kFightSpec = "eboot+0x7f1bd0->0xf0->0x10->0x10->0x188->0x80->0x30";

const char* Env(const char* name) {
    const char* v = std::getenv(name);
    return v != nullptr && *v != '\0' ? v : nullptr;
}

struct Probe {
    MenuProbe::Config cfg;
    bool ok = false;
};

const Probe& GetProbe() {
    static const Probe p = [] {
        Probe pr;
        const char* custom = Env("JSTARS_MENU_PROBE");
        std::string err;
        pr.ok = MenuProbe::ParseConfig(custom != nullptr ? custom : MenuProbe::kDefaultConfig, &pr.cfg, &err);
        if (!pr.ok) {
            LOG_ERROR(Lib_Pad, "jstars autostart: menu probe config refused ({}); the probe is off", err);
            pr.cfg = MenuProbe::Config{};
        } else {
            LOG_INFO(Lib_Pad, "jstars autostart: menu probe {} ({})", pr.cfg.Configured() ? "on" : "not mapped",
                     custom != nullptr ? "JSTARS_MENU_PROBE" : "built-in v1.02 map");
        }
        return pr;
    }();
    return p;
}

std::optional<double> ReadValue(const std::string& spec, const std::string& type) {
    double v = 0;
    if (!JStars::M0::ReadWatchValue(spec, type, &v)) {
        return std::nullopt;
    }
    return v;
}

MenuProbe::Reading ReadProbe() {
    return MenuProbe::Read(GetProbe().cfg, ReadValue);
}

struct State {
    bool on = false;
    bool lobby = false;
    Autostart::Role role = Autostart::Role::Host;
    std::unique_ptr<Autostart::Route> route;
    std::string peer;
    int cap_s = 240;
    // game thread
    Autostart::Output last;
    bool route_logged_end = false;
    bool fight_seen = false;
    bool post_match_left = false;
    u64 last_end_check = 0;
    // shared (render / watchdog threads)
    std::atomic<bool> masking{false};
    std::atomic<bool> cover{false};
    std::atomic<int> step{1};
    std::atomic<bool> leaving{false};
    std::atomic<bool> returned{false};
    std::atomic<s64> t0_ms{0};
    // TEST ONLY (online/lobby_autopilot.h): the launcher's lobby autopilot asks the linked host to leave this many
    // seconds after character select, so the match returns to the lobby unattended (0 = never)
    int ap_leave_s = 0;
    s64 ap_charsel_ms = 0;
    bool ap_left = false;
    std::mutex text_mutex;
    std::string detail, notice;
};

State& Get() {
    static State s;
    return s;
}

s64 NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
}

void PushQuitAfter(int seconds) {
    Glue::CloseGameAfter(seconds > 0 ? seconds : 1);
}

// The launcher's session folder only (LOBBY_REVIEW F9: no shared fallback path). "" without the launcher.
std::string HandoffPath() {
    std::filesystem::path dir;
    const char* d = Env(JStars::Online::Lobby::kEnvSessionDir);
    if (d == nullptr || Env(JStars::Online::Lobby::kEnvLaunchId) == nullptr) {
        return {};
    }
    dir = std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(d)));
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const auto u8 = (dir / "lobby_handoff.json").u8string();
    return std::string(u8.begin(), u8.end());
}

// The "return" hand-off (online/lobby_handoff.h): bound to this launch (JSTARS_LAUNCH_ID) and fresh (steady clock).
// rematch: a normal end after a played fight: the lobby offers Rematch with the same player (the session's sid; the
// previous host makes the room, UX review A2).
std::string ReturnText(const std::string& reason, bool rematch) {
    using namespace JStars::Online::Lobby;
    Handoff h;
    h.kind = HandoffKind::Return;
    if (const char* sid = Env(kEnvSid); rematch && sid != nullptr && is_hex(sid, 32)) {
        h.rematch = true;
        h.sid = sid;
        const char* np = Env("JSTARS_NETPLAY");
        h.host = np != nullptr && std::string(np).rfind("host", 0) == 0;
    }
    if (const char* m = Env("JSTARS_MODE")) {
        mode_from(m, &h.mode);
    }
    if (const char* id = Env(kEnvLaunchId)) {
        h.launch_id = id;
    }
    h.made_ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
    h.reason = reason;
    return handoff_json(h);
}

// Once per process: the return hand-off (lobby sessions only), then the game closes itself.
void ReturnToLobby(const std::string& reason, int close_after_s, bool rematch = false) {
    auto& s = Get();
    if (s.returned.exchange(true)) {
        return;
    }
    if (s.lobby && HandoffPath().empty()) {
        LOG_WARNING(Lib_Pad, "jstars autostart: no launcher session folder; no lobby return");
    } else if (s.lobby) {
        const std::string path = HandoffPath();
        const std::string tmp = path + ".tmp";
        bool ok = false;
        {
            std::ofstream f(std::filesystem::path(std::u8string(tmp.begin(), tmp.end())),
                            std::ios::out | std::ios::trunc | std::ios::binary);
            if (f) {
                f << ReturnText(reason, rematch);
                ok = static_cast<bool>(f);
            }
        }
        std::error_code ec;
        if (ok) {
            std::filesystem::rename(std::filesystem::path(std::u8string(tmp.begin(), tmp.end())),
                                    std::filesystem::path(std::u8string(path.begin(), path.end())), ec);
        }
        if (ok && !ec) {
            LOG_INFO(Lib_Pad, "jstars autostart: lobby return written ({}), reason \"{}\"", path, reason);
        } else {
            LOG_ERROR(Lib_Pad, "jstars autostart: cannot write the lobby return {} ({})", path, ec.message());
        }
    }
    PushQuitAfter(close_after_s);
}

void SetText(std::string detail, std::string notice) {
    auto& s = Get();
    std::lock_guard lk(s.text_mutex);
    s.detail = std::move(detail);
    s.notice = std::move(notice);
}

void StopRoute(const char* why) {
    auto& s = Get();
    s.masking = false;
    s.cover = false;
    LOG_INFO(Lib_Pad, "jstars autostart: cover off ({})", why);
}

// Watchdog (own thread): the cap and the Circle hold also work while the game thread waits for the other PC.
void Watchdog() {
    auto& s = Get();
    Clock::time_point circle_since{};
    bool circle = false;
    while (!s.returned.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        if (!s.cover.load()) {
            return; // the route ended (or gave up): nothing left to watch
        }
        const s64 t0 = s.t0_ms.load();
        if (t0 != 0 && NowMs() - t0 > static_cast<s64>(s.cap_s) * 1000) {
            LOG_ERROR(Lib_Pad, "jstars autostart: character select not reached after {} s; giving up", s.cap_s);
            StopRoute("cap");
            JStars::Net::GameLink::Leave();
            ReturnToLobby("The other player could not start the match", 3);
            return;
        }
        auto* pad = (*Common::Singleton<Input::GameControllers>::Instance())[0];
        const bool down = pad != nullptr && (static_cast<u32>(pad->ReadState().buttonsState) & kCircleBit) != 0;
        if (down && !circle) {
            circle_since = Clock::now();
        }
        circle = down;
        if (down && Clock::now() - circle_since >= kCircleHold) {
            LOG_INFO(Lib_Pad, "jstars autostart: Circle held on the cover: leaving");
            s.leaving = true;
            SetText("Leaving...", "");
            JStars::Net::GameLink::Leave();
            StopRoute("left");
            ReturnToLobby("", 2);
            return;
        }
    }
}

void Init(State& s) {
    s.lobby = Env("JSTARS_LOBBY_SESSION") != nullptr && std::string_view(Env("JSTARS_LOBBY_SESSION")) == "1";
    const char* np = std::getenv("JSTARS_NETPLAY");
    if (!Profile::NetplayRole(np)) {
        return;
    }
    Autostart::Target target;
    if (!Autostart::ParseTarget(std::getenv("JSTARS_NETPLAY_AUTOSTART"), &target)) {
        LOG_ERROR(Lib_Pad, "jstars autostart: JSTARS_NETPLAY_AUTOSTART={} not understood (charsel); off",
                  std::getenv("JSTARS_NETPLAY_AUTOSTART"));
    }
    if (target != Autostart::Target::Charsel) {
        return;
    }
    s.on = true;
    s.role = std::string_view(np).rfind("host", 0) == 0 ? Autostart::Role::Host : Autostart::Role::Join;
    if (const char* p = Env("JSTARS_LOBBY_PEER")) {
        s.peer = std::string(p).substr(0, 32);
    }
    if (const char* c = Env("JSTARS_NETPLAY_AUTOSTART_CAP_S")) {
        s.cap_s = std::max(30, std::atoi(c));
    }
    const char* pv = Env("JSTARS_NETPLAY_AUTOSTART_PROBE");
    const bool probe = GetProbe().cfg.Configured() && !(pv != nullptr && pv[0] == '0');
    s.route = std::make_unique<Autostart::Route>(s.role, probe, GetProbe().cfg);
    s.masking = true;
    s.cover = true;
    s.t0_ms = NowMs(); // the cap counts from the first use (boot), not from the first pad read
    if (const char* v = Env(JStars::Online::Lobby::kEnvAutopilotLeaveS); v != nullptr && s.lobby) {
        s.ap_leave_s = std::clamp(std::atoi(v), 1, 600);
        LOG_WARNING(Lib_Pad, "jstars lobby autopilot: TEST ONLY: this linked game leaves {} s after character select",
                    s.ap_leave_s);
    }
    SetText(Autostart::StepText(1), "");
    LOG_INFO(Lib_Pad, "jstars autostart: on ({} route to character select, {}; cover cap {} s{})",
             probe ? "probe" : "timeline", s.role == Autostart::Role::Host ? "host = player 1 navigates"
                                                                           : "joiner = player 2 joins",
             s.cap_s, s.lobby ? ", lobby session" : "");
    std::thread(Watchdog).detach();
}

} // namespace

bool Enabled() {
    static const bool on = [] {
        auto& s = Get();
        Init(s);
        return s.on;
    }();
    return on;
}

bool LobbySession() {
    (void)Enabled();
    return Get().lobby;
}

bool SkipMovie(std::string_view path) {
    if (!Enabled() || path.find("opening_movie") == std::string_view::npos) {
        return false;
    }
    static const bool keep = [] {
        const char* v = std::getenv("JSTARS_NETPLAY_AUTOSTART_MOVIE");
        return v != nullptr && v[0] == '1';
    }();
    if (!keep) {
        LOG_INFO(Lib_Pad, "jstars autostart: opening movie skipped under the cover ({})", path);
    }
    return !keep;
}

bool MaskingLocalPad() {
    return Enabled() && Get().masking.load(std::memory_order_relaxed);
}

void OnPadRead(int pad_index, bool boundary, Libraries::Pad::OrbisPadData* data, int count, u32 raw_buttons) {
    (void)raw_buttons; // the Circle hold reads the controller in the watchdog (also while the link waits)
    if (!Enabled()) {
        return;
    }
    auto& s = Get();
    if (boundary && s.ap_leave_s > 0 && !s.ap_left && s.route->Finished() &&
        s.route->GetPhase() == Autostart::Phase::Done) {
        // TEST ONLY: the lobby autopilot's leave (the other PC sees the player leave and returns too)
        if (s.ap_charsel_ms == 0) {
            s.ap_charsel_ms = NowMs();
        } else if (NowMs() - s.ap_charsel_ms >= static_cast<s64>(s.ap_leave_s) * 1000) {
            s.ap_left = true;
            s.post_match_left = true; // a normal leave: no reason in the lobby
            LOG_INFO(Lib_Pad, "jstars lobby autopilot: leaving the linked match {} s after character select",
                     s.ap_leave_s);
            if (!JStars::Net::GameLink::Leave()) {
                ReturnToLobby("", 2);
            }
        }
    }
    if (boundary) {
        const u64 b = JStars::FrameClock::Frame();
        if (!s.route->Finished() && !s.leaving.load()) {
            Autostart::Observation ob;
            ob.boundary = b;
            ob.flips = JStars::FrameClock::Flips();
            ob.file_reads = JStars::M0::g_file_reads.load(std::memory_order_relaxed);
            ob.reading = ReadProbe();
            s.last = s.route->Step(ob);
            if (!s.last.event.empty()) {
                LOG_INFO(Lib_Pad, "jstars autostart: frame {} [{} step {}] {}", b, Autostart::PhaseName(s.last.phase),
                         s.last.step, s.last.event);
            }
            s.step = s.last.step;
            SetText(Autostart::StepText(s.last.step), "");
            if (s.route->Finished()) {
                s.last.buttons = 0;
                if (s.route->GetPhase() == Autostart::Phase::Failed) {
                    LOG_ERROR(Lib_Pad, "jstars autostart: route gave up ({}); the players take over",
                              s.route->FailReason());
                }
                StopRoute(s.route->GetPhase() == Autostart::Phase::Done ? "character select" : "gave up");
            }
        } else if (s.lobby && !s.post_match_left && s.route->GetPhase() == Autostart::Phase::Done &&
                   b >= s.last_end_check + 30) {
            // After the route: a fight ran, then both games show the main menu again = the post-match menu's
            // "Return to main menu". The session is over; both PCs see it on the same frame and leave.
            s.last_end_check = b;
            if (!s.fight_seen) {
                double t = 0;
                s.fight_seen = JStars::M0::ReadWatchValue(kFightSpec, "u32", &t) && t >= 1;
            } else if (ReadProbe().screen == MenuProbe::Screen::Menu) {
                s.post_match_left = true;
                LOG_INFO(Lib_Pad, "jstars autostart: main menu after the match: the session ends");
                if (!JStars::Net::GameLink::Leave()) {
                    ReturnToLobby("", 2, true); // a normal end: Rematch offered
                }
            }
        }
    }
    if (pad_index != 0 || data == nullptr || count <= 0 || !s.masking.load()) {
        return;
    }
    const u32 add = s.route->Finished() ? 0u : s.last.buttons;
    for (int i = 0; i < count; ++i) {
        auto& d = data[i];
        const u32 keep = static_cast<u32>(d.buttons) & ~0xFFFFu; // touch pad click etc. stay as they are
        d.buttons = static_cast<OrbisPadButtonDataOffset>(keep | add);
        d.leftStick = {128, 128};
        d.rightStick = {128, 128};
        d.analogButtons = {};
        d.touchData.touchNum = 0;
        d.connected = true;
    }
}

Cover GetCover() {
    Cover c;
    if (!Enabled()) {
        return c;
    }
    auto& s = Get();
    c.show = s.cover.load();
    // TEST ONLY (JSTARS_TEST_AUTOSTART_NOCOVER=1): the cover is not drawn, so the menus under it can be screenshot.
    // Everything else is as before (pads masked, the cap, the Circle hold).
    static const bool hidden = [] {
        const char* v = std::getenv("JSTARS_TEST_AUTOSTART_NOCOVER");
        const bool on = v != nullptr && v[0] == '1';
        if (on) {
            LOG_WARNING(Lib_Pad, "jstars autostart: TEST ONLY: the Connecting cover is not drawn (JSTARS_TEST_AUTOSTART_NOCOVER)");
        }
        return on;
    }();
    if (!c.show || hidden) {
        c.show = false;
        return c;
    }
    c.step = s.step.load();
    c.title = s.peer.empty() ? std::string("Connecting...") : "Connecting to " + s.peer + "...";
    {
        std::lock_guard lk(s.text_mutex);
        c.detail = s.detail;
        c.message = s.notice;
    }
    const s64 t0 = s.t0_ms.load();
    c.elapsed_s = t0 == 0 ? 0 : static_cast<int>((NowMs() - t0) / 1000);
    if (c.message.empty()) {
        // The link's own status ("waiting for the other player", ping) is the liveness sign; then the way out.
        std::string st = JStars::Net::GameLink::StatusLine();
        if (st.size() > 80) {
            st.resize(80);
        }
        c.message = st.empty() ? std::string("Hold Circle to leave") : st + "  -  Hold Circle to leave";
    }
    return c;
}

std::optional<double> ScreenValue(const std::string& name) {
    const auto want = MenuProbe::ScreenFromName(name);
    if (!want || !GetProbe().ok || !GetProbe().cfg.Configured()) {
        return std::nullopt;
    }
    const auto r = ReadProbe();
    return r.screen == *want && r.ready ? 1.0 : 0.0;
}

bool OnOnlineBattleItem() {
    const auto& p = GetProbe();
    if (!p.ok || !p.cfg.Configured()) {
        return false;
    }
    return MenuProbe::OnMenuItem(ReadProbe(), p.cfg.target_online);
}

void OnLinkEnded(int end_kind, bool by_local_leave, const std::string& end_line, int end_exit_s) {
    (void)Enabled();
    auto& s = Get();
    StopRoute("session ended");
    if (!s.lobby) {
        return;
    }
    const auto kind = static_cast<EndKind>(end_kind);
    std::string reason;
    // a normal end is decided from the post-match state only (BRANCH_REVIEW 5): this side saw the main menu after a
    // fight (post_match_left), or the other side's goodbye came while this side is on that menu already (both PCs reach
    // it on the same frame; one says goodbye first). A leave in the middle of a fight is "the other player left".
    const bool peer_left = kind == EndKind::PeerLeft;
    const bool on_menu = s.fight_seen && peer_left && ReadProbe().screen == MenuProbe::Screen::Menu;
    const bool normal_end =
        JStars::Online::Lobby::normal_match_end(s.leaving.load(), s.fight_seen, s.post_match_left, peer_left, on_menu);
    // TEST ONLY: the lobby autopilot's planned leave on the other PC is its normal end too (it rematches by itself)
    const bool ap_end = s.ap_leave_s > 0 && kind == EndKind::PeerLeft && !s.leaving.load();
    if (normal_end || ap_end || by_local_leave || s.post_match_left || s.leaving.load()) {
        reason = ""; // a normal leave
    } else if (kind == EndKind::PeerLeft) {
        reason = "The other player left the match.";
    } else {
        reason = JStars::Online::Lobby::lobby_words(end_line);
    }
    ReturnToLobby(reason, end_exit_s > 0 ? std::min(end_exit_s, 5) : 4, normal_end);
}

void OnLinkFailed(const std::string& why, int end_exit_s) {
    (void)Enabled();
    StopRoute("link failed");
    if (Get().lobby) {
        ReturnToLobby(why.empty() ? std::string("The online match could not start.") : JStars::Online::Lobby::lobby_words(why),
                      end_exit_s > 0 ? std::min(end_exit_s, 6) : 5);
    }
}

} // namespace JStars::Net::AutostartGlue
