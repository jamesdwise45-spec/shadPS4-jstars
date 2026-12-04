// SPDX-FileCopyrightText: Copyright 2026 jamesdwise45-spec
// SPDX-License-Identifier: GPL-2.0-or-later
//
// TEST ONLY: the lobby autopilot, so a pair of launchers on one PC can run the whole in-game lobby unattended
// (tools/netplay/Run-LobbyPair.ps1). It never runs unless JSTARS_LOBBY_AUTOPILOT is set; when it is, the game and the
// launcher each log one warning line at start.
//
//   launcher  --lobby (or JSTARS_LAUNCHER_AUTOSTART=lobby): no pages, the game starts unlinked with JSTARS_LOBBY_OPEN=1
//             (online must already be on in launcher.json). With JSTARS_LOBBY_AUTOPILOT=host|join and
//             JSTARS_LOBBY_AUTOPILOT_DIR=<shared folder> it passes the autopilot to the games that need it
//             (autopilot_env below): the first lobby game (step 1), the linked games (the host leaves a few seconds after
//             character select, so the match returns to the lobby), and the first return (step 2: Rematch, if asked).
//   game      step 1  host: Create Room (code only, "autotest"), code -> <dir>/code.txt, Ready.
//                     join: waits up to 120 s for <dir>/code.txt, Join by Code, Ready.
//             step 2  (JSTARS_LOBBY_AUTOPILOT_REMATCH=1) Rematch once with the last session, Ready; then it stops.
// Every step logs "jstars lobby autopilot: ...". Pure: the glue gives it the flow, the time and the code file.
#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "jstars/online/lobby_flow.h"

namespace JStars::Online::Lobby {

inline constexpr const char* kEnvAutopilot = "JSTARS_LOBBY_AUTOPILOT";                  // host | join
inline constexpr const char* kEnvAutopilotDir = "JSTARS_LOBBY_AUTOPILOT_DIR";           // the shared folder (code.txt)
inline constexpr const char* kEnvAutopilotRematch = "JSTARS_LOBBY_AUTOPILOT_REMATCH";   // 1: step 2 presses Rematch once
inline constexpr const char* kEnvAutopilotStep = "JSTARS_LOBBY_AUTOPILOT_STEP";         // launcher: 1 first lobby, 2 after the return
inline constexpr const char* kEnvAutopilotSid = "JSTARS_LOBBY_AUTOPILOT_SID";           // launcher: the session to rematch (step 2)
inline constexpr const char* kEnvAutopilotLeaveS = "JSTARS_LOBBY_AUTOPILOT_LEAVE_S";    // launcher -> linked host: leave N s after charsel
inline constexpr const char* kEnvAutopilotLinkScript = "JSTARS_LOBBY_AUTOPILOT_LINK_SCRIPT"; // launcher only: pad script of the linked games
inline constexpr const char* kEnvLauncherAutostart = "JSTARS_LAUNCHER_AUTOSTART";      // "lobby" = the --lobby switch
inline constexpr const char* kAutopilotRoomName = "autotest";
inline constexpr const char* kAutopilotCodeFile = "code.txt";
inline constexpr int64_t kAutopilotCodeWaitMs = 120000;
inline constexpr int64_t kAutopilotStartWaitMs = 180000;   // Ready -> session start
inline constexpr int kAutopilotLeaveDefaultS = 8;

enum class ApRole : uint8_t { Off, Host, Join };

inline const char* ap_role_key(ApRole r)
{
    return r == ApRole::Host ? "host" : r == ApRole::Join ? "join" : "";
}

struct ApConfig {
    ApRole role = ApRole::Off;
    std::string dir;
    bool rematch = false;
    int step = 1;
    std::string sid;   // step 2: the session to rematch
};

using EnvGet = std::function<const char*(const char*)>;

// The autopilot's settings from the environment. Off unless JSTARS_LOBBY_AUTOPILOT is host or join and a folder is set.
inline ApConfig autopilot_config(const EnvGet& get)
{
    const auto str = [&](const char* k) {
        const char* v = get(k);
        return v != nullptr ? std::string(v) : std::string();
    };
    ApConfig c;
    const std::string role = str(kEnvAutopilot);
    c.role = role == "host" ? ApRole::Host : role == "join" ? ApRole::Join : ApRole::Off;
    c.dir = str(kEnvAutopilotDir);
    if (c.dir.empty()) c.role = ApRole::Off;
    c.rematch = str(kEnvAutopilotRematch) == "1";
    const std::string step = str(kEnvAutopilotStep);
    c.step = step == "2" ? 2 : step.empty() || step == "1" ? 1 : 3;   // anything else: nothing left to do
    c.sid = str(kEnvAutopilotSid);
    return c;
}

// ---- the game side ------------------------------------------------------------------------------------------------------
enum class ApDo : uint8_t { None, OpenCreate, OpenJoin, OpenRematch };

class Autopilot {
public:
    struct Files {
        std::function<bool(const std::string& code)> write_code;    // <dir>/code.txt
        std::function<std::optional<std::string>()> read_code;      // nullopt while it is not there
    };
    Autopilot(ApConfig c, Files f) : cfg_(std::move(c)), files_(std::move(f)) {}

