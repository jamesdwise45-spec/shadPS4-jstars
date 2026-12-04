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
//   game      step 1  JSTARS_LOBBY_AUTOPILOT=host|join (Join by Code):
//                       host: Create Room (code only, "autotest"), code -> <dir>/code.txt, Ready.
//                       join: waits up to 120 s for <dir>/code.txt, Join by Code, Ready.
//                     JSTARS_LOBBY_AUTOPILOT=quick (Enhanced): both sides Quick Match, Ready once paired.
//                     JSTARS_LOBBY_AUTOPILOT=list (Enhanced) with JSTARS_LOBBY_AUTOPILOT_SIDE=host|join:
//                       host: Create Room (anyone can join, "autotest"), room id -> <dir>/room.txt, Ready.
//                       join: waits for <dir>/room.txt, opens Room List, refreshes until that room is listed (up to
//                       120 s), joins it, Ready.
//             step 2  (JSTARS_LOBBY_AUTOPILOT_REMATCH=1) Rematch once with the last session, Ready; then it stops.
//                     JSTARS_LOBBY_AUTOPILOT_REMATCH=late: the same, but the session's host opens the match-ended
//                     dialog instead, waits there until it shows "<name> wants a rematch" (the joiner chose Rematch
//                     first) and at least 15 s have passed, logs "rematch late: offer seen" and "rematch late: Accept",
//                     and presses Accept. The offer must stay up until then. The joiner's side runs as with 1.
// Room-page shots: once both players are in the room the autopilot asks the glue for one shot with the overlays drawn
// ("room_two"), waits up to 14 s for the room ping ("Ping about N ms", a Worker with the rtt field) and asks for another
// ("room_ping"), then presses Ready.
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

inline constexpr const char* kEnvAutopilot = "JSTARS_LOBBY_AUTOPILOT";                  // host | join | quick | list
inline constexpr const char* kEnvAutopilotSide = "JSTARS_LOBBY_AUTOPILOT_SIDE";         // quick / list: host | join
inline constexpr const char* kEnvAutopilotDir = "JSTARS_LOBBY_AUTOPILOT_DIR";           // the shared folder (code.txt)
inline constexpr const char* kEnvAutopilotRematch = "JSTARS_LOBBY_AUTOPILOT_REMATCH";   // 1: step 2 presses Rematch once; late: the host waits on the offer
inline constexpr const char* kEnvAutopilotStep = "JSTARS_LOBBY_AUTOPILOT_STEP";         // launcher: 1 first lobby, 2 after the return
inline constexpr const char* kEnvAutopilotSid = "JSTARS_LOBBY_AUTOPILOT_SID";           // launcher: the session to rematch (step 2)
inline constexpr const char* kEnvAutopilotLeaveS = "JSTARS_LOBBY_AUTOPILOT_LEAVE_S";    // launcher -> linked host: leave N s after charsel
inline constexpr const char* kEnvAutopilotLinkScript = "JSTARS_LOBBY_AUTOPILOT_LINK_SCRIPT"; // launcher only: pad script of the linked games ("{role}" = host / join)
inline constexpr const char* kEnvLauncherAutostart = "JSTARS_LAUNCHER_AUTOSTART";      // "lobby" = the --lobby switch
inline constexpr const char* kAutopilotRoomName = "autotest";
inline constexpr const char* kAutopilotCodeFile = "code.txt";
inline constexpr const char* kAutopilotRoomFile = "room.txt";   // list: the host's room id
inline constexpr int64_t kAutopilotListWaitMs = 120000;       // list: room.txt, then the room in the list
inline constexpr int64_t kAutopilotListRefreshMs = 5000;      // list: Triangle (refresh) while the room is not listed
inline constexpr int64_t kAutopilotQuickWaitMs = 180000;      // quick: paired within
inline constexpr int64_t kAutopilotLateMs = 15000;           // rematch late: the host waits this long on the match-ended dialog
inline constexpr int64_t kAutopilotLateOfferMs = 60000;      // ... and fails if no "wants a rematch" offer came by then
inline constexpr int64_t kAutopilotPingWaitMs = 14000;        // two in the room: wait this long for "Ping about" before Ready (two heartbeats)
inline constexpr int64_t kAutopilotCodeWaitMs = 120000;
inline constexpr int64_t kAutopilotStartWaitMs = 180000;   // Ready -> session start
inline constexpr int kAutopilotLeaveDefaultS = 8;

