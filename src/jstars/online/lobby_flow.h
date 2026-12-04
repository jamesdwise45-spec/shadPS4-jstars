// SPDX-FileCopyrightText: Copyright 2026 jamesdwise45-spec
// SPDX-License-Identifier: GPL-2.0-or-later
//
// lobby_flow.h -- the in-game lobby's flow as pure code (research INGAME_LOBBY_DESIGN.md): Room List, Join by Code, Room
// (two slots, ready, leave), Quick Match, Recent Players, Connecting and the error dialogs, over the meeting Worker's rooms
// API v1 (lobby_wire.h). The hub's Play page is the lobby home; it opens this flow at one Entry, and the flow says Close when
// the player backs out of it.
// No sockets, no clock, no files: the caller feeds pad edges (input), the time (tick) and the HTTP answers (reply), and
// carries out what take() returns: HTTP requests (tagged with an id to answer), the hand-off for the linked relaunch, Close,
// and log lines (JSON, for events.jsonl). Host test: tests/lobby_flow_test.cpp (with a mock Worker and two clients).
// Base / Enhanced (owner, 2026-12-04): the room list and Quick Match are Enhanced only; Base keeps Create Room (code only,
// never listed) and Join by Code. Quick Match in Base is an owner decision (FlowConfig::quick_in_base, default false).
// Text rules: plain words; never name the netcode technique; never names in log lines.
#ifndef JSTARS_ONLINE_LOBBY_FLOW_H
#define JSTARS_ONLINE_LOBBY_FLOW_H

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <initializer_list>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "lobby_handoff.h"
#include "lobby_wire.h"
#include "mini_json.h"

namespace JStars::Online::Lobby {

enum class In : uint8_t { Up, Down, Left, Right, Cross, Circle, Square, Triangle, L1, R1, Options };
enum class Entry : uint8_t { QuickMatch, CreateRoom, RoomList, JoinCode, Recent };
enum class Screen : uint8_t { Closed, RoomList, JoinCode, Room, Quick, Recent, Connecting, Rematch };

inline const char* entry_label(Entry e)
{
    switch (e) {
    case Entry::QuickMatch: return "Quick Match";
    case Entry::CreateRoom: return "Create Room";
    case Entry::RoomList: return "Room List";
    case Entry::JoinCode: return "Join by Code";
    default: return "Recent Players";
    }
}
inline const char* entry_desc(Entry e)
{
    switch (e) {
    case Entry::QuickMatch: return "Meet the next player who is looking for a match.";
    case Entry::CreateRoom: return "Make a room and give its code to a friend.";
    case Entry::RoomList: return "Browse open rooms and join one.";
    case Entry::JoinCode: return "Join a friend's room with its code.";
    default: return "The players you met lately.";
    }
}

struct Availability {
    bool ok = true;
    const char* why = "";   // plain words when !ok (the home page's description for a greyed item)
};
// Whether a lobby home item can be used. server_set: a lobby server (signal_url) is configured. launcher: the game was
// started by the launcher (JSTARS_SESSION_DIR set), which carries out the relaunch (LOBBY_REVIEW F4/F9).
inline Availability available(Entry e, Mode m, bool server_set, bool quick_in_base = false, bool launcher = true)
{
    if (e == Entry::Recent) return {};
    if (!launcher) return {false, "Start the game from the launcher to play online."};
    if (!server_set) return {false, "No lobby server is set in this build."};
    if (m == Mode::Base && (e == Entry::RoomList || (e == Entry::QuickMatch && !quick_in_base)))
        return {false, "Enhanced mode only. In Base mode, play with Create Room and Join by Code."};
    return {};
}

struct RecentRow { std::string name, when, mode; };

// ---- the room ping (before a match: through the meeting server) ---------------------------------------------------------
constexpr size_t kRttSamples = 3;

// The median of up to kRttSamples round trips (-1 = none).
inline int rtt_median(std::vector<int> v)
{
    if (v.empty()) return -1;
    std::sort(v.begin(), v.end());
    const size_t n = v.size();
    return n % 2 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2] + 1) / 2;
}

// Both members' reported round trips to the meeting server, summed: about the path between them (-1 = a member has
// not reported one, or the room is not full).
inline int room_ping_about(const Room& r)
{
    if (!r.slots[0].present || !r.slots[1].present || r.slots[0].rtt_ms < 0 || r.slots[1].rtt_ms < 0) return -1;
    return r.slots[0].rtt_ms + r.slots[1].rtt_ms;
}

inline std::string room_ping_text(int ms) { return "Ping about " + std::to_string(std::min(ms, 999)) + " ms."; }

struct FlowConfig {
    Who who;                     // pid, online name, mode, build digest
    std::string signal_url;      // the Worker ("" = none)
    bool quick_in_base = false;  // owner decision D2
    bool recent_on = false;      // Recent Players is opt-in
    std::vector<RecentRow> recent;
    // The transport pushes room updates (a WebSocket to the room's Durable Object, planned by the traversal lane):
    // the heartbeat then only keeps the membership alive (kHeartbeatPushedMs) and push_room() brings the changes.
    bool pushed_updates = false;
    bool launcher = true;        // started by the launcher (see available())
    // The host's shared save (online/session_save.h MakeBlob; "" = none). Sent with Ready only while this player is slot
    // 0 (the host); the joiner gets the blob back in the session and both stash the same text. The joiner plays the
    // host's save (or both an empty session save); the linked games' handshake compares the save each PC actually
    // started from (session_save.h SaveId), so save_digest is only written to the log.
    std::string save_blob;
    std::string save_digest;
    // The service answered "unavailable" (the platform's own 429 / 5xx page: the daily free quota) a short while ago: the
    // online items say so at once instead of asking again (LOBBY_REVIEW F2; the glue keeps a 5 minute back-off).
    bool service_closed = false;
    // The room's name ("" = "<name>'s room"). The test autopilot (lobby_autopilot.h) names its rooms "autotest".
    std::string room_name;
};

// Timings (ms). Heartbeat (LOBBY_ROOMS_API v1.1): 10 s alone, 3-5 s with two members (the server refuses < 5 s / < 3 s).
inline constexpr int64_t kHeartbeatAloneMs = 10000;
inline constexpr int64_t kHeartbeatFullMs = 6000;   // LOBBY_REVIEW F7: not on the server's floor (jitter -> 429)
inline constexpr int64_t kHeartbeatPushedMs = 20000;   // pushed updates: keep-alive only (the server drops at 30 s)
inline constexpr int64_t kQuickPollMs = 3000;
inline constexpr int64_t kListRefreshMs = 15000;
inline constexpr int64_t kRematchPeekMs = 3000;       // the match-ended dialog's first peek interval (did the other ask?)
inline constexpr int64_t kRematchOfferPeekMaxMs = 300000;   // ... it stops asking after this (the dialog stays)
// The previous joiner never makes the rematch room (the Worker gives slot 0, the host's place, to whoever asks first):
// it peeks until the previous host's room exists, then asks and so joins it. Roles stay as they were whatever the
// timing (lobby pair 20261204-163914: a 1.5 s head start on the joiner's own clock lost to a host that booted later).
inline constexpr int64_t kRematchWaitPeekMs = 2000;   // the joiner's first peek interval while it waits for the host's room
inline constexpr int64_t kRematchWaitMs = 120000;     // ... at most this long: a chosen give-up time (the host boots in seconds)
inline constexpr int64_t kRematchJoinDelayMs = 1500;  // a Worker without the peek route (404): the joiner asks this long
                                                      // after it opened (the host's head start before the peek existed)