    // Once per frame while the hub is open. `flow` is the lobby's flow (null before the first open). Returns what the
    // glue must open (it builds the flow with the room name "autotest" and calls open / open_rematch).
    ApDo tick(int64_t now_ms, Flow* flow);

    bool done() const { return st_ == St::Done; }
    bool failed() const { return failed_; }
    const ApConfig& config() const { return cfg_; }
    const std::string& code() const { return code_; }
    std::vector<std::string> take_log() { std::vector<std::string> l; l.swap(log_); return l; }

private:
    enum class St : uint8_t { Start, Opening, InRoom, Readied, Done };
    void say(const std::string& s) { log_.push_back(s); }
    void press_ready(Flow* flow, int64_t now)
    {
        flow->input(In::Cross);   // the room's first row: Ready
        if (presses_++ == 0) first_ready_at_ = now;
        ready_at_ = now;
        say(presses_ == 1 ? "Ready" : "Ready again (press " + std::to_string(presses_) + ")");
    }
    void fail(const std::string& why) { say("FAILED: " + why); failed_ = true; st_ = St::Done; }
    // An error dialog on the lobby page: the step failed (the dialog stays up for the screenshots).
    bool error_dialog(const FlowView& v)
    {
        if (!v.dialog) return false;
        std::string text = v.dialog_title;
        for (const auto& t : v.dialog_text) text += (text.empty() ? "" : ": ") + t;
        fail("lobby dialog \"" + text + "\"");
        return true;
    }

