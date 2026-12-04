// SPDX-FileCopyrightText: Copyright 2026 jamesdwise45-spec
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Host test of src/jstars/online/hub_model.h: the J-Stars Online hub's pages, focus, tabs, dialogs, settings save on leave, host:port
// validation, the on-screen keyboard, Who's playing, the text table and determinism. No game, no files (the scratch dir is ignored).
#include "../hub_model.h"
#include <cctype>
#include <cstdio>
#include <set>
#include <string>

using namespace JStars::Online::Hub;
static int fails = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static std::string lower(std::string s)
{
    for (char& c : s) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return s;
}
static bool bad_word(const std::string& s)
{
    if (lower(s).find(std::string("roll") + "back") != std::string::npos) return true;   // the technique's name
    if (s.find("AI") != std::string::npos) return true;   // the acronym, any position
    const std::string l = lower(s);                         // "ai" as a whole word
    for (size_t i = l.find("ai"); i != std::string::npos; i = l.find("ai", i + 1)) {
        const bool a = i == 0 || !std::isalpha(static_cast<unsigned char>(l[i - 1]));
        const bool b = i + 2 >= l.size() || !std::isalpha(static_cast<unsigned char>(l[i + 2]));
        if (a && b) return true;
    }
    return false;
}
static const ItemView* item(const View& v, ItemId id)
{
    for (const auto& it : v.items) if (it.id == id) return &it;
    return nullptr;
}
static ItemId focused(const View& v)
{
    for (const auto& it : v.items) if (it.focused) return it.id;
    return ItemId::None;
}
static int active_tab(const std::vector<TabView>& t)
{
    for (int i = 0; i < static_cast<int>(t.size()); i++) if (t[i].active) return i;
    return -1;
}
static void focus_to(Model& m, ItemId id)
{
    for (int i = 0; i < 12 && focused(m.view()) != id; i++) m.input(Input::Down);
}
static void subtab_to(Model& m, int t)
{
    for (int i = 0; i < 4 && active_tab(m.view().sub_tabs) != t; i++) m.input(Input::R1);
}
static void press(Model& m, std::initializer_list<Input> ins) { for (Input i : ins) m.input(i); }
static Model online_model(std::vector<ProfileEntry> profiles = {{"p1", "Goku"}, {"p2", "Luffy"}})
{
    Config c;
    c.saved.server = "lobby.example.org:3657";
    c.profiles = std::move(profiles);
    return Model(c);
}
// Move the keyboard cursor to a glyph on the current page (test helper; uses only Up/Down/Left/Right).
static bool kb_goto(Model& m, const std::string& glyph)
{
    for (int guard = 0; guard < 400; guard++) {
        const View v = m.view();
        int fr = -1, fc = -1, tr = -1, tc = -1;
        for (int r = 0; r < static_cast<int>(v.keyboard.rows.size()); r++)
            for (int c = 0; c < static_cast<int>(v.keyboard.rows[r].size()); c++) {
                if (v.keyboard.rows[r][c].focused) fr = r, fc = c;
                if (v.keyboard.rows[r][c].kind == KeyKind::Char && v.keyboard.rows[r][c].glyph == glyph) tr = r, tc = c;
            }
        if (tr < 0 || fr < 0) return false;
        if (fr == tr && fc == tc) return true;
        m.input(fr != tr ? Input::Down : Input::Right);
    }
    return false;
}
static bool kb_goto_special(Model& m, KeyKind k)
{
    for (int guard = 0; guard < 100; guard++) {
        const View v = m.view();
        const auto& last = v.keyboard.rows.back();
        bool on_last = false;
        for (const auto& key : last) on_last = on_last || key.focused;
        if (!on_last) { m.input(Input::Down); continue; }
        for (const auto& key : last) if (key.focused && key.kind == k) return true;
        m.input(Input::Right);
    }
    return false;
}
static void type(Model& m, const std::string& s)
{
    for (const auto& ch : utf8_split(s)) {
        if (ch == " ") { m.input(Input::Triangle); continue; }
        bool found = false;
        for (int p = 0; p < 3 && !found; p++) {
            found = kb_goto(m, ch);
            if (!found) m.input(Input::R1);
        }
        CHECK(found);
        if (found) m.input(Input::Cross);
    }
}