enum class ApRole : uint8_t { Off, Host, Join };
// How step 1 gets the two players into one room.
enum class ApEntry : uint8_t { Code, Quick, List };

inline const char* ap_entry_key(ApEntry e)
{
    return e == ApEntry::Quick ? "quick" : e == ApEntry::List ? "list" : "code";
}

inline const char* ap_role_key(ApRole r)
{
    return r == ApRole::Host ? "host" : r == ApRole::Join ? "join" : "";
}

struct ApConfig {
    ApRole role = ApRole::Off;   // the side (quick: from JSTARS_LOBBY_AUTOPILOT_SIDE, host when unset)
    ApEntry entry = ApEntry::Code;
    std::string dir;
    bool rematch = false;
    bool rematch_late = false;   // REMATCH=late: the host lets the joiner choose Rematch first, then accepts its offer
    int step = 1;
    std::string sid;   // step 2: the session to rematch
};

using EnvGet = std::function<const char*(const char*)>;

// The autopilot's settings from the environment. Off unless JSTARS_LOBBY_AUTOPILOT is host, join, quick or list (list
// with JSTARS_LOBBY_AUTOPILOT_SIDE host or join) and a folder is set.
inline ApConfig autopilot_config(const EnvGet& get)
{
    const auto str = [&](const char* k) {
        const char* v = get(k);
        return v != nullptr ? std::string(v) : std::string();
    };
    ApConfig c;
    const std::string role = str(kEnvAutopilot), side = str(kEnvAutopilotSide);
    const ApRole side_role = side == "host" ? ApRole::Host : side == "join" ? ApRole::Join : ApRole::Off;
    if (role == "host" || role == "join") {
        c.role = role == "host" ? ApRole::Host : ApRole::Join;
    } else if (role == "quick") {
        c.entry = ApEntry::Quick;
        c.role = side.empty() ? ApRole::Host : side_role;   // the side names the log lines (and the rematch order)
    } else if (role == "list") {
        c.entry = ApEntry::List;
        c.role = side_role;                                  // which side creates the room: required
    }
    c.dir = str(kEnvAutopilotDir);
    if (c.dir.empty()) c.role = ApRole::Off;
    const std::string rm = str(kEnvAutopilotRematch);
    c.rematch = rm == "1" || rm == "late";
    c.rematch_late = rm == "late";
    const std::string step = str(kEnvAutopilotStep);
    c.step = step == "2" ? 2 : step.empty() || step == "1" ? 1 : 3;   // anything else: nothing left to do
    c.sid = str(kEnvAutopilotSid);
    return c;
}

// ---- the game side ------------------------------------------------------------------------------------------------------
enum class ApDo : uint8_t { None, OpenCreate, OpenJoin, OpenRematch, OpenQuick, OpenList, OpenRematchOffer };

