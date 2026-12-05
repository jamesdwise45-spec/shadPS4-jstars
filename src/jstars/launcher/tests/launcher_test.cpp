// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// launcher_test.cpp -- launcher.json round trips (keys of the console launcher kept), the game
// folder check on made-up folders (no game data), session files, and the page model driven by
// keyboard/pad inputs and mouse clicks. Scratch folder: the last argument.

#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "jstars/assets/hub_layout_data.h"
#include "jstars/launcher/firewall_prime.h"
#include "jstars/launcher/game_check.h"
#include "jstars/launcher/launcher_model.h"
#include "jstars/launcher/launcher_session.h"
#include "jstars/launcher/launcher_settings.h"
#include "jstars/memory_reserve.h"
#include "jstars/netcore/tests/check.h"
#include "jstars/overlay/launcher_layout.h"
#include "jstars/overlay/list_fit.h"

using namespace JStars::Launcher;
namespace fs = std::filesystem;
using JStars::Mode::Mode;

namespace {

void Put(const fs::path& p, const std::string& bytes) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary).write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

// A param.sfo with string entries (format 0x0204) and one integer (0x0404).
std::string MakeSfo(const std::vector<std::pair<std::string, std::string>>& strs) {
    std::string keys, data;
    std::vector<std::string> entries;
    auto le16 = [](uint16_t v) { return std::string{char(v & 0xFF), char(v >> 8)}; };
    auto le32 = [](uint32_t v) {
        return std::string{char(v & 0xFF), char((v >> 8) & 0xFF), char((v >> 16) & 0xFF), char(v >> 24)};
    };
    for (const auto& [k, v] : strs) {
        const std::string val = v + std::string(1, '\0');
        entries.push_back(le16(uint16_t(keys.size())) + le16(0x0204) + le32(uint32_t(val.size())) +
                          le32(uint32_t(val.size())) + le32(uint32_t(data.size())));
        keys += k + std::string(1, '\0');
        data += val;
    }
    entries.push_back(le16(uint16_t(keys.size())) + le16(0x0404) + le32(4) + le32(4) +
                      le32(uint32_t(data.size())));
    keys += std::string("APP_TYPE") + '\0';
    data += le32(1);
    while (keys.size() % 4) keys.push_back('\0');
    const uint32_t n = uint32_t(entries.size());
    const uint32_t kt = 20 + 16 * n, dt = kt + uint32_t(keys.size());
    std::string out = std::string("\0PSF", 4) + le32(0x101) + le32(kt) + le32(dt) + le32(n);
    for (const auto& e : entries) out += e;
    return out + keys + data;
}

void MakeGame(const fs::path& dir, const std::string& title, const std::string& ver, bool cpk = true,
              bool module = true, bool npbind = true) {
    Put(dir / "eboot.bin", "not a real eboot");
    Put(dir / "sce_sys" / "param.sfo", MakeSfo({{"APP_VER", ver}, {"TITLE_ID", title}, {"TITLE", "x"}}));
    if (module) fs::create_directories(dir / "sce_module");
    if (cpk) Put(dir / "data" / "PS4" / "data0.cpk", "x");
    if (npbind) Put(dir / "sce_sys" / "npbind.dat", "x");
}