int main(int, char**)
{
    // ---- text table ------------------------------------------------------------------------------------------------------------------
    {
        std::set<std::string> keys;
        for (int i = 0; i < kTextCount; i++) {
            const Text t = static_cast<Text>(i);
            CHECK(!bad_word(text(t)));
            keys.insert(text_key(t));
            if (i > 0) CHECK(text(t)[0] != 0);
        }
        CHECK(static_cast<int>(keys.size()) == kTextCount);
        CHECK(bad_word(std::string("Roll") + "back on") && bad_word(std::string("ROLL") + "BACK") && bad_word("an AI") && bad_word("ai menus") && !bad_word("Try again"));
        CHECK(std::string(text(Text::SetNetcodeLabel)) == "Netcode: the game's own (delay-based)");
        for (int p = 0; p < 3; p++)
            for (const auto& r : kb_rows(static_cast<KbPage>(p))) for (const auto& g : r) CHECK(utf8_len(g) == 1);
    }

    // ---- online is always on (owner 2026-12-04): a fresh install opens straight into the lobby home; no on / off text --------------
    {
        Model m;   // fresh install: no profiles, no server, nothing saved
        View v = m.view();
        CHECK(v.page == Page::Play && v.tabs.size() == 5 && active_tab(v.tabs) == 0 && focused(v) == ItemId::QuickMatch);
        CHECK(v.items.size() == 5 && v.dialog.kind == Dialog::None && !v.busy && !m.busy());
        for (const auto& it : v.items) CHECK(it.id >= ItemId::QuickMatch && it.id <= ItemId::RecentPlayers);
        for (int i = 0; i < kTextCount; i++) {
            std::string t = text(static_cast<Text>(i));
            for (auto& ch : t) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            for (const char* w : {"online on", "online off", "go online", "go offline", "turn online", "online is off", "offline"})
                CHECK(t.find(w) == std::string::npos);
        }
        // nothing is asked of the caller (no server contact) until the player picks a lobby entry
        CHECK(m.input(Input::Down).kind == ActionKind::None && m.input(Input::Up).kind == ActionKind::None);
        const Action a = m.input(Input::Cross);
        CHECK(a.kind == ActionKind::OpenLobby && a.lobby == 0);
        CHECK(m.input(Input::Circle).kind == ActionKind::Close);
    }

    // ---- the firewall, in the hub (always allow, minimal setup): due -> the helper at once, no question of ours (Windows' UAC
    // prompt is the only one; a non-blocking line says so); refused -> once more at the next match-looking lobby entry, then quiet;
    // not due -> nothing; a block rule -> its message at a lobby entry, Try anyway focused -----------------------------------------
    {
        // due: the helper launches with no question
        Model m = online_model();
        Action a = m.set_firewall(true, false);
        CHECK(a.kind == ActionKind::AllowFirewall && a.lobby == -1);
        View v = m.view();
        CHECK(v.dialog.kind == Dialog::None && !v.busy && !m.busy() && v.message == Text::MsgFirewallAsking);
        CHECK(text(Text::MsgFirewallAsking) == std::string("Windows will ask once: choose Yes (mouse, or Left then Enter)."));
        CHECK(m.set_firewall(true, false).kind == ActionKind::None);   // a second status read while the prompt is up: nothing more
        CHECK(m.input(Input::Down).kind == ActionKind::None && m.input(Input::Up).kind == ActionKind::None);   // the hub stays usable
        a = m.input(Input::Cross);   // a lobby entry while the prompt is up: it just opens
        CHECK(a.kind == ActionKind::OpenLobby && a.lobby == 0);
        // refused: one more try at the next lobby entry that looks for a match (the entry opens beside it), then quiet
        m.firewall_result(false);
        CHECK(m.firewall_due() && m.view().dialog.kind == Dialog::None && m.view().message != Text::MsgFirewallAsking);
        focus_to(m, ItemId::RecentPlayers);
        a = m.input(Input::Cross);   // Recent Players looks for no match: no retry there
        CHECK(a.kind == ActionKind::OpenLobby && a.lobby == 4);
        focus_to(m, ItemId::CreateRoom);
        a = m.input(Input::Cross);
        CHECK(a.kind == ActionKind::AllowFirewall && a.lobby == 1 && !m.busy() && m.view().dialog.kind == Dialog::None);
        CHECK(m.view().message == Text::MsgFirewallAsking);
        m.firewall_result(false);   // refused again
        for (int i = 0; i < 3; i++) {
            a = m.input(Input::Cross);
            CHECK(a.kind == ActionKind::OpenLobby && a.lobby == 1 && m.view().dialog.kind == Dialog::None);   // quiet from now on
        }
        CHECK(m.set_firewall(true, false).kind == ActionKind::None);   // a later status read does not start it again
        // allowed at the first prompt: done, no more
        Model ok = online_model();
        CHECK(ok.set_firewall(true, false).kind == ActionKind::AllowFirewall);
        ok.firewall_result(true);
        CHECK(!ok.firewall_due() && ok.view().message == Text::None);
        focus_to(ok, ItemId::QuickMatch);
        CHECK(ok.input(Input::Cross).kind == ActionKind::OpenLobby);
        // not due: nothing at all
        Model n = online_model();
        CHECK(n.set_firewall(false, false).kind == ActionKind::None && n.view().message == Text::None && !n.firewall_due());
        a = n.input(Input::Cross);
        CHECK(a.kind == ActionKind::OpenLobby && a.lobby == 0);
        n.firewall_result(false);   // a stray answer is ignored
        CHECK(n.view().message == Text::None);
        // the keyboard being up does not hold the helper back (no dialog of ours to show)
        Model k = online_model();
        k.input(Input::R1);
        focus_to(k, ItemId::CreateProfile);
        k.input(Input::Cross);
        CHECK(k.view().keyboard.open);
        CHECK(k.set_firewall(true, false).kind == ActionKind::AllowFirewall && k.view().keyboard.open);
        // kept across processes (BRANCH_REVIEW 1): one shown before -> no prompt on open, one retry at a match-looking entry
        Model p1 = online_model();
        CHECK(p1.set_firewall(true, false, 1).kind == ActionKind::None && p1.view().message == Text::None);
        focus_to(p1, ItemId::QuickMatch);
        a = p1.input(Input::Cross);
        CHECK(a.kind == ActionKind::AllowFirewall && a.lobby == 0 && p1.firewall_asks() == 2);
        p1.firewall_result(false);
        CHECK(p1.input(Input::Cross).kind == ActionKind::OpenLobby);   // then quiet
        // two shown before: never again for this path
        Model p2 = online_model();
        CHECK(p2.set_firewall(true, false, 2).kind == ActionKind::None);
        for (int i = 0; i < 3; i++) CHECK(p2.input(Input::Cross).kind == ActionKind::OpenLobby);
        // a return relaunch (the hub opened by itself after a match): never a prompt on open; the entry may still ask
        Model rr = online_model();
        CHECK(rr.set_firewall(true, false, 0, false).kind == ActionKind::None && rr.view().message == Text::None);
        CHECK(rr.set_firewall(true, false, 0, false).kind == ActionKind::None);
        focus_to(rr, ItemId::RecentPlayers);
        CHECK(rr.input(Input::Cross).kind == ActionKind::OpenLobby);
        focus_to(rr, ItemId::CreateRoom);
        a = rr.input(Input::Cross);
        CHECK(a.kind == ActionKind::AllowFirewall && rr.firewall_asks() == 1);
        rr.firewall_result(false);
        CHECK(rr.input(Input::Cross).kind == ActionKind::AllowFirewall && rr.firewall_asks() == 2);   // the one retry
        rr.firewall_result(false);
        CHECK(rr.input(Input::Cross).kind == ActionKind::OpenLobby);
        // the count the caller keeps: 1 after the open-time prompt
        Model c1 = online_model();
        CHECK(c1.set_firewall(true, false, 0, true).kind == ActionKind::AllowFirewall && c1.firewall_asks() == 1);
        // a block rule: one message at a match-looking lobby entry, Try anyway focused (goes on), Back stays; the rule is never touched
        Model b = online_model();
        CHECK(b.set_firewall(true, true).kind == ActionKind::None);
        CHECK(b.view().dialog.kind == Dialog::None && !b.firewall_due());
        focus_to(b, ItemId::JoinByCode);
        CHECK(b.input(Input::Cross).kind == ActionKind::None);
        v = b.view();
        CHECK(v.dialog.kind == Dialog::FirewallBlocked && v.dialog.title == Text::DlgFwBlockedTitle && v.dialog.buttons[0].focused &&
              v.dialog.buttons[0].label == Text::BtnTryAnyway && v.dialog.buttons[1].label == Text::BtnBack);
        a = b.input(Input::Cross);   // Try anyway
        CHECK(a.kind == ActionKind::OpenLobby && a.lobby == 3 && b.view().dialog.kind == Dialog::None);
        b.input(Input::Cross);
        b.input(Input::Right);
        CHECK(b.input(Input::Cross).kind == ActionKind::None && b.view().dialog.kind == Dialog::None);   // Back
        b.input(Input::Cross);
        CHECK(b.input(Input::Circle).kind == ActionKind::None && b.view().dialog.kind == Dialog::None);   // Circle = Back
    }

    // ---- the prerelease view (UX review A7): only Play and About; nothing that does nothing is in view --------------------------
    {
        Config c;
        c.saved.server = "lobby.example.org:3657";
        c.build = "tb1 abc123";
        c.server_status = "Set by this build";
        c.prerelease = true;
        Model m(c);
        View v = m.view();
        CHECK(v.page == Page::Play && v.tabs.size() == 2 && v.tabs[0].label == Text::TabPlay && v.tabs[1].label == Text::SetTabAbout);
        CHECK(v.tabs[0].active && v.tabs[1].enabled);
        m.input(Input::R1);
        v = m.view();
        CHECK(m.page() == Page::Settings && v.tabs[1].active && v.sub_tabs.empty() && v.title == Text::SetTabAbout);
        CHECK(v.help_text == Text::HelpAbout && v.items.size() == 2 && v.items[0].id == ItemId::Build && v.items[0].value == "tb1 abc123" &&
              v.items[1].id == ItemId::ServerStatus && v.items[1].value == "Set by this build");
        for (const auto& it : v.items)
            for (ItemId gone : {ItemId::Server, ItemId::Relay, ItemId::UdpPort, ItemId::Upnp, ItemId::InputDelay, ItemId::NetcodeLabel})
                CHECK(it.id != gone);
        CHECK(m.input(Input::Cross).kind == ActionKind::None && m.input(Input::Left).kind == ActionKind::None);
        m.input(Input::R1);   // About -> Play (two tabs)
        CHECK(m.page() == Page::Play);
        m.input(Input::L1);
        CHECK(m.page() == Page::Settings);
        CHECK(m.input(Input::Circle).kind == ActionKind::None && m.page() == Page::Play);   // nothing changed: no save, back to Play
        // a full random walk never reaches a hidden page or setting row
        uint32_t r = 7;
        for (int step = 0; step < 5000; step++) {
            r = r * 1664525u + 1013904223u;
            const Input in = static_cast<Input>((r >> 8) % static_cast<int>(Input::Count));
            if (in == Input::Circle && m.page() == Page::Play) continue;
            const Action a = m.input(in);
            CHECK(a.kind != ActionKind::SaveSettings);
            CHECK(m.page() == Page::Play || m.page() == Page::Settings || m.page() == Page::WhosPlaying || m.page() == Page::CreateProfile);
            if (m.page() == Page::Settings) for (const auto& it : m.view().items) CHECK(it.id == ItemId::Build || it.id == ItemId::ServerStatus);
            if (a.kind == ActionKind::AllowFirewall) m.firewall_result(false);
        }
    }

    // ---- tabs: wrap, disabled tabs skipped; Settings opens and returns ------------------------------------------------------------
    {
        Model m = online_model();
        View v = m.view();
        CHECK(v.page == Page::Play && v.tabs.size() == 5 && active_tab(v.tabs) == 0);
        CHECK(!v.tabs[2].enabled && !v.tabs[3].enabled && v.tabs[4].enabled);
        m.input(Input::R1);
        CHECK(m.page() == Page::Profile);
        m.input(Input::R1);   // Watch, Ghosts skipped
        v = m.view();
        CHECK(v.page == Page::Settings && active_tab(v.tabs) == 4 && v.sub_tabs.size() == 4 && active_tab(v.sub_tabs) == 0);
        // inside Settings L1/R1 are the inner tabs, wrapping
        m.input(Input::L1);
        CHECK(active_tab(m.view().sub_tabs) == 3);
        m.input(Input::R1);
        m.input(Input::R1);
        CHECK(active_tab(m.view().sub_tabs) == 1 && m.page() == Page::Settings);
        m.input(Input::Circle);   // unchanged: no save, back where it came from
        CHECK(m.page() == Page::Profile);
        m.input(Input::L1);
        CHECK(m.page() == Page::Play);
        m.input(Input::L1);   // wraps to Settings
        CHECK(m.page() == Page::Settings);
        CHECK(m.input(Input::Circle).kind == ActionKind::None && m.page() == Page::Play);
        CHECK(m.input(Input::Circle).kind == ActionKind::Close);
        // soon_focusable: the Watch / Ghosts tabs are reachable and say coming soon
        Config c;
        c.soon_focusable = true;
        Model s(c);
        press(s, {Input::R1, Input::R1});
        CHECK(s.page() == Page::Watch && s.view().body == Text::WatchBody && s.view().items.empty());
        s.input(Input::R1);
        CHECK(s.page() == Page::Ghosts);
        s.input(Input::R1);
        CHECK(s.page() == Page::Settings);
    }

    // ---- the lobby home (Play page); disabled items skipped; Coming soon ---------------------------------------------------------
    {
        Model m = online_model();
        View v = m.view();
        CHECK(v.cols == 1 && v.items.size() == 5 && focused(v) == ItemId::QuickMatch);
        for (const auto& it : v.items) CHECK(it.enabled && !it.soon);
        m.input(Input::Down);
        m.input(Input::Down);
        CHECK(focused(m.view()) == ItemId::RoomList);
        Action a = m.input(Input::Cross);
        CHECK(a.kind == ActionKind::OpenLobby && a.lobby == 2 && m.page() == Page::Play);
        m.input(Input::Up);
        m.input(Input::Up);
        m.input(Input::Up);   // wraps to Recent Players
        CHECK(focused(m.view()) == ItemId::RecentPlayers && m.input(Input::Cross).lobby == 4);
        // Base: Quick Match and the room list greyed with the reason; Create Room first
        Config bc;
        bc.lobby_enhanced = false;
        Model b(bc);
        v = b.view();
        CHECK(focused(v) == ItemId::CreateRoom && !item(v, ItemId::RoomList)->enabled && item(v, ItemId::RoomList)->desc == Text::DescLobbyEnhanced);
        CHECK(!item(v, ItemId::QuickMatch)->enabled && item(v, ItemId::QuickMatch)->value_id == Text::ValEnhancedOnly);
        b.input(Input::Down);
        CHECK(focused(b.view()) == ItemId::JoinByCode);
        b.input(Input::Down);
        CHECK(focused(b.view()) == ItemId::RecentPlayers);
        b.input(Input::Down);
        CHECK(focused(b.view()) == ItemId::CreateRoom);
        b.set_lobby(false, true, true);   // owner switch: Quick Match in Base
        CHECK(item(b.view(), ItemId::QuickMatch)->enabled);
        b.set_lobby(true, false, false);  // no server: only Recent Players
        v = b.view();
        CHECK(focused(v) == ItemId::RecentPlayers && !item(v, ItemId::CreateRoom)->enabled && item(v, ItemId::CreateRoom)->desc == Text::DescLobbyNoServer);
        bc.lobby_launcher = false;        // not started by the launcher: nobody can carry out the relaunch
        Model nl(bc);
        v = nl.view();
        CHECK(!item(v, ItemId::JoinByCode)->enabled && item(v, ItemId::JoinByCode)->desc == Text::DescLobbyNoLauncher);
        CHECK(item(v, ItemId::RecentPlayers)->enabled);
        // Profile page: only Switch profile and Create profile are focusable; wrap
        m.input(Input::R1);
        v = m.view();
        CHECK(focused(v) == ItemId::SwitchProfile && item(v, ItemId::PlayerCard)->soon && !item(v, ItemId::PlayerCard)->enabled);
        m.input(Input::Down);
        CHECK(focused(m.view()) == ItemId::CreateProfile);
        m.input(Input::Down);
        CHECK(focused(m.view()) == ItemId::SwitchProfile);
        m.input(Input::Up);
        CHECK(focused(m.view()) == ItemId::CreateProfile);
        // read-only rows are skipped in Settings too (Netcode tab: input delay <-> restore, never the label)
        press(m, {Input::R1, Input::R1});
        CHECK(m.page() == Page::Settings && active_tab(m.view().sub_tabs) == 1);
        v = m.view();
        CHECK(focused(v) == ItemId::InputDelay && !item(v, ItemId::NetcodeLabel)->enabled);
        m.input(Input::Down);
        CHECK(focused(m.view()) == ItemId::RestoreDefaults);
        m.input(Input::Down);
        CHECK(focused(m.view()) == ItemId::InputDelay);
        press(m, {Input::R1, Input::R1});   // About: nothing focusable
        CHECK(focused(m.view()) == ItemId::None && item(m.view(), ItemId::Build)->value_id == Text::ValUnknown);
        // soon_focusable: Cross on a coming-soon item (Profile page) opens Coming soon
        Config c;
        c.soon_focusable = true;
        Model s(c);
        s.input(Input::R1);
        CHECK(focused(s.view()) == ItemId::PlayerCard);
        CHECK(s.input(Input::Cross).kind == ActionKind::None && s.view().dialog.kind == Dialog::ComingSoon);
        s.input(Input::Cross);
        CHECK(s.view().dialog.kind == Dialog::None);
    }

    // ---- settings: dirty, save on leave, save failure, discard, restore defaults ----------------------------------------------------
    {
        Model m = online_model();
        m.input(Input::L1);   // Settings > Connection
        CHECK(m.page() == Page::Settings && focused(m.view()) == ItemId::Server);
        m.input(Input::Down);   // Relay
        m.input(Input::Right);
        CHECK(m.working().relay == Relay::Always && m.dirty() && m.saved().relay == Relay::Auto);
        m.input(Input::Down);   // UDP port
        m.input(Input::Right);
        m.input(Input::Right);
        CHECK(m.working().udp_port == 2 && item(m.view(), ItemId::UdpPort)->value == "2");
        m.input(Input::Left), m.input(Input::Left), m.input(Input::Left);
        CHECK(m.working().udp_port == 0 && item(m.view(), ItemId::UdpPort)->value_id == Text::ValPortAny);
        m.input(Input::Down);   // UPnP
        m.input(Input::Cross);
        CHECK(m.working().upnp && item(m.view(), ItemId::Upnp)->value_id == Text::ValOn);
        m.input(Input::R1);     // Netcode
        for (int i = 0; i < 20; i++) m.input(Input::Right);
        CHECK(m.working().input_delay == kInputDelayMax);
        for (int i = 0; i < 20; i++) m.input(Input::Left);
        CHECK(m.working().input_delay == 0 && item(m.view(), ItemId::InputDelay)->value == "0 frames");
        m.input(Input::Right);
        CHECK(item(m.view(), ItemId::InputDelay)->value == "1 frame");
        // leave: SaveSettings carrying the new values; busy until the answer
        Action a = m.input(Input::Circle);
        CHECK(a.kind == ActionKind::SaveSettings && a.settings.relay == Relay::Always && a.settings.upnp && a.settings.input_delay == 1);
        CHECK(a.settings.server == "lobby.example.org:3657" && m.busy() && m.page() == Page::Settings);
        m.save_result(false, "The settings file is read-only.");
        View v = m.view();
        CHECK(v.dialog.kind == Dialog::NotSaved && v.dialog.detail == "The settings file is read-only." && v.dialog.buttons.size() == 2);
        CHECK(v.dialog.buttons[0].label == Text::BtnRetry && v.dialog.buttons[0].focused && v.dialog.buttons[1].label == Text::BtnDiscard);
        a = m.input(Input::Cross);   // Retry
        CHECK(a.kind == ActionKind::SaveSettings && m.busy());
        m.save_result(false, "again");
        m.input(Input::Circle);      // Stay: changes kept
        CHECK(m.page() == Page::Settings && m.dirty() && m.view().dialog.kind == Dialog::None);
        a = m.input(Input::Circle);
        CHECK(a.kind == ActionKind::SaveSettings);
        m.save_result(true);
        CHECK(m.page() == Page::Play && !m.dirty() && m.saved().relay == Relay::Always && m.saved().input_delay == 1);
        // Discard
        m.input(Input::L1);
        subtab_to(m, 0);
        focus_to(m, ItemId::Relay);
        m.input(Input::Right);
        CHECK(m.dirty() && m.working().relay == Relay::Off);
        m.input(Input::Circle);
        m.save_result(false);
        m.input(Input::Right);
        CHECK(m.view().dialog.buttons[1].focused);
        CHECK(m.input(Input::Cross).kind == ActionKind::None && m.page() == Page::Play && !m.dirty() && m.saved().relay == Relay::Always);
        // Restore defaults (Connection): confirm first, default Cancel, the server stays
        m.input(Input::L1);
        CHECK(active_tab(m.view().sub_tabs) == 0);   // Settings remembers its tab
        focus_to(m, ItemId::RestoreDefaults);
        CHECK(focused(m.view()) == ItemId::RestoreDefaults);
        m.input(Input::Cross);
        v = m.view();
        CHECK(v.dialog.kind == Dialog::RestoreDefaults && v.dialog.buttons[1].focused && v.dialog.body == Text::DlgRestoreConnBody);
        m.input(Input::Cross);   // Cancel
        CHECK(!m.dirty());
        m.input(Input::Cross);
        m.input(Input::Left);
        m.input(Input::Cross);   // Restore
        CHECK(m.working().relay == Relay::Auto && !m.working().upnp && m.working().server == "lobby.example.org:3657");
        CHECK(m.working().input_delay == 1);   // another tab's value is untouched
        m.input(Input::R1);
        focus_to(m, ItemId::RestoreDefaults);
        press(m, {Input::Cross, Input::Left, Input::Cross});
        CHECK(m.working().input_delay == kInputDelayDefault);
        a = m.input(Input::Circle);
        CHECK(a.kind == ActionKind::SaveSettings && a.settings.relay == Relay::Auto);
        m.save_result(true);
        // default profile for controller 1 cycles Guest -> profiles
        m.input(Input::L1);
        subtab_to(m, 2);
        CHECK(item(m.view(), ItemId::DefaultProfile)->value_id == Text::ValGuest);
        m.input(Input::Right);
        CHECK(m.working().default_profile == "p1" && item(m.view(), ItemId::DefaultProfile)->value == "Goku");
        m.input(Input::Left), m.input(Input::Left);
        CHECK(m.working().default_profile == "p2");
        a = m.input(Input::Circle);
        CHECK(a.kind == ActionKind::SaveSettings);
        m.save_result(true);
        CHECK(m.page() == Page::Play);
    }

    // ---- host:port validation ------------------------------------------------------------------------------------------------------
    {
        CHECK(check_host_port("lobby.example.org:3657") == Text::None);
        CHECK(check_host_port("127.0.0.1:1") == Text::None && check_host_port("localhost:65535") == Text::None);
        CHECK(check_host_port("") == Text::MsgHostEmpty && check_host_port(":80") == Text::MsgHostEmpty);
        CHECK(check_host_port("host") == Text::MsgPortMissing && check_host_port("host:") == Text::MsgPortMissing);
        CHECK(check_host_port("host:0") == Text::MsgPortBad && check_host_port("host:65536") == Text::MsgPortBad);
        CHECK(check_host_port("host:12a") == Text::MsgPortBad && check_host_port("host:123456") == Text::MsgPortBad);
        CHECK(check_host_port("256.1.1.1:80") == Text::MsgIpBad && check_host_port("1.2.3:80") == Text::MsgIpBad);
        CHECK(check_host_port("bad_host:80") == Text::MsgHostBad && check_host_port("a..b:80") == Text::MsgHostBad);
        CHECK(check_host_port(".a:80") == Text::MsgHostBad && check_host_port("a-:80") == Text::MsgHostBad);
        CHECK(check_host_port("::1:80") == Text::MsgHostBad);
        CHECK(check_host_port(std::string(253, 'a') + ":1") == Text::None && check_host_port(std::string(254, 'a') + ":1") == Text::MsgHostBad);
        // through the keyboard: refused with the message id, the value unchanged
        Model m = online_model();
        m.input(Input::L1);
        m.input(Input::Cross);
        View v = m.view();
        CHECK(v.keyboard.open && v.keyboard.purpose == KbPurpose::Server && v.keyboard.text == "lobby.example.org:3657");
        CHECK(!v.keyboard.rows.back()[1].enabled);   // no space in a server address
        for (int i = 0; i < 5; i++) m.input(Input::Square);
        CHECK(m.view().keyboard.text == "lobby.example.org");
        CHECK(kb_goto_special(m, KeyKind::Done));
        m.input(Input::Cross);
        v = m.view();
        CHECK(v.keyboard.open && v.keyboard.message == Text::MsgPortMissing && m.working().server == "lobby.example.org:3657");
        type(m, ":99999");
        CHECK(kb_goto_special(m, KeyKind::Done));
        m.input(Input::Cross);
        CHECK(m.view().keyboard.message == Text::MsgPortBad);
        while (m.view().keyboard.page != KbPage::Symbols) m.input(Input::R1);
        CHECK(kb_goto(m, "!"));
        m.input(Input::Cross);
        CHECK(m.view().keyboard.message == Text::MsgCharNotAllowed);
        for (int i = 0; i < 6; i++) m.input(Input::Square);
        type(m, ":4000");
        CHECK(kb_goto_special(m, KeyKind::Done));
        m.input(Input::Cross);
        CHECK(!m.view().keyboard.open && m.working().server == "lobby.example.org:4000");
        // UDP port by keyboard
        press(m, {Input::Down, Input::Down, Input::Cross});
        CHECK(m.view().keyboard.purpose == KbPurpose::UdpPort);
        type(m, "70000");
        CHECK(kb_goto_special(m, KeyKind::Done));
        m.input(Input::Cross);
        CHECK(m.view().keyboard.message == Text::MsgUdpBad);
        m.input(Input::Square);
        CHECK(kb_goto_special(m, KeyKind::Done));
        m.input(Input::Cross);
        CHECK(m.working().udp_port == 7000);
        m.input(Input::Cross);
        m.input(Input::Circle);   // cancel the keyboard: value unchanged, still in Settings
        CHECK(m.page() == Page::Settings && m.working().udp_port == 7000 && !m.view().keyboard.open);
    }

    // ---- keyboard: backspace at 0, max length, pages, hooks ------------------------------------------------------------------------
    {
        Config c;
        c.hooks.name_max = 4;
        c.hooks.name_char_ok = [](const std::string& ch) { return ch != "#"; };
        c.hooks.check_name = [](const std::string& n) {
            if (n.empty()) return NameCheck::Empty;
            if (n == "Taken") return NameCheck::Taken;
            return NameCheck::Ok;
        };
        Model m(c);
        m.input(Input::R1);
        m.input(Input::Down);   // Create profile
        m.input(Input::Cross);
        View v = m.view();
        CHECK(v.page == Page::CreateProfile && v.keyboard.text.empty() && v.keyboard.max == 4 && v.keyboard.page == KbPage::Letters);
        CHECK(v.keyboard.rows.size() == 6 && v.keyboard.rows[0][0].focused && v.keyboard.rows.back().size() == 4);
        m.input(Input::Square);   // backspace at 0
        CHECK(m.view().keyboard.text.empty() && m.view().keyboard.length == 0);
        CHECK(kb_goto_special(m, KeyKind::Backspace));
        m.input(Input::Cross);
        CHECK(m.view().keyboard.text.empty());
        CHECK(kb_goto_special(m, KeyKind::Done));
        m.input(Input::Cross);
        CHECK(m.view().keyboard.message == Text::MsgNameEmpty && !m.busy());
        type(m, "\xC3\x89va");     // E acute: one character, two bytes
        v = m.view();
        CHECK(v.keyboard.text == "\xC3\x89va" && v.keyboard.length == 3);
        m.input(Input::Triangle);
        CHECK(m.view().keyboard.length == 4);
        type(m, "x");              // at max: refused
        CHECK(m.view().keyboard.length == 4 && m.view().keyboard.message == Text::MsgTooLong);
        m.input(Input::Square), m.input(Input::Square), m.input(Input::Square);
        CHECK(m.view().keyboard.text == "\xC3\x89");
        m.input(Input::Square);
        CHECK(m.view().keyboard.text.empty());
        // page cycling with L1 / R1 and the page key
        m.input(Input::L1);
        CHECK(m.view().keyboard.page == KbPage::Symbols);
        CHECK(kb_goto(m, "#"));
        CHECK(!m.view().keyboard.rows[0][9].enabled);
        m.input(Input::Cross);
        CHECK(m.view().keyboard.message == Text::MsgCharNotAllowed && m.view().keyboard.text.empty());
        CHECK(kb_goto_special(m, KeyKind::PageSwitch));
        CHECK(m.view().keyboard.rows.back()[0].label == Text::KbLetters);
        m.input(Input::Cross);
        CHECK(m.view().keyboard.page == KbPage::Letters && m.view().keyboard.rows.back()[0].focused);
        // wrap left/right and up/down
        m.input(Input::Down);      // from the wide Page key to the key above its middle
        CHECK(m.view().keyboard.rows[0][1].focused);
        m.input(Input::Left), m.input(Input::Left);
        CHECK(m.view().keyboard.rows[0][12].focused);
        type(m, "Taken");          // 5 chars, max 4: "Take"
        CHECK(m.view().keyboard.text == "Take");
        m.input(Input::Square);
        type(m, "n");
        CHECK(m.view().keyboard.text == "Takn");
        // Options: help card over the keyboard
        m.input(Input::Options);
        CHECK(m.view().help && m.view().help_text == Text::HelpKeyboard);
        m.input(Input::Cross);
        CHECK(m.view().help);
        m.input(Input::Options);
        CHECK(!m.view().help);
        // a valid name: CreateProfile, failure keeps the keyboard with a message
        for (int i = 0; i < 6; i++) m.input(Input::Square);
        type(m, "Ken");
        CHECK(kb_goto_special(m, KeyKind::Done));
        Action a = m.input(Input::Cross);
        CHECK(a.kind == ActionKind::CreateProfile && a.name == "Ken");
        m.profile_result(false);
        CHECK(m.view().keyboard.open && m.view().keyboard.message == Text::MsgProfileNotSaved);
        a = m.input(Input::Cross);
        CHECK(a.kind == ActionKind::CreateProfile);
        m.profile_result(true);
        CHECK(m.page() == Page::Profile && !m.view().keyboard.open);
        // Taken comes from the hook
        Config c2;
        c2.hooks.check_name = c.hooks.check_name;
        Model t(c2);
        press(t, {Input::R1, Input::Down, Input::Cross});
        type(t, "Taken");
        CHECK(kb_goto_special(t, KeyKind::Done));
        CHECK(t.input(Input::Cross).kind == ActionKind::None && t.view().keyboard.message == Text::MsgNameTaken);
        // the default check: blank is empty, over max is too long (can only happen through the hook-free path's initial text)
        Model d = online_model();
        press(d, {Input::R1, Input::Down, Input::Cross});
        press(d, {Input::Triangle, Input::Triangle});
        CHECK(kb_goto_special(d, KeyKind::Done));
        d.input(Input::Cross);
        CHECK(d.view().keyboard.message == Text::MsgNameEmpty);
    }

    // ---- Who's playing ---------------------------------------------------------------------------------------------------------------
    {
        Config c;
        c.profiles = {{"a", "Ann"}, {"b", "Ben"}};
        c.pads_connected = 0x5;   // controllers 1 and 3
        c.bindings = {"b", "", "", ""};
        Model m(c);
        m.input(Input::R1);
        m.input(Input::Cross);   // Switch profile
        View v = m.view();
        CHECK(v.page == Page::WhosPlaying && v.title == Text::WhosTitle && focused(v) == ItemId::Pad1);
        CHECK(item(v, ItemId::Pad1)->value == "Ben" && item(v, ItemId::Pad3)->value_id == Text::ValGuest);
        CHECK(!item(v, ItemId::Pad2)->enabled && item(v, ItemId::Pad2)->value_id == Text::ValNotConnected && !item(v, ItemId::Pad4)->enabled);
        m.input(Input::Down);
        CHECK(focused(m.view()) == ItemId::Pad3);   // pad 2 skipped
        Action a = m.input(Input::Right);
        CHECK(a.kind == ActionKind::SelectProfile && a.pad == 3 && a.profile_id == "a");
        a = m.input(Input::Right);   // Ben is on controller 1: skipped, back to Guest
        CHECK(a.kind == ActionKind::SelectProfile && a.pad == 3 && a.profile_id.empty());
        a = m.input(Input::Left);
        CHECK(a.pad == 3 && a.profile_id == "a");
        m.input(Input::Up);
        a = m.input(Input::Cross);   // controller 1: Ben -> Guest (Ann is taken)
        CHECK(a.kind == ActionKind::SelectProfile && a.pad == 1 && a.profile_id.empty());
        a = m.input(Input::Cross);
        CHECK(a.pad == 1 && a.profile_id == "b");
        CHECK(m.bindings()[0] == "b" && m.bindings()[2] == "a");
        // only Guest left: no action
        Config one;
        one.profiles = {{"a", "Ann"}};
        one.pads_connected = 0x3;
        one.bindings = {"a", "", "", ""};
        Model o(one);
        press(o, {Input::R1, Input::Cross, Input::Down});
        CHECK(o.input(Input::Right).kind == ActionKind::None);
        // a removed profile falls back to Guest
        m.set_profiles({{"a", "Ann"}});
        CHECK(m.bindings()[0].empty() && item(m.view(), ItemId::Pad1)->value_id == Text::ValGuest);
        // Create profile from here returns here
        press(m, {Input::Down, Input::Down});
        CHECK(focused(m.view()) == ItemId::CreateProfile);
        m.input(Input::Cross);
        CHECK(m.page() == Page::CreateProfile);
        m.input(Input::Circle);
        CHECK(m.page() == Page::WhosPlaying);
        m.input(Input::Down);
        CHECK(focused(m.view()) == ItemId::Done);
        m.input(Input::Cross);
        CHECK(m.page() == Page::Profile);
    }

    // ---- help card; going offline from the hub ----------------------------------------------------------------------------------
    {
        Model m = online_model();
        m.input(Input::Options);
        CHECK(m.view().help && m.view().help_text == Text::HelpHub);
        CHECK(m.input(Input::Cross).kind == ActionKind::None && m.view().help);
        m.input(Input::Circle);
        CHECK(!m.view().help && m.page() == Page::Play);
    }

    // ---- determinism and the action set: replay a random input sequence twice ----------------------------------------------------
    {
        auto run = [](uint32_t seed, std::set<ActionKind>& kinds, int& bad) {
            uint32_t r = seed;
            auto rnd = [&r]() { r = r * 1664525u + 1013904223u; return r >> 8; };
            Config c;
            c.saved.server = "lobby.example.org:3657";
            c.build = "1.0.0 (abc123)";
            c.hooks.name_max = 12;
            Model m(c);
            if (m.set_firewall(true, seed % 2 == 0).kind == ActionKind::AllowFirewall) m.firewall_result(false);   // refused: the retry is in the run
            uint64_t h = 1469598103934665603ull;
            std::vector<ProfileEntry> profiles;
            for (int step = 0; step < 20000; step++) {
                const Input in = static_cast<Input>(rnd() % static_cast<int>(Input::Count));
                const Action a = m.input(in);
                kinds.insert(a.kind);
                switch (a.kind) {
                case ActionKind::SaveSettings: m.save_result(rnd() % 3 != 0, "disk"); break;
                case ActionKind::AllowFirewall: m.firewall_result(rnd() % 2 == 0); break;
                case ActionKind::CreateProfile:
                    if (rnd() % 4) { profiles.push_back({"id" + std::to_string(step), a.name}); m.set_profiles(profiles); m.profile_result(true); }
                    else m.profile_result(false);
                    break;
                case ActionKind::Close:
                    if (rnd() % 8 == 0) m.set_pads_connected(static_cast<uint8_t>(rnd() & 0xF));
                    break;
                default: break;
                }
                const View v = m.view();
                const uint64_t vh = v.hash();
                for (int k = 0; k < 8; k++) h = (h ^ ((vh >> (8 * k)) & 0xFF)) * 1099511628211ull;
                for (const auto& it : v.items) bad += bad_word(it.value);
                bad += bad_word(v.dialog.detail);
                int focus_count = 0;
                for (const auto& it : v.items) {
                    focus_count += it.focused;
                    if (it.focused && !it.enabled) bad++;   // soon_focusable is off: never focus a disabled item
                }
                if (focus_count > 1) bad++;
                if (v.busy && !m.busy()) bad++;
            }
            return h;
        };
        std::set<ActionKind> k1, k2;
        int bad1 = 0, bad2 = 0;
        const uint64_t h1 = run(12345, k1, bad1), h2 = run(12345, k2, bad2);
        CHECK(h1 == h2 && k1 == k2 && bad1 == 0 && bad2 == 0);
        std::set<ActionKind> k3;
        int bad3 = 0;
        CHECK(run(999, k3, bad3) != h1 && bad3 == 0);
        // every action the hub produced is one of the hand-off-by-data kinds: none presses a game button
        const std::set<ActionKind> allowed = {ActionKind::None, ActionKind::Close, ActionKind::AllowFirewall,
                                              ActionKind::SaveSettings, ActionKind::OpenGameRankMatch, ActionKind::OpenLobby, ActionKind::CreateProfile,
                                              ActionKind::SelectProfile};
        for (ActionKind k : k1) CHECK(allowed.count(k) == 1);
        CHECK(k1.count(ActionKind::SaveSettings) && k1.count(ActionKind::OpenLobby) && k1.count(ActionKind::Close));
        std::printf("replay: %zu action kinds seen, view hash %016llx\n", k1.size(), static_cast<unsigned long long>(h1));
    }

    if (fails) { std::printf("hub_model_test: %d failed\n", fails); return 1; }
    std::printf("hub_model_test: all passed\n");
    return 0;
}