class Autopilot {
public:
    struct Files {
        std::function<bool(const std::string& code)> write_code;    // <dir>/code.txt
        std::function<std::optional<std::string>()> read_code;      // nullopt while it is not there
        std::function<bool(const std::string& id)> write_room;      // list: <dir>/room.txt
        std::function<std::optional<std::string>()> read_room;      // list: nullopt while it is not there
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
    // Shots the glue should take now (with the overlays drawn), by name: "room_two", "room_ping".
    std::vector<std::string> take_shots() { std::vector<std::string> l; l.swap(shots_); return l; }

private:
    enum class St : uint8_t { Start, Offer, Opening, InRoom, Readied, Done };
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
    std::string room_id_;           // list (join): the host's room, from room.txt
    int64_t list_since_ = 0, next_refresh_ = 0, open_at_ = 0;
    bool offer_seen_ = false;       // rematch late: the host's dialog said "<name> wants a rematch"
    static std::string trimmed(std::string t)   // a file written by hand or by PowerShell: spaces, line ends, a BOM
    {
        if (t.compare(0, 3, "\xEF\xBB\xBF") == 0) t.erase(0, 3);
        const size_t b = t.find_first_not_of(" \t\r\n"), e = t.find_last_not_of(" \t\r\n");
        return b == std::string::npos ? std::string() : t.substr(b, e - b + 1);
    }
    ApDo tick_list_join(int64_t now, Flow* flow);
    std::vector<std::string> log_;
    std::vector<std::string> shots_;
    bool shot_two_ = false, shot_ping_ = false;
    int64_t two_at_ = 0;
    void shot(const char* name) { shots_.push_back(name); say(std::string("shot ") + name + " (room page)"); }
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
            if (cfg_.rematch_late && host) {
                say("step 2: Rematch late: the match-ended dialog, waiting for the joiner's offer (session " +
                    cfg_.sid.substr(0, 8) + ")");
                st_ = St::Offer;
                open_at_ = now;
                return ApDo::OpenRematchOffer;
            }
            say("step 2: Rematch (session " + cfg_.sid.substr(0, 8) + ")");
            st_ = St::Opening;
            return ApDo::OpenRematch;
        }
        if (cfg_.entry == ApEntry::Quick) {
            say(std::string("step 1: Quick Match (") + ap_role_key(cfg_.role) + " side)");
            st_ = St::Opening;
            open_at_ = now;
            return ApDo::OpenQuick;
        }
        if (cfg_.entry == ApEntry::List && !host) return tick_list_join(now, flow);
        if (host) {
            say(cfg_.entry == ApEntry::List
                    ? std::string("step 1: Create Room (anyone can join, \"") + kAutopilotRoomName + "\")"
                    : std::string("step 1: Create Room (code only, \"") + kAutopilotRoomName + "\")");
            st_ = St::Opening;
            open_at_ = now;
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
    case St::Offer: {
        if (flow == nullptr) return ApDo::None;
        if (flow->screen() != Screen::Rematch) { fail("rematch late: the match-ended dialog closed"); return ApDo::None; }
        const FlowView v = flow->view();
        const std::string tail = " wants a rematch";
        const bool offered = v.dialog_title.size() > tail.size() &&
                             v.dialog_title.compare(v.dialog_title.size() - tail.size(), tail.size(), tail) == 0;
        const int64_t s_in = (now - open_at_) / 1000;
        if (offered && !offer_seen_) {
            offer_seen_ = true;
            say("rematch late: offer seen (\"wants a rematch\") after " + std::to_string(s_in) + " s");
        }
        if (offer_seen_ && !offered) { fail("rematch late: the offer went away before Accept"); return ApDo::None; }
        if (!offer_seen_) {
            if (now - open_at_ >= kAutopilotLateOfferMs) fail("rematch late: no \"wants a rematch\" offer within 60 s");
            return ApDo::None;
        }
        if (now - open_at_ < kAutopilotLateMs) return ApDo::None;
        if (v.buttons.empty() || v.buttons[0].label != "Accept") { fail("rematch late: no Accept button"); return ApDo::None; }
        for (int g = 0; g < 4 && !flow->view().buttons[0].focused; g++) flow->input(In::Left);
        flow->input(In::Cross);
        say("rematch late: Accept after " + std::to_string(s_in) + " s");
        st_ = St::Opening;
        return ApDo::None;
    }
    case St::Opening: {
        if (flow == nullptr) return ApDo::None;
        if (flow->screen() == Screen::Closed) { fail("the lobby closed before a room"); return ApDo::None; }
        const FlowView v = flow->view();
        if (v.dialog) {
            int target = -1;
            const char* want = cfg_.entry == ApEntry::List ? "Anyone can join" : "Only with the code";
            for (int i = 0; i < static_cast<int>(v.buttons.size()); i++)
                if (v.buttons[i].label == want) target = i;
            if (target < 0) { error_dialog(v); return ApDo::None; }
            for (int g = 0; g < 4 && !flow->view().buttons[target].focused; g++) flow->input(In::Right);
            flow->input(In::Cross);
            say(cfg_.entry == ApEntry::List ? "privacy: anyone can join" : "privacy: only with the code");
            return ApDo::None;
        }
        if (cfg_.entry == ApEntry::Quick && !flow->in_room()) {
            if (now - open_at_ >= kAutopilotQuickWaitMs) fail("Quick Match found nobody within 180 s");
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
        if (cfg_.entry == ApEntry::Quick) say("quick matched: room " + r.id + " (slot " + std::to_string(r.you) + ")");
        if (host && cfg_.step == 1 && cfg_.entry == ApEntry::List) {
            if (!files_.write_room || !files_.write_room(r.id)) {
                fail("could not write the room id to room.txt");
                return ApDo::None;
            }
            say("room " + r.id + " written to room.txt");
        } else if (host && cfg_.step == 1 && cfg_.entry == ApEntry::Code) {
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
        if (!shot_two_) {   // the room with both players, before Ready (the shot is taken at the next present)
            shot_two_ = true;
            two_at_ = now;
            shot("room_two");
            return ApDo::None;
        }
        if (!shot_ping_ && v.body.find("Ping about") != std::string::npos) {
            shot_ping_ = true;
            shot("room_ping");
            return ApDo::None;
        }
        if (!shot_ping_ && now - two_at_ < kAutopilotPingWaitMs) return ApDo::None;
        if (!shot_ping_) {
            shot_ping_ = true;   // once
            say("no room ping within 14 s (a Worker without the rtt field); Ready");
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

// List, join side: room.txt, then Room List until the host's room is listed, then join it.
inline ApDo Autopilot::tick_list_join(int64_t now, Flow* flow)
{
    if (room_id_.empty()) {
        if (now < next_read_) return ApDo::None;
        next_read_ = now + 500;
        std::optional<std::string> id = files_.read_room ? files_.read_room() : std::nullopt;
        if (id && room_id_ok(trimmed(*id))) {
            room_id_ = trimmed(*id);
            say("step 1: room " + room_id_ + " read after " + std::to_string((now - t0_) / 1000) + " s; Room List");
            list_since_ = now;
            next_refresh_ = now + kAutopilotListRefreshMs;
            return ApDo::OpenList;
        }
        if (now - t0_ >= kAutopilotListWaitMs) fail("no room id in room.txt after 120 s");
        return ApDo::None;
    }
    if (flow == nullptr) return ApDo::None;
    if (flow->screen() == Screen::Closed) { fail("the room list closed"); return ApDo::None; }
    const FlowView v = flow->view();
    if (error_dialog(v)) return ApDo::None;
    if (flow->screen() != Screen::RoomList) return ApDo::None;
    const auto& rooms = flow->rooms();
    int at = -1;
    for (int i = 0; i < static_cast<int>(rooms.size()); i++)
        if (rooms[i].id == room_id_) at = i;
    if (at < 0) {
        if (now - list_since_ >= kAutopilotListWaitMs) { fail("room " + room_id_ + " not listed within 120 s"); return ApDo::None; }
        if (now >= next_refresh_ && flow->pending() == 0) {
            next_refresh_ = now + kAutopilotListRefreshMs;
            flow->input(In::Triangle);
            say("room not listed yet (" + std::to_string(rooms.size()) + " rooms); refresh");
        }
        return ApDo::None;
    }
    for (int g = 0; g < static_cast<int>(rooms.size()) && flow->list_focus() != at; g++) flow->input(In::Down);
    say("room " + room_id_ + " listed after " + std::to_string((now - list_since_) / 1000) + " s (row " +
        std::to_string(at + 1) + " of " + std::to_string(rooms.size()) + "); join");
    flow->input(In::Cross);
    st_ = St::Opening;
    open_at_ = now;
    return ApDo::None;
}

// ---- the launcher side -----------------------------------------------------------------------------------------------
enum class ApStart : uint8_t { Lobby, Link, Return };

struct ApLauncher {
    ApConfig cfg;               // from the launcher's own environment (role Off: not a test run)
    std::string link_script;    // JSTARS_LOBBY_AUTOPILOT_LINK_SCRIPT: the linked games' pad script (MARK shots)
    int leave_s = kAutopilotLeaveDefaultS;
    int returns = 0;            // return relaunches so far (counted before autopilot_env for the Return)
    std::string last_sid;       // the last linked session
    bool last_host = false;     // its role here (Quick Match and Room List decide it in the lobby, not by the side)
};

// Test-only variables the launcher may itself have been started with. A lobby start (the --lobby game and every
// relaunch) never inherits them as they are: autopilot_env sets the ones that start needs.
inline const std::vector<const char*>& autopilot_strip_vars()
{
    static const std::vector<const char*> v = {
        // the pad script and its companions (tools/jstest)
        "JSTARS_PAD_SCRIPT", "JSTARS_INPUT_REPLAY", "JSTARS_INPUT_LOG", "JSTARS_ZERO_WATCH",
        // the autopilot itself
        kEnvAutopilot, kEnvAutopilotSide, kEnvAutopilotDir, kEnvAutopilotRematch, kEnvAutopilotStep, kEnvAutopilotSid, kEnvAutopilotLeaveS,
        kEnvAutopilotLinkScript, kEnvLauncherAutostart};
    return v;
}

// The linked game's pad script: "{role}" in the path becomes "host" or "join" from this link's real role (a Quick
// Match, a Room List join or a rematch decides it in the lobby, not the launcher folder).
inline std::string link_script_for(std::string path, bool host)
{
    static const std::string token = "{role}";
    for (size_t at = path.find(token); at != std::string::npos; at = path.find(token, at))
        path.replace(at, token.size(), host ? "host" : "join"), at += 4;
    return path;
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
        if (a.cfg.entry == ApEntry::Code) {
            set(kEnvAutopilot, ap_role_key(a.cfg.role));
        } else {
            set(kEnvAutopilot, ap_entry_key(a.cfg.entry));
            set(kEnvAutopilotSide, ap_role_key(a.cfg.role));
        }
        set(kEnvAutopilotDir, a.cfg.dir);
        set(kEnvAutopilotRematch, a.cfg.rematch_late ? "late" : a.cfg.rematch ? "1" : "");
        set(kEnvAutopilotStep, std::to_string(step));
    };
    switch (k) {
    case ApStart::Lobby: lobby_vars(1); break;
    case ApStart::Link:
        // the linked game needs no lobby autopilot: the hand-off's JSTARS_NETPLAY_AUTOSTART drives it; the host leaves
        // after character select so the match returns to the lobby
        if (host && a.leave_s > 0) set(kEnvAutopilotLeaveS, std::to_string(a.leave_s));
        if (!a.link_script.empty()) set("JSTARS_PAD_SCRIPT", link_script_for(a.link_script, host));
        break;
    case ApStart::Return:
        if (a.cfg.rematch && a.returns == 1 && is_hex(a.last_sid, 32)) {
            lobby_vars(2);
            set(kEnvAutopilotSid, a.last_sid);
            // the rematch order follows the session's real roles (Quick Match / Room List may differ from the side)
            if (a.cfg.entry != ApEntry::Code) set(kEnvAutopilotSide, a.last_host ? "host" : "join");
        }
        break;
    }
    return e;
}

} // namespace JStars::Online::Lobby
