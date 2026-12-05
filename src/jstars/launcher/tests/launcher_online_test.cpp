// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// launcher_online_test.cpp -- the launcher's online 1v1 pages: the netplay environment built from
// one profile (and cleared for offline play), the host's address choice (VPN first, this PC never
// first), the Host / Join / Hosting / Joining pages driven by pad and keyboard, the join code check
// with the game's real decoder (net/join_code.cpp), what the game's log says about the link and the
// plain end reasons, and the Check this PC page. Scratch folder: the last argument (unused).

#include <algorithm>
#include <cctype>
#include <map>
#include <string>
#include <vector>

#include "jstars/launcher/join_check.h"
#include "jstars/launcher/launcher_model.h"
#include "jstars/launcher/launcher_session.h"
#include "jstars/netcore/tests/check.h"

// the game's own join code reader and writer (pure; no other launcher test links it)
#include "jstars/net/join_code.cpp"
#include "jstars/net/traversal/ladder_code.cpp"
#include "jstars/net/traversal/wire.cpp"

using namespace JStars::Launcher;
namespace S = JStars::Launcher::Session;

namespace {

std::map<std::string, std::string> EnvMap(const S::NetplayProfile& p) {
    std::map<std::string, std::string> m;
    for (const auto& [k, v] : S::NetplayEnv(p)) {
        m[k] = v;
    }
    return m;
}

int RowIndex(const View& v, RowId id) {
    for (size_t i = 0; i < v.rows.size(); ++i)
        if (v.rows[i].id == id) return int(i);
    return -1;
}

RowId Focused(const View& v) {
    for (const auto& r : v.rows)
        if (r.focused) return r.id;
    return RowId::Back;
}

const RowView* Row(const View& v, RowId id) {
    const int i = RowIndex(v, id);
    return i < 0 ? nullptr : &v.rows[size_t(i)];
}

bool Contains(const std::string& s, const char* part) {
    return s.find(part) != std::string::npos;
}

std::string HostCode(uint8_t a, uint8_t b, uint8_t c, uint8_t d, uint16_t port, uint64_t nonce) {
    JStars::Net::JoinInfo ji;
    ji.host = JStars::Net::NetAddress::V4(a, b, c, d, port);
    ji.nonce = nonce;
    return JStars::Net::EncodeJoinCode(ji);
}

Settings Ready() {
    Settings s;
    s.game_dir = "D:\\g";
    return s;
}

ModelConfig Config() {
    ModelConfig c;
    c.build_label = "tb1-test";
    c.check_code = &JoinCheck;
    return c;
}

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);

    // ---- the netplay environment: one profile, one place ----------------------------------------
    {
        S::NetplayProfile p = S::TestNetplayDefaults();
        CHECK(p.window == 8 && p.det_time && p.load_sync == 1 && p.epoch_s == 1764800000ull,
              "test defaults are today's working set");
        CHECK(p.role == S::NetplayProfile::Role::Off && p.port == 31415, "off, port 31415");

        auto off = EnvMap(p);
        CHECK(!off.empty() && std::all_of(off.begin(), off.end(), [](const auto& kv) { return kv.second.empty(); }),
              "offline: every netplay variable is cleared");
        CHECK(off.count("JSTARS_NETPLAY") && off.count("JSTARS_NETPLAY_HOST_IP") && off.count("JSTARS_FIGHTSTATE") &&
                  off.count("JSTARS_NETPLAY_EPOCH") && off.count("JSTARS_NETPLAY_TEST_LAG_MS"),
              "offline clears the switches a developer shell may hold");

        p.role = S::NetplayProfile::Role::Host;
        p.host_ip = "100.101.102.103";
        p.code_file = "C:\\s\\join_code.txt";
        p.fightstate = "C:\\r.json";
        auto h = EnvMap(p);
        CHECK(h["JSTARS_NETPLAY"] == "host:31415", "host on 31415: %s", h["JSTARS_NETPLAY"].c_str());
        CHECK(h["JSTARS_NETPLAY_ONLINE"] == "1", "host listens on the network");
        CHECK(h["JSTARS_NETPLAY_HOST_IP"] == "100.101.102.103", "advertised address");
        CHECK(h["JSTARS_NETPLAY_CODE_FILE"] == "C:\\s\\join_code.txt", "code file");
        CHECK(h["JSTARS_NETPLAY_WINDOW"] == "8" && h["JSTARS_NETPLAY_DET_TIME"] == "1" &&
                  h["JSTARS_NETPLAY_LOAD_SYNC"] == "1" && h["JSTARS_NETPLAY_EPOCH"] == "1764800000",
              "match settings");
        CHECK(h["JSTARS_FIGHTSTATE"] == "C:\\r.json", "region list");
        CHECK(h["JSTARS_NETPLAY_TEST_LAG_MS"].empty() && h["JSTARS_NETPLAY_TEST_LOSS_PCT"].empty(),
              "test impairment never reaches a match");

        p.role = S::NetplayProfile::Role::Join;
        p.code = "ABCD-EFGH";
        auto j = EnvMap(p);
        CHECK(j["JSTARS_NETPLAY"] == "join:ABCD-EFGH" && j["JSTARS_NETPLAY_ONLINE"] == "1", "join");
        CHECK(j["JSTARS_NETPLAY_HOST_IP"].empty() && j["JSTARS_NETPLAY_CODE_FILE"].empty(), "joiner: no host keys");
        CHECK(j["JSTARS_NETPLAY_WINDOW"] == h["JSTARS_NETPLAY_WINDOW"] &&
                  j["JSTARS_NETPLAY_EPOCH"] == h["JSTARS_NETPLAY_EPOCH"],
              "both sides get the same match settings");
    }

    // ---- a JSTARS_NETPLAY_WINDOW the launcher was started with wins over the profile -------------
    {
        CHECK(S::WindowOverride(nullptr, 8) == 8 && S::WindowOverride("", 8) == 8 &&
                  S::WindowOverride("x", 8) == 8,
              "unset, empty or not a number keeps the profile window");
        CHECK(S::WindowOverride("0", 8) == 0, "0 = lockstep only");
        CHECK(S::WindowOverride("4", 8) == 4 && S::WindowOverride("99", 8) == 24 &&
                  S::WindowOverride("-3", 8) == 0,
              "a number wins, clamped to 0..24");
        S::NetplayProfile p = S::TestNetplayDefaults();
        p.window = S::WindowOverride("0", p.window);
        p.role = S::NetplayProfile::Role::Host;
        auto h = EnvMap(p);
        p.role = S::NetplayProfile::Role::Join;
        auto j = EnvMap(p);
        CHECK(h["JSTARS_NETPLAY_WINDOW"] == "0" && j["JSTARS_NETPLAY_WINDOW"] == "0",
              "window 0 reaches both copies");
    }

    // ---- the host's address -----------------------------------------------------------------------
    {
        CHECK(S::IsIpv4("1.2.3.4") && S::IsIpv4("255.255.255.255") && !S::IsIpv4("256.1.1.1") &&
                  !S::IsIpv4("1.2.3") && !S::IsIpv4("1.2.3.4.5") && !S::IsIpv4("1..2.3") && !S::IsIpv4("") &&
                  !S::IsIpv4("1.2.3.4 ") && !S::IsIpv4("a.b.c.d") && !S::IsIpv4("1234.1.1.1"),
              "IPv4 check");
        CHECK(S::ClassifyAddress({"Tailscale Tailscale Tunnel", "100.80.1.2"}) == S::AddressKind::Tailscale &&
                  S::ClassifyAddress({"Ethernet 3", "100.127.255.1"}) == S::AddressKind::Tailscale &&
                  S::ClassifyAddress({"Ethernet 3", "100.128.0.1"}) == S::AddressKind::Internet &&
                  S::ClassifyAddress({"ZeroTier One [8056c2e21c000001]", "10.147.17.5"}) == S::AddressKind::ZeroTier &&
                  S::ClassifyAddress({"Radmin VPN", "26.1.2.3"}) == S::AddressKind::Radmin &&
                  S::ClassifyAddress({"Wi-Fi", "192.168.1.20"}) == S::AddressKind::Lan &&
                  S::ClassifyAddress({"Wi-Fi", "172.20.1.2"}) == S::AddressKind::Lan &&
                  S::ClassifyAddress({"Wi-Fi", "172.32.1.2"}) == S::AddressKind::Internet &&
                  S::ClassifyAddress({"Loopback", "127.0.0.1"}) == S::AddressKind::ThisPc,
              "address kinds");

        const auto r = S::RankAddresses({{"Wi-Fi", "192.168.1.20"},
                                         {"Ethernet", "169.254.3.4"},
                                         {"Loopback Pseudo-Interface 1", "127.0.0.1"},
                                         {"ZeroTier One", "10.147.17.5"},
                                         {"vEthernet (WSL)", "172.25.0.1"},
                                         {"Tailscale", "100.80.1.2"},
                                         {"Wi-Fi again", "192.168.1.20"},
                                         {"bad", "x.y"}});
        CHECK(r.size() == 5, "link-local, repeats and junk dropped, this PC once: %d", int(r.size()));
        CHECK(r.size() == 5 && r[0].kind == S::AddressKind::Tailscale && r[0].ip == "100.80.1.2" &&
                  r[0].label == "Tailscale 100.80.1.2",
              "Tailscale first");
        CHECK(r.size() == 5 && r[1].kind == S::AddressKind::ZeroTier && r[2].ip == "192.168.1.20" &&
                  r[3].ip == "172.25.0.1",
              "then ZeroTier, then home network in adapter order");
        CHECK(!r.empty() && r.back().kind == S::AddressKind::ThisPc && r.back().ip == "127.0.0.1", "this PC last");
        const auto none = S::RankAddresses({});
        CHECK(none.size() == 1 && none[0].kind == S::AddressKind::ThisPc, "nothing found: only this PC");
    }

    // ---- what the game's log says -------------------------------------------------------------
    {
        const std::string log =
            "[Lib.Pad] <Info> (GAME_MainThread) game_link.cpp:459 Setup: jstars netplay: hosting; join code written to x\n"
            "[Lib.Pad] <Info> (GAME_MainThread) game_link.cpp:985 Step: jstars netplay: waiting for the other player\r\n"
            "[Lib.Pad] <Info> (GAME_MainThread) game_link.cpp:974 Step: jstars netplay: first frame-derived time read answered (frame 3)\n";
        auto l = S::ScanNetplayLog(log);
        CHECK(l.hosting && l.waiting && l.linked && l.ended.empty() && l.error.empty(), "host linked");
        CHECK(S::NetplayEndText(l, "Base").empty(), "nothing went wrong: no text");

        auto w = S::ScanNetplayLog(
            "[Lib.Pad] <Info> (x) a.cpp:1 f: jstars netplay: waiting for the other player\n"
            "[Lib.Pad] <Info> (x) a.cpp:1 f: jstars netplay: waiting for the other player's input\n");
        CHECK(w.waiting && w.linked, "waiting for input means linked");
        CHECK(!S::ScanNetplayLog("[Lib.Pad] <Info> (x) a.cpp:1 f: jstars netplay: waiting for the other player").linked,
              "handshake wait is not linked");

        auto mm = S::ScanNetplayLog(
            "[Lib.Pad] <Warning> (x) game_link.cpp:605 Finish: jstars netplay: match ended at frame 0: Match settings "
            "differ between the two PCs. Both players need the same netplay settings.\n");
        CHECK(mm.ended == "Match settings differ between the two PCs. Both players need the same netplay settings.",
              "end reason: %s", mm.ended.c_str());
        const std::string mt = S::NetplayEndText(mm, "Enhanced");
        CHECK(Contains(mt, "Match settings differ") && Contains(mt, "Enhanced mode on") &&
                  Contains(mt, "you are in Enhanced mode"),
              "mode hint: %s", mt.c_str());

        auto ver = S::ScanNetplayLog(
            "[Lib.Pad] <Warning> (x) g.cpp:1 Finish: jstars netplay: match ended at frame 0: The other player is on "
            "build v1 (abc); you are on build v2 (def). Both players need the same release.\n");
        CHECK(Contains(S::NetplayEndText(ver, "Base"), "same release"), "version reason passed on");

        auto to = S::ScanNetplayLog(
            "[Lib.Pad] <Warning> (x) g.cpp:1 Finish: jstars netplay: match ended at frame 0: Could not reach the other "
            "player. Check the join code, and that the host's port is open (or that both PCs are on the same VPN).\n");
        CHECK(Contains(S::NetplayEndText(to, "Base"), "Could not reach"), "timeout reason passed on");

        auto bad = S::ScanNetplayLog(
            "[Lib.Pad] <Error> (x) game_link.cpp:467 Setup: jstars netplay: That code has a typo. Check it against the "
            "host's code.\n"
            "[Lib.Pad] <Error> (x) game_link.cpp:421 Setup: jstars netplay: could not open the network port: x\n");
        CHECK(bad.error == "That code has a typo. Check it against the host's code.", "first error kept");
        CHECK(S::NetplayEndText(bad, "Base") == bad.error, "error text shown as it is");

        auto fs = S::ScanNetplayLog(
            "[Lib.Pad] <Error> (x) resim_link.cpp:160 f: jstars resim: JSTARS_FIGHTSTATE (the fight-state region list) "
            "is not set; resim off\n");
        CHECK(Contains(S::NetplayEndText(fs, "Base"), "missing from this folder"), "missing region list in words");
        auto port = S::ScanNetplayLog(
            "[Lib.Pad] <Error> (x) game_link.cpp:421 Setup: jstars netplay: could not open the network port: The "
            "netplay port could not be opened on this PC.\n");
        CHECK(Contains(S::NetplayEndText(port, "Base"), "could not open its network port"), "port in words");
        CHECK(!Contains(S::NetplayEndText(fs, "Base"), "fight-state"), "no developer name for the missing file");
        // developer lines never reach the dialog word for word (walkthrough Top 10 #6)
        const auto rs = S::ScanNetplayLog(
            "[Lib.Pad] <Error> (x) resim_link.cpp:412 f: jstars resim: no side state (clock, stacks) for frame 812\n");
        CHECK(S::NetplayEndText(rs, "Base") == S::kUnexpectedEnd, "resim error: %s", S::NetplayEndText(rs, "Base").c_str());
        const auto nk = S::ScanNetplayLog(
            "[Lib.Pad] <Error> (x) game_link.cpp:709 f: jstars netplay: [clock frame 40] JSTARS_NETPLAY_WINDOW needs x\n");
        CHECK(S::NetplayEndText(nk, "Base") == S::kUnexpectedEnd, "unknown netplay error in plain words");
        const auto ab = S::ScanNetplayLog(
            "[Lib.Pad] <Error> (x) game_link.cpp:2794 f: jstars netplay: snapshot ring overflow at 0x1234\n");
        CHECK(S::NetplayEndText(ab, "Base") == S::kUnexpectedEnd, "abort reason in plain words");
        const auto lad = S::ScanNetplayLog(
            "[Lib.Pad] <Error> (x) game_link.cpp:1367 f: jstars netplay: Could not reach the other player. Some mobile "
            "and shared internet connections can't connect yet.\n");
        CHECK(S::NetplayEndText(lad, "Base") == lad.error, "the ladder's player sentence as is");
        const auto ds = S::ScanNetplayLog(
            "[Lib.Pad] <Warning> (x) g.cpp:1 Finish: jstars netplay: match ended at frame 900: The two games went out of "
            "sync at frame 899. The match was stopped on both PCs.\n");
        const std::string dt = S::NetplayEndText(ds, "Base");
        CHECK(Contains(dt, "out of sync") && !Contains(dt, "frame") && Contains(dt, "support bundle"), "desync: %s", dt.c_str());
        const auto ie = S::ScanNetplayLog(
            "[Lib.Pad] <Warning> (x) g.cpp:1 Finish: jstars netplay: match ended at frame 0: Netplay stopped because of an "
            "internal error. The match was stopped on both PCs.\n");
        CHECK(S::NetplayEndText(ie, "Base") == S::kUnexpectedEnd, "internal end in plain words");
        CHECK(S::NetplayEndText(S::ScanNetplayLog("[Lib.Pad] <Warning> (x) g.cpp:1 Finish: jstars netplay: match ended at "
                                                  "frame 0: The other player left the match.\n"),
                                "Base") == "The other player left the match.",
              "known ending as is");
        const auto other = S::ScanNetplayLog("[Lib.Pad] <Error> (x) a.cpp:1 f: something else\n");
        CHECK(other.error.empty() && !other.hosting, "other errors are not the link's");
        CHECK(S::CodeFromFile("\xEF\xBB\xBF" "ABCD-1234  \r\nnext\n") == "ABCD-1234" && S::CodeFromFile("").empty(),
              "code file read");
    }

    // ---- the join code check (the game's own reader) --------------------------------------------
    const std::string code = HostCode(100, 80, 1, 2, 31415, 0x0123456789ABCDEFull);
    {
        std::string pretty;
        CHECK(!code.empty() && JoinCheck(code, &pretty).empty() && pretty == code, "a host's code is good");
        std::string lower = code;
        for (auto& c : lower) c = char(std::tolower(static_cast<unsigned char>(c)));
        CHECK(JoinCheck(lower, nullptr).empty(), "lower case is fine");
        std::string typo = code;
        typo[0] = typo[0] == '7' ? '8' : '7';
        CHECK(Contains(JoinCheck(typo, nullptr), "typo"), "one wrong character: %s", JoinCheck(typo, nullptr).c_str());
        CHECK(Contains(JoinCheck(code.substr(0, code.size() - 3), nullptr), "too short"), "cut short");
        CHECK(Contains(JoinCheck("", nullptr), "Type or paste"), "empty");
        CHECK(Contains(JoinCheck("UUUU", nullptr), "never use"), "bad character");
    }

    // ---- Host: addresses, Start hosting, the code, Stop (online is always on: no question) -----------------
    {
        Model m(Ready(), Config());
        View v = m.BuildView();
        CHECK(m.GetSettings().online, "fresh install: online (always on)");
        // no main-page row any more (owner 2026-12-04): the test / command-line opener
        CHECK(RowIndex(v, RowId::HostMatch) < 0 && RowIndex(v, RowId::JoinMatch) < 0, "no Host / Join rows on Main");
        CHECK(m.OpenHostJoin(Page::Host) == Action::None && m.GetDialog() == DialogKind::None &&
                  m.GetPage() == Page::Host,
              "the Host page opens with nothing asked");
        CHECK(m.WantsAddresses(), "Host page asks for the addresses");
        v = m.BuildView();
        CHECK(Row(v, RowId::HostAddress) && Row(v, RowId::HostAddress)->value == "Looking...", "looking");
        CHECK(Row(v, RowId::HostPort) && Contains(Row(v, RowId::HostPort)->value, "31415") &&
                  Contains(Row(v, RowId::HostPort)->value, "UDP"),
              "port shown");
        CHECK(!Row(v, RowId::StartHosting)->enabled, "no address yet: Start hosting off");

        m.SetAddresses(S::RankAddresses({{"Wi-Fi", "192.168.1.20"}, {"Tailscale", "100.80.1.2"}}));
        CHECK(!m.WantsAddresses() && m.HostIp() == "100.80.1.2", "best address chosen: %s", m.HostIp().c_str());
        v = m.BuildView();
        CHECK(Focused(v) == RowId::HostAddress && Row(v, RowId::HostAddress)->value == "Tailscale 100.80.1.2" &&
                  Row(v, RowId::HostAddress)->toggle,
              "address row");
        m.Feed(Input::Right);
        CHECK(m.HostIp() == "192.168.1.20", "Right: next address");
        m.Feed(Input::Right);
        CHECK(m.HostIp() == "127.0.0.1", "this PC is there, last");
        m.Feed(Input::Right);
        CHECK(m.HostIp().empty() && m.Typing() && m.BuildView().typing, "then a typed address");
        m.TypeText("203.0.1x13.25 ");
        CHECK(m.HostIp() == "203.0.113.25", "digits and dots only: %s", m.HostIp().c_str());
        m.Erase();
        CHECK(m.HostIp() == "203.0.113.2", "erase");
        m.TypeText("999");
        CHECK(m.HostIp().empty() && Contains(Row(m.BuildView(), RowId::HostAddress)->desc, "not an address"),
              "a bad typed address is refused");
        m.Feed(Input::Left);
        CHECK(m.HostIp() == "127.0.0.1" && !m.Typing(), "Left leaves typing");

        // this PC: a warning first, Back keeps the page
        m.Feed(Input::Down);
        m.Feed(Input::Down);
        CHECK(Focused(m.BuildView()) == RowId::StartHosting, "start row");
        CHECK(m.Feed(Input::Confirm) == Action::None && m.GetDialog() == DialogKind::ConfirmThisPc,
              "this PC only: asks");
        CHECK(m.BuildView().buttons[1].focused, "Back focused");
        CHECK(m.Feed(Input::Confirm) == Action::None && m.GetPage() == Page::Host, "Back: no hosting");
        m.Feed(Input::Up);
        m.Feed(Input::Up);
        m.Feed(Input::Right); // typed
        m.Feed(Input::Right); // wraps to Tailscale
        CHECK(m.HostIp() == "100.80.1.2", "wraps to the best one");
        m.Feed(Input::Down);
        m.Feed(Input::Down);
        CHECK(m.Feed(Input::Confirm) == Action::HostStart, "Start hosting");

        m.NetplayStarted(true);
        v = m.BuildView();
        CHECK(v.page == Page::Hosting && v.title == "Waiting for opponent", "hosting page");
        CHECK(!Row(v, RowId::CopyCode)->enabled && Focused(v) == RowId::ShowGame, "no code yet: copy off");
        CHECK(Contains(v.body, "appears here"), "starting text");
        m.SetHostCode(code);
        v = m.BuildView();
        CHECK(Focused(v) == RowId::CopyCode && Row(v, RowId::CopyCode)->value == code && Contains(v.body, code.c_str()) &&
                  Contains(v.body, "31415"),
              "code shown with the port");
        CHECK(m.Feed(Input::Confirm) == Action::CopyCode && m.BuildView().notice, "copy");
        CHECK(m.Feed(Input::Back) == Action::None && Focused(m.BuildView()) == RowId::StopGame &&
                  m.GetPage() == Page::Hosting,
              "Back walks to Stop, never closes the game");
        S::NetplayLog l;
        l.hosting = l.waiting = l.linked = true;
        m.SetLink(l);
        CHECK(m.BuildView().title == "Opponent connected", "linked title");
        CHECK(m.Feed(Input::Confirm) == Action::StopGame, "Stop hosting");
        m.NetplayEnded("", true);
        v = m.BuildView();
        CHECK(v.page == Page::Main && v.dialog == DialogKind::None && Contains(v.help, "Hosting stopped") &&
                  Focused(v) == RowId::Play,
              "stopped: back on Main, no dialog");
        CHECK(m.HostCode().empty(), "code forgotten");

        // online already on: Host opens straight away; nothing found but this PC: never preselected
        CHECK(m.OpenHostJoin(Page::Host) == Action::None && m.GetPage() == Page::Host && m.GetDialog() == DialogKind::None,
              "online on: no question");
        m.SetAddresses(S::RankAddresses({}));
        CHECK(m.HostIp().empty() && m.Typing(), "only this PC found: the player types an address");
        CHECK(m.Feed(Input::Back) == Action::None && m.GetPage() == Page::Main, "Back to Main");
    }

    // ---- Join: code entry, paste, check characters, Connecting, end reasons -------------------------
    {
        Settings s = Ready();
        s.online = true;
        Model m(s, Config());
        CHECK(m.OpenHostJoin(Page::Join) == Action::None && m.GetPage() == Page::Join, "Join page");
        View v = m.BuildView();
        CHECK(Focused(v) == RowId::JoinCode && v.typing && !Row(v, RowId::Connect)->enabled, "typing the code");
        CHECK(Contains(Row(v, RowId::JoinCode)->value, "_"), "caret");
        CHECK(m.Feed(Input::Confirm) == Action::None && Contains(m.BuildView().help, "Type or paste"),
              "Enter with no code says what to do");
        std::string typo = code;
        typo[1] = typo[1] == 'A' ? 'B' : 'A';
        m.TypeText(typo);
        CHECK(Contains(Row(m.BuildView(), RowId::JoinCode)->desc, "typo") && !Row(m.BuildView(), RowId::Connect)->enabled,
              "a typo is caught before connecting");
        for (size_t i = 0; i < typo.size(); ++i) m.Erase();
        CHECK(m.JoinCode().empty(), "erased");
        m.TypeText(" " + code.substr(0, 5) + "\t");
        m.TypeText(code.substr(5));
        CHECK(m.JoinCode() == code, "typed in two parts, spaces dropped: %s", m.JoinCode().c_str());
        CHECK(m.Feed(Input::Confirm) == Action::JoinStart, "Enter on a good code connects");
        m.Feed(Input::Down);
        CHECK(Focused(m.BuildView()) == RowId::PasteCode && !m.Typing(), "paste row");
        CHECK(m.Feed(Input::Confirm) == Action::PasteCode, "paste action");
        std::string lower = "  " + code + "\r\n";
        for (auto& c : lower) c = char(std::tolower(static_cast<unsigned char>(c)));
        m.PasteText(lower);
        v = m.BuildView();
        CHECK(m.JoinCode() == code && Focused(v) == RowId::Connect && v.notice && Contains(v.help, "looks right"),
              "pasted, upper-cased, Connect focused");
        CHECK(m.Feed(Input::Confirm) == Action::JoinStart, "Connect");

        m.NetplayStarted(true);
        v = m.BuildView();
        CHECK(v.page == Page::Joining && v.title == "Connecting" && Focused(v) == RowId::ShowGame, "Connecting page");
        CHECK(Row(v, RowId::StopGame)->label == "Cancel", "Cancel");
        S::NetplayLog l = S::ScanNetplayLog(
            "[Lib.Pad] <Warning> (x) g.cpp:1 Finish: jstars netplay: match ended at frame 0: Match settings differ "
            "between the two PCs. Both players need the same netplay settings.\n");
        m.SetLink(l);
        CHECK(Contains(m.BuildView().body, "Base mode"), "the reason shows while the game still runs");
        CHECK(m.Feed(Input::Confirm) == Action::ShowGame, "go to the game");
        m.NetplayEnded(S::NetplayEndText(l, "Base"), false);
        v = m.BuildView();
        CHECK(v.page == Page::Main && v.dialog == DialogKind::NetplayEnded && v.dialog_title == "The match could not start" &&
                  !v.dialog_text.empty() && Contains(v.dialog_text[0], "Enhanced mode on"),
              "end dialog with the mode hint");
        m.Feed(Input::Confirm);
        CHECK(m.GetDialog() == DialogKind::None && Focused(m.BuildView()) == RowId::Play, "OK closes");

        // a linked match that ended says so
        m.OpenHostJoin(Page::Join);
        CHECK(m.GetPage() == Page::Join && m.JoinCode() == code, "the code is kept");
        m.Feed(Input::Down);
        m.Feed(Input::Down);
        CHECK(m.Feed(Input::Confirm) == Action::JoinStart, "connect again");
        m.NetplayStarted(true);
        S::NetplayLog done;
        done.linked = true;
        done.ended = "The other player left the match.";
        m.SetLink(done);
        m.NetplayEnded(S::NetplayEndText(done, "Base"), false);
        CHECK(m.BuildView().dialog_title == "The online match ended", "ended after linking");
        m.Feed(Input::Confirm);
        m.NetplayStarted(false);
        CHECK(m.GetPage() == Page::Main, "a failed start stays where it was");
    }

    // ---- offer only: no Host / Join in a setup-check build; mouse ----------------------------------
    {
        Model t0(Ready(), ModelConfig{false, {}, {}, "tb0-x", &JoinCheck});
        const View v = t0.BuildView();
        CHECK(RowIndex(v, RowId::HostMatch) < 0 && RowIndex(v, RowId::JoinMatch) < 0, "tb0: no Host / Join");
        Settings none;
        Model nf(none, Config());
        CHECK(nf.GetPage() == Page::Welcome, "no folder: welcome");
        Model m(Ready(), Config());
        const View mv = m.BuildView();
        CHECK(RowIndex(mv, RowId::JoinMatch) < 0 && m.OpenHostJoin(Page::Join) == Action::None &&
                  m.GetDialog() == DialogKind::None && m.GetPage() == Page::Join,
              "Join (test opener) opens with nothing asked");
    }

    // ---- Check this PC ----------------------------------------------------------------------------
    {
        Model m(Ready(), Config());
        for (int i = 0; i < 3; ++i) m.Feed(Input::Down); // past Mode, Game folder
        CHECK(Focused(m.BuildView()) == RowId::OpenSettings, "settings row");
        m.Feed(Input::Confirm);
        for (int i = 0; i < 4; ++i) m.Feed(Input::Down); // past Display, Resolution, Rebuild the menu art
        CHECK(Focused(m.BuildView()) == RowId::CheckPc, "check row");
        CHECK(m.Feed(Input::Confirm) == Action::RunDoctor && m.GetPage() == Page::Doctor, "runs the checks");
        View v = m.BuildView();
        CHECK(Row(v, RowId::CheckGame)->value == "Checking..." && !Row(v, RowId::CheckAgain)->enabled, "checking");
        CHECK(m.Feed(Input::Up) == Action::None && Focused(m.BuildView()) != RowId::CheckAgain, "Check again waits");
        DoctorReport r;
        r.game = {true, "CUSA01593 version 01.02"};
        r.vulkan = {false, "No Vulkan driver found."};
        r.udp = {true, "UDP port 31415 can be opened."};
        m.DoctorDone(r);
        v = m.BuildView();
        CHECK(Row(v, RowId::CheckGame)->value == "OK" && Row(v, RowId::CheckVulkan)->value == "Problem" &&
                  Row(v, RowId::CheckUdp)->value == "OK" && Row(v, RowId::CheckAgain)->enabled,
              "results");
        m.Point(RowIndex(v, RowId::CheckVulkan));
        CHECK(Contains(m.BuildView().help, "No Vulkan"), "details in the help line");
        CHECK(m.Click(RowIndex(v, RowId::CheckAgain)) == Action::RunDoctor, "check again");
        CHECK(m.Feed(Input::Back) == Action::None && m.GetPage() == Page::Settings &&
                  Focused(m.BuildView()) == RowId::CheckPc,
              "Back to the settings");
    }

    // ---- the connection ladder: no address row, firewall asked once, Connecting... / Connected ---------
    {
        namespace T = JStars::Net::Traversal;
        // format 2 codes check and come back the same; format 1 still checks
        T::LadderCode lc;
        lc.nonce = 0x1122334455667788ull;
        lc.cands = {{T::PathKind::Lan, JStars::Net::NetAddress::V4(192, 168, 1, 20, 31415)},
                    {T::PathKind::Vpn, JStars::Net::NetAddress::V4(100, 101, 102, 103, 31415)}};
        const std::string code2 = T::EncodeLadderCode(lc);
        std::string pretty;
        CHECK(!code2.empty() && JoinCheck(code2, &pretty).empty() && pretty == code2, "format 2 code: %s",
              code2.c_str());
        std::string lower = code2;
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        CHECK(JoinCheck(lower, &pretty).empty() && pretty == code2, "format 2, lower case");
        const std::string code1 = HostCode(10, 0, 0, 5, 31415, 99);
        CHECK(JoinCheck(code1, &pretty).empty() && pretty == code1, "format 1 still good");
        T::LadderCode big;
        big.nonce = 5;
        for (int i = 0; i < 8; ++i) {
            JStars::Net::NetAddress a;
            a.v6 = true;
            a.ip[0] = 0x24;
            a.ip[15] = uint8_t(i + 1);
            a.port = uint16_t(40000 + i);
            big.cands.push_back({T::PathKind::Ipv6, a});
        }
        const std::string longest = T::EncodeLadderCode(big);
        ModelConfig c = Config();
        c.ladder = true;
        Settings st = Ready();
        st.online = true;
        {
            Model m(st, c);
            m.PasteText(longest); // not on the Join page: ignored, fine
            const View mv = m.BuildView();
            (void)mv;
            m.OpenHostJoin(Page::Join);
            CHECK(m.GetPage() == Page::Join, "join page");
            m.PasteText(longest);
            CHECK(m.JoinCode().size() >= 300 && JoinCheck(m.JoinCode(), nullptr).empty(),
                  "the longest code fits the box (%zu)", m.JoinCode().size());
        }
        Model m(st, c);
        m.SetFirewallNeeded(true);
        View v = m.BuildView();
        CHECK(m.OpenHostJoin(Page::Host) == Action::None && m.GetPage() == Page::Host, "host page");
        CHECK(!m.WantsAddresses(), "no adapter list needed");
        v = m.BuildView();
        CHECK(RowIndex(v, RowId::HostAddress) < 0 && RowIndex(v, RowId::HostPort) < 0 && v.rows.size() == 2,
              "no address or port row");
        CHECK(m.Click(RowIndex(v, RowId::StartHosting)) == Action::None && m.GetDialog() == DialogKind::ConfirmFirewall,
              "firewall asked before hosting");
        v = m.BuildView();
        CHECK(v.dialog_title == "Allow J-Stars through Windows Firewall?" && v.buttons.size() == 2 &&
                  v.buttons[0].label == "Allow",
              "one clear prompt");
        CHECK(m.Feed(Input::Confirm) == Action::AllowFirewall, "Allow runs the helper");
        CHECK(m.FirewallDone(true) == Action::HostStart, "then hosting starts");
        m.NetplayStarted(true);
        CHECK(m.GetPage() == Page::Hosting && m.BuildView().title == "Connecting...", "Connecting...");
        CHECK(Row(m.BuildView(), RowId::LinkPath)->value == "Connecting...", "connection row");
        m.SetHostCode(code2);
        T::NetStatus ns;
        ns.state = "waiting";
        ns.code_ready = true;
        ns.detail = "lan none; router ok";
        m.SetNetStatus(ns, 10);
        v = m.BuildView();
        CHECK(Contains(v.body, code2.c_str()) && !Contains(v.body, "Still waiting"), "code shown");
        m.SetNetStatus(ns, 95);
        CHECK(Contains(m.BuildView().body, "VPN app"), "hint after a while without a server");
        m.Point(RowIndex(m.BuildView(), RowId::LinkPath));
        CHECK(Contains(m.BuildView().help, "Paths: lan none"), "detail line in the help band");
        ns.state = "connected";
        ns.path = "punch";
        ns.rtt_ms = 41;
        m.SetNetStatus(ns, 99);
        v = m.BuildView();
        CHECK(v.title == "Connected" && Row(v, RowId::LinkPath)->value == "Direct through both routers, 41 ms",
              "Connected: %s", Row(v, RowId::LinkPath)->value.c_str());
        m.NetplayEnded("", true);
        // joining: firewall not asked again after Allow; a failure keeps the plain reason
        m.OpenHostJoin(Page::Join);
        m.PasteText(code2);
        v = m.BuildView();
        CHECK(m.Click(RowIndex(v, RowId::Connect)) == Action::JoinStart, "join starts at once");
        m.NetplayStarted(true);
        T::NetStatus f;
        f.state = "failed";
        f.reason = "Could not reach the other player.";
        m.SetNetStatus(f, 15);
        CHECK(m.BuildView().body == f.reason, "reason shown");
        m.NetplayEnded("", false);
        CHECK(m.GetDialog() == DialogKind::NetplayEnded && m.BuildView().dialog_text[0] == f.reason,
              "the reason in the end dialog");
        // Not now: carries on without the rule, asked again next time
        Model n(st, c);
        n.SetFirewallNeeded(true);
        n.OpenHostJoin(Page::Host);
        n.Click(RowIndex(n.BuildView(), RowId::StartHosting));
        CHECK(n.Feed(Input::Back) == Action::HostStart, "Not now still hosts");
        Model d(st, c);
        d.SetFirewallNeeded(true);
        d.OpenHostJoin(Page::Host);
        d.Click(RowIndex(d.BuildView(), RowId::StartHosting));
        d.Feed(Input::Confirm);
        CHECK(d.FirewallDone(false) == Action::HostStart && Contains(d.BuildView().help, "not changed"),
              "UAC refused: hosts anyway, says so");
        // the environment: status file and server URL; lobby switches cleared
        S::NetplayProfile p = S::TestNetplayDefaults();
        p.role = S::NetplayProfile::Role::Join;
        p.code = code2;
        p.status_file = "C:\\s\\net_status.txt";
        p.signal_url = "https://meet.example.workers.dev";
        auto e = EnvMap(p);
        CHECK(e["JSTARS_NETPLAY"] == "join:" + code2 && e["JSTARS_NETPLAY_STATUS_FILE"] == p.status_file &&
                  e["JSTARS_SIGNAL_URL"] == p.signal_url,
              "ladder environment");
        CHECK(e.count("JSTARS_NETPLAY_SID") && e["JSTARS_NETPLAY_SID"].empty() && e["JSTARS_NETPLAY_NONCE"].empty() &&
                  e["JSTARS_NETPLAY_TOKEN"].empty() && e.count("JSTARS_NETPLAY_KEY") && e["JSTARS_NETPLAY_KEY"].empty(),
              "lobby switches cleared");
    }

    return Check::Finish("launcher_online_test");
}