// Peek backoff (the Worker's daily request budget): the first interval for 20 s, then every 5 s, then every 10 s after
// a minute (the waiting joiner: every 8 s, so its "want", which lives 10 s on the Worker, never lapses between peeks).
inline constexpr int64_t rematch_peek_interval(int64_t elapsed_ms, int64_t first_ms, int64_t top_ms = 10000)
{
    return elapsed_ms < 20000 ? first_ms : elapsed_ms < 60000 ? 5000 : top_ms;
}
inline constexpr int64_t kRematchWaitPeekTopMs = 8000;
// The match-ended dialog keeps "<name> wants a rematch" this long after the last answer that said so: one answer that
// misses the other's offer never hides it; an offer that is really gone (the other stopped waiting) goes away.
inline constexpr int64_t kRematchOfferHoldMs = 12000;
inline constexpr const char* kRematchRoomTwoText =
    "Rematch: press Ready when you are set. The match starts when both players are Ready.";
inline constexpr const char* kRematchRoomAloneText = "Rematch: waiting for the other player to come back.";
inline constexpr const char* kQuickOneAddressText =
    "Quick Match can't pair two players on the same internet connection, and only one of you can search at a time. "
    "To play someone on your connection, use Create Room and Join by Code.";
inline constexpr int kHeartbeatMisses = 3;   // network failures in a row before "lost contact" (the server drops at 30 s)
inline constexpr int kRoomNameMax = 24;      // characters
inline constexpr int kNameMax = 16;          // characters of a player name on screen

// HandoffCancel: the player backed out of Connecting before the hand-off file was written: drop the pending hand-off.
enum class OutKind : uint8_t { Http, Handoff, Close, Log, HandoffCancel };

// One request id counter for every flow of the process (PRERELEASE_REVIEW S1): every Open() makes a new flow, all of
// them share one HTTP worker, and an old flow's answer must never land on a new flow's request.
inline int next_request_id()
{
    static std::atomic<int> n{0};
    return ++n;
}
struct Out {
    OutKind kind = OutKind::Http;
    int id = 0;            // Http: answer with reply(id, ...)
    Request req;
    Handoff handoff;
    std::string save_blob; // Handoff: the session's shared save to stash before the hand-off ("" = none; session_save.h)
    std::string log;       // Log: one JSON line (no names)
};

struct Row {
    std::string label, value;
    bool focused = false, enabled = true;
};
struct Button {
    std::string label;
    bool focused = false;
};
struct FlowView {
    Screen screen = Screen::Closed;
    std::string key;           // changes when the page changes (the painter slides the content in)
    std::string title, status, body;
    std::vector<Row> rows;
    std::string help;          // the help band
    bool notice = false;       // help drawn as a notice
    bool dialog = false;
    std::string dialog_title;
    std::vector<std::string> dialog_text;
    std::vector<Button> buttons;
    std::string busy;          // non-empty: busy box with spinner
    // Join by Code
    std::string code;
    std::vector<std::vector<std::string>> keys;   // the last row is Delete / Done
    int key_row = 0, key_col = 0;
    // Connecting
    std::string connecting;
};

// The code keyboard: digits, then the Crockford letters (no I L O U), then Delete / Done.
inline const std::vector<std::vector<std::string>>& code_keys()
{
    static const std::vector<std::vector<std::string>> k = {
        {"0", "1", "2", "3", "4", "5", "6", "7", "8", "9"},
        {"A", "B", "C", "D", "E", "F", "G"},
        {"H", "J", "K", "M", "N", "P", "Q"},
        {"R", "S", "T", "V", "W", "X", "Y", "Z"},
        {"Delete", "Done"}};
    return k;
}

inline std::string utf8_truncate(const std::string& s, int max_chars)
{
    int n = 0;
    for (size_t i = 0; i < s.size(); i++) {
        if ((static_cast<unsigned char>(s[i]) & 0xC0) != 0x80) {
            if (n == max_chars) return s.substr(0, i);
            n++;
        }
    }
    return s;
}

class Flow {
public:
    explicit Flow(FlowConfig c) : cfg_(std::move(c)) {}

    // ---- driving ---------------------------------------------------------------------------------------------------------
    // Opens the flow at a home item. Ignored (with a Close) when the item is not available.
    void open(Entry e);
    // After a "return" relaunch whose session may be played again (LOBBY_REVIEW F11): back into a room with the same player.
    // host: this side hosted the session: it asks at once and so makes the room. The joiner asks at once only when the
    // host already asked (the offer said so); else it peeks until the host's room exists, then asks and so joins it as
    // slot 1: roles never depend on who boots first. It gives up after kRematchWaitMs, or after kHeartbeatMisses failed
    // peeks in a row ("Lost contact").
    void open_rematch(const std::string& sid, bool host = true);
    // The match ended normally (UX review A2): "The online match ended" with Rematch (focused) / Back to the lobby. While it
    // is up it asks the Worker whether the other player asked already; then "<name> wants a rematch" with Accept.
    void open_rematch_offer(const std::string& sid, bool host);
    void input(In in);
    // Join by Code with a whole code at once (the code page's Done with `code` typed). Ignored off that page or while busy.
    void submit_code(const std::string& code);
    // Join by Code from a PC keyboard (UX review A9): letters and digits as typed or pasted (spaces and dashes skipped, O
    // reads as 0, I and L as 1, anything else dropped), up to 6; a full code puts the cursor on Done. Ignored off that
    // page, under a dialog or while busy.
    void type_code(const std::string& text);
    void code_backspace();
    // The room's code went to the clipboard: the room page says so.
    void code_copied() { copied_room_ = room_.id; }
    // The room code a host can copy ("" when not in a room or the code is not valid).
    std::string room_code() const { return in_room() && code_valid(room_.code) ? room_.code : std::string(); }
    void tick(int64_t now_ms);
    // The answer to Http out `id`: HTTP status (0 = no answer) and body. Ignored when `id` is not one of this flow's.
    void reply(int id, int status, const std::string& body) { reply(id, parse(status, body)); }
    // The same, already parsed (the glue parses on its HTTP thread).
    void reply(int id, const Reply& r);
    // Whether `id` is a request of this flow still waiting for its answer.
    bool owns(int id) const { return pending_.count(id) != 0; }
    // The glue wrote the hand-off file: Connecting can no longer be cancelled (the game quits for the relaunch).
    void handoff_done() { handoff_written_ = true; }
    // The glue may write the hand-off now: still on Connecting and not cancelled (Circle in the same frame wins:
    // PRERELEASE follow-up 2).
    bool handoff_wanted() const { return screen_ == Screen::Connecting && !handoff_written_; }
    // The hand-off file could not be written: the other PC is told (bye), the player is told, OK closes the lobby.
    // `why`: the dialog text instead of the default one; `bye_reason`: the bye's reason key (req_bye).
    void handoff_failed(const std::string& why = {}, const std::string& bye_reason = {});
    // The hub is closing or the game quits: leave the room / cancel the search (fire and forget), then Closed.
    void shutdown();
    // A room update the transport pushed (same JSON as a heartbeat answer: {"room": {...}} with the member view). Ignored
    // unless it is the room this client is in.
    void push_room(const std::string& body);
    std::vector<Out> take() { std::vector<Out> o; o.swap(out_); return o; }

