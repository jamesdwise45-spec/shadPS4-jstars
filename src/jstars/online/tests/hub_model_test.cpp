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
    c.online = true;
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

    // ---- fresh install: OnlineOff; Go online needs confirm, default No (no lobby service: a hub server is needed) -------------------
    {
        Config oc;
        oc.lobby_server = false;
        Model m(oc);
        View v = m.view();
        CHECK(v.page == Page::OnlineOff && !v.online && v.tabs.empty() && v.title == Text::OffTitle && v.body == Text::OffBody);
        CHECK(v.items.size() == 3 && focused(v) == ItemId::GoOnline);
        CHECK(m.input(Input::Cross).kind == ActionKind::None);
        v = m.view();
        CHECK(v.dialog.kind == Dialog::ConfirmGoOnline && v.dialog.buttons.size() == 2);
        CHECK(v.dialog.buttons[1].focused && v.dialog.buttons[1].label == Text::BtnNo);   // default No
        CHECK(v.dialog.body == Text::DlgGoOnlineBody && v.dialog.detail == text(Text::DlgNoServer));
        CHECK(focused(v) == ItemId::None);                                                 // the dialog owns focus
        CHECK(m.input(Input::Cross).kind == ActionKind::None);                             // Cross on No
        CHECK(m.view().dialog.kind == Dialog::None && m.page() == Page::OnlineOff);
        m.input(Input::Cross);
        CHECK(m.input(Input::Circle).kind == ActionKind::None && m.view().dialog.kind == Dialog::None);
        // Yes without a server: Settings > Connection, Server focused, a notice; nothing connects
        m.input(Input::Cross);
        m.input(Input::Left);
        CHECK(m.view().dialog.buttons[0].focused);
        CHECK(m.input(Input::Cross).kind == ActionKind::None);
        v = m.view();
        CHECK(v.page == Page::Settings && focused(v) == ItemId::Server && v.message == Text::MsgPickServer && v.tabs.empty());
        CHECK(item(v, ItemId::Server)->value_id == Text::ValNotSet && !item(v, ItemId::GoOffline)->enabled);
        CHECK(m.input(Input::Circle).kind == ActionKind::None && m.page() == Page::OnlineOff);   // nothing changed: no save
        // Back and Circle close
        press(m, {Input::Down, Input::Down});
        CHECK(focused(m.view()) == ItemId::Back && m.input(Input::Cross).kind == ActionKind::Close);
        CHECK(m.input(Input::Circle).kind == ActionKind::Close);
        CHECK(m.input(Input::L1).kind == ActionKind::None && m.page() == Page::OnlineOff);
    }

    // ---- the lobby service (the release): online lives only in the game. Turn online on asks first (No focused), Yes turns it on
    // with no hub server; the lobby home offers Turn online off, which turns it off again --------------------------------------
    {
        Config c;
        c.profiles = {ProfileEntry{"p1", "Aki"}};
        Model m(c);
        View v = m.view();
        CHECK(v.page == Page::OnlineOff && !v.online && focused(v) == ItemId::GoOnline);
        CHECK(std::string(text(Text::ItemGoOnline)) == "Turn online on" && std::string(text(Text::DlgGoOnlineTitle)) == "Turn online on?");
        m.input(Input::Cross);
        v = m.view();
        CHECK(v.dialog.kind == Dialog::ConfirmGoOnline && v.dialog.buttons[1].focused && v.dialog.detail.empty());
        CHECK(m.input(Input::Cross).kind == ActionKind::None && m.page() == Page::OnlineOff);   // Cancel is the default
        m.input(Input::Cross);
        m.input(Input::Left);
        Action a = m.input(Input::Cross);
        CHECK(a.kind == ActionKind::EnableOnline && a.settings.server.empty() && m.busy());   // no Settings detour
        m.set_online(true);
        v = m.view();
        CHECK(v.online && v.page == Page::Play && item(v, ItemId::CreateRoom)->enabled && item(v, ItemId::JoinByCode)->enabled);
        CHECK(v.items.back().id == ItemId::GoOffline && v.items.back().label == Text::ItemTurnOffline && v.items.back().enabled);
        focus_to(m, ItemId::GoOffline);
        CHECK(m.input(Input::Cross).kind == ActionKind::DisableOnline);
        m.set_online(false);
        CHECK(m.page() == Page::OnlineOff && !m.view().online);
    }

    // ---- Yes with a server: EnableOnline, busy until the answer; unreachable; then online with no profile: first run --------------
    {
        Config c;
        c.saved.server = "10.0.0.2:3657";
        Model m(c);
        m.input(Input::Cross);
        CHECK(m.view().dialog.detail == "10.0.0.2:3657");
        m.input(Input::Left);
        Action a = m.input(Input::Cross);
        CHECK(a.kind == ActionKind::EnableOnline && a.settings.server == "10.0.0.2:3657");
        CHECK(m.busy() && m.view().busy && m.view().message == Text::MsgWorking);
        CHECK(m.input(Input::Circle).kind == ActionKind::None && m.busy());   // ignored while waiting
        m.server_unreachable("No answer in 10 s.");
        View v = m.view();
        CHECK(!v.busy && v.dialog.kind == Dialog::CantReachServer && v.dialog.detail == "No answer in 10 s." && v.dialog.buttons[0].focused);
        a = m.input(Input::Cross);   // Try again
        CHECK(a.kind == ActionKind::EnableOnline && m.busy());
        m.set_online(true);
        v = m.view();
        CHECK(v.online && v.page == Page::CreateProfile && v.keyboard.open && v.keyboard.purpose == KbPurpose::Name);
        type(m, "Naruto");
        CHECK(m.view().keyboard.text == "Naruto");
        CHECK(kb_goto_special(m, KeyKind::Done));
        a = m.input(Input::Cross);
        CHECK(a.kind == ActionKind::CreateProfile && a.name == "Naruto" && m.busy());
        m.set_profiles({{"n1", "Naruto"}});
        m.profile_result(true);
        v = m.view();
        CHECK(v.page == Page::WhosPlaying && !v.keyboard.open);
        a = m.input(Input::Right);
        CHECK(a.kind == ActionKind::SelectProfile && a.pad == 1 && a.profile_id == "n1");
        CHECK(item(m.view(), ItemId::Pad1)->value == "Naruto");
        m.input(Input::Circle);
        CHECK(m.page() == Page::Play);
        // the CantReachServer Settings button
        Model m2(c);
        press(m2, {Input::Cross, Input::Left});
        m2.input(Input::Cross);
        m2.server_unreachable("x");
        m2.input(Input::Right);
        m2.input(Input::Cross);
        CHECK(m2.page() == Page::Settings && focused(m2.view()) == ItemId::Server);
    }

    // ---- first run skip: Circle on the name keyboard goes to the hub as Guest ------------------------------------------------------
    {
        Config c;
        c.saved.server = "a.b:1";
        Model m(c);
        press(m, {Input::Cross, Input::Left, Input::Cross});
        m.set_online(true);
        CHECK(m.page() == Page::CreateProfile);
        m.input(Input::Circle);
        CHECK(m.page() == Page::Play && !m.view().keyboard.open);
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
        c.online = true;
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
        CHECK(v.cols == 1 && v.items.size() == 6 && focused(v) == ItemId::QuickMatch);
        for (const auto& it : v.items) CHECK(it.enabled && !it.soon);
        CHECK(v.items.back().id == ItemId::GoOffline);   // Turn online off, last
        m.input(Input::Down);
        m.input(Input::Down);
        CHECK(focused(m.view()) == ItemId::RoomList);
        Action a = m.input(Input::Cross);
        CHECK(a.kind == ActionKind::OpenLobby && a.lobby == 2 && m.page() == Page::Play);
        m.input(Input::Up);
        m.input(Input::Up);
        m.input(Input::Up);   // wraps to Turn online off
        CHECK(focused(m.view()) == ItemId::GoOffline);
        m.input(Input::Up);
        CHECK(focused(m.view()) == ItemId::RecentPlayers && m.input(Input::Cross).lobby == 4);
        // Base: Quick Match and the room list greyed with the reason; Create Room first
        Config bc;
        bc.online = true;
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
        CHECK(focused(b.view()) == ItemId::GoOffline);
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
        c.online = true;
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
        // Go offline
        subtab_to(m, 0);
        focus_to(m, ItemId::GoOffline);
        CHECK(focused(m.view()) == ItemId::GoOffline);
        CHECK(m.input(Input::Cross).kind == ActionKind::DisableOnline);
        m.set_online(false);
        a = m.input(Input::Circle);
        CHECK(a.kind == ActionKind::SaveSettings);
        m.save_result(true);
        CHECK(m.page() == Page::OnlineOff);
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
        c.online = true;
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
        c2.online = true;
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
        c.online = true;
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
        one.online = true;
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
        m.set_online(false);
        CHECK(m.page() == Page::OnlineOff && m.view().tabs.empty());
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
            uint64_t h = 1469598103934665603ull;
            std::vector<ProfileEntry> profiles;
            for (int step = 0; step < 20000; step++) {
                const Input in = static_cast<Input>(rnd() % static_cast<int>(Input::Count));
                const Action a = m.input(in);
                kinds.insert(a.kind);
                switch (a.kind) {
                case ActionKind::SaveSettings: m.save_result(rnd() % 3 != 0, "disk"); break;
                case ActionKind::EnableOnline: if (rnd() % 2) m.set_online(true); else m.server_unreachable("timeout"); break;
                case ActionKind::DisableOnline: m.set_online(false); break;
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
        const std::set<ActionKind> allowed = {ActionKind::None, ActionKind::Close, ActionKind::EnableOnline, ActionKind::DisableOnline,
                                              ActionKind::SaveSettings, ActionKind::OpenGameRankMatch, ActionKind::OpenLobby, ActionKind::CreateProfile,
                                              ActionKind::SelectProfile};
        for (ActionKind k : k1) CHECK(allowed.count(k) == 1);
        CHECK(k1.count(ActionKind::SaveSettings) && k1.count(ActionKind::EnableOnline) && k1.count(ActionKind::Close));
        std::printf("replay: %zu action kinds seen, view hash %016llx\n", k1.size(), static_cast<unsigned long long>(h1));
    }

    if (fails) { std::printf("hub_model_test: %d failed\n", fails); return 1; }
    std::printf("hub_model_test: all passed\n");
    return 0;
}