    ApConfig cfg_;
    Files files_;
    St st_ = St::Start;
    bool failed_ = false;
    int64_t t0_ = -1;
    int64_t next_read_ = 0;
    int64_t ready_at_ = 0, first_ready_at_ = 0, room_at_ = 0;
    int presses_ = 0;
    bool code_sent_ = false;
    std::string code_;
    std::vector<std::string> log_;
};

inline ApDo Autopilot::tick(int64_t now, Flow* flow)
{
    if (st_ == St::Done || cfg_.role == ApRole::Off) return ApDo::None;
    if (t0_ < 0) {
        t0_ = now;
        if (cfg_.step >= 3 || (cfg_.step == 2 && !cfg_.rematch)) {
            say("step " + std::to_string(cfg_.step) + ": nothing left to do; stopping");
            st_ = St::Done;
            return ApDo::None;
        }
    }
    const bool host = cfg_.role == ApRole::Host;
    switch (st_) {
    case St::Start: {
        if (cfg_.step == 2) {
            if (!is_hex(cfg_.sid, 32)) { fail("step 2: no session to rematch"); return ApDo::None; }
            say("step 2: Rematch (session " + cfg_.sid.substr(0, 8) + ")");
            st_ = St::Opening;
            return ApDo::OpenRematch;
        }
        if (host) {
            say(std::string("step 1: Create Room (code only, \"") + kAutopilotRoomName + "\")");
            st_ = St::Opening;
            return ApDo::OpenCreate;
        }
        if (now < next_read_) return ApDo::None;
        next_read_ = now + 500;
        std::optional<std::string> c = files_.read_code ? files_.read_code() : std::nullopt;
        if (c) {   // a file written by hand or by PowerShell: surrounding spaces, line ends, a BOM
            std::string t = *c;
            if (t.compare(0, 3, "\xEF\xBB\xBF") == 0) t.erase(0, 3);
            const size_t b = t.find_first_not_of(" \t\r\n"), e = t.find_last_not_of(" \t\r\n");
            *c = b == std::string::npos ? std::string() : t.substr(b, e - b + 1);
        }
        if (c && code_valid(normalize_code(*c))) {
            code_ = normalize_code(*c);
            say("step 1: code " + code_ + " read after " + std::to_string((now - t0_) / 1000) + " s; Join by Code");
            st_ = St::Opening;
            return ApDo::OpenJoin;
        }
        if (now - t0_ >= kAutopilotCodeWaitMs) fail("no code in code.txt after 120 s");
        return ApDo::None;
    }
    case St::Opening: {
        if (flow == nullptr) return ApDo::None;
        if (flow->screen() == Screen::Closed) { fail("the lobby closed before a room"); return ApDo::None; }
        const FlowView v = flow->view();
        if (v.dialog) {
            int target = -1;
            for (int i = 0; i < static_cast<int>(v.buttons.size()); i++)
                if (v.buttons[i].label == "Only with the code") target = i;
            if (target < 0) { error_dialog(v); return ApDo::None; }
            for (int g = 0; g < 4 && !flow->view().buttons[target].focused; g++) flow->input(In::Right);
            flow->input(In::Cross);
            say("privacy: only with the code");
            return ApDo::None;
        }
        if (flow->screen() == Screen::JoinCode && !code_sent_ && v.busy.empty()) {
            code_sent_ = true;
            flow->submit_code(code_);
            say("code entered");
            return ApDo::None;
        }
        if (!flow->in_room()) return ApDo::None;
        const Room& r = flow->room();
        say("in room " + r.id + " (slot " + std::to_string(r.you) + ")");
        if (host && cfg_.step == 1) {
            if (r.code.empty() || !files_.write_code || !files_.write_code(r.code)) {
                fail("could not write the room code to code.txt");
                return ApDo::None;
            }
            code_ = r.code;
            say("code " + r.code + " written to code.txt");
        }
        st_ = St::InRoom;
        room_at_ = now;
        return ApDo::None;
    }
    case St::InRoom: {
        const FlowView v = flow != nullptr ? flow->view() : FlowView{};
        if (flow == nullptr || !flow->in_room()) { fail("left the room before Ready"); return ApDo::None; }
        if (error_dialog(v) || !v.busy.empty()) return ApDo::None;
        if (flow->room().players() < 2) {   // Ready counts once both are in (as a player waits for the other)
            if (now - room_at_ >= kAutopilotStartWaitMs) fail("nobody joined the room within 180 s");
            return ApDo::None;
        }
        press_ready(flow, now);
        st_ = St::Readied;
        return ApDo::None;
    }
    case St::Readied: {
        if (flow == nullptr) { fail("the lobby went away after Ready"); return ApDo::None; }
        if (flow->screen() == Screen::Connecting) {
            say(std::string("session start (") + (flow->room().session.host ? "host" : "join") +
                "); the launcher relaunches linked");
            st_ = St::Done;
            return ApDo::None;
        }
        if (flow->screen() == Screen::Closed) { fail("the lobby closed after Ready"); return ApDo::None; }
        if (error_dialog(flow->view())) return ApDo::None;
        if (now - first_ready_at_ >= kAutopilotStartWaitMs) { fail("no session start 180 s after Ready"); return ApDo::None; }
        // the server did not take the Ready (the room changed under it, a busy answer): press again, a few times
        const Room& r = flow->room();
        const bool mine = r.you >= 0 && r.you < 2 && r.slots[r.you].ready;
        if (!mine && flow->in_room() && r.players() == 2 && flow->pending() == 0 && now - ready_at_ >= 4000 &&
            presses_ < 4)
            press_ready(flow, now);
        return ApDo::None;
    }
    default: return ApDo::None;
    }
}

// ---- the launcher side -----------------------------------------------------------------------------------------------
enum class ApStart : uint8_t { Lobby, Link, Return };

struct ApLauncher {
    ApConfig cfg;               // from the launcher's own environment (role Off: not a test run)
    std::string link_script;    // JSTARS_LOBBY_AUTOPILOT_LINK_SCRIPT: the linked games' pad script (MARK shots)
    int leave_s = kAutopilotLeaveDefaultS;
    int returns = 0;            // return relaunches so far (counted before autopilot_env for the Return)
    std::string last_sid;       // the last linked session
};

// Test-only variables the launcher may itself have been started with. A lobby start (the --lobby game and every
// relaunch) never inherits them as they are: autopilot_env sets the ones that start needs.
inline const std::vector<const char*>& autopilot_strip_vars()
{
    static const std::vector<const char*> v = {
        // the pad script and its companions (tools/jstest)
        "JSTARS_PAD_SCRIPT", "JSTARS_INPUT_REPLAY", "JSTARS_INPUT_LOG", "JSTARS_ZERO_WATCH",
        // the autopilot itself
        kEnvAutopilot, kEnvAutopilotDir, kEnvAutopilotRematch, kEnvAutopilotStep, kEnvAutopilotSid, kEnvAutopilotLeaveS,
        kEnvAutopilotLinkScript, kEnvLauncherAutostart};
    return v;
}

// The autopilot variables of one lobby start ("" = unset). Every strip variable is listed first, so nothing the launcher
// inherited passes unless this start needs it.
inline std::vector<std::pair<std::string, std::string>> autopilot_env(const ApLauncher& a, ApStart k, bool host)
{
    std::vector<std::pair<std::string, std::string>> e;
    for (const char* v : autopilot_strip_vars()) e.emplace_back(v, std::string());
    const auto set = [&](const char* key, const std::string& value) {
        for (auto& kv : e)
            if (kv.first == key) { kv.second = value; return; }
        e.emplace_back(key, value);
    };
    if (a.cfg.role == ApRole::Off) return e;
    const auto lobby_vars = [&](int step) {
        set(kEnvAutopilot, ap_role_key(a.cfg.role));
        set(kEnvAutopilotDir, a.cfg.dir);
        set(kEnvAutopilotRematch, a.cfg.rematch ? "1" : "");
        set(kEnvAutopilotStep, std::to_string(step));
    };
    switch (k) {
    case ApStart::Lobby: lobby_vars(1); break;
    case ApStart::Link:
        // the linked game needs no lobby autopilot: the hand-off's JSTARS_NETPLAY_AUTOSTART drives it; the host leaves
        // after character select so the match returns to the lobby
        if (host && a.leave_s > 0) set(kEnvAutopilotLeaveS, std::to_string(a.leave_s));
        if (!a.link_script.empty()) set("JSTARS_PAD_SCRIPT", a.link_script);
        break;
    case ApStart::Return:
        if (a.cfg.rematch && a.returns == 1 && is_hex(a.last_sid, 32)) {
            lobby_vars(2);
            set(kEnvAutopilotSid, a.last_sid);
        }
        break;
    }
    return e;
}

} // namespace JStars::Online::Lobby