    // ---- reading ---------------------------------------------------------------------------------------------------------
    Screen screen() const { return screen_; }
    FlowView view() const;
    const Room& room() const { return room_; }
    bool in_room() const { return !token_.empty() && !room_.id.empty(); }
    int pending() const { return static_cast<int>(pending_.size()); }
    // Room List: the rooms as listed (after the mode / build filter) and the focused row.
    const std::vector<Room>& rooms() const { return list_; }
    int list_focus() const { return focus_; }
    // True once the service answered "out for a long time" (Err::Unavailable): the glue keeps the lobby closed for a while.
    bool unavailable() const { return unavailable_; }
    // This client's round trip to the meeting server: the median of its last kRttSamples answered room requests (-1 =
    // none yet). Sent with heartbeats and readies as "rtt_ms".
    int own_rtt() const { return rtt_median(rtt_); }

private:
    enum class Purpose : uint8_t { List, Create, Join, JoinCode, Heartbeat, Ready, Leave, Quick, QuickPoll, QuickCancel, Rematch, Bye,
                                   RematchPeek };
    enum class Dlg : uint8_t { None, Error, ConfirmLeave, Privacy };
    enum class AfterOk : uint8_t { Stay, Close };

    int send(Purpose p, Request r)
    {
        const int id = next_request_id();
        pending_[id] = p;
        sent_at_[id] = now_;
        Out o;
        o.kind = OutKind::Http, o.id = id, o.req = std::move(r);
        out_.push_back(std::move(o));
        return id;
    }
    void add_rtt(int ms)
    {
        rtt_.push_back(std::max(0, ms));
        if (rtt_.size() > kRttSamples) rtt_.erase(rtt_.begin());
    }
    bool waiting(Purpose p) const
    {
        for (const auto& kv : pending_) if (kv.second == p) return true;
        return false;
    }
    void log(const char* ev, std::initializer_list<std::pair<const char*, std::string>> f = {})
    {
        Json::Value j = Json::Value::object();
        j.set("t_ms", Json::Value::number(static_cast<double>(now_)));
        j.set("ev", Json::Value::string(ev));
        for (const auto& kv : f) j.set(kv.first, Json::Value::string(kv.second));
        Out o;
        o.kind = OutKind::Log, o.log = Json::dump(j);
        out_.push_back(std::move(o));
    }
    void close()
    {
        screen_ = Screen::Closed;
        dlg_ = Dlg::None;
        busy_.clear();
        Out o;
        o.kind = OutKind::Close;
        out_.push_back(o);
        log("lobby_close");
    }
    void error(Err e, AfterOk after, const char* title = "Lobby")
    {
        Reply r;
        r.err = e;
        error(r, after, title);
    }
    void error(const Reply& r, AfterOk after, const char* title = "Lobby")
    {
        dlg_ = Dlg::Error, dlg_btn_ = 0, after_ok_ = after;
        dlg_title_ = title;
        dlg_text_ = reply_text(r);
        busy_.clear();
        if (r.err == Err::Unavailable) unavailable_ = true;
        log("lobby_error", {{"err", err_key(r.err)}});
    }
    void error_text(const std::string& text, AfterOk after, const char* title = "Lobby")
    {
        dlg_ = Dlg::Error, dlg_btn_ = 0, after_ok_ = after;
        dlg_title_ = title;
        dlg_text_ = text;
        busy_.clear();
    }
    void enter_room(const Room& r, const std::string& token)
    {
        room_ = r;
        token_ = token;
        screen_ = Screen::Room;
        focus_ = 0;
        hb_misses_ = 0;
        next_hb_ = now_ + hb_interval(r);
        busy_.clear();
        log("room_enter", {{"room", r.id}, {"slot", std::to_string(r.you)}, {"mode", mode_key(r.mode)}});
        check_start();
    }
    int64_t hb_interval(const Room& r) const
    {
        if (cfg_.pushed_updates) return kHeartbeatPushedMs;
        return r.players() == 2 ? kHeartbeatFullMs : kHeartbeatAloneMs;
    }
    void update_room(const Room& r)
    {
        const int before = room_.players();
        if (!r.session.save_blob.empty()) peer_blob_ = r.session.save_blob;   // handed over once: keep it
        room_ = r;
        if (r.players() != before) log("room_players", {{"room", r.id}, {"n", std::to_string(r.players())}});
        check_start();
    }
    void check_start()
    {
        if (screen_ != Screen::Room || room_.state != RoomState::Starting || !room_.session.present) return;
        Handoff h;
        if (!handoff_from_room(room_, cfg_.who.build, &h)) return;
        screen_ = Screen::Connecting;
        link_ = h;
        handoff_written_ = false;
        Out o;
        o.kind = OutKind::Handoff, o.handoff = h;
        // both PCs start from the host's save: the host its own blob (the server never sends it back), the joiner the
        // copy the server handed over (none: the launcher gives each PC an empty session save, never the real one)
        o.save_blob = h.host ? (blob_refused_ ? std::string() : cfg_.save_blob) : peer_blob_;
        out_.push_back(std::move(o));
        log("session_start", {{"room", room_.id}, {"role", h.host ? "host" : "join"}, {"sid", h.sid}});
    }
    void start_list()
    {
        screen_ = Screen::RoomList;
        list_loaded_ = false;
        send(Purpose::List, req_list(cfg_.who.mode, cfg_.who.build));
        next_list_ = now_ + kListRefreshMs;
    }
    void create(Privacy p)
    {
        busy_ = "Making your room...";
        std::string name = cfg_.who.name.empty() ? std::string("Player") : cfg_.who.name;
        name = utf8_truncate(cfg_.room_name.empty() ? name + "'s room" : cfg_.room_name, kRoomNameMax);
        send(Purpose::Create, req_create(cfg_.who, name, p));
        log("room_create", {{"privacy", p == Privacy::Code ? "code" : "open"}});
    }
    void leave_room()
    {
        if (in_room()) {
            send(Purpose::Leave, req_leave(room_.id, token_));
            log("room_leave", {{"room", room_.id}});
        }
        token_.clear();
        room_ = Room{};
    }
    std::vector<std::string> dialog_buttons() const
    {
        switch (dlg_) {
        case Dlg::Error: return {"OK"};
        case Dlg::ConfirmLeave: return {"Leave", "Stay"};
        case Dlg::Privacy: return {"Anyone can join", "Only with the code", "Cancel"};
        default: return {};
        }
    }
    void dialog_input(In in);
    void room_input(In in);
    void list_input(In in);
    void code_input(In in);
    int room_rows_focusable() const { return 2; }   // Ready, Leave