bool HasText(const std::vector<std::string>& v, const char* part) {
    for (const auto& s : v)
        if (s.find(part) != std::string::npos) return true;
    return false;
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

std::string RowValue(const View& v, RowId id) {
    const int i = RowIndex(v, id);
    return i < 0 ? std::string("?") : v.rows[size_t(i)].value;
}

GameCheck GoodCheck() {
    GameCheck c;
    c.ok = true;
    c.title_id = "CUSA01593";
    c.app_ver = "01.02";
    c.eboot_sha256 = "AB";
    c.npbind = true;
    return c;
}

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    const fs::path work = argc > 1 ? fs::path(argv[argc - 1]) : fs::temp_directory_path() / "launcher_test";
    fs::create_directories(work);

    // ---- display settings: the Display and Resolution rows over the emulator's own window keys ----
    {
        namespace D = JStars::Launcher::Display;
        using D::Config;
        using D::Size;
        // the mapping, each way
        const Config def{};
        CHECK(!def.full_screen && def.full_screen_mode == "Windowed" && def.width == 1280 && def.height == 720,
              "display: emulator defaults");
        CHECK(D::ModeOf(def) == D::Mode::Windowed, "display: default is windowed");
        CHECK(D::ModeOf(Config{true, "Windowed", 1280, 720}) == D::Mode::Borderless,
              "display: the old On row (full screen, mode Windowed) reads as borderless, as the game shows it");
        CHECK(D::ModeOf(Config{true, "Fullscreen", 1280, 720}) == D::Mode::Fullscreen, "display: exclusive");
        CHECK(D::ModeOf(Config{true, "Fullscreen (Borderless)", 1280, 720}) == D::Mode::Borderless,
              "display: borderless");
        CHECK(D::ModeOf(Config{false, "Fullscreen", 1280, 720}) == D::Mode::Windowed, "display: off = windowed");
        const struct {
            D::Mode mode;
            bool full;
            const char* key;
            const char* name;
        } want[] = {{D::Mode::Windowed, false, "Windowed", "Windowed"},
                    {D::Mode::Fullscreen, true, "Fullscreen", "Full screen"},
                    {D::Mode::Borderless, true, "Fullscreen (Borderless)", "Borderless full screen"}};
        for (const auto& w : want) {
            Config c{true, "junk", 1600, 900};
            D::SetMode(c, w.mode);
            CHECK(c.full_screen == w.full && c.full_screen_mode == w.key && c.width == 1600 && c.height == 900,
                  "display: SetMode writes the expected keys, size kept");
            CHECK(D::ModeOf(c) == w.mode && std::string(D::ModeName(w.mode)) == w.name, "display: round trip");
        }
        CHECK(D::NextMode(D::Mode::Windowed, 0) == D::Mode::Fullscreen &&
                  D::NextMode(D::Mode::Fullscreen, 1) == D::Mode::Borderless &&
                  D::NextMode(D::Mode::Borderless, 1) == D::Mode::Windowed &&
                  D::NextMode(D::Mode::Windowed, -1) == D::Mode::Borderless,
              "display: cycles both ways");

        // sizes that fit the screen
        const Size s1080{1920, 1080};
        auto ch = D::SizeChoices(s1080, Size{1280, 720});
        CHECK(ch.size() == 3 && ch[0] == (Size{1280, 720}) && ch[1] == (Size{1600, 900}) &&
                  ch[2] == (Size{1920, 1080}),
              "display: a 1080p screen offers 720p, 900p, 1080p");
        CHECK(D::SizeChoices(Size{3840, 2160}, Size{1280, 720}).size() == 5, "display: a 4K screen offers all five");
        CHECK(D::SizeChoices(Size{}, Size{1280, 720}).size() == 5, "display: unknown screen offers all five");
        ch = D::SizeChoices(s1080, Size{1366, 768});
        CHECK(ch.size() == 4 && ch[1] == (Size{1366, 768}), "display: a size set elsewhere stays in the list");
        CHECK(D::SizeChoices(Size{1920, 1200}, Size{1280, 720}).size() == 3, "display: 16:10 screen fits 1080p");
        CHECK(D::NextSize(s1080, Size{1920, 1080}, 1) == (Size{1280, 720}) &&
                  D::NextSize(s1080, Size{1280, 720}, -1) == (Size{1920, 1080}) &&
                  D::NextSize(s1080, Size{1280, 720}, 0) == (Size{1600, 900}),
              "display: sizes cycle both ways");
        CHECK(D::SizeText(Size{1920, 1080}, s1080) == "1920 x 1080 (your screen)" &&
                  D::SizeText(Size{1280, 720}, s1080) == "1280 x 720",
              "display: the screen's own size is marked");
        CHECK(D::ShownSize(Config{true, "Fullscreen (Borderless)", 1280, 720}, s1080) == s1080 &&
                  D::ShownSize(Config{true, "Fullscreen", 1280, 720}, s1080) == (Size{1280, 720}),
              "display: borderless shows the screen size");

        // the rows: nothing changes unless the player changes it
        Settings st;
        st.game_dir = "D:\\g";
        ModelConfig mc;
        mc.screen = s1080;
        Model m(st, mc);
        CHECK(m.GetDisplay() == Config{}, "display: default model leaves the config as it is");
        m.Feed(Input::Down);
        m.Feed(Input::Down);
        m.Feed(Input::Down);
        m.Feed(Input::Confirm); // Settings
        View v = m.BuildView();
        CHECK(v.page == Page::Settings, "display: settings page");
        CHECK(RowValue(v, RowId::Display) == "Windowed" && RowValue(v, RowId::Resolution) == "1280 x 720",
              "display: rows show the config");
        for (int i = 0; i < 6; ++i) {
            m.Feed(Input::Down);
            m.Feed(Input::Up);
        }
        m.Feed(Input::Back);
        CHECK(m.GetDisplay() == Config{}, "display: walking past the rows changes nothing");
        m.Feed(Input::Confirm); // Settings again (focus restored on the Settings row)
        m.Feed(Input::Down);    // Display
        CHECK(Focused(m.BuildView()) == RowId::Display, "display: focus");
        m.Feed(Input::Down); // Resolution
        CHECK(m.Feed(Input::Right) == Action::SaveDisplay && m.GetDisplay().width == 1600 &&
                  m.GetDisplay().height == 900 && !m.GetDisplay().full_screen,
              "display: Right picks 1600 x 900, still windowed");
        CHECK(m.Feed(Input::Right) == Action::SaveDisplay &&
                  RowValue(m.BuildView(), RowId::Resolution) == "1920 x 1080 (your screen)",
              "display: 1080p marked");
        m.Feed(Input::Up); // Display
        CHECK(m.Feed(Input::Right) == Action::SaveDisplay &&
                  m.GetDisplay() == (Config{true, "Fullscreen", 1920, 1080}),
              "display: full screen at 1920 x 1080");
        CHECK(m.Feed(Input::Right) == Action::SaveDisplay &&
                  m.GetDisplay() == (Config{true, "Fullscreen (Borderless)", 1920, 1080}),
              "display: borderless");
        m.Feed(Input::Down); // Resolution, fixed in borderless
        v = m.BuildView();
        bool greyed = false, toggle = true;
        for (const auto& r : v.rows) {
            if (r.id == RowId::Resolution) {
                greyed = !r.enabled;
                toggle = r.toggle;
            }
        }
        CHECK(Focused(v) == RowId::Resolution && greyed && !toggle, "display: resolution greyed in borderless");
        CHECK(m.Feed(Input::Right) == Action::None && m.Feed(Input::Confirm) == Action::None &&
                  m.GetDisplay().width == 1920,
              "display: resolution fixed in borderless");
        m.Feed(Input::Up);
        CHECK(m.Feed(Input::Right) == Action::SaveDisplay &&
                  m.GetDisplay() == (Config{false, "Windowed", 1920, 1080}),
              "display: back to windowed, size kept");
        // a config this code did not write is kept until the player changes it
        ModelConfig odd;
        odd.screen = s1080;
        odd.display = Config{true, "Windowed", 1366, 768};
        Model m2(st, odd);
        CHECK(m2.GetDisplay() == odd.display, "display: an unusual config is not rewritten");
    }

    // ---- the opening swallows the press that ends it (mashing Cross must not start the game) ----
    {
        namespace LL = JStars::Overlay::LauncherLayout;
        Settings st;
        st.game_dir = "D:\\g";
        Model m(st, ModelConfig{});
        LL::IntroClock clock;
        CHECK(clock.Start(LL::IntroGate{1920, 1080, true, false, false}, 0.0) && clock.Playing(), "opening plays");
        int skips = 0;
        const auto press = [&](Input in) {
            return FeedPastIntro(m, in, clock.Playing(), [&] {
                ++skips;
                clock.Skip();
            });
        };
        CHECK(Focused(m.BuildView()) == RowId::Play, "Play focused under the opening");
        const auto first = press(Input::Confirm);
        CHECK(!first && skips == 1 && !clock.Playing(), "the first Cross only ends the opening");
        CHECK(m.GetDialog() == DialogKind::None && Focused(m.BuildView()) == RowId::Play && m.GetPage() == Page::Main,
              "the model never saw it");
        const auto second = press(Input::Confirm);
        CHECK(second && *second == Action::Play && skips == 1, "the next Cross plays");
        // a move while it plays: swallowed too, the focus stays
        Model m2(st, ModelConfig{});
        LL::IntroClock clock2;
        clock2.Start(LL::IntroGate{1920, 1080, true, false, false}, 0.0);
        const auto moved = FeedPastIntro(m2, Input::Down, clock2.Playing(), [&] { clock2.Skip(); });
        CHECK(!moved && Focused(m2.BuildView()) == RowId::Play, "Down while it plays: no move");
        // mashing: every press before the opening has ended is swallowed, none plays
        Model m3(st, ModelConfig{});
        int played = 0, swallowed = 0;
        for (int i = 0; i < 10; ++i) {
            const auto a = FeedPastIntro(m3, Input::Confirm, true, [] {}); // the painter has not caught up yet
            played += a && *a == Action::Play;
            swallowed += !a;
        }
        CHECK(played == 0 && swallowed == 10, "10 presses during the opening: none plays");
        // no opening (a piece missing): the press goes straight to the model
        LL::IntroClock none;
        none.Start(LL::IntroGate{1920, 1080, false, false, false}, 0.0);
        Model m4(st, ModelConfig{});
        const auto direct = FeedPastIntro(m4, Input::Confirm, none.Playing(), [] {});
        CHECK(direct && *direct == Action::Play, "no opening: Cross plays at once");
    }

    // ---- launcher.json ----------------------------------------------------------------------
    {
        // what Start-JStars.ps1 writes (ConvertTo-Json), plus a key we do not know
        const std::string ps = R"({
    "schema":  1,
    "game_dir":  "D:\\Games\\CUSA01593",
    "game":  { "title_id":  "CUSA01593", "app_ver":  "01.02", "eboot_sha256":  "AB12", "eboot_known":  true, "npbind":  false },
    "online":  true, "record_perf":  false, "keep_sessions":  3, "art_built":  true, "online_name":  "Ace",
    "future_key":  { "a": [1, 2] }
})";
        std::string note;
        const Settings s = ParseSettings(ps, &note);
        CHECK(note.empty(), "note: %s", note.c_str());
        CHECK(s.game_dir == "D:\\Games\\CUSA01593", "game_dir %s", s.game_dir.c_str());
        CHECK(s.game && s.game->title_id == "CUSA01593" && s.game->eboot_known && !s.game->npbind, "game");
        CHECK(s.online && !s.record_perf && s.keep_sessions == 3 && s.art_built, "flags");
        CHECK(s.online_name == "Ace", "online_name");
        CHECK(s.mode == Mode::Base, "no mode key: Base");

        Settings t = s;
        t.mode = Mode::Enhanced;
        t.online = false;
        const std::string out = DumpSettings(t, ps);
        const auto j = nlohmann::json::parse(out);
        CHECK(j.at("mode") == "enhanced", "mode written");
        CHECK(s.signal_url.empty() && j.at("signal_url") == "", "no meeting server by default");
        Settings u = s;
        u.signal_url = "https://meet.example.workers.dev";
        CHECK(ParseSettings(DumpSettings(u, ps)).signal_url == u.signal_url, "signal_url kept");
        CHECK(j.at("online") == false, "online written");
        CHECK(j.contains("future_key") && j.at("future_key").at("a").size() == 2, "unknown key kept");
        CHECK(j.at("schema") == 1 && j.at("keep_sessions") == 3, "schema, keep");
        const Settings back = ParseSettings(out);
        CHECK(back.mode == Mode::Enhanced && !back.online && back.game_dir == s.game_dir &&
                  back.game && back.game->eboot_sha256 == "AB12",
              "round trip");

        // fresh install, bad file, odd values
        const Settings fresh = ParseSettings("");
        CHECK(!fresh.online && fresh.record_perf && fresh.keep_sessions == 30 && fresh.mode == Mode::Base &&
                  !fresh.game,
              "fresh defaults: online off, Base");
        note.clear();
        const Settings bad = ParseSettings("{oops", &note);
        CHECK(!bad.online && bad.mode == Mode::Base && !note.empty(), "bad file: defaults + note");
        const Settings odd = ParseSettings(R"({"online":"true","keep_sessions":0,"mode":"Enhanced","game":null})");
        CHECK(odd.online && odd.keep_sessions == 1 && odd.mode == Mode::Enhanced && !odd.game, "odd values");
        // keep_sessions: 10 was the old default (a lobby match makes 2 folders); other values stay
        CHECK(ParseSettings(R"({"keep_sessions":10})").keep_sessions == 30, "old default 10 -> 30");
        CHECK(ParseSettings(R"({"keep_sessions":12})").keep_sessions == 12, "a chosen value stays");
        CHECK(ParseSettings(R"({"keep_sessions":50})").keep_sessions == 50, "a test value stays");
        const auto jn = nlohmann::json::parse(DumpSettings(Settings{}, "{oops"));
        CHECK(jn.at("game").is_null() && jn.at("mode") == "base" && jn.at("online") == false,
              "dump over a bad file starts fresh");

        // the meeting Worker and the install id (in-game lobby): empty by default, only https kept
        CHECK(fresh.signal_url.empty() && fresh.install_id.empty(), "fresh: no lobby server, no install id");
        const Settings lob = ParseSettings(
            R"({"signal_url":"https://meet.example.workers.dev","install_id":"0123456789abcdef0123456789abcdef"})");
        CHECK(lob.signal_url == "https://meet.example.workers.dev" && lob.install_id.size() == 32, "lobby keys read");
        const Settings lob_bad = ParseSettings(R"({"signal_url":"http://example.com","install_id":"XYZ"})");
        CHECK(lob_bad.signal_url.empty() && lob_bad.install_id.empty(), "plain http / bad id refused");
        CHECK(ParseSettings(R"({"signal_url":"http://127.0.0.1.evil.example"})").signal_url.empty(),
              "a look-alike of the local test Worker is refused");
        CHECK(ParseSettings(R"({"signal_url":"http://127.0.0.1:8787"})").signal_url == "http://127.0.0.1:8787",
              "the local test Worker is kept");
        // the release's lobby server (release_defaults.json beside the exe, filled in by the packager)
        CHECK(ReleaseSignalUrl(R"({"signal_url":"https://meet.example.workers.dev"})") == "https://meet.example.workers.dev",
              "release default read");
        CHECK(ReleaseSignalUrl(R"({"signal_url":""})").empty() && ReleaseSignalUrl("").empty() &&
                  ReleaseSignalUrl("{oops").empty(), "source-tree file (empty) / missing / bad: none");
        CHECK(ReleaseSignalUrl(R"({"signal_url":"http://127.0.0.1.evil.example"})").empty(), "release default checked too");
        Settings rel;
        rel.release_signal_url = "https://release.example.workers.dev";
        CHECK(EffectiveSignalUrl(rel) == rel.release_signal_url, "empty launcher.json value: the release's");
        rel.signal_url = "http://127.0.0.1:8787";
        CHECK(EffectiveSignalUrl(rel) == "http://127.0.0.1:8787", "the player's own wins");
        rel.signal_url.clear();
        CHECK(DumpSettings(rel).find("release.example") == std::string::npos, "the release's never goes into launcher.json");
        CHECK(ParseSettings(DumpSettings(rel)).release_signal_url.empty(), "and is not read back from it");
        {
            std::ifstream tree(std::filesystem::path(__FILE__).parent_path().parent_path() / "release_defaults.json");
            std::string t((std::istreambuf_iterator<char>(tree)), std::istreambuf_iterator<char>());
            CHECK(!t.empty() && ReleaseSignalUrl(t).empty() && t.find("signal_url") != std::string::npos,
                  "source tree: release_defaults.json present and empty");
        }
        const Settings lob_back = ParseSettings(DumpSettings(lob, ps));
        CHECK(lob_back.signal_url == lob.signal_url && lob_back.install_id == lob.install_id, "lobby keys round trip");
    }

    // ---- the firewall prompt before a linked relaunch (LOBBY_REVIEW F10) -------------------------
    {
        namespace F = JStars::Launcher::Firewall;
        F::Status fresh_pc;   // firewall on, prompts on, no rule yet
        fresh_pc.known = true;
        CHECK(F::Decide(true, fresh_pc, false).decision == F::Decision::Prime, "no rule yet: ask with the launcher in front");
        CHECK(F::Decide(false, fresh_pc, false).decision == F::Decision::Skip, "online off: never");
        F::Status ruled = fresh_pc;
        ruled.rule = true;
        CHECK(F::Decide(true, ruled, false).decision == F::Decision::Skip, "rule exists: skip");
        F::Status off = fresh_pc;
        off.enabled = false;
        CHECK(F::Decide(true, off, false).decision == F::Decision::Skip, "firewall off: skip");
        F::Status quiet = fresh_pc;
        quiet.notifications = false;
        CHECK(F::Decide(true, quiet, false).decision == F::Decision::Skip, "no prompts shown: skip");
        F::Status unknown;
        CHECK(F::Decide(true, unknown, false).decision == F::Decision::Prime &&
                  F::Decide(true, unknown, true).decision == F::Decision::Skip,
              "unreadable firewall: once per run");
        CHECK(!F::Decide(true, fresh_pc, false).why.empty(), "a reason for the log");

        F::Prime p;
        CHECK(!p.Active() && p.Step(0.0, false), "idle prime is done");
        p.Start(100.0);
        CHECK(p.Active() && !p.Step(101.0, false) && !p.Step(129.9, false), "waits for an answer");
        CHECK(p.Step(110.0, true) && p.Answered() && !p.Active(), "answered: done at once");
        p.Start(200.0);
        CHECK(!p.Step(229.0, false) && p.Step(230.0, false) && !p.Answered(), "30 s cap");

        // a block rule: one clear message, never "skip" and never a prompt
        F::Status blocked = fresh_pc;
        blocked.rule = blocked.blocked = true;
        CHECK(F::Decide(true, blocked, false).decision == F::Decision::Blocked, "block rule: say so");
        CHECK(F::Decide(true, blocked, true).decision == F::Decision::Blocked, "block rule: every time");
        CHECK(F::Decide(false, blocked, false).decision == F::Decision::Skip, "online off: still never");
        F::Status blocked_off = blocked;
        blocked_off.enabled = false;
        CHECK(F::Decide(true, blocked_off, false).decision == F::Decision::Skip, "firewall off: a block rule does nothing");
        const std::string bt = F::BlockedText();
        CHECK(bt.find("Allow an app through Windows Firewall") != std::string::npos &&
                  bt.find("shadps4.exe") != std::string::npos && bt.find("Private and Public") != std::string::npos,
              "blocked text names the steps");
        // the "could not reach" text names the firewall when a block rule exists
        const std::string reach = "Could not reach the other player. Check the join code. Over the internet the host "
                                  "must forward the UDP port.";
        CHECK(F::WithBlockHint(reach, false) == reach, "no block rule: unchanged");
        const std::string hinted = F::WithBlockHint(reach, true);
        CHECK(hinted.rfind("Could not reach the other player.", 0) == 0 &&
                  hinted.find("Windows Firewall is blocking J-Stars") != std::string::npos &&
                  hinted.find("join code") == std::string::npos,
              "block rule: firewall named: %s", hinted.c_str());
        CHECK(F::WithBlockHint("Match settings differ.", true) == "Match settings differ.", "other reasons unchanged");
        CHECK(F::WithBlockHint("", true).empty(), "empty stays empty");

        // the launcher page: Try anyway is the default (always allow, owner 2026-12-04), Back is one Right away
        Model fm(Settings{}, ModelConfig{true, {}, {}, "tb1-test"});
        fm.SetBusy("Starting");
        fm.FirewallBlocked();
        View fv = fm.BuildView();
        CHECK(fv.dialog == DialogKind::FirewallBlocked && fv.dialog_title == F::BlockedTitle() &&
                  fv.dialog_text.size() == 1 && fv.buttons.size() == 2 && !fm.Busy(),
              "blocked dialog");
        CHECK(fv.buttons[0].label == "Try anyway" && fv.buttons[1].label == "Back" && fv.buttons[0].focused,
              "Try anyway focused");
        fm.Feed(Input::Right);
        CHECK(fm.Feed(Input::Confirm) == Action::LinkBack && fm.GetDialog() == DialogKind::None, "Back");
        fm.FirewallBlocked();
        CHECK(fm.Feed(Input::Back) == Action::LinkBack, "Circle / Esc = Back");
        fm.FirewallBlocked();
        CHECK(fm.Feed(Input::Confirm) == Action::LinkAnyway, "Try anyway: Cross at once");
        // one firewall question for every first online action: before the first lobby match too (Action::LinkCheck)
        {
            Model lm(Settings{}, ModelConfig{true, {}, {}, "tb1-test"});
            CHECK(!lm.FirewallAskDue() && lm.AskFirewallBefore(Action::LinkCheck) == Action::LinkCheck,
                  "rule present: the lobby match goes straight to the fallback checks");
            lm.SetFirewallNeeded(true);
            CHECK(lm.FirewallAskDue(), "no rule yet: the question is due");
            CHECK(lm.AskFirewallBefore(Action::LinkCheck) == Action::None &&
                      lm.GetDialog() == DialogKind::ConfirmFirewall,
                  "asked before the lobby match");
            CHECK(!lm.FirewallAskDue(), "asked once");
            CHECK(lm.Feed(Input::Confirm) == Action::AllowFirewall, "Allow: the one UAC prompt");
            CHECK(lm.FirewallDone(true) == Action::LinkCheck && !lm.FirewallAskDue(), "rule added: the match goes on");
            Model ln(Settings{}, ModelConfig{true, {}, {}, "tb1-test"});
            ln.SetFirewallNeeded(true);
            ln.AskFirewallBefore(Action::LinkCheck);
            CHECK(ln.Feed(Input::Back) == Action::LinkCheck, "Not now: the fallback checks (prompt / block message)");
            Model lr(Settings{}, ModelConfig{true, {}, {}, "tb1-test"});
            lr.SetFirewallNeeded(true);
            lr.AskFirewallBefore(Action::LinkCheck);
            lr.Feed(Input::Confirm);
            CHECK(lr.FirewallDone(false) == Action::LinkCheck && lr.FirewallAskDue(),
                  "UAC refused: the match goes on through the fallback, asked again next time");
        }
        const std::string br = F::BackReason();
        CHECK(br.size() <= 200 && br.find("Windows Firewall") != std::string::npos, "Back reason fits the lobby notice");
        std::string t = F::PromptText();
        CHECK(t.find("Allow") != std::string::npos && t.find("ollback") == std::string::npos, "prompt text");
    }

    // Online lives only in the game and is always on (owner 2026-12-04): no launcher row turns it on or off, opens the
    // lobby or Host / Join, and no launcher page or help line mentions online, the lobby, hosting or joining.
    {
        Settings st;
        st.game_dir = "D:\\g";
        st.release_signal_url = "https://meet.example.workers.dev";
        const auto no_online_words = [](const View& v, const char* where) {
            std::vector<std::string> texts = {v.title, v.body, v.help};
            for (const auto& r : v.rows) {
                texts.push_back(r.label);
                texts.push_back(r.value);
                texts.push_back(r.desc);
            }
            for (std::string t : texts) {
                for (auto& c : t) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                for (const char* w : {"online", "lobby", "host", "join"}) {
                    CHECK(t.find(w) == std::string::npos, "%s: \"%s\" names %s", where, t.c_str(), w);
                }
            }
        };
        for (const bool available : {true, false}) {
            for (const bool on : {false, true}) {
                Settings s2 = st;
                s2.online = on;
                Model m(s2, ModelConfig{available, {}, {}, available ? "tb1-test" : "tb0-x"});
                View v = m.BuildView();
                CHECK(RowIndex(v, RowId::Online) < 0 && RowIndex(v, RowId::OnlineLobby) < 0 &&
                          RowIndex(v, RowId::HostMatch) < 0 && RowIndex(v, RowId::JoinMatch) < 0,
                      "no online row (available %d, on %d)", available, on);
                for (size_t i = 0; i < v.rows.size(); ++i) {
                    m.Point(static_cast<int>(i));
                    no_online_words(m.BuildView(), "main");
                }
                m.Click(RowIndex(v, RowId::OpenSettings));
                v = m.BuildView();
                CHECK(v.page == Page::Settings, "settings page");
                for (size_t i = 0; i < v.rows.size(); ++i) {
                    m.Point(static_cast<int>(i));
                    no_online_words(m.BuildView(), "settings");
                }
                CHECK(m.Click(RowIndex(v, RowId::CheckPc)) == Action::RunDoctor && m.GetPage() == Page::Doctor,
                      "check this PC");
                v = m.BuildView();
                for (size_t i = 0; i < v.rows.size(); ++i) {
                    m.Point(static_cast<int>(i));
                    no_online_words(m.BuildView(), "doctor");
                }
            }
        }
        // a fresh install counts as online (launcher.json says off, or nothing); a setup-check build has none
        Model m(st, ModelConfig{true, {}, {}, "tb1-test"});
        CHECK(m.GetSettings().online && m.GetDialog() == DialogKind::None, "fresh install: online, nothing asked");
        Settings on = st;
        on.online = true;
        CHECK(!Model(on, ModelConfig{false, {}, {}, "tb0-x"}).GetSettings().online, "tb0: none");
    }

    // ---- the game folder check ----------------------------------------------------------------
    {
        const auto sfo = MakeSfo({{"TITLE_ID", "CUSA01593"}, {"APP_VER", "01.02"}});
        const auto parsed = ParseSfo(std::span(reinterpret_cast<const uint8_t*>(sfo.data()), sfo.size()));
        CHECK(parsed && parsed->strings.at("TITLE_ID") == "CUSA01593" && parsed->strings.at("APP_VER") == "01.02",
              "sfo strings");
        CHECK(parsed && parsed->numbers.at("APP_TYPE") == 1, "sfo number");
        const std::string junk = "not an sfo at all, really";
        CHECK(!ParseSfo(std::span(reinterpret_cast<const uint8_t*>(junk.data()), junk.size())), "junk sfo");
        std::string cut = sfo.substr(0, 24);
        CHECK(!ParseSfo(std::span(reinterpret_cast<const uint8_t*>(cut.data()), cut.size())), "cut sfo");

        const fs::path good = work / "games" / "CUSA01593";
        MakeGame(good, "CUSA01593", "01.02");
        GameCheck c = CheckGame(good);
        CHECK(c.ok && c.problems.empty(), "good folder: %s", c.problems.empty() ? "" : c.problems[0].c_str());
        CHECK(c.title_id == "CUSA01593" && c.app_ver == "01.02" && c.cpk_count == 1 && c.npbind, "facts");
        CHECK(!c.eboot_known && c.warnings.empty(),
              "no stored eboot list: any eboot passes on title id and version, no warning");
        CHECK(c.eboot_sha256 == FileSha256(good / "eboot.bin") && c.eboot_sha256.size() == 64, "sha");
        // SHA-256("abc"), the FIPS 180 example
        Put(work / "abc.txt", "abc");
        CHECK(FileSha256(work / "abc.txt") ==
                  "BA7816BF8F01CFEA414140DE5DAE2223B00361A396177A9CB410FF61F20015AD",
              "sha256 abc");
        const std::string_view mine[] = {c.eboot_sha256};
        CHECK(CheckGame(good, mine).eboot_known, "known list");

        // what the player may pick: the folder's parent, eboot.bin, the -app folder
        CHECK(ResolveGameFolder(work / "games") == good, "parent");
        CHECK(ResolveGameFolder(good / "eboot.bin") == good, "eboot.bin itself");
        const fs::path app = work / "games2" / "CUSA01593-app";
        MakeGame(app, "CUSA01593", "01.02");
        CHECK(ResolveGameFolder(work / "games2") == app, "-app folder");
        CHECK(ResolveGameFolder(work / "nowhere") == work / "nowhere", "unknown unchanged");

        c = CheckGame(work / "nowhere");
        CHECK(!c.ok && HasText(c.problems, "does not exist"), "missing folder");
        Put(work / "game.pkg", "x");
        c = CheckGame(work / "game.pkg");
        CHECK(!c.ok && HasText(c.problems, ".pkg file"), "pkg");
        c = CheckGame(work / "abc.txt");
        CHECK(!c.ok && HasText(c.problems, "not a file"), "a file");

        const fs::path other = work / "other";
        MakeGame(other, "CUSA00001", "01.00");
        c = CheckGame(other);
        CHECK(!c.ok && HasText(c.problems, "This is CUSA00001, not CUSA01593"), "other title");
        const fs::path old = work / "old";
        MakeGame(old, "CUSA01593", "01.00");
        c = CheckGame(old);
        CHECK(!c.ok && HasText(c.problems, "version 01.00"), "old version");
        const fs::path bare = work / "bare";
        MakeGame(bare, "CUSA01593", "01.02", false, false, false);
        c = CheckGame(bare);
        CHECK(!c.ok && HasText(c.problems, "sce_module") && HasText(c.problems, "cpk"), "missing parts");
        CHECK(HasText(c.warnings, "npbind.dat"), "npbind warning");
        const fs::path badsfo = work / "badsfo";
        MakeGame(badsfo, "CUSA01593", "01.02");
        Put(badsfo / "sce_sys" / "param.sfo", "garbage");
        c = CheckGame(badsfo);
        CHECK(!c.ok && HasText(c.problems, "could not be read"), "bad sfo");
        const fs::path noeboot = work / "noeboot";
        MakeGame(noeboot, "CUSA01593", "01.02");
        fs::remove(noeboot / "eboot.bin");
        c = CheckGame(noeboot);
        CHECK(!c.ok && HasText(c.problems, "No eboot.bin"), "no eboot");

        // a 1.00 game folder with the 1.02 update beside it (the emulator lays <folder>-UPDATE over it)
        const auto update_only = [](const fs::path& d) { // an update: eboot, sfo, modules, no game data
            MakeGame(d, "CUSA01593", "01.02", false, true, false);
            Put(d / "eboot.bin", "a newer made-up eboot");
        };
        const fs::path two = work / "two";
        MakeGame(two / "CUSA01593", "CUSA01593", "01.00");
        update_only(two / "CUSA01593-UPDATE");
        CHECK(SiblingUpdateFolder(two / "CUSA01593") == two / "CUSA01593-UPDATE", "sibling -UPDATE");
        c = CheckGame(two / "CUSA01593");
        CHECK(c.ok && c.problems.empty(), "base + -UPDATE accepted: %s", c.problems.empty() ? "" : c.problems[0].c_str());
        CHECK(c.app_ver == "01.02" && c.base_app_ver == "01.00" && c.update_dir == two / "CUSA01593-UPDATE" &&
                  c.cpk_count == 1 && c.npbind,
              "base + -UPDATE facts");
        CHECK(c.eboot_sha256 == FileSha256(two / "CUSA01593-UPDATE" / "eboot.bin"), "the update's eboot is hashed");
        CHECK(ResolveGameFolder(two) == two / "CUSA01593", "parent of base + update: the base");
        CHECK(CheckGame(two / "CUSA01593" / "").ok, "trailing separator");
        // the -patch spelling, and a game folder not named after the title id
        const fs::path twop = work / "twop";
        MakeGame(twop / "J-Stars", "CUSA01593", "01.00");
        update_only(twop / "J-Stars-patch");
        c = CheckGame(twop / "J-Stars");
        CHECK(c.ok && c.update_dir == twop / "J-Stars-patch", "base + -patch accepted");
        // the update split the data: a module folder only in the update still counts
        fs::remove_all(twop / "J-Stars" / "sce_module");
        CHECK(CheckGame(twop / "J-Stars").ok, "sce_module from the update");
        // the update picked on its own, the game folder beside it: name the folder to pick
        c = CheckGame(two / "CUSA01593-UPDATE");
        CHECK(!c.ok && c.problems.size() == 1 && HasText(c.problems, "update on its own") &&
                  HasText(c.problems, "named CUSA01593 instead"),
              "update alone, base beside it: %s", c.problems.empty() ? "" : c.problems[0].c_str());
        c = CheckGame(twop / "J-Stars-patch");
        CHECK(!c.ok && HasText(c.problems, "named J-Stars instead"), "-patch alone");
        // even an update that carries game data: the game folder beside it is the one to pick
        Put(two / "CUSA01593-UPDATE" / "data" / "PS4" / "patch.cpk", "x");
        c = CheckGame(two / "CUSA01593-UPDATE");
        CHECK(!c.ok && HasText(c.problems, "named CUSA01593 instead"), "update with data, base beside it");
        CHECK(CheckGame(two / "CUSA01593").cpk_count == 2, "cpks of both folders");
        // the update alone with no game folder beside it
        const fs::path lone = work / "lone" / "CUSA01593-UPDATE";
        update_only(lone);
        c = CheckGame(lone);
        CHECK(!c.ok && c.problems.size() == 1 && HasText(c.problems, "Pick the main game folder") &&
                  HasText(c.problems, "-UPDATE at the end"),
              "update alone, nothing beside it");
        // a full 1.02 copy named -patch with nothing beside it is fine
        const fs::path fullp = work / "fullp" / "CUSA01593-patch";
        MakeGame(fullp, "CUSA01593", "01.02");
        CHECK(CheckGame(fullp).ok, "full copy named -patch");
        // a 1.00 folder alone: say how to add the update
        c = CheckGame(old);
        CHECK(!c.ok && HasText(c.problems, "needs the 1.02 update") && HasText(c.problems, "name it old-UPDATE"),
              "old version, how to add the update: %s", c.problems.empty() ? "" : c.problems[0].c_str());
        CHECK(SiblingUpdateFolder(old).empty(), "no sibling");
        // an update beside it that is not 1.02
        const fs::path wrong = work / "wrong";
        MakeGame(wrong / "CUSA01593", "CUSA01593", "01.00");
        MakeGame(wrong / "CUSA01593-UPDATE", "CUSA01593", "01.01", false, true, false);
        c = CheckGame(wrong / "CUSA01593");
        CHECK(!c.ok && HasText(c.problems, "is not the 1.02 update (it is version 01.01)"), "wrong update version");
        // -UPDATE wins over -patch, as in the emulator
        update_only(wrong / "CUSA01593-patch");
        c = CheckGame(wrong / "CUSA01593");
        CHECK(!c.ok && SiblingUpdateFolder(wrong / "CUSA01593") == wrong / "CUSA01593-UPDATE", "-UPDATE first");
        // another title's update does not count
        const fs::path alien = work / "alien";
        MakeGame(alien / "CUSA01593", "CUSA01593", "01.00");
        MakeGame(alien / "CUSA01593-UPDATE", "CUSA00001", "01.02", false, true, false);
        CHECK(!CheckGame(alien / "CUSA01593").ok, "other title's update");

        // a 1.02 game folder: the emulator still lays a sibling update over it, so it is checked too
        const fs::path stale = work / "stale";
        MakeGame(stale / "CUSA01593", "CUSA01593", "01.02");
        MakeGame(stale / "CUSA01593-UPDATE", "CUSA01593", "01.01", false, true, false);
        c = CheckGame(stale / "CUSA01593");
        CHECK(!c.ok && c.problems.size() == 1 && HasText(c.problems, "CUSA01593-UPDATE, is not the 1.02 update (it is version 01.01)") &&
                  HasText(c.problems, "Move it somewhere else or rename it (for example to CUSA01593-UPDATE-old)"),
              "1.02 base, stale update beside it: %s", c.problems.empty() ? "" : c.problems[0].c_str());
        fs::rename(stale / "CUSA01593-UPDATE", stale / "CUSA01593-UPDATE-old");
        c = CheckGame(stale / "CUSA01593");
        CHECK(c.ok && c.update_dir.empty() && c.eboot_sha256 == FileSha256(stale / "CUSA01593" / "eboot.bin"),
              "renamed away: the 1.02 folder plays as is");
        // another game's update beside a 1.02 base, and a -patch one
        const fs::path stale2 = work / "stale2";
        MakeGame(stale2 / "G", "CUSA01593", "01.02");
        MakeGame(stale2 / "G-patch", "CUSA00001", "01.02", false, true, false);
        c = CheckGame(stale2 / "G");
        CHECK(!c.ok && HasText(c.problems, "G-patch, is not the 1.02 update (it belongs to another game, CUSA00001)"),
              "1.02 base, other game's -patch");
        // an update with an eboot but no param.sfo would still replace the game's eboot: refused
        fs::remove_all(stale2 / "G-patch");
        Put(stale2 / "G-patch" / "eboot.bin", "some eboot");
        c = CheckGame(stale2 / "G");
        CHECK(!c.ok && HasText(c.problems, "missing or can't be read"), "1.02 base, update with eboot and no sfo");
        // an empty sibling folder hides nothing
        fs::remove_all(stale2 / "G-patch");
        fs::create_directories(stale2 / "G-patch");
        CHECK(CheckGame(stale2 / "G").ok, "1.02 base, empty sibling folder");
        // a good 1.02 update over a 1.02 base: used, and its eboot is the one hashed (the one the game runs)
        const fs::path both = work / "both";
        MakeGame(both / "CUSA01593", "CUSA01593", "01.02");
        update_only(both / "CUSA01593-UPDATE");
        c = CheckGame(both / "CUSA01593");
        CHECK(c.ok && c.update_dir == both / "CUSA01593-UPDATE" && c.base_app_ver == "01.02" &&
                  c.eboot_sha256 == FileSha256(both / "CUSA01593-UPDATE" / "eboot.bin") &&
                  c.eboot_sha256 != FileSha256(both / "CUSA01593" / "eboot.bin"),
              "1.02 base + 1.02 update: the update's eboot is hashed");
        // an update without its own eboot: the base's eboot runs and is hashed
        fs::remove(both / "CUSA01593-UPDATE" / "eboot.bin");
        c = CheckGame(both / "CUSA01593");
        CHECK(c.ok && c.eboot_sha256 == FileSha256(both / "CUSA01593" / "eboot.bin"), "update without eboot: base eboot");
        // the problem lines are plain words for players
        for (const fs::path& d : {two / "CUSA01593-UPDATE", lone, old, wrong / "CUSA01593"}) {
            for (const auto& p : CheckGame(d).problems) {
                CHECK(p.find("overlay") == std::string::npos && p.find("mount") == std::string::npos &&
                          p.find("APP_VER") == std::string::npos && p.find("merged") == std::string::npos,
                      "plain words: %s", p.c_str());
            }
        }
    }

    // ---- sessions ---------------------------------------------------------------------------
    {
        const fs::path root = work / "sessions";
        for (const char* n : {"20261201-100000", "20261203-090000", "20261202-120000", "20261203-100000",
                              "20261130-235959"})
            fs::create_directories(root / n);
        CHECK(Session::Prune(root, 2) == 3, "prune removes 3");
        CHECK(fs::exists(root / "20261203-100000") && fs::exists(root / "20261203-090000") &&
                  !fs::exists(root / "20261202-120000"),
              "newest kept");
        CHECK(Session::Prune(root, 0) == 1 && fs::exists(root / "20261203-100000"), "keep at least 1");

        // Session recorder folders (<16 hex>-<side>) are kept by last write time, apart from the game starts.
        const fs::path r2 = work / "sessions2";
        for (const char* n : {"20261203-100000", "20261203-110000", "20261203-120000"})
            fs::create_directories(r2 / n);
        const char* recs[] = {"ffffffffffffffff-host", "0000000000000001-join", "1234567890abcdef-local"};
        const auto base = fs::file_time_type::clock::now();
        for (int i = 0; i < 3; ++i) {
            fs::create_directories(r2 / recs[i]);
            fs::last_write_time(r2 / recs[i], base - std::chrono::hours(3 - i)); // recs[2] newest, recs[0] oldest
        }
        CHECK(Session::Prune(r2, 2) == 2, "prune removes one of each kind");
        CHECK(fs::exists(r2 / "20261203-120000") && fs::exists(r2 / "20261203-110000") &&
                  !fs::exists(r2 / "20261203-100000"),
              "game starts by name");
        CHECK(fs::exists(r2 / recs[2]) && fs::exists(r2 / recs[1]) && !fs::exists(r2 / recs[0]),
              "recorder folders by time, not by name");

        const auto t = Session::Clock::now();
        const std::string st = Session::Stamp(t);
        CHECK(st.size() == 15 && st[8] == '-', "stamp %s", st.c_str());
        CHECK(Session::ExitHex(-1073741819) == "0xC0000005", "exit hex %s", Session::ExitHex(-1073741819).c_str());
        CHECK(Session::ExitHex(std::nullopt).empty(), "no code");

        Session::Info info;
        info.id = "0123456789abcdef";
        info.started = t;
        info.ended = t + std::chrono::seconds(90);
        info.exit_code = 0;
        info.mode = "enhanced";
        auto j = nlohmann::json::parse(Session::InfoJson(info));
        CHECK(j.at("duration_s") == 90 && j.at("crashed") == false && j.at("exit_hex") == "0x00000000" &&
                  j.at("mode") == "enhanced" && j.at("schema") == 1,
              "session.json");
        info.exit_code.reset();
        j = nlohmann::json::parse(Session::InfoJson(info));
        CHECK(j.at("exit_code").is_null() && j.at("crashed") == false, "unknown exit");

        const fs::path logs = work / "log", sess = work / "sess1";
        fs::create_directories(sess);
        Put(logs / "old.txt", "old");
        fs::last_write_time(logs / "old.txt", fs::file_time_type::clock::now() - std::chrono::hours(1));
        const auto since = fs::file_time_type::clock::now();
        Put(logs / "CUSA01593.log", "game");
        Put(logs / "jstars_launcher.log", "launcher");
        CHECK(Session::CollectLogs(logs, sess, since) == 2, "two new logs");
        CHECK(fs::exists(sess / "shad_log.txt") && fs::exists(sess / "jstars_launcher.log") &&
                  !fs::exists(sess / "old.txt"),
              "game log renamed, old log left");

        const std::string out =
            "\r\nSupport bundle ready (120 KB):\r\n  C:\\Users\\x\\Desktop\\jstars-bundle-tb1-a-b-solo.zip\r\n"
            "Send this file to the team.\r\n\r\npath  : C:\\Users\\x\\Desktop\\jstars-bundle-tb1-a-b-solo.zip\r\n";
        CHECK(Session::BundlePathFromOutput(out) == "C:\\Users\\x\\Desktop\\jstars-bundle-tb1-a-b-solo.zip",
              "bundle path");
        CHECK(Session::BundlePathFromOutput("Could not make the bundle: disk full\n").empty(), "no bundle");

        // a crash at start-up: name the graphics driver when the log or the PC check points at Vulkan
        CHECK(Session::VulkanStartFailure("[Debug] <Critical> assert.cpp:29 assert_fail_impl: Assertion Failed!\n"
                                          "Failed to create instance: ErrorIncompatibleDriver\n"),
              "vulkan: no instance");
        CHECK(Session::VulkanStartFailure("Vulkan 1.3 is required, but only 1.2 is supported by device!"),
              "vulkan: too old");
        CHECK(Session::VulkanStartFailure("Required Vulkan extension unavailable: VK_EXT_robustness2"), "vulkan: ext");
        CHECK(Session::VulkanStartFailure("[Render.Vulkan] <Critical> (shadPS4:Main) vk_instance.cpp:608 "
                                          "CreateDevice: Failed to create device: ErrorFeatureNotPresent"),
              "vulkan: device");
        CHECK(!Session::VulkanStartFailure("[Render.Vulkan] <Warning> (shadPS4:Main) vk_instance.cpp:253 lambda: "
                                           "Extension VK_AMD_shader_explicit_vertex_parameter unavailable.\n"
                                           "[Kernel.Fs] <Error> open failed\n"),
              "vulkan: warnings only");
        Session::Info ci;
        ci.started = Session::Clock::now();
        ci.ended = ci.started + std::chrono::seconds(4);
        ci.exit_code = -1073740791;
        const std::string vk_log = "Failed to create instance: ErrorIncompatibleDriver";
        const std::string cause = Session::CrashCause(ci, vk_log, true);
        CHECK(cause == "Your graphics driver may be too old or doesn't support Vulkan. Update it and try again.",
              "early vulkan crash: %s", cause.c_str());
        CHECK(!Session::CrashCause(ci, "", false).empty(), "early crash, PC check fails");
        CHECK(Session::CrashCause(ci, "", true).empty(), "early crash, nothing points at Vulkan");
        Session::Info late = ci;
        late.ended = ci.started + std::chrono::minutes(5);
        CHECK(Session::CrashCause(late, vk_log, false).empty(), "a late crash: no guess");
        Session::Info clean = ci;
        clean.exit_code = 0;
        CHECK(Session::CrashCause(clean, vk_log, false).empty(), "a clean exit: no cause");
        Session::Info unknown = ci;
        unknown.exit_code.reset();
        CHECK(Session::CrashCause(unknown, vk_log, false).empty(), "unknown exit: no cause");
        // the game's memory was refused (memory_reserve.h): named whenever it comes, Vulkan or not
        Session::Info mem = late;
        mem.exit_code = JStars::MemoryReserve::kExitNoMemory;
        CHECK(Session::CrashCause(mem, "", true) == JStars::MemoryReserve::kMessage, "refused memory: plain cause");
        CHECK(Session::ExitHex(mem.exit_code) == "0x4A530001", "refused memory exit code: %s",
              Session::ExitHex(mem.exit_code).c_str());
    }

    { // memory_reserve.h Retry: tries until it works, waits between tries only, gives up after `tries`
        int calls = 0, waits = 0, waited_ms = 0;
        int used = JStars::MemoryReserve::Retry([&] { return ++calls == 3; },
                                                [&](int ms) {
                                                    ++waits;
                                                    waited_ms += ms;
                                                });
        CHECK(used == 3 && calls == 3 && waits == 2 && waited_ms == 2 * JStars::MemoryReserve::kWaitMs,
              "third try works (used %d, waits %d)", used, waits);
        calls = waits = 0;
        used = JStars::MemoryReserve::Retry([&] { return ++calls < 0; }, [&](int) { ++waits; });
        CHECK(used == 0 && calls == JStars::MemoryReserve::kTries && waits == JStars::MemoryReserve::kTries - 1,
              "gives up after %d tries", JStars::MemoryReserve::kTries);
        CHECK(JStars::MemoryReserve::kTries * JStars::MemoryReserve::kWaitMs >= 5000 &&
                  JStars::MemoryReserve::kTries * JStars::MemoryReserve::kWaitMs <= 6000,
              "about 5 s in all");
        calls = waits = 0;
        used = JStars::MemoryReserve::Retry([&] { return ++calls > 0; }, [&](int) { ++waits; });
        CHECK(used == 1 && waits == 0, "first try: no wait");
    }

    // ---- the page model -----------------------------------------------------------------------
    {
        // first run: Welcome, choose the folder, a refused folder, then a good one
        Model m(Settings{}, ModelConfig{true, {}, {}, "tb1-test"});
        View v = m.BuildView();
        CHECK(v.page == Page::Welcome && Focused(v) == RowId::ChooseFolder && !v.body.empty(), "welcome");
        CHECK(v.status == "tb1-test", "build label");
        CHECK(m.Feed(Input::Confirm) == Action::PickFolder, "choose folder");
        m.SetBusy("Checking");
        CHECK(m.Feed(Input::Down) == Action::None && Focused(m.BuildView()) == RowId::ChooseFolder,
              "busy ignores input");
        GameCheck bad;
        bad.problems = {"This is CUSA00001, not CUSA01593 (J-Stars Victory VS+ for PS4)."};
        CHECK(m.FolderChecked("D:\\x", bad) == Action::None, "refused: nothing saved");
        v = m.BuildView();
        CHECK(v.dialog == DialogKind::FolderProblems && v.dialog_text == bad.problems && !m.Busy(),
              "problems dialog");
        CHECK(m.Feed(Input::Confirm) == Action::PickFolder, "choose another");
        CHECK(m.GetSettings().game_dir.empty(), "still no folder");
        GameCheck good = GoodCheck();
        good.warnings = {"Trophies use a fallback (sce_sys\\npbind.dat is missing); the game plays normally."};
        CHECK(m.FolderChecked("D:\\Games\\CUSA01593", good) == Action::SaveSettings, "good folder saves");
        v = m.BuildView();
        CHECK(v.page == Page::Main && v.dialog == DialogKind::None, "main, no dialog for the trophy warning");
        CHECK(v.help.find("Game folder OK: CUSA01593 version 01.02.") != std::string::npos &&
                  v.help.find("Trophies use a fallback") != std::string::npos && v.help.find('\n') == std::string::npos,
              "one-line notice: %s", v.help.c_str());
        CHECK(m.GetSettings().game_dir == "D:\\Games\\CUSA01593" && m.GetSettings().game, "folder kept");
        CHECK(m.GetDialog() == DialogKind::None, "nothing to close");
        {
            Model mu(Settings{}, ModelConfig{});
            GameCheck up = GoodCheck();
            up.update_dir = "D:\\Games\\CUSA01593-UPDATE";
            up.base_app_ver = "01.00";
            mu.FolderChecked("D:\\Games\\CUSA01593", up);
            CHECK(mu.BuildView().help.find("with the update folder next to it") != std::string::npos,
                  "notice names the update folder");
        }

        // main page
        v = m.BuildView();
        CHECK(Focused(v) == RowId::Play && v.rows.size() == 6, "main rows");
        {
            // owner 2026-12-04: Play, Mode (Base / Enhanced), Game folder, Settings, Make a support bundle, Quit
            const RowId want[] = {RowId::Play,         RowId::Enhanced, RowId::GameFolder,
                                  RowId::OpenSettings, RowId::Bundle,   RowId::Quit};
            bool order = v.rows.size() == 6;
            for (size_t i = 0; order && i < 6; ++i) order = v.rows[i].id == want[i];
            CHECK(order, "main page order");
            CHECK(RowIndex(v, RowId::HostMatch) < 0 && RowIndex(v, RowId::JoinMatch) < 0, "no Host / Join rows");
            for (const auto& r : v.rows)
                CHECK(r.desc.find("Host a match") == std::string::npos && r.desc.find("Join a match") == std::string::npos,
                      "no row text sends players to Host / Join: %s", r.desc.c_str());
        }
        CHECK(RowValue(v, RowId::Enhanced) == "Base" && v.rows[1].label == "Mode", "fresh: Mode Base");
        CHECK(m.Feed(Input::Confirm) == Action::Play, "play");

        // Mode: one row, Left / Right or Cross switches Base / Enhanced
        m.Feed(Input::Down);
        v = m.BuildView();
        CHECK(Focused(v) == RowId::Enhanced, "mode row directly under Play");
        bool change = false;
        for (const auto& g : v.guide) change = change || g.label == "Change";
        CHECK(change, "Change in the guide on a toggle row");
        CHECK(m.Feed(Input::Confirm) == Action::SaveSettings && m.GetSettings().mode == Mode::Enhanced,
              "enhanced on");
        CHECK(RowValue(m.BuildView(), RowId::Enhanced) == "Enhanced", "shows Enhanced");
        CHECK(m.Feed(Input::Right) == Action::SaveSettings && m.GetSettings().mode == Mode::Base, "back to Base");
        CHECK(m.BuildView().help.find("Base") == 0, "help line explains Base");
        CHECK(m.Feed(Input::Left) == Action::SaveSettings && m.GetSettings().mode == Mode::Enhanced, "Left switches");
        m.Feed(Input::Left);

        // settings page and back, focus restored
        m.Feed(Input::Down); // game folder
        CHECK(m.Feed(Input::Confirm) == Action::PickFolder, "change folder");
        m.FolderCancelled();
        CHECK(m.BuildView().notice, "cancel notice");
        m.Feed(Input::Down);
        CHECK(Focused(m.BuildView()) == RowId::OpenSettings, "settings row");
        m.Feed(Input::Confirm);
        v = m.BuildView();
        CHECK(v.page == Page::Settings && Focused(v) == RowId::RecordPerf, "settings page");
        CHECK(m.Feed(Input::Confirm) == Action::SaveSettings && !m.GetSettings().record_perf, "perf off");
        m.Feed(Input::Down);
        CHECK(Focused(m.BuildView()) == RowId::Display && RowValue(m.BuildView(), RowId::Display) == "Windowed",
              "display row");
        CHECK(m.Feed(Input::Confirm) == Action::SaveDisplay && m.GetDisplay().full_screen, "display: full screen");
        CHECK(RowValue(m.BuildView(), RowId::Display) == "Full screen", "full screen shown");
        CHECK(m.Feed(Input::Left) == Action::SaveDisplay && !m.GetDisplay().full_screen, "Left: back to windowed");
        m.Feed(Input::Down);
        CHECK(Focused(m.BuildView()) == RowId::Resolution, "resolution row");
        m.Feed(Input::Down);
        CHECK(m.Feed(Input::Confirm) == Action::RebuildArt, "rebuild art");
        CHECK(m.Feed(Input::Back) == Action::None && m.GetPage() == Page::Main &&
                  Focused(m.BuildView()) == RowId::OpenSettings,
              "back restores focus");

        // Back walks to Quit, then quits; wrap-around
        CHECK(m.Feed(Input::Back) == Action::None && Focused(m.BuildView()) == RowId::Quit, "back to Quit");
        CHECK(m.Feed(Input::Down) == Action::None && Focused(m.BuildView()) == RowId::Play, "wraps");
        m.Feed(Input::Up);
        CHECK(m.Feed(Input::Back) == Action::Quit, "quit");

        // mouse
        v = m.BuildView();
        m.Point(RowIndex(v, RowId::Bundle));
        CHECK(Focused(m.BuildView()) == RowId::Bundle, "hover focuses");
        CHECK(m.Click(RowIndex(v, RowId::Play)) == Action::Play, "click plays");
        CHECK(m.Click(99) == Action::None && m.Click(-1) == Action::None, "click outside");

        // the game ended badly: offer a bundle; bundle result
        m.GameEnded(false, "0x00000000");
        CHECK(m.GetDialog() == DialogKind::None, "clean exit: no dialog");
        m.GameEnded(true, "0xC0000005");
        v = m.BuildView();
        CHECK(v.dialog == DialogKind::Crashed && HasText(v.dialog_text, "0xC0000005") && v.dialog_text.size() == 2,
              "crash dialog");
        {
            Model mc(Settings{}, ModelConfig{});
            mc.GameEnded(true, "0xC0000409", "Your graphics driver may be too old or doesn't support Vulkan. Update it and try again.");
            const View cv = mc.BuildView();
            CHECK(cv.dialog == DialogKind::Crashed && cv.dialog_text.size() == 3 && HasText(cv.dialog_text, "graphics driver") &&
                      HasText(cv.dialog_text, "support bundle"),
                  "crash dialog names the likely cause");
        }
        CHECK(m.Click(0) == Action::None && m.GetDialog() == DialogKind::Crashed, "rows dead under a dialog");
        m.PointButton(0);
        CHECK(m.BuildView().buttons[0].focused, "hover button");
        CHECK(m.Feed(Input::Confirm) == Action::MakeBundle, "make bundle");
        m.SetBusy("Making a support bundle...");
        CHECK(m.BuildView().guide.empty() && !m.BuildView().busy.empty(), "busy view");
        m.BundleMade("C:\\b.zip", "");
        v = m.BuildView();
        CHECK(v.dialog == DialogKind::BundleDone && HasText(v.dialog_text, "C:\\b.zip") && !m.Busy(), "bundle done");
        CHECK(v.buttons.size() == 2 && v.buttons[0].label == "Show in folder" && v.buttons[1].label == "OK",
              "bundle done: Show in folder, OK");
        CHECK(m.BundlePath() == "C:\\b.zip", "bundle path kept");
        CHECK(m.Feed(Input::Confirm) == Action::ShowBundle && m.GetDialog() == DialogKind::None, "show in folder");
        m.BundleMade("C:\\b.zip", "");
        CHECK(m.ClickButton(1) == Action::None && m.GetDialog() == DialogKind::None, "OK just closes");
        m.BundleMade("", "The bundle tool stopped with code 1.");
        CHECK(m.GetDialog() == DialogKind::BundleFailed, "bundle failed");
        m.Feed(Input::Back);

        // a setup-check build: online stays off and says why
        Settings on;
        on.game_dir = "D:\\g";
        on.online = true;
        Model t0(on, ModelConfig{false, {}, {}, "tb0-x"});
        CHECK(!t0.GetSettings().online, "tb0 forces online off");
        v = t0.BuildView();
        CHECK(v.rows.size() == 6 && RowIndex(v, RowId::Online) < 0, "tb0: the same six rows");
        CHECK(Model(on, ModelConfig{}).BuildView().page == Page::Main, "folder set: Main first");
    }

    // ---- list fit (overlay/list_fit.h, hub_painter.cpp RowsCore) ---------------------------------
    {
        // the shipped layout, in design space (1920 x 1080 scaled uniformly into the window, so this holds at
        // 1296 x 759, at the smallest window and at any other size): the last row's bottom, and the panel's padding
        // under it, stay at or above the help line's top, for the main page (6 rows) and longer lists
        namespace LF = JStars::Overlay::ListFit;
        const auto lay = nlohmann::json::parse(JStars::Assets::kHubLayoutJson);
        const auto& ls = lay.at("list");
        const float top = lay.at("content").at("top_body").get<float>();
        const float row_h = ls.at("row_h").get<float>(), gap = ls.at("gap").get<float>();
        const float pad_bottom = ls.at("panel_pad")[3].get<float>();
        const float help_top = lay.at("help_band").at("rect")[1].get<float>();
        const float limit = help_top - pad_bottom - 6.0f; // as RowsCore
        const float min_pitch = ls.value("min_pitch", 50.0f);
        CHECK(top + 8 * (row_h + gap) - gap + pad_bottom > help_top, "8 rows at full size would cross the help line");
        for (const int n : {6, 7, 8, 10, 30}) {
            for (int focus = 0; focus < n; ++focus) {
                const LF::Fit f = LF::Compute(n, focus, top, limit, row_h, gap, min_pitch);
                const float bottom = LF::Bottom(f, top);
                CHECK(bottom <= help_top && bottom + pad_bottom <= help_top,
                      "n=%d focus=%d: last row ends at %.1f, help line at %.1f", n, focus, bottom, help_top);
                CHECK(f.row_h + f.gap >= min_pitch - 0.01f, "n=%d: pitch %.1f >= minimum", n, f.row_h + f.gap);
                CHECK(focus >= f.first && focus < f.first + f.count, "n=%d: focus %d shown", n, focus);
                if (n <= 10) {
                    CHECK(f.first == 0 && f.count == n, "n=%d: every row shown", n);
                } else {
                    CHECK(f.count >= 5 && f.count < n && f.first + f.count <= n, "n=%d: a window that scrolls", n);
                }
            }
        }
        CHECK(LF::Compute(6, 0, top, limit, row_h, gap, min_pitch).row_h == row_h, "the main page's 6 rows keep their size");
        CHECK(LF::Compute(7, 0, top, limit, row_h, gap, min_pitch).row_h == row_h, "7 rows keep their size");
        CHECK(LF::Compute(30, 29, top, limit, row_h, gap, min_pitch).first > 0, "focus at the end scrolls the list");
        CHECK(LF::Compute(0, -1, top, limit, row_h, gap, min_pitch).count == 0, "no rows");
    }

    return Check::Finish("launcher_test");
}
