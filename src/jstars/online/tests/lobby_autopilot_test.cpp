// SPDX-FileCopyrightText: Copyright 2026 jamesdwise45-spec
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Host test of src/jstars/online/lobby_autopilot.h (TEST ONLY lobby autopilot) against the mock meeting Worker: two
// autopilot clients drive create (code only, "autotest") -> code.txt -> join by code -> ready -> session start -> the
// hand-off files (written and read back the way the game and the launcher do) -> the launcher's return relaunch ->
// step 2 rematch -> second session start -> stop. Also: the launcher's per-start variables (nothing test-only leaks,
// pad-script variables included), the code wait limit, error dialogs, Off never acts. No game, no network.
#include "../lobby_autopilot.h"
#include "mock_worker.h"

#include <cstdio>
#include <map>
#include <memory>
#include <string>

static int fails = 0, checks = 0;
#define CHECK(c, what)                                                                                                 \
    do {                                                                                                               \
        checks++;                                                                                                      \
        if (!(c)) {                                                                                                    \
            std::printf("FAIL line %d: %s (%s)\n", __LINE__, what, #c);                                                \
            fails++;                                                                                                   \
        }                                                                                                              \
    } while (0)

using namespace JStars::Online::Lobby;

static MockWorker::Server g_srv;
static int64_t g_now = 0;
static std::optional<std::string> g_code_file;   // the shared <dir>/code.txt
static std::optional<std::string> g_room_file;   // the shared <dir>/room.txt (list)

using Env = std::map<std::string, std::string>;

static ApConfig config_of(const Env& env)
{
    return autopilot_config([&](const char* k) -> const char* {
        auto it = env.find(k);
        return it == env.end() || it->second.empty() ? nullptr : it->second.c_str();
    });
}

// One game: the lobby controller's glue around the autopilot (lobby_controller.cpp AutopilotTick).
struct Game {
    std::string pid, name;
    Autopilot ap;
    std::unique_ptr<Flow> flow;
    std::vector<Handoff> handoffs;
    std::vector<std::string> handoff_files;   // lobby_handoff.json as written
    std::vector<std::string> log;
    std::vector<std::string> shots;
    Game(const std::string& p, const std::string& n, ApConfig c)
        : pid(p), name(n), ap(std::move(c), Autopilot::Files{[](const std::string& code) {
                                                                  g_code_file = code + "\n";
                                                                  return true;
                                                              },
                                                              [] { return g_code_file; },
                                                              [](const std::string& id) {
                                                                  g_room_file = id + "\r\n";
                                                                  return true;
                                                              },
                                                              [] { return g_room_file; }}) {}
    void pump()
    {
        if (!flow) return;
        for (int guard = 0; guard < 50; guard++) {
            auto outs = flow->take();
            if (outs.empty()) return;
            for (auto& o : outs) {
                if (o.kind == OutKind::Http) {
                    g_srv.now_ms = g_now;
                    const auto a = g_srv.handle(o.req.method, o.req.path, o.req.body);
                    flow->reply(o.id, a.first, a.second);
                } else if (o.kind == OutKind::Handoff) {
                    Handoff h = o.handoff;
                    h.launch_id = "0123456789abcdef";
                    h.made_ms = g_now;
                    handoffs.push_back(h);
                    handoff_files.push_back(handoff_json(h));
                }
            }
        }
    }
    void open(Entry e, const std::string& sid = {}, bool offer = false)
    {
        FlowConfig c;
        c.who = Who{pid, name, Mode::Enhanced, "b1"};
        c.signal_url = "https://meet.example.workers.dev";
        c.room_name = kAutopilotRoomName;
        flow = std::make_unique<Flow>(std::move(c));
        flow->tick(g_now);
        if (sid.empty()) flow->open(e);
        else if (offer) flow->open_rematch_offer(sid, true);
        else flow->open_rematch(sid, ap.config().role == ApRole::Host);   // as the glue does
        pump();
    }
    void frame()
    {
        if (flow) { flow->tick(g_now); pump(); }
        switch (ap.tick(g_now, flow.get())) {
        case ApDo::OpenCreate: open(Entry::CreateRoom); break;
        case ApDo::OpenJoin: open(Entry::JoinCode); break;
        case ApDo::OpenRematch: open(Entry::Recent, ap.config().sid); break;
        case ApDo::OpenRematchOffer: open(Entry::Recent, ap.config().sid, true); break;
        case ApDo::OpenQuick: open(Entry::QuickMatch); break;
        case ApDo::OpenList: open(Entry::RoomList); break;
        default: break;
        }
        pump();
        for (auto& l : ap.take_log()) log.push_back(l);
        for (auto& x : ap.take_shots()) shots.push_back(x);
    }
};

static bool has(const std::vector<std::string>& log, const std::string& part)
{
    for (const auto& l : log)
        if (l.find(part) != std::string::npos) return true;
    return false;
}

static void run(std::initializer_list<Game*> gs, int64_t ms)
{
    const int64_t end = g_now + ms;
    while (g_now < end) {
        g_now += 250;
        for (Game* g : gs) g->frame();
    }
}

static std::string val(const std::vector<std::pair<std::string, std::string>>& e, const std::string& k, bool* listed = nullptr)
{
    for (const auto& kv : e)
        if (kv.first == k) {
            if (listed) *listed = true;
            return kv.second;
        }
    if (listed) *listed = false;
    return "<absent>";
}

int main()
{
    const std::string pa = "aaaa1111aaaa1111aaaa1111aaaa1111", pb = "bbbb2222bbbb2222bbbb2222bbbb2222";

    // ---- the launcher's variables per start ----------------------------------------------------------------------
    Env launcher_env = {{kEnvAutopilot, "host"}, {kEnvAutopilotDir, "D:\\pair\\ap"}, {kEnvAutopilotRematch, "1"},
                        {"JSTARS_PAD_SCRIPT", "x.txt"}};
    ApLauncher la;
    la.cfg = config_of(launcher_env);
    CHECK(la.cfg.role == ApRole::Host && la.cfg.rematch && la.cfg.step == 1, "launcher reads its autopilot");
    {
        const auto e = autopilot_env(la, ApStart::Lobby, false);
        CHECK(val(e, kEnvAutopilot) == "host" && val(e, kEnvAutopilotStep) == "1" && val(e, kEnvAutopilotDir) == "D:\\pair\\ap",
              "first lobby game: step 1");
        bool listed = false;
        CHECK(val(e, "JSTARS_PAD_SCRIPT", &listed).empty() && listed, "first lobby game: the launcher's pad script is cleared");
        CHECK(val(e, kEnvAutopilotLinkScript, &listed).empty() && listed, "the link script never reaches a game by name");
    }
    {
        la.link_script = "D:\\pair\\marks.txt";
        const auto eh = autopilot_env(la, ApStart::Link, true), ej = autopilot_env(la, ApStart::Link, false);
        for (const auto* e : {&eh, &ej}) {
            bool listed = false;
            CHECK(val(*e, kEnvAutopilot, &listed).empty() && listed, "linked relaunch: no lobby autopilot");
            CHECK(val(*e, kEnvAutopilotDir).empty() && val(*e, kEnvAutopilotStep).empty() && val(*e, kEnvAutopilotSid).empty(),
                  "linked relaunch: no autopilot folder / step / sid");
            CHECK(val(*e, "JSTARS_PAD_SCRIPT") == "D:\\pair\\marks.txt", "linked relaunch: only the link script as pad script");
            CHECK(val(*e, "JSTARS_INPUT_REPLAY", &listed).empty() && listed && val(*e, "JSTARS_INPUT_LOG").empty() &&
                      val(*e, "JSTARS_ZERO_WATCH").empty(),
                  "linked relaunch: pad-script companions cleared");
        }
        CHECK(val(eh, kEnvAutopilotLeaveS) == "8" && val(ej, kEnvAutopilotLeaveS).empty(), "only the linked host leaves");
        // "{role}": the linked game's script follows its real link role, not the launcher folder (a rematch or a
        // Quick Match may make the host folder's game the joiner)
        la.link_script = "D:/pair/link_{role}.txt";
        CHECK(val(autopilot_env(la, ApStart::Link, true), "JSTARS_PAD_SCRIPT") == "D:/pair/link_host.txt", "{role} -> host");
        CHECK(val(autopilot_env(la, ApStart::Link, false), "JSTARS_PAD_SCRIPT") == "D:/pair/link_join.txt", "{role} -> join");
        CHECK(link_script_for("a_{role}/b_{role}.txt", false) == "a_join/b_join.txt", "every {role} replaced");
        CHECK(link_script_for("plain.txt", true) == "plain.txt", "no token: unchanged");
        la.link_script.clear();
        CHECK(val(autopilot_env(la, ApStart::Link, true), "JSTARS_PAD_SCRIPT").empty(),
              "no link script: the launcher's pad script does not leak into the linked relaunch");
    }
    {
        la.returns = 1;
        la.last_sid = "0123456789abcdef0123456789abcdef";
        const auto e = autopilot_env(la, ApStart::Return, true);
        CHECK(val(e, kEnvAutopilot) == "host" && val(e, kEnvAutopilotStep) == "2" && val(e, kEnvAutopilotSid) == la.last_sid,
              "first return: step 2 with the session to rematch");
        la.returns = 2;
        const auto e2 = autopilot_env(la, ApStart::Return, true);
        CHECK(val(e2, kEnvAutopilot).empty() && val(e2, kEnvAutopilotStep).empty(), "second return: the autopilot stopped");
        la.returns = 1;
        la.cfg.rematch = false;
        CHECK(val(autopilot_env(la, ApStart::Return, true), kEnvAutopilot).empty(), "no rematch asked: no step 2");
    }
    {
        ApLauncher off;   // not a test run: the launcher passes nothing test-only on, whatever it inherited
        for (ApStart k : {ApStart::Lobby, ApStart::Link, ApStart::Return}) {
            const auto e = autopilot_env(off, k, true);
            bool all_clear = true;
            for (const auto& kv : e) all_clear = all_clear && kv.second.empty();
            CHECK(all_clear && e.size() == autopilot_strip_vars().size(), "autopilot off: every test variable cleared");
        }
        CHECK(config_of({{kEnvAutopilot, "host"}}).role == ApRole::Off, "no folder: off");
        CHECK(config_of({{kEnvAutopilot, "yes"}, {kEnvAutopilotDir, "d"}}).role == ApRole::Off, "unknown role: off");
        CHECK(config_of({}).role == ApRole::Off, "unset: off");
        CHECK(config_of({{kEnvAutopilot, "join"}, {kEnvAutopilotDir, "d"}, {kEnvAutopilotStep, "7"}}).step == 3,
              "unknown step: nothing to do");
    }

    // ---- off: the autopilot never acts ----------------------------------------------------------------------------
    {
        Game g(pa, "A", ApConfig{});
        run({&g}, 5000);
        CHECK(!g.flow && g.log.empty() && g_srv.calls == 0, "off: no flow, no log, no request");
    }

    // ---- step 1: host and joiner through the mock Worker ----------------------------------------------------------
    ApConfig hc = config_of({{kEnvAutopilot, "host"}, {kEnvAutopilotDir, "d"}, {kEnvAutopilotRematch, "1"}});
    ApConfig jc = config_of({{kEnvAutopilot, "join"}, {kEnvAutopilotDir, "d"}, {kEnvAutopilotRematch, "1"}});
    Game host(pa, "A", hc), join(pb, "B", jc);
    run({&join}, 3000);   // the joiner starts first: it waits for code.txt
    CHECK(!join.flow && !join.ap.done() && join.log.empty(), "joiner waits quietly for the code");
    run({&host, &join}, 40000);
    CHECK(has(host.log, "step 1: Create Room (code only, \"autotest\")"), "host: Create Room");
    CHECK(has(host.log, "privacy: only with the code"), "host: code-only room");
    CHECK(host.flow && host.flow->room().name == "autotest", "the room is named autotest");
    CHECK(g_code_file && g_code_file->substr(0, 6) == host.ap.code() && host.ap.code().size() == 6, "code.txt holds the room code");
    CHECK(has(join.log, "step 1: code " + host.ap.code() + " read"), "joiner read the code");
    CHECK(has(host.log, "Ready") && has(join.log, "Ready"), "both pressed Ready");
    CHECK(host.shots.size() == 1 && host.shots[0] == "room_two" && join.shots.size() == 1 && join.shots[0] == "room_two",
          "one room-page shot each with both players in (no ping without the Worker's rtt field)");
    CHECK(has(host.log, "shot room_two (room page)") && has(host.log, "no room ping within 14 s"), "shot and ping wait logged");
    CHECK(host.handoffs.size() == 1 && join.handoffs.size() == 1, "both got the hand-off");
    CHECK(host.ap.done() && join.ap.done() && !host.ap.failed() && !join.ap.failed(), "step 1 done on both");
    CHECK(has(host.log, "session start (host)") && has(join.log, "session start (join)"), "session start logged with roles");
    std::string sid;
    if (host.handoffs.size() == 1 && join.handoffs.size() == 1) {
        // the files the launcher reads: both parse, opposite roles, one session
        Handoff hh, jh;
        CHECK(parse_handoff(host.handoff_files[0], "0123456789abcdef", g_now, &hh) == "" &&
                  parse_handoff(join.handoff_files[0], "0123456789abcdef", g_now, &jh) == "",
              "both hand-off files read back");
        CHECK(hh.kind == HandoffKind::Link && jh.kind == HandoffKind::Link && hh.host && !jh.host && hh.sid == jh.sid &&
                  hh.nonce == jh.nonce,
              "hand-offs: one session, opposite roles");
        sid = hh.sid;
        // the linked relaunch's variables come from the hand-off: autostart charsel, the join side through the ladder
        const auto ej = handoff_env(jh);
        CHECK(val(ej, "JSTARS_NETPLAY") == "join:lobby" && val(ej, kEnvAutostart) == "charsel" && val(ej, kEnvSid) == sid,
              "linked relaunch: JSTARS_NETPLAY_AUTOSTART from the hand-off");
    }
    const size_t hl = host.log.size(), jl = join.log.size();
    run({&host, &join}, 10000);
    CHECK(host.log.size() == hl && join.log.size() == jl, "after step 1 the autopilot is quiet");

    // ---- the launcher's return relaunch -> step 2: Rematch once, Ready, second session start ----------------------
    {
        ApLauncher lh, lj;
        lh.cfg = hc, lj.cfg = jc;
        lh.returns = lj.returns = 1;
        lh.last_sid = lj.last_sid = sid;
        Env eh, ej;
        for (auto& kv : autopilot_env(lh, ApStart::Return, true)) eh[kv.first] = kv.second;
        for (auto& kv : autopilot_env(lj, ApStart::Return, false)) ej[kv.first] = kv.second;
        // the other side is the rematch room's host this time: the joiner of step 1 asks first
        Game h2(pa, "A", config_of(eh)), j2(pb, "B", config_of(ej));
        CHECK(h2.ap.config().step == 2 && j2.ap.config().sid == sid, "step 2 from the return's variables");
        run({&j2}, 1000);
        run({&h2, &j2}, 40000);
        CHECK(has(h2.log, "step 2: Rematch") && has(j2.log, "step 2: Rematch"), "both pressed Rematch");
        CHECK(h2.flow && j2.flow && h2.flow->room().id == j2.flow->room().id, "rematch: one room");
        CHECK(h2.handoffs.size() == 1 && j2.handoffs.size() == 1 && h2.handoffs[0].sid == j2.handoffs[0].sid &&
                  h2.handoffs[0].sid != sid && h2.handoffs[0].host != j2.handoffs[0].host,
              "rematch: a new session, opposite roles");
        CHECK(h2.ap.done() && j2.ap.done() && !h2.ap.failed() && !j2.ap.failed(), "step 2 done");
        CHECK(!has(h2.log, "Create Room") && !has(j2.log, "Join by Code"), "step 2 does not make a new room by code");

        // the second return: the launcher passes nothing, the game's autopilot is off
        lh.returns = 2;
        Env e3;
        for (auto& kv : autopilot_env(lh, ApStart::Return, true)) e3[kv.first] = kv.second;
        CHECK(config_of(e3).role == ApRole::Off, "after the rematch the autopilot stops");
    }

    // ---- REMATCH=late: the joiner chooses Rematch first; the host sees "<name> wants a rematch", keeps seeing it,
    //      and accepts after 15 s; one room, host slot 0, a new session with the same sides -----------------------------
    {
        const std::string sid2 = "c0ffee00c0ffee00c0ffee00c0ffee00";
        g_srv.stubs[sid2] = MockWorker::Server::Stub{{pa, pb}, {}, {}};   // a finished session of A (host) and B
        ApLauncher lh, lj;
        lh.cfg = hc, lj.cfg = jc;
        lh.cfg.rematch_late = lj.cfg.rematch_late = true;
        lh.returns = lj.returns = 1;
        lh.last_sid = lj.last_sid = sid2;
        Env eh, ej;
        for (auto& kv : autopilot_env(lh, ApStart::Return, true)) eh[kv.first] = kv.second;
        for (auto& kv : autopilot_env(lj, ApStart::Return, false)) ej[kv.first] = kv.second;
        CHECK(eh[kEnvAutopilotRematch] == "late" && config_of(eh).rematch_late && config_of(eh).rematch,
              "launcher passes REMATCH=late on");
        Game h3(pa, "A", config_of(eh)), j3(pb, "B", config_of(ej));
        run({&h3, &j3}, 1000);
        CHECK(h3.flow && h3.flow->screen() == Screen::Rematch && !j3.flow->in_room(), "late: host on the dialog, joiner waits");
        run({&h3, &j3}, 13000);
        CHECK(h3.flow->screen() == Screen::Rematch && has(h3.log, "rematch late: offer seen") &&
                  !has(h3.log, "rematch late: Accept"),
              "late: the host sees the offer and still waits");
        run({&h3, &j3}, 45000);
        CHECK(has(h3.log, "rematch late: Accept"), "late: the host accepts");
        CHECK(h3.flow->in_room() && h3.flow->room().you == 0 && j3.flow->in_room() && j3.flow->room().you == 1 &&
                  h3.flow->room().id == j3.flow->room().id,
              "late: one room, the host in slot 0");
        CHECK(h3.handoffs.size() == 1 && j3.handoffs.size() == 1 && h3.handoffs[0].host && !j3.handoffs[0].host,
              "late: a new session, same sides");
        CHECK(h3.ap.done() && j3.ap.done() && !h3.ap.failed() && !j3.ap.failed(), "late: step 2 done");
        // no offer ever (the joiner never comes): the host fails after 60 s with a plain line
        const std::string sid3 = "c0ffee11c0ffee11c0ffee11c0ffee11";
        g_srv.stubs[sid3] = MockWorker::Server::Stub{{pa, pb}, {}, {}};
        lh.last_sid = sid3;
        Env e4;
        for (auto& kv : autopilot_env(lh, ApStart::Return, true)) e4[kv.first] = kv.second;
        Game h4(pa, "A", config_of(e4));
        run({&h4}, kAutopilotLateOfferMs + 1000);
        CHECK(h4.ap.failed() && has(h4.log, "FAILED: rematch late: no \"wants a rematch\" offer within 60 s"),
              "late: no offer -> a clean failure");
    }

    // ---- step 2 without REMATCH=1, or without a session: stops / fails, sends nothing -------------------------------
    {
        const int calls = g_srv.calls;
        Game g(pa, "A", config_of({{kEnvAutopilot, "host"}, {kEnvAutopilotDir, "d"}, {kEnvAutopilotStep, "2"}}));
        run({&g}, 2000);
        CHECK(g.ap.done() && !g.ap.failed() && has(g.log, "nothing left to do") && !g.flow && g_srv.calls == calls,
              "step 2 without rematch: stops");
        Game f(pa, "A",
               config_of({{kEnvAutopilot, "host"}, {kEnvAutopilotDir, "d"}, {kEnvAutopilotStep, "2"}, {kEnvAutopilotRematch, "1"}}));
        run({&f}, 2000);
        CHECK(f.ap.failed() && has(f.log, "FAILED: step 2: no session to rematch") && g_srv.calls == calls,
              "step 2 without a session id: fails, sends nothing");
    }

    // ---- the joiner's 120 s limit; a wrong code ends in a logged failure ------------------------------------------
    {
        g_code_file.reset();
        Game j(pb, "B", jc);
        run({&j}, 119000);
        CHECK(!j.ap.done(), "still waiting at 119 s");
        run({&j}, 2000);
        CHECK(j.ap.failed() && has(j.log, "FAILED: no code in code.txt after 120 s") && !j.flow, "gives up at 120 s");

        g_code_file = std::string("ZZZZZ9\n");
        Game w(pb, "B", jc);
        run({&w}, 5000);
        CHECK(w.ap.failed() && has(w.log, "FAILED: lobby dialog"), "wrong code: the lobby's error is logged as a failure");
        g_code_file = std::string("not a code");
        Game v(pb, "B", jc);
        run({&v}, 3000);
        CHECK(!v.ap.done() && !v.flow, "an unreadable code.txt is not used (waits on)");
    }

    // ---- quick: both sides Quick Match (Enhanced), paired, Ready, session start ---------------------------------------
    {
        const ApConfig qa = config_of({{kEnvAutopilot, "quick"}, {kEnvAutopilotDir, "d"}, {kEnvAutopilotSide, "host"}});
        const ApConfig qb = config_of({{kEnvAutopilot, "quick"}, {kEnvAutopilotDir, "d"}, {kEnvAutopilotSide, "join"}});
        CHECK(qa.entry == ApEntry::Quick && qa.role == ApRole::Host && qb.role == ApRole::Join, "quick: config with sides");
        CHECK(config_of({{kEnvAutopilot, "quick"}, {kEnvAutopilotDir, "d"}}).role == ApRole::Host, "quick: no side = host");
        Game a("aaaa3333aaaa3333aaaa3333aaaa3333", "A", qa), b("bbbb4444bbbb4444bbbb4444bbbb4444", "B", qb);
        run({&a}, 2000);
        run({&a, &b}, 45000);
        CHECK(has(a.log, "step 1: Quick Match (host side)") && has(b.log, "step 1: Quick Match (join side)"), "quick: both opened Quick Match");
        CHECK(has(a.log, "quick matched: room") && has(b.log, "quick matched: room"), "quick: paired (log line)");
        CHECK(a.flow && b.flow && a.flow->room().id == b.flow->room().id, "quick: one room");
        CHECK(a.handoffs.size() == 1 && b.handoffs.size() == 1 && a.handoffs[0].sid == b.handoffs[0].sid &&
                  a.handoffs[0].host != b.handoffs[0].host,
              "quick: one session, opposite roles");
        CHECK(a.ap.done() && b.ap.done() && !a.ap.failed() && !b.ap.failed(), "quick: done");
        CHECK(has(a.log, "session start (") && has(b.log, "session start ("), "quick: session start logged");
        CHECK(!has(a.log, "Create Room") && !has(b.log, "Join by Code") && !has(a.log, "code.txt"), "quick: no room by code");

        // nobody else looking: the logged failure after 180 s
        Game lone("cccc5555cccc5555cccc5555cccc5555", "C", qa);
        run({&lone}, 179000);
        CHECK(!lone.ap.done(), "quick: still looking at 179 s");
        run({&lone}, 2000);
        CHECK(lone.ap.failed() && has(lone.log, "FAILED: Quick Match found nobody within 180 s"), "quick: gives up at 180 s");

        // the launcher passes quick on with the side; the rematch side follows the session's real role
        ApLauncher l;
        l.cfg = qb;
        auto e = autopilot_env(l, ApStart::Lobby, false);
        CHECK(val(e, kEnvAutopilot) == "quick" && val(e, kEnvAutopilotSide) == "join" && val(e, kEnvAutopilotStep) == "1",
              "launcher: quick and the side for the first lobby game");
        l.cfg.rematch = true;
        l.returns = 1;
        l.last_sid = "0123456789abcdef0123456789abcdef";
        l.last_host = true;
        e = autopilot_env(l, ApStart::Return, false);
        CHECK(val(e, kEnvAutopilot) == "quick" && val(e, kEnvAutopilotSide) == "host" && val(e, kEnvAutopilotStep) == "2",
              "launcher: quick rematch uses the session's role (host)");
        CHECK(config_of([&] { Env m; for (auto& kv : e) m[kv.first] = kv.second; m[kEnvAutopilotDir] = "d"; return m; }()).role ==
                  ApRole::Host,
              "the step-2 game reads that side");
    }

    // ---- list: the host makes a public room, the joiner finds it in Room List and joins it ----------------------------
    {
        CHECK(config_of({{kEnvAutopilot, "list"}, {kEnvAutopilotDir, "d"}}).role == ApRole::Off, "list without a side: off");
        const ApConfig la_ = config_of({{kEnvAutopilot, "list"}, {kEnvAutopilotDir, "d"}, {kEnvAutopilotSide, "host"}});
        const ApConfig lb_ = config_of({{kEnvAutopilot, "list"}, {kEnvAutopilotDir, "d"}, {kEnvAutopilotSide, "join"}});
        CHECK(la_.entry == ApEntry::List && la_.role == ApRole::Host && lb_.role == ApRole::Join, "list: config");
        // another public room is listed already: the joiner must pick the host's, not the first row
        Game other("eeee7777eeee7777eeee7777eeee7777", "E", la_);
        other.open(Entry::CreateRoom);
        other.flow->input(In::Cross);   // Anyone can join
        other.pump();
        CHECK(other.flow->in_room(), "list: a decoy public room exists");
        g_room_file.reset();
        g_srv.room_rtt = true;   // a Worker with the room ping: the second shot shows "Ping about"
        Game a("aaaa6666aaaa6666aaaa6666aaaa6666", "A", la_), b("bbbb6666bbbb6666bbbb6666bbbb6666", "B", lb_);
        run({&b}, 3000);
        CHECK(!b.flow && !b.ap.done() && b.log.empty(), "list: the joiner waits quietly for room.txt");
        run({&a, &b}, 45000);
        CHECK(has(a.log, "step 1: Create Room (anyone can join, \"autotest\")") && has(a.log, "privacy: anyone can join"),
              "list: host made a public room");
        CHECK(a.flow && g_room_file && g_room_file->find(a.flow->room().id) == 0, "list: room.txt holds the room id");
        CHECK(has(a.log, "written to room.txt"), "list: host logged room.txt");
        CHECK(has(b.log, "step 1: room ") && has(b.log, "; Room List"), "list: joiner read room.txt");
        CHECK(has(b.log, "listed after") && has(b.log, "; join"), "list: joiner found the room (log line)");
        CHECK(b.flow && a.flow && b.flow->room().id == a.flow->room().id && b.flow->room().id != other.flow->room().id,
              "list: joined the host's room, not the decoy");
        CHECK(a.handoffs.size() == 1 && b.handoffs.size() == 1 && a.handoffs[0].host && !b.handoffs[0].host,
              "list: session start, host is host");
        CHECK(a.ap.done() && b.ap.done() && !a.ap.failed() && !b.ap.failed(), "list: done");
        CHECK(!has(a.log, "code.txt") && !has(b.log, "Join by Code"), "list: no code used");
        CHECK(a.shots == std::vector<std::string>({"room_two", "room_ping"}) &&
                  b.shots == std::vector<std::string>({"room_two", "room_ping"}),
              "room page shots: both players in, then with the ping");
        g_srv.room_rtt = false;

        // the room shows up late: the joiner refreshes until it is listed
        g_room_file = std::string("0123456789ab\n");
        Game late("bbbb8888bbbb8888bbbb8888bbbb8888", "L", lb_);
        run({&late}, 12000);
        CHECK(has(late.log, "room not listed yet") && !late.ap.done(), "list: refreshes while the room is missing");
        run({&late}, 110000);
        CHECK(late.ap.failed() && has(late.log, "FAILED: room 0123456789ab not listed within 120 s"), "list: gives up at 120 s");
        g_room_file.reset();
        Game none("bbbb9999bbbb9999bbbb9999bbbb9999", "N", lb_);
        run({&none}, 121000);
        CHECK(none.ap.failed() && has(none.log, "FAILED: no room id in room.txt after 120 s") && !none.flow,
              "list: no room.txt in 120 s");
        // the launcher passes list on with the side
        ApLauncher l;
        l.cfg = la_;
        const auto e = autopilot_env(l, ApStart::Lobby, true);
        CHECK(val(e, kEnvAutopilot) == "list" && val(e, kEnvAutopilotSide) == "host", "launcher: list and the side");
        bool listed = false;
        CHECK(val(autopilot_env(ApLauncher{}, ApStart::Lobby, true), kEnvAutopilotSide, &listed).empty() && listed,
              "off: the side variable is cleared too");
    }

    // ---- the log lines name steps, rooms and codes only --------------------------------------------------------------
    CHECK(!has(host.log, "\"A\"") && !has(join.log, "\"B\""), "no player names in the autopilot log");

    std::printf("lobby_autopilot_test: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