    FlowConfig cfg_;
    Screen screen_ = Screen::Closed;
    Entry entry_ = Entry::RoomList;
    int64_t now_ = 0;
    std::vector<Out> out_;
    std::map<int, Purpose> pending_;
    std::map<int, int64_t> sent_at_;   // when each pending request went out (the room ping)
    std::vector<int> rtt_;             // the last kRttSamples round trips of answered room requests (oldest first)
    Handoff link_;                  // Connecting: the session being started
    bool handoff_written_ = false;  // Connecting: the glue wrote the hand-off file (no cancel any more)
    std::string busy_;
    Dlg dlg_ = Dlg::None;
    int dlg_btn_ = 0;
    AfterOk after_ok_ = AfterOk::Stay;
    std::string rm_sid_;             // the session a rematch is about
    bool rm_host_ = false, rm_offered_ = false, rm_peek_ok_ = true;
    std::string rm_other_;           // the other player's name (peek)
    int64_t rm_next_peek_ = 0;
    int64_t rm_offered_at_ = 0;      // the last peek answer that said the other player wants a rematch
    bool rm_wait_ = false;           // the previous joiner waits for the previous host's rematch room (peeks)
    int64_t rm_wait_since_ = 0, rm_wait_peek_ = 0;
    bool rm_old_worker_ = false;     // the peek route is missing: the joiner asks kRematchJoinDelayMs after it opened
    bool rm_room_ = false;           // the room this side is in came from a rematch
    int rm_misses_ = 0;              // failed wait peeks in a row
    int64_t rm_offer_since_ = 0;     // the match-ended dialog opened (-1: at the next tick)
    void rematch_ask_after_wait(const std::string& why)
    {
        rm_wait_ = false;
        rm_old_worker_ = false;
        busy_ = "Getting back into a room with the same player...";
        log("rematch_ask", {{"role", "join"}, {"why", why}});
        send(Purpose::Rematch, req_rematch(rm_sid_, cfg_.who));
    }
    void rematch_wait_end(const std::string& text, const char* title, const char* why)
    {
        rm_wait_ = false;
        rm_old_worker_ = false;
        busy_.clear();
        log("rematch_wait_end", {{"why", why}});
        error_text(text, AfterOk::Close, title);
    }
    std::string copied_room_;        // the room whose code is on the clipboard
    bool join_mode_known_ = false;   // the listed room being joined: its mode (for an "incompatible" answer)
    Mode join_mode_ = Mode::Base;
    std::string dlg_title_, dlg_text_;
    int focus_ = 0;
    // room
    Room room_;
    std::string token_;
    std::string peer_blob_;      // the host's save, as the server handed it to this joiner
    bool blob_refused_ = false;  // the server refused the blob (too_large): readies go without it
    int64_t ready_retry_at_ = 0; // a ready the server asked to wait for (rate_limited / busy), sent again then
    bool ready_retry_value_ = false;
    // "closed_today" from a Room endpoint (API v1.3): the room is gone for today; the lobby closes with the usual words
    void closed_today_in_room()
    {
        token_.clear();
        unavailable_ = true;
        error(Err::Unavailable, AfterOk::Close, "J-Stars Online");
        log("room_closed_today", {{"room", room_.id}});
    }
    void send_ready(bool ready)
    {
        const bool host_slot = room_.you == 0;
        const std::string blob = host_slot && !blob_refused_ ? cfg_.save_blob : std::string();
        // no "save" digest: the joiner plays the host's save, so there is nothing for the server to compare (the host's
        // digest is only logged, for support)
        if (host_slot && ready && !cfg_.save_digest.empty() && !digest_logged_) {
            digest_logged_ = true;
            log("host_save", {{"room", room_.id}, {"digest", cfg_.save_digest}, {"blob", blob.empty() ? "0" : "1"}});
        }
        send(Purpose::Ready, req_ready(room_.id, token_, ready, std::string(), blob, own_rtt()));
    }
    void send_bye(const std::string& reason = {})
    {
        Request req;
        if (req_bye(link_, &req, reason)) send(Purpose::Bye, std::move(req));
        log("session_bye", {{"sid", link_.sid}, {"reason", reason}});
    }
    bool digest_logged_ = false;
    int64_t next_hb_ = 0;
    int hb_misses_ = 0;
    // list
    std::vector<Room> list_;
    bool list_loaded_ = false;
    int64_t next_list_ = 0;
    // code
    std::string code_;
    int key_row_ = 0, key_col_ = 0;
    std::string code_msg_;
    // quick
    std::string ticket_;
    int64_t next_poll_ = 0;
    bool unavailable_ = false;
};

// ======================================================================================================================
inline void Flow::open(Entry e)
{
    out_.clear();
    entry_ = e;
    dlg_ = Dlg::None;
    busy_.clear();
    focus_ = 0;
    const Availability a = available(e, cfg_.who.mode, !cfg_.signal_url.empty(), cfg_.quick_in_base, cfg_.launcher);
    log("lobby_open", {{"entry", entry_label(e)}, {"mode", mode_key(cfg_.who.mode)}});
    if (!a.ok) { close(); return; }
    if (cfg_.service_closed && e != Entry::Recent) {
        screen_ = Screen::RoomList;   // an empty page under the dialog; OK closes the lobby
        list_.clear();
        list_loaded_ = true;
        error(Err::Unavailable, AfterOk::Close, "J-Stars Online");
        return;
    }
    switch (e) {
    case Entry::RoomList: start_list(); break;
    case Entry::JoinCode:
        screen_ = Screen::JoinCode;
        code_.clear(), code_msg_.clear(), key_row_ = 0, key_col_ = 0;
        break;
    case Entry::CreateRoom:
        screen_ = Screen::Room;   // the room page under the busy box / the privacy question
        room_ = Room{};
        if (cfg_.who.mode == Mode::Enhanced) { dlg_ = Dlg::Privacy, dlg_btn_ = 0; }
        else create(Privacy::Code);
        break;
    case Entry::QuickMatch:
        screen_ = Screen::Quick;
        ticket_.clear();
        send(Purpose::Quick, req_quick(cfg_.who));
        log("quick_start");
        break;
    case Entry::Recent: screen_ = Screen::Recent; break;
    }
}

inline void Flow::open_rematch_offer(const std::string& sid, bool host)
{
    out_.clear();
    dlg_ = Dlg::None;
    focus_ = 0;
    if (!available(Entry::CreateRoom, cfg_.who.mode, !cfg_.signal_url.empty(), cfg_.quick_in_base, cfg_.launcher).ok ||
        !is_hex(sid, 32)) {
        close();
        return;
    }
    log("rematch_offer", {{"role", host ? "host" : "join"}});
    screen_ = Screen::Rematch;
    rm_sid_ = sid, rm_host_ = host, rm_offered_ = false, rm_peek_ok_ = true, rm_other_.clear();
    rm_next_peek_ = 0;
    rm_offer_since_ = -1;
    tick(now_);
}

inline void Flow::open_rematch(const std::string& sid, bool host)
{
    out_.clear();
    dlg_ = Dlg::None;
    focus_ = 0;
    log("rematch_open");
    if (!available(Entry::CreateRoom, cfg_.who.mode, !cfg_.signal_url.empty(), cfg_.quick_in_base, cfg_.launcher).ok ||
        !is_hex(sid, 32)) {
        close();
        return;
    }
    screen_ = Screen::Room;
    room_ = Room{};
    token_.clear();
    busy_ = "Getting back into a room with the same player...";
    rm_sid_ = sid, rm_host_ = host;
    rm_wait_ = false;
    if (host || rm_offered_) {   // the host makes the room; a joiner whose host already asked joins it
        log("rematch_ask", {{"role", host ? "host" : "join"}, {"why", host ? "host" : "offered"}});
        send(Purpose::Rematch, req_rematch(sid, cfg_.who));
        return;
    }
    // the joiner: only once the host's room exists (peek), so it can only ever join it as slot 1
    rm_wait_ = true;
    rm_wait_since_ = -1, rm_wait_peek_ = 0;   // the wait's clock starts at the next tick (a flow may open before its first)
    rm_old_worker_ = false, rm_misses_ = 0;
    busy_ = "Waiting for the other player to accept the rematch...";
    log("rematch_wait", {{"role", "join"}, {"sid", sid.substr(0, 8)}});
    tick(now_);
}

inline void Flow::shutdown()
{
    if (screen_ == Screen::Quick && !ticket_.empty()) send(Purpose::QuickCancel, req_quick_cancel(ticket_, token_));
    if (screen_ != Screen::Connecting) leave_room();
    ticket_.clear();
    screen_ = Screen::Closed;
    dlg_ = Dlg::None;
    busy_.clear();
}

inline void Flow::push_room(const std::string& body)
{
    if (screen_ != Screen::Room || !in_room()) return;
    const Reply r = parse(200, body);
    if (!r.ok() || !r.has_room || r.room.id != room_.id || r.room.you < 0) return;
    update_room(r.room);
}

inline void Flow::tick(int64_t now_ms)
{
    now_ = now_ms;
    if (rm_wait_ && screen_ == Screen::Room && !in_room()) {
        if (rm_wait_since_ < 0 && now_ > 0) rm_wait_since_ = now_;   // 0: the flow's clock has not started
        const int64_t el = rm_wait_since_ < 0 ? 0 : now_ - rm_wait_since_;
        if (el >= kRematchWaitMs) {
            // the host declined, closed its game or never answered: the client cannot tell which
            rematch_wait_end("The other player did not accept the rematch. You are back in the lobby.", "Rematch", "timeout");
        } else if (rm_old_worker_) {
            if (rm_wait_since_ >= 0 && el >= kRematchJoinDelayMs) rematch_ask_after_wait("old_worker");
        } else if (now_ >= rm_wait_peek_ && !waiting(Purpose::RematchPeek)) {
            rm_wait_peek_ = now_ + rematch_peek_interval(el, kRematchWaitPeekMs, kRematchWaitPeekTopMs);
            send(Purpose::RematchPeek, req_rematch_peek(rm_sid_, cfg_.who, true));   // "I want a rematch": the host sees it
        }
    }
    if (screen_ == Screen::Rematch) {
        if (rm_offer_since_ < 0 && now_ > 0) rm_offer_since_ = now_;
        const int64_t el = rm_offer_since_ < 0 ? 0 : now_ - rm_offer_since_;
        if (rm_peek_ok_ && el < kRematchOfferPeekMaxMs && now_ >= rm_next_peek_ &&
            !waiting(Purpose::RematchPeek)) {
            rm_next_peek_ = now_ + rematch_peek_interval(el, kRematchPeekMs);
            send(Purpose::RematchPeek, req_rematch_peek(rm_sid_, cfg_.who));
        }
    }
    if (screen_ == Screen::Room && in_room() && ready_retry_at_ != 0 && now_ >= ready_retry_at_ &&
        !waiting(Purpose::Ready) && dlg_ == Dlg::None) {
        ready_retry_at_ = 0;
        const int me = room_.you < 0 ? 0 : room_.you;
        room_.slots[me].ready = ready_retry_value_;
        send_ready(ready_retry_value_);
    }
    if (screen_ == Screen::Room && in_room() && now_ >= next_hb_ && !waiting(Purpose::Heartbeat)) {
        send(Purpose::Heartbeat, req_heartbeat(room_.id, token_, own_rtt()));
        next_hb_ = now_ + hb_interval(room_);
    }
    if (screen_ == Screen::Quick && !ticket_.empty() && now_ >= next_poll_ && !waiting(Purpose::QuickPoll) && dlg_ == Dlg::None) {
        send(Purpose::QuickPoll, req_quick_poll(ticket_, token_));
        next_poll_ = now_ + kQuickPollMs;
    }
    if (screen_ == Screen::RoomList && dlg_ == Dlg::None && now_ >= next_list_ && !waiting(Purpose::List) && !waiting(Purpose::Join)) {
        send(Purpose::List, req_list(cfg_.who.mode, cfg_.who.build));
        next_list_ = now_ + kListRefreshMs;
    }
}

inline void Flow::handoff_failed(const std::string& why, const std::string& bye_reason)
{
    if (screen_ != Screen::Connecting || handoff_written_) return;
    send_bye(bye_reason);
    log("handoff_failed", {{"room", link_.room}, {"reason", bye_reason}});
    error_text(!why.empty() ? why
                            : std::string("The online match could not be started on this PC (its files could not be "
                                          "written). You have left the room."),
               AfterOk::Close, "Can't start the match");
}

inline void Flow::reply(int id, const Reply& r)
{
    const auto it = pending_.find(id);
    if (it == pending_.end()) return;
    const Purpose p = it->second;
    pending_.erase(it);
    if (const auto st = sent_at_.find(id); st != sent_at_.end()) {
        // a room request the meeting server answered (any answer): one round trip for the room ping
        const bool room_call = p == Purpose::Create || p == Purpose::Join || p == Purpose::JoinCode ||
                               p == Purpose::Heartbeat || p == Purpose::Ready || p == Purpose::Rematch;
        if (room_call && r.err != Err::Network && st->second > 0 && now_ >= st->second)
            add_rtt(static_cast<int>(std::min<int64_t>(now_ - st->second, kRttMaxMs)));
        sent_at_.erase(st);
    }
    if (r.err == Err::Unavailable) unavailable_ = true;
    switch (p) {
    case Purpose::List:
        if (screen_ != Screen::RoomList) return;
        if (!r.ok()) { if (!list_loaded_) error(r, AfterOk::Stay); return; }
        list_ = r.rooms;
        // only same-mode, same-release rooms are ever shown (the Worker filters too and sends "build" with each room; a
        // room without it is judged on its mode alone, BRANCH_REVIEW 7)
        list_.erase(std::remove_if(list_.begin(), list_.end(), [this](const Room& x) {
                        return x.mode != cfg_.who.mode || (!x.build.empty() && x.build != cfg_.who.build);
                    }), list_.end());
        list_loaded_ = true;
        focus_ = std::min(focus_, std::max(0, static_cast<int>(list_.size()) - 1));
        return;
    case Purpose::Create:
    case Purpose::Join:
    case Purpose::JoinCode:
    case Purpose::Rematch:
        busy_.clear();
        if (!r.ok() || !r.has_room || r.token.empty()) {
            Reply e = r;
            if (r.ok()) e.err = Err::BadAnswer;
            if (p == Purpose::Rematch) {
                if (e.err == Err::NotFound || e.err == Err::Expired)
                    error_text("The other player is not coming back to this match. You are in the lobby.", AfterOk::Close, "Play again");
                else error(e, AfterOk::Close, "Play again");
                return;
            }
            if (p == Purpose::Create) { error(e, AfterOk::Close, "Can't make a room"); return; }
            if (e.err == Err::Incompatible) {   // caught here, before any relaunch
                log("lobby_error", {{"err", err_key(e.err)}, {"mode", mode_key(cfg_.who.mode)}});
                error_text(incompatible_text(e, cfg_.who.mode, p == Purpose::Join && join_mode_known_, join_mode_),
                           AfterOk::Stay, "Can't join");
            } else error(e, AfterOk::Stay, "Can't join");
            if (p == Purpose::Join && screen_ == Screen::RoomList) send(Purpose::List, req_list(cfg_.who.mode, cfg_.who.build));
            return;
        }
        if (screen_ == Screen::Closed) {   // backed out meanwhile: leave at once
            send(Purpose::Leave, req_leave(r.room.id, r.token));
            return;
        }
        if (p == Purpose::Rematch && r.room.you != (rm_host_ ? 0 : 1))   // the sides swapped: visible in the logs
            log("rematch_role_flipped", {{"role", rm_host_ ? "host" : "join"}, {"slot", std::to_string(r.room.you)}});
        if (r.room.mode != cfg_.who.mode) {   // a Worker that let it through: leave before any relaunch
            send(Purpose::Leave, req_leave(r.room.id, r.token));
            log("lobby_error", {{"err", "mode"}, {"mode", mode_key(cfg_.who.mode)}});
            error_text(mode_mismatch_text(r.room.mode, cfg_.who.mode), p == Purpose::Rematch ? AfterOk::Close : AfterOk::Stay,
                       p == Purpose::Rematch ? "Play again" : "Can't join");
            return;
        }
        enter_room(r.room, r.token);
        rm_room_ = p == Purpose::Rematch;   // the room page says "Rematch" and gives no code instruction
        return;
    case Purpose::Heartbeat:
        if (screen_ != Screen::Room || !in_room()) return;
        if (r.ok() && r.has_room) { hb_misses_ = 0; update_room(r.room); return; }
        if (r.closed_today) { closed_today_in_room(); return; }   // v1.3: Room endpoints say it too
        if (r.err == Err::RateLimited || (r.err == Err::Busy && r.retry_after_s > 0)) {   // not a miss: wait as asked (F7)
            next_hb_ = now_ + std::max<int64_t>(hb_interval(room_), static_cast<int64_t>(r.retry_after_s) * 1000);
            return;
        }
        if (r.err == Err::Network || r.err == Err::BadAnswer || r.err == Err::Unavailable || r.err == Err::Busy) {
            if (++hb_misses_ >= kHeartbeatMisses) {
                token_.clear();
                error_text("Lost contact with the lobby server. You have left the room.", AfterOk::Close, "Connection lost");
                log("room_lost", {{"room", room_.id}});
            }
            return;
        }
        token_.clear();
        error_text("This room has closed.", AfterOk::Close, "Room closed");
        log("room_gone", {{"room", room_.id}, {"err", err_key(r.err)}});
        return;
    case Purpose::Ready:
        if (screen_ != Screen::Room || !in_room()) return;
        if (r.ok() && r.has_room) { ready_retry_at_ = 0; update_room(r.room); return; }
        if (r.closed_today) { closed_today_in_room(); return; }
        if (r.err == Err::RateLimited || (r.err == Err::Busy && r.retry_after_s > 0)) {
            // v1.3: ready changes are limited (4 at once, then 1 per 3 s) and an unexpected server error is "busy" with
            // retry_after_s 5: keep the player's choice and send it again after the wait, no dialog
            const int me = room_.you < 0 ? 0 : room_.you;
            ready_retry_value_ = room_.slots[me].ready;
            ready_retry_at_ = now_ + std::max<int64_t>(1000, static_cast<int64_t>(r.retry_after_s) * 1000);
            log("room_ready_retry", {{"room", room_.id}, {"err", err_key(r.err)}});
            return;
        }
        if (r.err == Err::BadToken || r.err == Err::NotFound || r.err == Err::Expired) {
            token_.clear();
            error_text("This room has closed.", AfterOk::Close, "Room closed");
            return;
        }
        {
            const int me = room_.you < 0 ? 0 : room_.you;
            room_.slots[me].ready = false;   // the optimistic tick goes back
        }
        if (r.err == Err::TooLarge && !blob_refused_) {   // the save does not travel: ready again without it
            blob_refused_ = true;
            log("save_blob_refused", {{"room", room_.id}});
            const int me = room_.you < 0 ? 0 : room_.you;
            room_.slots[me].ready = true;
            send_ready(true);
            return;
        }
        if (r.err == Err::WrongState) {     // the room started meanwhile (LOBBY_REVIEW F16): read it now
            if (!waiting(Purpose::Heartbeat)) send(Purpose::Heartbeat, req_heartbeat(room_.id, token_, own_rtt()));
            return;
        }
        error(r, AfterOk::Stay);
        return;
    case Purpose::Quick:
    case Purpose::QuickPoll:
        if (screen_ != Screen::Quick) {
            // backed out while the answer was on its way: give the ticket / the room back
            if (r.ok() && r.has_room && !r.token.empty()) send(Purpose::Leave, req_leave(r.room.id, r.token));
            else if (r.ok() && !r.ticket.empty()) send(Purpose::QuickCancel, req_quick_cancel(r.ticket, r.token));
            return;
        }
        if (!r.ok() && p == Purpose::QuickPoll && !ticket_.empty() &&
            (r.err == Err::RateLimited || (r.err == Err::Busy && r.retry_after_s > 0 && r.retry_after_s <= 15))) {
            next_poll_ = now_ + std::max<int64_t>(kQuickPollMs, static_cast<int64_t>(r.retry_after_s) * 1000);
            return;   // a short wait the server asked for: the ticket lives 15 s after its last poll
        }
        if (!r.ok()) {
            ticket_.clear();
            if (p == Purpose::Quick && r.err == Err::RateLimited) {
                // The Worker allows one waiting ticket per internet address and never pairs two tickets from one
                // address (worker.js opQuick): friends in one house get this, not a real flood. Its own limit on
                // Quick Match starts gives the same code; these words cover both.
                log("lobby_error", {{"err", "quick_refused"}});
                error_text(kQuickOneAddressText, AfterOk::Close, "Quick Match");
                return;
            }
            Reply e = r;
            if (e.err == Err::NotFound) e.err = Err::Expired;
            error(e, AfterOk::Close, "Quick Match");
            return;
        }
        if (r.has_room) {
            log("quick_matched", {{"room", r.room.id}});
            ticket_.clear();
            if (r.room.mode != cfg_.who.mode) {   // Quick Match only ever pairs one mode: a lax answer is left at once
                send(Purpose::Leave, req_leave(r.room.id, r.token.empty() ? token_ : r.token));
                error_text(mode_mismatch_text(r.room.mode, cfg_.who.mode), AfterOk::Close, "Quick Match");
                return;
            }
            enter_room(r.room, r.token.empty() ? token_ : r.token);
            return;
        }
        if (!r.ticket.empty()) ticket_ = r.ticket;
        if (!r.token.empty()) token_ = r.token;
        next_poll_ = now_ + kQuickPollMs;
        return;
    case Purpose::RematchPeek:
        if (rm_wait_ && screen_ == Screen::Room && !in_room() && !rm_old_worker_) {
            // Only the host's room makes the joiner ask ("room_ready"; an older Worker's "offered" means just that).
            // No other answer ever does: a passing fault must never make this side the room's maker (slot 0).
            if (r.ok()) {
                rm_misses_ = 0;
                if (r.has_rematch_room ? r.rematch_room : r.rematch_offered) rematch_ask_after_wait("host_room");
                return;
            }
            if (r.closed_today) {
                rm_wait_ = false;
                log("rematch_wait_end", {{"why", "closed_today"}});
                error(Err::Unavailable, AfterOk::Close, "J-Stars Online");
                return;
            }
            if (r.err == Err::RateLimited || (r.err == Err::Busy && r.retry_after_s > 0)) {   // not a miss: wait as asked
                const int64_t el = rm_wait_since_ < 0 ? 0 : now_ - rm_wait_since_;
                rm_wait_peek_ = now_ + std::max<int64_t>(rematch_peek_interval(el, kRematchWaitPeekMs, kRematchWaitPeekTopMs),
                                                         static_cast<int64_t>(r.retry_after_s) * 1000);
                return;
            }
            if (r.err == Err::NotFound) {   // a Worker without the peek route (or no stub: the ask then says so)
                rm_old_worker_ = true;
                log("rematch_peek_missing");
                return;
            }
            if (r.err == Err::Expired || r.err == Err::BadToken) {   // the session cannot be played again: asking repeats it
                rematch_wait_end("The other player is not coming back to this match. You are in the lobby.", "Play again",
                                 err_key(r.err));
                return;
            }
            // network down, an answer we cannot read, the service out, an unknown error: try again, a few times
            if (++rm_misses_ >= kHeartbeatMisses)
                rematch_wait_end("Lost contact with the lobby server. You are in the lobby.", "Connection lost", err_key(r.err));
            return;
        }
        if (screen_ != Screen::Rematch) return;
        if (r.err == Err::RateLimited || (r.err == Err::Busy && r.retry_after_s > 0)) {
            rm_next_peek_ = std::max(rm_next_peek_, now_ + static_cast<int64_t>(r.retry_after_s) * 1000);
            return;
        }
        if (r.err == Err::NotFound || r.err == Err::BadRequest || r.err == Err::Unknown || r.err == Err::Expired) {
            rm_peek_ok_ = false;   // a Worker without the route, or the session is gone: just offer Rematch
            return;
        }
        if (r.ok() && r.rematch_offered) {
            if (!rm_offered_) {
                focus_ = 0;   // Accept
                log("rematch_offered");
            }
            rm_offered_ = true;
            rm_other_ = r.rematch_name;
            rm_offered_at_ = now_;
        } else if (r.ok() && rm_offered_ && now_ - rm_offered_at_ >= kRematchOfferHoldMs) {
            rm_offered_ = false;   // the other player stopped waiting
            log("rematch_offer_gone");
        }
        return;
    case Purpose::Leave:
    case Purpose::QuickCancel:
    case Purpose::Bye:
        return;   // fire and forget
    }
}

inline void Flow::dialog_input(In in)
{
    const int n = static_cast<int>(dialog_buttons().size());
    if (in == In::Left || in == In::Up) { dlg_btn_ = (dlg_btn_ + n - 1) % n; return; }
    if (in == In::Right || in == In::Down) { dlg_btn_ = (dlg_btn_ + 1) % n; return; }
    if (in != In::Cross && in != In::Circle) return;
    const Dlg d = dlg_;
    const int b = in == In::Circle ? -1 : dlg_btn_;
    dlg_ = Dlg::None;
    switch (d) {
    case Dlg::Error:
        if (after_ok_ == AfterOk::Close) { leave_room(); close(); }
        return;
    case Dlg::ConfirmLeave:
        if (b == 0) { leave_room(); close(); }
        return;
    case Dlg::Privacy:
        if (b == 0) create(Privacy::Open);
        else if (b == 1) create(Privacy::Code);
        else close();
        return;
    default: return;
    }
}

inline void Flow::room_input(In in)
{
    switch (in) {
    case In::Up: case In::Down: focus_ = (focus_ + 1) % room_rows_focusable(); return;
    case In::Circle: dlg_ = Dlg::ConfirmLeave, dlg_btn_ = 1; return;
    case In::Cross:
        if (!in_room()) return;
        if (focus_ == 1) { dlg_ = Dlg::ConfirmLeave, dlg_btn_ = 1; return; }
        if (waiting(Purpose::Ready)) return;
        {
            const int me = room_.you < 0 ? 0 : room_.you;
            const bool ready = !room_.slots[me].ready;
            room_.slots[me].ready = ready;   // shown at once; the answer corrects it
            ready_retry_at_ = 0;   // the player's newest choice wins over a pending retry
            send_ready(ready);
            log("room_ready", {{"room", room_.id}, {"ready", ready ? "1" : "0"}});
        }
        return;
    default: return;
    }
}

inline void Flow::list_input(In in)
{
    const int n = static_cast<int>(list_.size());
    switch (in) {
    case In::Up: if (n) focus_ = (focus_ + n - 1) % n; return;
    case In::Down: if (n) focus_ = (focus_ + 1) % n; return;
    case In::Circle: close(); return;
    case In::Triangle:
        if (!waiting(Purpose::List)) { send(Purpose::List, req_list(cfg_.who.mode, cfg_.who.build)); next_list_ = now_ + kListRefreshMs; }
        return;
    case In::Cross:
        if (focus_ < 0 || focus_ >= n || list_[focus_].state != RoomState::Open) return;
        busy_ = "Joining the room...";
        join_mode_known_ = true, join_mode_ = list_[focus_].mode;
        send(Purpose::Join, req_join(list_[focus_].id, cfg_.who));
        log("room_join", {{"room", list_[focus_].id}});
        return;
    default: return;
    }
}

inline void Flow::type_code(const std::string& text)
{
    if (screen_ != Screen::JoinCode || dlg_ != Dlg::None || !busy_.empty()) return;
    const auto& k = code_keys();
    const int rows = static_cast<int>(k.size());
    code_msg_.clear();
    for (const char ch : normalize_code(text)) {
        bool key = false;
        for (int r = 0; r < rows - 1 && !key; r++)
            for (const auto& g : k[r]) key = key || g == std::string(1, ch);
        if (!key) continue;   // not a code character (U, punctuation, a pasted URL's slashes)
        if (static_cast<int>(code_.size()) >= kCodeLen) { code_msg_ = "A code has 6 characters."; break; }
        code_ += ch;
        if (static_cast<int>(code_.size()) == kCodeLen) key_row_ = rows - 1, key_col_ = 1;   // on Done
    }
}

inline void Flow::code_backspace()
{
    if (screen_ != Screen::JoinCode || dlg_ != Dlg::None || !busy_.empty()) return;
    code_msg_.clear();
    if (!code_.empty()) code_.pop_back();
}

inline void Flow::code_input(In in)
{
    const auto& k = code_keys();
    const int rows = static_cast<int>(k.size());
    code_msg_.clear();
    switch (in) {
    case In::Up: case In::Down: {
        const int old_len = static_cast<int>(k[key_row_].size());
        key_row_ = (key_row_ + (in == In::Up ? rows - 1 : 1)) % rows;
        const int len = static_cast<int>(k[key_row_].size());
        key_col_ = std::min(len - 1, (key_col_ * 2 + 1) * len / (old_len * 2));
        return;
    }
    case In::Left: case In::Right: {
        const int len = static_cast<int>(k[key_row_].size());
        key_col_ = (key_col_ + (in == In::Left ? len - 1 : 1)) % len;
        return;
    }
    case In::Square: if (!code_.empty()) code_.pop_back(); return;
    case In::Circle: close(); return;
    case In::Options: case In::Cross: {
        const bool done = in == In::Options || (key_row_ == rows - 1 && key_col_ == 1);
        if (!done && key_row_ == rows - 1) { if (!code_.empty()) code_.pop_back(); return; }
        if (!done) {
            if (static_cast<int>(code_.size()) >= kCodeLen) { code_msg_ = "A code has 6 characters."; return; }
            code_ += k[key_row_][key_col_];
            if (static_cast<int>(code_.size()) == kCodeLen) key_row_ = rows - 1, key_col_ = 1;   // jump to Done
            return;
        }
        const std::string c = normalize_code(code_);
        if (!code_valid(c)) { code_msg_ = "A code has 6 characters: letters and numbers."; return; }
        busy_ = "Joining the room...";
        send(Purpose::JoinCode, req_join_code(c, cfg_.who));
        log("room_join_code");
        return;
    }
    default: return;
    }
}

inline void Flow::submit_code(const std::string& code)
{
    if (screen_ != Screen::JoinCode || dlg_ != Dlg::None || !busy_.empty()) return;
    code_ = code.substr(0, kCodeLen);
    key_row_ = static_cast<int>(code_keys().size()) - 1, key_col_ = 1;   // on Done, as after typing
    code_input(In::Cross);
}

inline void Flow::input(In in)
{
    if (screen_ == Screen::Closed) return;
    if (dlg_ != Dlg::None) { dialog_input(in); return; }
    if (screen_ == Screen::Connecting) {
        // Circle backs out while the hand-off file is not written yet (the glue waits for a save write, PRERELEASE S2)
        if (in == In::Circle && !handoff_written_) {
            Out o;
            o.kind = OutKind::HandoffCancel;
            out_.push_back(std::move(o));
            send_bye();
            log("connect_cancel", {{"room", link_.room}});
            leave_room();
            close();
        }
        return;
    }
    if (rm_wait_ && in == In::Circle && screen_ == Screen::Room && !in_room()) {   // stop waiting for the host
        rm_wait_ = false;
        busy_.clear();
        log("rematch_wait_cancel");
        close();
        return;
    }
    if (!busy_.empty()) return;   // waiting for create / join
    switch (screen_) {
    case Screen::RoomList: list_input(in); return;
    case Screen::JoinCode: code_input(in); return;
    case Screen::Room: room_input(in); return;
    case Screen::Quick:
        if (in == In::Circle || in == In::Cross) {
            if (!ticket_.empty()) send(Purpose::QuickCancel, req_quick_cancel(ticket_, token_));
            ticket_.clear(), token_.clear();
            log("quick_cancel");
            close();
        }
        return;
    case Screen::Recent:
        if (in == In::Circle || in == In::Cross) close();
        return;
    case Screen::Rematch:
        if (in == In::Left || in == In::Right || in == In::Up || in == In::Down) { focus_ = 1 - focus_; return; }
        if (in == In::Circle || (in == In::Cross && focus_ == 1)) { log("rematch_declined"); close(); return; }
        if (in == In::Cross) {
            const bool offered = rm_offered_;
            open_rematch(rm_sid_, rm_host_);
            log("rematch_yes", {{"offered", offered ? "1" : "0"}});
        }
        return;
    default: return;
    }
}

inline FlowView Flow::view() const
{
    FlowView v;
    v.screen = screen_;
    v.busy = busy_;
    switch (screen_) {
    case Screen::RoomList: {
        v.key = "lobby_list";
        v.title = "Room List";
        v.status = mode_name(cfg_.who.mode);
        if (!list_loaded_) v.busy = "Looking for rooms...";
        else if (list_.empty()) v.body = "No open rooms right now. Create one, and a friend can join it.";
        for (int i = 0; i < static_cast<int>(list_.size()); i++) {
            const Room& r = list_[i];
            Row row;
            row.label = display_name(r.name, kRoomNameMax, "Room");
            const std::string region = display_name(r.region, 8, "");
            std::string val = region.empty() ? std::string() : region + "   ";
            val += mode_name(r.mode);
            val += r.state == RoomState::Open ? "   " + std::to_string(r.players()) + "/2" : "   Full";
            row.value = val;
            row.enabled = r.state == RoomState::Open;
            row.focused = i == focus_ && dlg_ == Dlg::None;
            v.rows.push_back(std::move(row));
        }
        v.help = "Cross: join.  Triangle: refresh.  Circle: back.";
        break;
    }
    case Screen::JoinCode:
        v.key = "lobby_code";
        v.title = "Join by Code";
        v.code = code_;
        v.keys = code_keys();
        v.key_row = key_row_, v.key_col = key_col_;
        v.help = code_msg_.empty() ? "Cross: type.  Square: delete.  OPTIONS: join.  Circle: back.  Keyboard: type or paste (Ctrl+V), Enter joins." : code_msg_;
        v.notice = !code_msg_.empty();
        break;
    case Screen::Room: {
        v.key = "lobby_room";
        if (!in_room() && (rm_wait_ || waiting(Purpose::Rematch))) {   // a rematch on its way: no room to show yet
            v.title = "Rematch";
            v.help = rm_wait_ ? "Circle: stop waiting." : "";
            break;
        }
        v.title = display_name(room_.name, kRoomNameMax, "Room");
        const std::string code = code_valid(room_.code) ? room_.code : std::string();   // server text, checked (N3)
        if (!code.empty() && !rm_room_)
            v.status = "Code " + code + (copied_room_ == room_.id ? " (copied)" : "") + "   " + mode_name(room_.mode);
        else if (rm_room_)
            v.status = mode_name(room_.mode);
        const bool two = room_.players() == 2;
        if (in_room() && rm_room_)   // Ready is never automatic after a rematch: the text says to press it
            v.body = two ? kRematchRoomTwoText : kRematchRoomAloneText;
        else if (in_room())
            v.body = two ? "Both players press Ready to start. The game restarts into the online match."
                         : (code.empty() ? std::string("Waiting for a player.")
                                         : "Waiting for a player. Give your friend the code " + code + ".");
        // Before the match there is no direct path: the two players' round trips to the meeting server, summed, shown
        // as "about" (only once the room carries both; a Worker without the field sends neither).
        if (in_room() && two) {
            const int about = room_ping_about(room_);
            if (about >= 0) v.body += "  " + room_ping_text(about);
        }
        // The name in the label column, the state in the value column: a name can never pass for a state (LOBBY_REVIEW F8).
        for (int s = 0; s < 2; s++) {
            Row row;
            const Slot& sl = room_.slots[s];
            if (!sl.present) {
                row.label = "Waiting for a player...";
            } else {
                row.label = display_name(sl.name, kNameMax, "Player");
                row.value = std::string(s == room_.you ? "You, " : "") + (sl.ready ? "Ready" : "Not ready");
            }
            row.enabled = false;
            v.rows.push_back(std::move(row));
        }
        const int me = room_.you < 0 ? 0 : room_.you;
        v.rows.push_back(Row{"Ready", room_.slots[me].ready ? "Yes" : "No", focus_ == 0 && dlg_ == Dlg::None, in_room()});
        v.rows.push_back(Row{"Leave room", "", focus_ == 1 && dlg_ == Dlg::None, true});
        v.help = "Cross: choose.  Circle: leave the room.";
        break;
    }
    case Screen::Quick:
        v.key = "lobby_quick";
        v.title = "Quick Match";
        v.status = mode_name(cfg_.who.mode);
        if (busy_.empty()) v.busy = "Looking for a player on your version...";
        v.help = "Circle: stop looking.";
        break;
    case Screen::Rematch: {
        v.key = "lobby_rematch";
        v.title = "J-Stars Online";
        v.dialog = true;
        const std::string other = display_name(rm_other_, kNameMax, "The other player");
        v.dialog_title = rm_offered_ ? other + " wants a rematch" : "The online match ended";
        v.dialog_text = {rm_offered_ ? std::string("Play again with the same player?") : std::string("Play the same player again?")};
        v.buttons = {Button{rm_offered_ ? "Accept" : "Rematch", focus_ == 0}, Button{"Back to the lobby", focus_ == 1}};
        v.help = "Cross: choose.  Circle: back to the lobby.";
        break;
    }
    case Screen::Recent:
        v.key = "lobby_recent";
        v.title = "Recent Players";
        if (!cfg_.recent_on) v.body = "Recent Players is not kept in this build yet.";
        else if (cfg_.recent.empty()) v.body = "No players yet. Players you meet online show here.";
        for (const auto& r : cfg_.recent) v.rows.push_back(Row{display_name(r.name, kNameMax, "Player"), r.when + "   " + r.mode, false, false});
        v.help = "Circle: back.";
        break;
    case Screen::Connecting: {
        v.key = "lobby_connecting";
        v.title = "Connecting";
        v.connecting = "Starting the online match...";
        if (!handoff_written_) v.help = "Circle: cancel.";
        break;
    }
    default: break;
    }
    if (dlg_ != Dlg::None) {
        v.dialog = true;
        switch (dlg_) {
        case Dlg::Error: v.dialog_title = dlg_title_; v.dialog_text = {dlg_text_}; break;
        case Dlg::ConfirmLeave:
            v.dialog_title = "Leave the room?";
            v.dialog_text = {room_.players() == 2 ? "The other player stays and waits for someone new." : "The room closes."};
            break;
        case Dlg::Privacy:
            v.dialog_title = "Who can join?";
            v.dialog_text = {"Anyone: your room shows in the Room List.", "Only with the code: give the code to a friend."};
            break;
        default: break;
        }
        const auto b = dialog_buttons();
        for (int i = 0; i < static_cast<int>(b.size()); i++) v.buttons.push_back(Button{b[i], i == dlg_btn_});
    }
    return v;
}

} // namespace JStars::Online::Lobby

#endif
