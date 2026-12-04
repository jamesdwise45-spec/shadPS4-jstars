// SPDX-FileCopyrightText: Copyright 2026 jamesdwise45-spec
// SPDX-License-Identifier: GPL-2.0-or-later
//
// hub_model.h -- ENHANCEMENT (online menus, OM1): the pure page, navigation and settings model of the J-Stars Online hub
// (research ONLINE_MENUS_SPEC sections 0-2 and 6). Header only. No drawing, no emulator calls, no files, no sockets, no clock:
// the overlay feeds it edge-triggered pad inputs and the results of the work it asked for, and draws View. Every input returns one
// Action; the model never performs a side effect itself and never presses a game button (the game's own screens are reached by
// data: OpenGameRankMatch asks the caller to show the game's own Rank Match, it carries no button).
// Host-tested by src/jstars/online/tests/hub_model_test.cpp (tools/online/Test-Online.ps1).
//
// Pages:
//   OnlineOff      fresh installs. What turning online on does; Turn online on (asks first, default No), Settings, Back.
//                  With the lobby service (lobby_server) no hub server is needed: Yes asks for EnableOnline with an empty
//                  server and the controller turns online on. Online lives only in the game (owner 2026-12-04).
//   Play           the lobby home: Quick Match, Create Room, Room List, Join by Code, Recent Players, Turn online off; each opens the
//                  lobby flow (lobby_flow.h) through ActionKind::OpenLobby. Greyed with a reason: no server / Enhanced only.
//   Profile        Player Card, Fighters, Match History, Feats & Titles, Rivals (OM1: coming soon), Switch profile, Create profile.
//   Watch, Ghosts  disabled tabs (coming soon).
//   Settings       inner tabs Connection | Netcode | Profile | About, edited on a working copy, saved when you leave.
//   CreateProfile  name entry on the on-screen keyboard; the caller's hooks validate the name.
//   WhosPlaying    controller 1..4 -> a profile or Guest.
// Controls: L1/R1 tabs (top level; inner tabs inside Settings), d-pad focus (disabled items skipped, wraps), Left/Right change a value,
// Cross select, Circle back, Options the help card. Keyboard: d-pad keys, Cross type, Square delete, Triangle space, L1/R1 key page,
// Circle cancel.
// "Coming soon" items are greyed and skipped by focus (the earlier hub's rule). Config::soon_focusable = true makes them focusable
// (and the Watch / Ghosts tabs reachable); Cross on one then opens the Coming soon dialog. Owner decision pending.
#ifndef JSTARS_ONLINE_HUB_MODEL_H
#define JSTARS_ONLINE_HUB_MODEL_H

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace JStars::Online::Hub {

// ---- all on-screen text (English), keyed by id ------------------------------------------------------------------------------------
// No string names another game, mentions AI, or names the netcode technique (the netcode is the game's own, delay-based, until R-NET-02 passes).
#define JSTARS_HUB_TEXTS(X)                                                                                                            \
    X(None, "")                                                                                                                        \
    X(HubTitle, "J-Stars Online")                                                                                                      \
    X(TabPlay, "Play")                                                                                                                 \
    X(TabProfile, "Profile")                                                                                                           \
    X(TabWatch, "Watch")                                                                                                               \
    X(TabGhosts, "Ghosts")                                                                                                             \
    X(TabSettings, "Settings")                                                                                                         \
    X(SetTabConnection, "Connection")                                                                                                  \
    X(SetTabNetcode, "Netcode")                                                                                                        \
    X(SetTabProfile, "Profile")                                                                                                        \
    X(SetTabAbout, "About")                                                                                                            \
    X(OffTitle, "Online is off")                                                                                                       \
    X(OffBody, "Turn online on to play friends in the lobby: create a room or join one by code. "                                      \
               "Nothing connects until you turn it on, and you can turn it off again here.")                                           \
    X(ItemGoOnline, "Turn online on")                                                                                                  \
    X(DescGoOnline, "Opens the online lobby. Asks first.")                                                                             \
    X(ItemSettings, "Settings")                                                                                                        \
    X(DescSettings, "Server, connection and netcode settings.")                                                                        \
    X(ItemBack, "Back")                                                                                                                \
    X(DescBack, "Return to Online Battle.")                                                                                            \
    X(ItemQuickPlay, "Quick Play")                                                                                                     \
    X(DescQuickPlay, "Finds an open room on your version.")                                                                            \
    X(ItemRankMatch, "Rank Match")                                                                                                     \
    X(DescRankMatch, "Opens the game's own Rank Match.")                                                                               \
    X(ItemJoinCode, "Join with Code")                                                                                                  \
    X(DescJoinCode, "Join a friend's room by its code.")                                                                               \
    X(ItemDirect, "Direct Connection")                                                                                                 \
    X(DescDirect, "Play on this network or on this PC.")                                                                               \
    X(ItemQuickMatch, "Quick Match")                                                                                                   \
    X(DescQuickMatch, "Meet the next player who is looking for a match.")                                                              \
    X(ItemCreateRoom, "Create Room")                                                                                                   \
    X(DescCreateRoom, "Make a room and give its code to a friend.")                                                                    \
    X(ItemRoomList, "Room List")                                                                                                       \
    X(DescRoomList, "Browse open rooms and join one.")                                                                                 \
    X(ItemJoinByCode, "Join by Code")                                                                                                  \
    X(DescJoinByCode, "Join a friend's room with its code.")                                                                           \
    X(ItemRecentPlayers, "Recent Players")                                                                                             \
    X(DescRecentPlayers, "The players you met lately.")                                                                                \
    X(ItemTurnOffline, "Turn online off")                                                                                              \
    X(DescTurnOffline, "Leaves the lobby and turns online off. Turn it on again from here.")                                           \
    X(DescLobbyNoLauncher, "Start the game from the launcher to play online.")                                                         \
    X(DescLobbyNoServer, "No lobby server is set. Choose one in the launcher's Online settings.")                                      \
    X(DescLobbyEnhanced, "Enhanced mode only. In Base mode, play with Create Room and Join by Code.")                                  \
    X(ValEnhancedOnly, "Enhanced only")                                                                                                \
    X(ItemPlayerCard, "Player Card")                                                                                                   \
    X(ItemFighters, "Fighters")                                                                                                        \
    X(ItemHistory, "Match History")                                                                                                    \
    X(ItemFeats, "Feats & Titles")                                                                                                     \
    X(ItemRivals, "Rivals")                                                                                                            \
    X(ItemSwitchProfile, "Switch profile")                                                                                             \
    X(DescSwitchProfile, "Choose who is playing on each controller.")                                                                  \
    X(ItemCreateProfile, "Create profile")                                                                                             \
    X(DescCreateProfile, "Make a new named profile.")                                                                                  \
    X(DescComingSoon, "Coming soon.")                                                                                                  \
    X(WatchBody, "Watching matches is coming soon.")                                                                                   \
    X(GhostsBody, "Ghosts are coming soon.")                                                                                           \
    X(ValComingSoon, "Coming soon")                                                                                                    \
    X(SettingsTitle, "Online Settings")                                                                                                \
    X(SettingsStatus, "Saved when you leave")                                                                                          \
    X(SetServer, "Server")                                                                                                             \
    X(DescServer, "The server address, as host:port.")                                                                                 \
    X(SetRelay, "Relay")                                                                                                               \
    X(DescRelay, "Auto: only when a direct link fails. Always: hides your address. Off: direct only.")                                 \
    X(SetUdpPort, "UDP port")                                                                                                          \
    X(DescUdpPort, "The port this PC listens on. Any lets the system choose.")                                                         \
    X(SetUpnp, "UPnP")                                                                                                                 \
    X(DescUpnp, "Asks your router to open the port. Off unless you need it.")                                                          \
    X(SetGoOffline, "Go offline")                                                                                                      \
    X(DescGoOffline, "Disconnect and turn online features off.")                                                                       \
    X(SetRestore, "Restore defaults")                                                                                                  \
    X(DescRestore, "Put this tab's settings back to their defaults.")                                                                  \
    X(SetInputDelay, "Input delay")                                                                                                    \
    X(DescInputDelay, "Frames added before your inputs are used online.")                                                              \
    X(SetNetcodeLabel, "Netcode: the game's own (delay-based)")                                                                        \
    X(SetDefaultProfile, "Default profile (controller 1)")                                                                             \
    X(DescDefaultProfile, "The profile controller 1 starts with.")                                                                     \
    X(SetBuild, "Build")                                                                                                               \
    X(SetServerStatus, "Server status")                                                                                                \
    X(ValNotSet, "Not set")                                                                                                            \
    X(ValRelayAuto, "Auto")                                                                                                            \
    X(ValRelayAlways, "Always")                                                                                                        \
    X(ValRelayOff, "Off")                                                                                                              \
    X(ValPortAny, "Any")                                                                                                               \
    X(ValOn, "On")                                                                                                                     \
    X(ValOff, "Off")                                                                                                                   \
    X(ValFrame, "frame")                                                                                                               \
    X(ValFrames, "frames")                                                                                                             \
    X(ValGuest, "Guest")                                                                                                               \
    X(ValNotConnected, "Not connected")                                                                                                \
    X(ValUnknown, "Unknown")                                                                                                           \
    X(CreateTitle, "Create profile")                                                                                                   \
    X(WhosTitle, "Who's playing?")                                                                                                     \
    X(WhosBody, "Choose a profile for each controller.")                                                                               \
    X(ItemPad1, "Controller 1")                                                                                                        \
    X(ItemPad2, "Controller 2")                                                                                                        \
    X(ItemPad3, "Controller 3")                                                                                                        \
    X(ItemPad4, "Controller 4")                                                                                                        \
    X(DescPad, "Left / Right: choose a profile.")                                                                                      \
    X(ItemDone, "Done")                                                                                                                \
    X(DlgGoOnlineTitle, "Turn online on?")                                                                                             \
    X(DlgGoOnlineBody, "The lobby connects to the game's server, and a match opens a UDP port on this PC. "                            \
                       "Windows may ask whether to allow the game through the firewall.")                                              \
    X(DlgNoServer, "No server chosen yet.")                                                                                            \
    X(BtnYes, "Yes")                                                                                                                   \
    X(BtnNo, "No")                                                                                                                     \
    X(DlgNotSavedTitle, "Not saved")                                                                                                   \
    X(DlgNotSavedBody, "Your settings could not be saved.")                                                                            \
    X(BtnRetry, "Retry")                                                                                                               \
    X(BtnDiscard, "Discard changes")                                                                                                   \
    X(DlgRestoreTitle, "Restore defaults?")                                                                                            \
    X(DlgRestoreConnBody, "Relay, UDP port and UPnP go back to their defaults. The server stays as it is.")                            \
    X(DlgRestoreNetBody, "Input delay goes back to its default.")                                                                      \
    X(BtnRestore, "Restore")                                                                                                           \
    X(BtnCancel, "Cancel")                                                                                                             \
    X(DlgCantReachTitle, "Can't reach the server")                                                                                     \
    X(DlgCantReachBody, "Check the server address and your connection, then try again.")                                              \
    X(BtnTryAgain, "Try again")                                                                                                        \
    X(BtnSettings, "Settings")                                                                                                         \
    X(DlgSoonTitle, "Coming soon")                                                                                                     \
    X(DlgSoonBody, "This part of J-Stars Online is on its way.")                                                                       \
    X(BtnOk, "OK")                                                                                                                     \
    X(MsgPickServer, "Choose a server first.")                                                                                         \
    X(MsgHostEmpty, "Enter a server address.")                                                                                         \
    X(MsgHostBad, "That server name is not valid.")                                                                                    \
    X(MsgIpBad, "That IP address is not valid.")                                                                                       \
    X(MsgPortMissing, "Add the port after a colon (host:port).")                                                                       \
    X(MsgPortBad, "The port must be from 1 to 65535.")                                                                                 \
    X(MsgUdpBad, "Enter a number from 0 to 65535.")                                                                                    \
    X(MsgTooLong, "That is the maximum length.")                                                                                       \
    X(MsgCharNotAllowed, "That character can't be used here.")                                                                         \
    X(MsgNameEmpty, "Enter a name.")                                                                                                   \
    X(MsgNameTooLong, "That name is too long.")                                                                                        \
    X(MsgNameBadChar, "That name has a character that can't be used.")                                                                 \
    X(MsgNameTaken, "A profile already has that name.")                                                                                \
    X(MsgProfileNotSaved, "The profile could not be saved. Try again.")                                                                \
    X(MsgWorking, "Please wait...")                                                                                                    \
    X(KbTitleName, "Name your profile")                                                                                                \
    X(KbTitleServer, "Server address (host:port)")                                                                                     \
    X(KbTitleUdp, "UDP port (0 = any)")                                                                                                \
    X(KbLetters, "Letters")                                                                                                            \
    X(KbAccented, "Accented")                                                                                                          \
    X(KbSymbols, "Symbols")                                                                                                            \
    X(KbSpace, "Space")                                                                                                                \
    X(KbBackspace, "Delete")                                                                                                           \
    X(KbDone, "Done")                                                                                                                  \
    X(HelpOff, "Cross: select. Circle: back. Online stays off until you turn it on.")                                                  \
    X(HelpHub, "L1 / R1: change tab. Cross: select. Circle: leave J-Stars Online. Options: close this card.")                         \
    X(HelpSoon, "This tab is coming soon. L1 / R1: change tab. Circle: leave.")                                                       \
    X(HelpSettings, "L1 / R1: change tab. Left / Right: change a value. Cross: edit. Circle: save and leave.")                         \
    X(HelpKeyboard, "Cross: type. Square: delete. Triangle: space. L1 / R1: change keys. Circle: cancel.")                            \
    X(HelpWhos, "Left / Right: choose a profile for a controller. Cross: next profile. Circle: done.")

enum class Text : uint16_t {
#define JSTARS_HUB_TEXT_ID(id, s) id,
    JSTARS_HUB_TEXTS(JSTARS_HUB_TEXT_ID)
#undef JSTARS_HUB_TEXT_ID
        Count
};
inline constexpr int kTextCount = static_cast<int>(Text::Count);

inline const char* text(Text t)
{
    static const char* const k[] = {
#define JSTARS_HUB_TEXT_STR(id, s) s,
        JSTARS_HUB_TEXTS(JSTARS_HUB_TEXT_STR)
#undef JSTARS_HUB_TEXT_STR
    };
    const int i = static_cast<int>(t);
    return (i >= 0 && i < kTextCount) ? k[i] : "";
}
inline const char* text_key(Text t)   // the id's name, for the art lane's font / label map
{
    static const char* const k[] = {
#define JSTARS_HUB_TEXT_KEY(id, s) #id,
        JSTARS_HUB_TEXTS(JSTARS_HUB_TEXT_KEY)
#undef JSTARS_HUB_TEXT_KEY
    };
    const int i = static_cast<int>(t);
    return (i >= 0 && i < kTextCount) ? k[i] : "";
}

// ---- inputs, pages, settings ----------------------------------------------------------------------------------------------------------
enum class Input : uint8_t { Up, Down, Left, Right, Cross, Circle, Square, Triangle, L1, R1, Options, Count };   // edges; the caller does repeat

enum class Page : uint8_t { OnlineOff, Play, Profile, Watch, Ghosts, Settings, CreateProfile, WhosPlaying, Count };
enum class SetTab : uint8_t { Connection, Netcode, Profile, About, Count };
enum class Dialog : uint8_t { None, ConfirmGoOnline, NotSaved, RestoreDefaults, CantReachServer, ComingSoon };
enum class Relay : uint8_t { Auto, Always, Off };

inline constexpr int kInputDelayMax = 8;
inline constexpr int kInputDelayDefault = 2;
inline constexpr int kPads = 4;

struct Settings {
    std::string server;                  // "host:port"; empty = not chosen yet (fresh installs)
    Relay relay = Relay::Auto;
    int udp_port = 0;                    // 0 = any
    bool upnp = false;
    int input_delay = kInputDelayDefault;   // frames, 0..kInputDelayMax
    std::string default_profile;         // profile id for controller 1; empty = Guest
    bool operator==(const Settings& o) const
    {
        return server == o.server && relay == o.relay && udp_port == o.udp_port && upnp == o.upnp && input_delay == o.input_delay &&
               default_profile == o.default_profile;
    }
    bool operator!=(const Settings& o) const { return !(*this == o); }
};

struct ProfileEntry { std::string id, name; };

// ---- outputs ---------------------------------------------------------------------------------------------------------------------
// One per input. Never a game button: the caller turns these into its own work and reports back through the result calls below.
enum class ActionKind : uint8_t {
    None,
    Close,              // leave the hub (back to the game's Online Battle)
    EnableOnline,       // go online with `settings` (the saved ones); answer set_online(true) or server_unreachable()
    DisableOnline,      // go offline; answer set_online(false)
    SaveSettings,       // write `settings`; answer save_result()
    OpenGameRankMatch,  // show the game's own Rank Match (by data, never by presses); not on the Play page for now
    OpenLobby,          // open the lobby flow (lobby_flow.h) at entry `lobby` (Lobby::Entry order: Quick Match, Create Room,
                        // Room List, Join by Code, Recent Players); the hub shows it until the flow closes
    CreateProfile,      // create a profile named `name`; answer profile_result()
    SelectProfile,      // bind controller `pad` (1..4) to `profile_id` ("" = Guest)
};
struct Action {
    ActionKind kind = ActionKind::None;
    Settings settings;
    std::string name;
    int pad = 0;
    std::string profile_id;
    int lobby = 0;
};

// The caller's profile rules (the profile lane owns them). All optional.
enum class NameCheck : uint8_t { Ok, Empty, TooLong, BadChar, Taken };
struct Hooks {
    std::function<NameCheck(const std::string& utf8_name)> check_name;   // on Done; default: not blank, not over name_max
    std::function<bool(const std::string& utf8_char)> name_char_ok;      // greys keys out; default: every key
    int name_max = 16;                                                   // in characters (code points)
};

struct Config {
    bool online = false;                 // fresh installs: false
    Settings saved;
    std::vector<ProfileEntry> profiles;
    std::array<std::string, kPads> bindings{};   // profile id per controller, "" = Guest
    uint8_t pads_connected = 1;          // bit n = controller n+1
    std::string build;                   // About: build text
    std::string server_status;           // About: status text; "" = Unknown
    Hooks hooks;
    bool soon_focusable = false;         // see the header comment
    // The lobby home (Play page). Base / Enhanced gating as lobby_flow.h available(): the room list and Quick Match are
    // Enhanced only (owner 2026-12-04; Quick Match in Base: lobby_quick_in_base), everything but Recent needs a server.
    bool lobby_enhanced = true;
    bool lobby_server = true;
    bool lobby_quick_in_base = false;
    bool lobby_launcher = true;   // the launcher started the game (it carries out the linked relaunch, LOBBY_REVIEW F9)
};

// ---- the view the renderer reads -------------------------------------------------------------------------------------------------
enum class ItemId : uint16_t {
    None, GoOnline, OpenSettings, Back,
    QuickPlay, RankMatch, JoinWithCode, DirectConnection,
    QuickMatch, CreateRoom, RoomList, JoinByCode, RecentPlayers,
    PlayerCard, Fighters, MatchHistory, FeatsTitles, Rivals, SwitchProfile, CreateProfile,
    Server, Relay, UdpPort, Upnp, GoOffline, RestoreDefaults, InputDelay, NetcodeLabel, DefaultProfile, Build, ServerStatus,
    Pad1, Pad2, Pad3, Pad4, Done,
};
struct ItemView {
    ItemId id = ItemId::None;
    Text label = Text::None;
    Text desc = Text::None;     // the help band line for this item
    bool enabled = true;
    bool soon = false;          // "Coming soon" (greyed)
    bool focused = false;
    Text value_id = Text::None; // the value when it is a table string
    std::string value;          // the value as shown (always filled when the row has a value)
};
struct TabView { Text label = Text::None; bool enabled = true; bool active = false; };
struct ButtonView { Text label = Text::None; bool focused = false; };
struct DialogView {
    Dialog kind = Dialog::None;
    Text title = Text::None, body = Text::None;
    std::string detail;         // a server address or the caller's reason
    std::vector<ButtonView> buttons;
};
enum class KbPurpose : uint8_t { Name, Server, UdpPort };
enum class KbPage : uint8_t { Letters, Accented, Symbols, Count };
enum class KeyKind : uint8_t { Char, PageSwitch, Space, Backspace, Done };
struct KeyView {
    KeyKind kind = KeyKind::Char;
    std::string glyph;          // UTF-8 character for Char keys
    Text label = Text::None;    // for the special keys (PageSwitch shows the next page's name)
    bool enabled = true;
    bool focused = false;
};
struct KeyboardView {
    bool open = false;
    KbPurpose purpose = KbPurpose::Name;
    KbPage page = KbPage::Letters;
    Text title = Text::None;
    std::vector<Text> pages;    // Letters, Accented, Symbols (the keyboard's own tab row)
    std::vector<std::vector<KeyView>> rows;   // the last row is Page / Space / Delete / Done
    std::string text;
    int length = 0, max = 0;    // in characters
    Text message = Text::None;
};
struct View {
    Page page = Page::OnlineOff;
    Text title = Text::None, body = Text::None, status = Text::None;
    std::vector<TabView> tabs;       // top level (empty on OnlineOff, CreateProfile, WhosPlaying and Settings opened from OnlineOff)
    std::vector<TabView> sub_tabs;   // Settings' own tabs
    int cols = 1;                    // 2 = the Play page's 2x2 tiles
    std::vector<ItemView> items;
    Text message = Text::None;       // a one-line notice (e.g. MsgPickServer); cleared by the next input
    DialogView dialog;
    bool help = false;
    Text help_text = Text::None;
    KeyboardView keyboard;
    bool busy = false;               // waiting for the caller's answer; inputs are ignored
    bool online = false;

    std::string serialize() const;
    uint64_t hash() const;
};

// ---- helpers (pure) ---------------------------------------------------------------------------------------------------------------
inline int utf8_len(const std::string& s)
{
    int n = 0;
    for (unsigned char c : s) n += (c & 0xC0) != 0x80;
    return n;
}
inline void utf8_pop_back(std::string& s)
{
    while (!s.empty()) {
        const unsigned char c = static_cast<unsigned char>(s.back());
        s.pop_back();
        if ((c & 0xC0) != 0x80) break;
    }
}
inline std::vector<std::string> utf8_split(const std::string& s)
{
    std::vector<std::string> out;
    for (unsigned char c : s) {
        if ((c & 0xC0) == 0x80 && !out.empty()) out.back() += static_cast<char>(c);
        else out.emplace_back(1, static_cast<char>(c));
    }
    return out;
}

// "host:port": host 1-253 of [A-Za-z0-9.-] (no leading, trailing or double dot, no label edge '-') or a dotted IPv4; port 1-65535.
// Text::None when valid, otherwise the message id to show.
inline Text check_host_port(const std::string& s)
{
    if (s.empty()) return Text::MsgHostEmpty;
    const size_t c = s.rfind(':');
    if (c == std::string::npos) return Text::MsgPortMissing;
    if (s.find(':') != c) return Text::MsgHostBad;   // IPv6 literals are not supported
    const std::string host = s.substr(0, c), port = s.substr(c + 1);
    if (host.empty()) return Text::MsgHostEmpty;
    if (host.size() > 253) return Text::MsgHostBad;
    bool digits_dots = true;
    for (char ch : host) digits_dots = digits_dots && ((ch >= '0' && ch <= '9') || ch == '.');
    if (digits_dots) {
        int parts = 0, len = 0, val = 0;
        for (size_t i = 0; i <= host.size(); i++) {
            if (i == host.size() || host[i] == '.') {
                if (len == 0 || len > 3 || val > 255) return Text::MsgIpBad;
                parts++, len = 0, val = 0;
            } else {
                val = val * 10 + (host[i] - '0'), len++;
            }
        }
        if (parts != 4) return Text::MsgIpBad;
    } else {
        char prev = '.';
        for (char ch : host) {
            const bool ok = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '.' || ch == '-';
            if (!ok) return Text::MsgHostBad;
            if (ch == '.' && (prev == '.' || prev == '-')) return Text::MsgHostBad;
            if (ch == '-' && prev == '.') return Text::MsgHostBad;
            prev = ch;
        }
        if (prev == '.' || prev == '-') return Text::MsgHostBad;
    }
    if (port.empty()) return Text::MsgPortMissing;
    if (port.size() > 5) return Text::MsgPortBad;
    int p = 0;
    for (char ch : port) {
        if (ch < '0' || ch > '9') return Text::MsgPortBad;
        p = p * 10 + (ch - '0');
    }
    return (p >= 1 && p <= 65535) ? Text::None : Text::MsgPortBad;
}

// The on-screen keyboard's character rows per page (UTF-8). The special row is added after them.
inline const std::vector<std::vector<std::string>>& kb_rows(KbPage p)
{
    static const std::vector<std::vector<std::string>> letters = {
        utf8_split("ABCDEFGHIJKLM"), utf8_split("NOPQRSTUVWXYZ"), utf8_split("abcdefghijklm"), utf8_split("nopqrstuvwxyz"),
        utf8_split("0123456789")};
    static const std::vector<std::vector<std::string>> accented = {
        utf8_split("\xC3\x80\xC3\x81\xC3\x82\xC3\x83\xC3\x84\xC3\x85\xC3\x86\xC3\x87\xC3\x88\xC3\x89\xC3\x8A\xC3\x8B\xC3\x8C"),
        utf8_split("\xC3\x8D\xC3\x8E\xC3\x8F\xC3\x91\xC3\x92\xC3\x93\xC3\x94\xC3\x95\xC3\x96\xC3\x98\xC3\x99\xC3\x9A\xC3\x9B"),
        utf8_split("\xC3\xA0\xC3\xA1\xC3\xA2\xC3\xA3\xC3\xA4\xC3\xA5\xC3\xA6\xC3\xA7\xC3\xA8\xC3\xA9\xC3\xAA\xC3\xAB\xC3\xAC"),
        utf8_split("\xC3\xAD\xC3\xAE\xC3\xAF\xC3\xB1\xC3\xB2\xC3\xB3\xC3\xB4\xC3\xB5\xC3\xB6\xC3\xB8\xC3\xB9\xC3\xBA\xC3\xBB"),
        utf8_split("\xC3\x9C\xC3\xBC\xC3\x9D\xC3\xBD\xC3\xBF\xC3\x9F\xC5\x92\xC5\x93")};
    static const std::vector<std::vector<std::string>> symbols = {
        utf8_split("-_.:!?'&+#()/"), utf8_split("@*,;=~^%$[]<>"), utf8_split("0123456789")};
    return p == KbPage::Accented ? accented : p == KbPage::Symbols ? symbols : letters;
}

// ---- the model ------------------------------------------------------------------------------------------------------------------
class Model {
public:
    explicit Model(Config c = {})
        : hooks_(std::move(c.hooks)), soon_focusable_(c.soon_focusable), online_(c.online), saved_(c.saved), work_(c.saved),
          profiles_(std::move(c.profiles)), bindings_(c.bindings), pads_(c.pads_connected), build_(std::move(c.build)),
          status_(std::move(c.server_status)), lobby_enhanced_(c.lobby_enhanced), lobby_server_(c.lobby_server),
          lobby_quick_base_(c.lobby_quick_in_base), lobby_launcher_(c.lobby_launcher)
    {
        page_ = online_ ? Page::Play : Page::OnlineOff;
        page_focus_.fill(ItemId::None);
        set_focus_.fill(ItemId::None);
        page_focus_[idx(Page::Play)] = ItemId::QuickMatch;
        fix_focus();
    }

    Action input(Input in);
    View view() const;

    // ---- results and data from the caller --------------------------------------------------------------------------------------
    void set_online(bool on);
    void server_unreachable(const std::string& reason);
    void save_result(bool ok, const std::string& reason = {});
    void profile_result(bool ok);
    void set_profiles(std::vector<ProfileEntry> p) { profiles_ = std::move(p); prune_bindings(); fix_focus(); }
    void set_binding(int pad, const std::string& id) { if (pad >= 1 && pad <= kPads) bindings_[pad - 1] = id; }
    void set_pads_connected(uint8_t mask) { pads_ = mask; fix_focus(); }
    void set_status(const std::string& build, const std::string& server_status) { build_ = build, status_ = server_status; }
    void set_lobby(bool enhanced, bool server, bool quick_in_base) { lobby_enhanced_ = enhanced, lobby_server_ = server, lobby_quick_base_ = quick_in_base; fix_focus(); }

    // read-only state for the caller and tests
    Page page() const { return page_; }
    Dialog dialog() const { return dlg_; }
    const Settings& saved() const { return saved_; }
    const Settings& working() const { return work_; }
    bool dirty() const { return work_ != saved_; }
    bool busy() const { return wait_ != Wait::None; }
    const std::array<std::string, kPads>& bindings() const { return bindings_; }

private:
    enum class Wait : uint8_t { None, Online, Save, Profile };
    struct Item { ItemId id; Text label, desc; bool enabled, soon; Text value_id; std::string value; };
    struct Kb { bool open = false; KbPurpose purpose = KbPurpose::Name; KbPage page = KbPage::Letters; int row = 0, col = 0; std::string text; Text msg = Text::None; };

    static int idx(Page p) { return static_cast<int>(p); }
    static bool is_top(Page p) { return p == Page::Play || p == Page::Profile || p == Page::Watch || p == Page::Ghosts; }
    bool tab_ok(Page p) const { return p == Page::Play || p == Page::Profile || p == Page::Settings || soon_focusable_; }
    bool focusable(const Item& it) const { return it.enabled || (it.soon && soon_focusable_); }
    bool pad_on(int pad) const { return (pads_ >> (pad - 1)) & 1; }
    std::string profile_name(const std::string& id) const
    {
        if (!id.empty())
            for (const auto& p : profiles_) if (p.id == id) return p.name;
        return text(Text::ValGuest);
    }
    void prune_bindings()
    {
        for (auto& b : bindings_) {
            bool found = b.empty();
            for (const auto& p : profiles_) found = found || p.id == b;
            if (!found) b.clear();
        }
    }

    std::vector<Item> items() const;
    int cols() const { return 1; }
    ItemId& focus_ref() { return page_ == Page::Settings ? set_focus_[static_cast<int>(set_tab_)] : page_focus_[idx(page_)]; }
    ItemId focus() const { return page_ == Page::Settings ? set_focus_[static_cast<int>(set_tab_)] : page_focus_[idx(page_)]; }
    void fix_focus();
    void step_focus(int step);
    void focus_vertical(int dir);

    void open_dialog(Dialog d, int button, std::string detail = {}) { dlg_ = d, dlg_btn_ = button, dlg_detail_ = std::move(detail); }
    std::vector<Text> dialog_buttons() const;
    Text dialog_body() const;
    Action dialog_input(Input in);

    void enter_settings(SetTab t, Page ret, ItemId focus_item = ItemId::None);
    Action leave_settings();
    Action settings_input(Input in, ItemId f);
    void restore_tab();
    void cycle_default_profile(int dir);

    void start_create(Page ret) { create_ret_ = ret, page_ = Page::CreateProfile; open_kb(KbPurpose::Name, {}); }
    void open_kb(KbPurpose p, std::string initial) { kb_ = Kb{}; kb_.open = true, kb_.purpose = p, kb_.text = std::move(initial); }
    int kb_max() const { return kb_.purpose == KbPurpose::Name ? hooks_.name_max : kb_.purpose == KbPurpose::Server ? 259 : 5; }
    bool kb_char_ok(const std::string& ch) const;
    int kb_row_count() const { return static_cast<int>(kb_rows(kb_.page).size()) + 1; }
    int kb_row_len(int r) const { return r < static_cast<int>(kb_rows(kb_.page).size()) ? static_cast<int>(kb_rows(kb_.page)[r].size()) : 4; }
    void kb_type(const std::string& ch);
    void kb_page_step(int dir);
    Action kb_input(Input in);
    Action kb_done();
    void kb_cancel();

    Action whos_input(Input in, ItemId f);
    Action cycle_pad(int pad, int dir);

    Hooks hooks_;
    bool soon_focusable_ = false;
    bool online_ = false;
    Settings saved_, work_;
    std::vector<ProfileEntry> profiles_;
    std::array<std::string, kPads> bindings_{};
    uint8_t pads_ = 1;
    std::string build_, status_;
    bool lobby_enhanced_ = true, lobby_server_ = true, lobby_quick_base_ = false, lobby_launcher_ = true;

    Page page_ = Page::OnlineOff;
    Page settings_ret_ = Page::OnlineOff, create_ret_ = Page::Profile, whos_ret_ = Page::Profile;
    bool first_run_ = false;
    SetTab set_tab_ = SetTab::Connection;
    std::array<ItemId, static_cast<int>(Page::Count)> page_focus_{};
    std::array<ItemId, static_cast<int>(SetTab::Count)> set_focus_{};
    Dialog dlg_ = Dialog::None;
    int dlg_btn_ = 0;
    std::string dlg_detail_;
    bool help_ = false;
    Text msg_ = Text::None;
    Wait wait_ = Wait::None;
    Kb kb_;
};

// ================================================================================================================================
// implementation
// ================================================================================================================================

inline std::vector<Model::Item> Model::items() const
{
    std::vector<Item> v;
    auto add = [&](ItemId id, Text label, Text desc, bool enabled = true, bool soon = false, Text vid = Text::None, std::string val = {}) {
        if (vid != Text::None && val.empty()) val = text(vid);
        v.push_back(Item{id, label, desc, enabled, soon, vid, std::move(val)});
    };
    auto soon = [&](ItemId id, Text label) { add(id, label, Text::DescComingSoon, false, true, Text::ValComingSoon); };
    switch (page_) {
    case Page::OnlineOff:
        add(ItemId::GoOnline, Text::ItemGoOnline, Text::DescGoOnline);
        add(ItemId::OpenSettings, Text::ItemSettings, Text::DescSettings);
        add(ItemId::Back, Text::ItemBack, Text::DescBack);
        break;
    case Page::Play: {   // the lobby home
        auto lobby = [&](ItemId id, Text label, Text desc, bool needs_server, bool enhanced_only) {
            if (needs_server && !lobby_launcher_) add(id, label, Text::DescLobbyNoLauncher, false);
            else if (needs_server && !lobby_server_) add(id, label, Text::DescLobbyNoServer, false);
            else if (enhanced_only && !lobby_enhanced_) add(id, label, Text::DescLobbyEnhanced, false, false, Text::ValEnhancedOnly);
            else add(id, label, desc);
        };
        lobby(ItemId::QuickMatch, Text::ItemQuickMatch, Text::DescQuickMatch, true, !lobby_quick_base_);
        lobby(ItemId::CreateRoom, Text::ItemCreateRoom, Text::DescCreateRoom, true, false);
        lobby(ItemId::RoomList, Text::ItemRoomList, Text::DescRoomList, true, true);
        lobby(ItemId::JoinByCode, Text::ItemJoinByCode, Text::DescJoinByCode, true, false);
        lobby(ItemId::RecentPlayers, Text::ItemRecentPlayers, Text::DescRecentPlayers, false, false);
        add(ItemId::GoOffline, Text::ItemTurnOffline, Text::DescTurnOffline);   // online lives only in the game (owner)
        break;
    }
    case Page::Profile:
        soon(ItemId::PlayerCard, Text::ItemPlayerCard);
        soon(ItemId::Fighters, Text::ItemFighters);
        soon(ItemId::MatchHistory, Text::ItemHistory);
        soon(ItemId::FeatsTitles, Text::ItemFeats);
        soon(ItemId::Rivals, Text::ItemRivals);
        add(ItemId::SwitchProfile, Text::ItemSwitchProfile, Text::DescSwitchProfile);
        add(ItemId::CreateProfile, Text::ItemCreateProfile, Text::DescCreateProfile);
        break;
    case Page::Watch:
    case Page::Ghosts:
        break;
    case Page::Settings:
        switch (set_tab_) {
        case SetTab::Connection: {
            add(ItemId::Server, Text::SetServer, Text::DescServer, true, false, work_.server.empty() ? Text::ValNotSet : Text::None,
                work_.server);
            const Text r = work_.relay == Relay::Always ? Text::ValRelayAlways : work_.relay == Relay::Off ? Text::ValRelayOff : Text::ValRelayAuto;
            add(ItemId::Relay, Text::SetRelay, Text::DescRelay, true, false, r);
            add(ItemId::UdpPort, Text::SetUdpPort, Text::DescUdpPort, true, false, work_.udp_port == 0 ? Text::ValPortAny : Text::None,
                work_.udp_port == 0 ? std::string() : std::to_string(work_.udp_port));
            add(ItemId::Upnp, Text::SetUpnp, Text::DescUpnp, true, false, work_.upnp ? Text::ValOn : Text::ValOff);
            add(ItemId::GoOffline, Text::SetGoOffline, Text::DescGoOffline, online_);
            add(ItemId::RestoreDefaults, Text::SetRestore, Text::DescRestore);
            break;
        }
        case SetTab::Netcode:
            add(ItemId::InputDelay, Text::SetInputDelay, Text::DescInputDelay, true, false, Text::None,
                std::to_string(work_.input_delay) + " " + text(work_.input_delay == 1 ? Text::ValFrame : Text::ValFrames));
            add(ItemId::NetcodeLabel, Text::SetNetcodeLabel, Text::None, false);
            add(ItemId::RestoreDefaults, Text::SetRestore, Text::DescRestore);
            break;
        case SetTab::Profile: {
            bool guest = true;
            for (const auto& p : profiles_) guest = guest && p.id != work_.default_profile;
            add(ItemId::DefaultProfile, Text::SetDefaultProfile, Text::DescDefaultProfile, true, false, guest ? Text::ValGuest : Text::None,
                guest ? std::string() : profile_name(work_.default_profile));
            break;
        }
        default:
            add(ItemId::Build, Text::SetBuild, Text::None, false, false, build_.empty() ? Text::ValUnknown : Text::None, build_);
            add(ItemId::ServerStatus, Text::SetServerStatus, Text::None, false, false, status_.empty() ? Text::ValUnknown : Text::None, status_);
            break;
        }
        break;
    case Page::CreateProfile:
        break;
    case Page::WhosPlaying: {
        const Text pads[] = {Text::ItemPad1, Text::ItemPad2, Text::ItemPad3, Text::ItemPad4};
        for (int p = 1; p <= kPads; p++) {
            const bool on = pad_on(p);
            const bool guest = bindings_[p - 1].empty();
            add(static_cast<ItemId>(static_cast<int>(ItemId::Pad1) + p - 1), pads[p - 1], Text::DescPad, on, false,
                !on ? Text::ValNotConnected : guest ? Text::ValGuest : Text::None, (on && !guest) ? profile_name(bindings_[p - 1]) : std::string());
        }
        add(ItemId::CreateProfile, Text::ItemCreateProfile, Text::DescCreateProfile);
        add(ItemId::Done, Text::ItemDone, Text::None);
        break;
    }
    default:
        break;
    }
    return v;
}

inline void Model::fix_focus()
{
    const auto v = items();
    ItemId& f = focus_ref();
    for (const auto& it : v)
        if (it.id == f && focusable(it)) return;
    f = ItemId::None;
    for (const auto& it : v)
        if (focusable(it)) { f = it.id; return; }
}

inline void Model::step_focus(int step)
{
    const auto v = items();
    const int n = static_cast<int>(v.size());
    if (n == 0 || step == 0) return;
    int i = -1;
    for (int k = 0; k < n; k++) if (v[k].id == focus()) i = k;
    if (i < 0) { fix_focus(); return; }
    for (int k = 1; k <= n; k++) {
        const int j = ((i + step * k) % n + n) % n;
        if (focusable(v[j])) { focus_ref() = v[j].id; return; }
    }
}

inline void Model::focus_vertical(int dir) { step_focus(dir * cols()); }

inline std::vector<Text> Model::dialog_buttons() const
{
    switch (dlg_) {
    case Dialog::ConfirmGoOnline: return {Text::BtnYes, Text::BtnNo};
    case Dialog::NotSaved: return {Text::BtnRetry, Text::BtnDiscard};
    case Dialog::RestoreDefaults: return {Text::BtnRestore, Text::BtnCancel};
    case Dialog::CantReachServer: return {Text::BtnTryAgain, Text::BtnSettings};
    case Dialog::ComingSoon: return {Text::BtnOk};
    default: return {};
    }
}

inline Text Model::dialog_body() const
{
    switch (dlg_) {
    case Dialog::ConfirmGoOnline: return Text::DlgGoOnlineBody;
    case Dialog::NotSaved: return Text::DlgNotSavedBody;
    case Dialog::RestoreDefaults: return set_tab_ == SetTab::Netcode ? Text::DlgRestoreNetBody : Text::DlgRestoreConnBody;
    case Dialog::CantReachServer: return Text::DlgCantReachBody;
    case Dialog::ComingSoon: return Text::DlgSoonBody;
    default: return Text::None;
    }
}

inline Action Model::dialog_input(Input in)
{
    Action a;
    const int n = static_cast<int>(dialog_buttons().size());
    if (in == Input::Left || in == Input::Up) { dlg_btn_ = (dlg_btn_ + n - 1) % n; return a; }
    if (in == Input::Right || in == Input::Down) { dlg_btn_ = (dlg_btn_ + 1) % n; return a; }
    if (in != Input::Cross && in != Input::Circle) return a;
    const Dialog d = dlg_;
    const bool cancel = in == Input::Circle;
    const int b = dlg_btn_;
    dlg_ = Dialog::None, dlg_detail_.clear();
    switch (d) {
    case Dialog::ConfirmGoOnline:
        if (cancel || b != 0) break;
        if (saved_.server.empty() && !lobby_server_) {   // no lobby service and no server: pick one first
            enter_settings(SetTab::Connection, page_, ItemId::Server);
            msg_ = Text::MsgPickServer;
            break;
        }
        wait_ = Wait::Online;
        a.kind = ActionKind::EnableOnline, a.settings = saved_;
        break;
    case Dialog::NotSaved:
        if (cancel) break;   // stay on Settings, changes kept
        if (b == 0) { wait_ = Wait::Save; a.kind = ActionKind::SaveSettings, a.settings = work_; }
        else { work_ = saved_; page_ = settings_ret_; }
        break;
    case Dialog::RestoreDefaults:
        if (!cancel && b == 0) restore_tab();
        break;
    case Dialog::CantReachServer:
        if (cancel) break;
        if (b == 0) { wait_ = Wait::Online; a.kind = ActionKind::EnableOnline, a.settings = saved_; }
        else enter_settings(SetTab::Connection, page_, ItemId::Server);
        break;
    default:
        break;
    }
    return a;
}

inline void Model::enter_settings(SetTab t, Page ret, ItemId focus_item)
{
    if (page_ != Page::Settings) { settings_ret_ = ret; work_ = saved_; }
    page_ = Page::Settings;
    set_tab_ = t;
    if (focus_item != ItemId::None) focus_ref() = focus_item;
}

inline Action Model::leave_settings()
{
    Action a;
    if (work_ == saved_) { page_ = settings_ret_; return a; }
    wait_ = Wait::Save;
    a.kind = ActionKind::SaveSettings, a.settings = work_;
    return a;
}

inline void Model::restore_tab()
{
    const Settings d;
    if (set_tab_ == SetTab::Connection) work_.relay = d.relay, work_.udp_port = d.udp_port, work_.upnp = d.upnp;
    else if (set_tab_ == SetTab::Netcode) work_.input_delay = d.input_delay;
}

inline void Model::cycle_default_profile(int dir)
{
    const int n = static_cast<int>(profiles_.size()) + 1;   // Guest + profiles
    int i = 0;
    for (int k = 0; k < static_cast<int>(profiles_.size()); k++) if (profiles_[k].id == work_.default_profile) i = k + 1;
    i = ((i + dir) % n + n) % n;
    work_.default_profile = i == 0 ? std::string() : profiles_[i - 1].id;
}

inline Action Model::settings_input(Input in, ItemId f)
{
    Action a;
    const int dir = in == Input::Left ? -1 : 1;
    switch (in) {
    case Input::L1:
    case Input::R1: {
        const int n = static_cast<int>(SetTab::Count);
        set_tab_ = static_cast<SetTab>((static_cast<int>(set_tab_) + (in == Input::L1 ? n - 1 : 1)) % n);
        return a;
    }
    case Input::Up: focus_vertical(-1); return a;
    case Input::Down: focus_vertical(1); return a;
    case Input::Circle: return leave_settings();
    case Input::Left:
    case Input::Right:
        if (f == ItemId::Relay) work_.relay = static_cast<Relay>((static_cast<int>(work_.relay) + 3 + dir) % 3);
        else if (f == ItemId::UdpPort) work_.udp_port = std::min(65535, std::max(0, work_.udp_port + dir));
        else if (f == ItemId::Upnp) work_.upnp = !work_.upnp;
        else if (f == ItemId::InputDelay) work_.input_delay = std::min(kInputDelayMax, std::max(0, work_.input_delay + dir));
        else if (f == ItemId::DefaultProfile) cycle_default_profile(dir);
        return a;
    case Input::Cross:
        switch (f) {
        case ItemId::Server: open_kb(KbPurpose::Server, work_.server); break;
        case ItemId::UdpPort: open_kb(KbPurpose::UdpPort, work_.udp_port ? std::to_string(work_.udp_port) : std::string()); break;
        case ItemId::Relay: work_.relay = static_cast<Relay>((static_cast<int>(work_.relay) + 1) % 3); break;
        case ItemId::Upnp: work_.upnp = !work_.upnp; break;
        case ItemId::DefaultProfile: cycle_default_profile(1); break;
        case ItemId::GoOffline: a.kind = ActionKind::DisableOnline; break;
        case ItemId::RestoreDefaults: open_dialog(Dialog::RestoreDefaults, 1); break;
        default: break;
        }
        return a;
    default:
        return a;
    }
}

inline bool Model::kb_char_ok(const std::string& ch) const
{
    if (kb_.purpose == KbPurpose::Name) return hooks_.name_char_ok ? hooks_.name_char_ok(ch) : true;
    if (ch.size() != 1) return false;
    const char c = ch[0];
    const bool digit = c >= '0' && c <= '9';
    if (kb_.purpose == KbPurpose::UdpPort) return digit;
    return digit || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '.' || c == '-' || c == ':';
}

inline void Model::kb_type(const std::string& ch)
{
    if (!kb_char_ok(ch)) { kb_.msg = Text::MsgCharNotAllowed; return; }
    if (utf8_len(kb_.text) >= kb_max()) { kb_.msg = Text::MsgTooLong; return; }
    kb_.text += ch;
}

inline void Model::kb_page_step(int dir)
{
    const int n = static_cast<int>(KbPage::Count);
    const int old_rows = kb_row_count();
    const bool on_special = kb_.row == old_rows - 1;
    kb_.page = static_cast<KbPage>((static_cast<int>(kb_.page) + n + dir) % n);
    if (on_special) kb_.row = kb_row_count() - 1;
    else kb_.row = std::min(kb_.row, kb_row_count() - 2);
    kb_.col = std::min(kb_.col, kb_row_len(kb_.row) - 1);
}

inline Action Model::kb_input(Input in)
{
    Action a;
    kb_.msg = Text::None;
    switch (in) {
    case Input::Up:
    case Input::Down: {
        const int rows = kb_row_count();
        const int old_len = kb_row_len(kb_.row);
        kb_.row = (kb_.row + (in == Input::Up ? rows - 1 : 1)) % rows;
        const int new_len = kb_row_len(kb_.row);
        kb_.col = std::min(new_len - 1, (kb_.col * 2 + 1) * new_len / (old_len * 2));   // keep the horizontal position
        return a;
    }
    case Input::Left:
    case Input::Right: {
        const int len = kb_row_len(kb_.row);
        kb_.col = (kb_.col + (in == Input::Left ? len - 1 : 1)) % len;
        return a;
    }
    case Input::L1: kb_page_step(-1); return a;
    case Input::R1: kb_page_step(1); return a;
    case Input::Square: utf8_pop_back(kb_.text); return a;
    case Input::Triangle: kb_type(" "); return a;
    case Input::Circle: kb_cancel(); return a;
    case Input::Cross: {
        const auto& rows = kb_rows(kb_.page);
        if (kb_.row < static_cast<int>(rows.size())) { kb_type(rows[kb_.row][kb_.col]); return a; }
        switch (kb_.col) {
        case 0: kb_page_step(1); break;
        case 1: kb_type(" "); break;
        case 2: utf8_pop_back(kb_.text); break;
        default: return kb_done();
        }
        return a;
    }
    default:
        return a;
    }
}

inline Action Model::kb_done()
{
    Action a;
    switch (kb_.purpose) {
    case KbPurpose::Name: {
        NameCheck r;
        if (hooks_.check_name) r = hooks_.check_name(kb_.text);
        else {
            bool blank = true;
            for (char c : kb_.text) blank = blank && c == ' ';
            r = blank ? NameCheck::Empty : utf8_len(kb_.text) > hooks_.name_max ? NameCheck::TooLong : NameCheck::Ok;
        }
        switch (r) {
        case NameCheck::Ok:
            wait_ = Wait::Profile;
            a.kind = ActionKind::CreateProfile, a.name = kb_.text;
            break;
        case NameCheck::Empty: kb_.msg = Text::MsgNameEmpty; break;
        case NameCheck::TooLong: kb_.msg = Text::MsgNameTooLong; break;
        case NameCheck::BadChar: kb_.msg = Text::MsgNameBadChar; break;
        default: kb_.msg = Text::MsgNameTaken; break;
        }
        return a;
    }
    case KbPurpose::Server: {
        const Text e = kb_.text.empty() ? Text::None : check_host_port(kb_.text);   // empty = not set
        if (e != Text::None) { kb_.msg = e; return a; }
        work_.server = kb_.text;
        kb_ = Kb{};
        return a;
    }
    default: {
        if (kb_.text.empty() || kb_.text.size() > 5) { kb_.msg = Text::MsgUdpBad; return a; }
        const int p = std::stoi(kb_.text);
        if (p > 65535) { kb_.msg = Text::MsgUdpBad; return a; }
        work_.udp_port = p;
        kb_ = Kb{};
        return a;
    }
    }
}

inline void Model::kb_cancel()
{
    const KbPurpose p = kb_.purpose;
    kb_ = Kb{};
    if (p == KbPurpose::Name) {
        // First run: skipping the profile goes on to the hub as Guest.
        page_ = create_ret_;
        first_run_ = false;
    }
}

inline Action Model::cycle_pad(int pad, int dir)
{
    Action a;
    // Guest, then each profile not bound to another controller.
    std::vector<std::string> choices{std::string()};
    for (const auto& p : profiles_) {
        bool taken = false;
        for (int k = 0; k < kPads; k++) taken = taken || (k != pad - 1 && bindings_[k] == p.id);
        if (!taken) choices.push_back(p.id);
    }
    const int n = static_cast<int>(choices.size());
    int i = 0;
    for (int k = 0; k < n; k++) if (choices[k] == bindings_[pad - 1]) i = k;
    i = ((i + dir) % n + n) % n;
    if (choices[i] == bindings_[pad - 1]) return a;
    bindings_[pad - 1] = choices[i];
    a.kind = ActionKind::SelectProfile, a.pad = pad, a.profile_id = choices[i];
    return a;
}

inline Action Model::whos_input(Input in, ItemId f)
{
    Action a;
    const bool pad_row = f >= ItemId::Pad1 && f <= ItemId::Pad4;
    const int pad = pad_row ? static_cast<int>(f) - static_cast<int>(ItemId::Pad1) + 1 : 0;
    switch (in) {
    case Input::Up: focus_vertical(-1); return a;
    case Input::Down: focus_vertical(1); return a;
    case Input::Left:
    case Input::Right: return pad_row ? cycle_pad(pad, in == Input::Left ? -1 : 1) : a;
    case Input::Cross:
        if (pad_row) return cycle_pad(pad, 1);
        if (f == ItemId::CreateProfile) { start_create(Page::WhosPlaying); return a; }
        if (f == ItemId::Done) { page_ = whos_ret_; first_run_ = false; }
        return a;
    case Input::Circle:
        page_ = whos_ret_;
        first_run_ = false;
        return a;
    default:
        return a;
    }
}

inline Action Model::input(Input in)
{
    Action a;
    if (wait_ != Wait::None) return a;   // the caller owes an answer
    msg_ = Text::None;
    if (help_) {
        if (in == Input::Options || in == Input::Circle) help_ = false;
        return a;
    }
    if (dlg_ != Dialog::None) {
        a = dialog_input(in);
        fix_focus();
        return a;
    }
    if (in == Input::Options) { help_ = true; return a; }
    if (kb_.open) {
        a = kb_input(in);
        fix_focus();
        return a;
    }
    const ItemId f = focus();
    switch (page_) {
    case Page::OnlineOff:
        if (in == Input::Up || in == Input::Down) focus_vertical(in == Input::Up ? -1 : 1);
        else if (in == Input::Circle) a.kind = ActionKind::Close;
        else if (in == Input::Cross) {
            if (f == ItemId::GoOnline)
                open_dialog(Dialog::ConfirmGoOnline, 1,
                            !saved_.server.empty() ? saved_.server : lobby_server_ ? std::string() : text(Text::DlgNoServer));
            else if (f == ItemId::OpenSettings) enter_settings(SetTab::Connection, Page::OnlineOff);
            else if (f == ItemId::Back) a.kind = ActionKind::Close;
        }
        break;
    case Page::Play:
    case Page::Profile:
    case Page::Watch:
    case Page::Ghosts:
        switch (in) {
        case Input::L1:
        case Input::R1: {
            static const Page order[] = {Page::Play, Page::Profile, Page::Watch, Page::Ghosts, Page::Settings};
            int i = 0;
            for (int k = 0; k < 5; k++) if (order[k] == page_) i = k;
            const int step = in == Input::L1 ? 4 : 1;
            for (int k = 0; k < 5; k++) {
                i = (i + step) % 5;
                if (!tab_ok(order[i])) continue;
                if (order[i] == Page::Settings) enter_settings(set_tab_, page_);
                else page_ = order[i];
                break;
            }
            break;
        }
        case Input::Up: focus_vertical(-1); break;
        case Input::Down: focus_vertical(1); break;
        case Input::Left: if (cols() > 1) step_focus(-1); break;
        case Input::Right: if (cols() > 1) step_focus(1); break;
        case Input::Circle: a.kind = ActionKind::Close; break;
        case Input::Cross: {
            for (const auto& it : items())
                if (it.id == f && it.soon && !it.enabled) { open_dialog(Dialog::ComingSoon, 0); return a; }
            if (f == ItemId::RankMatch) a.kind = ActionKind::OpenGameRankMatch;
            else if (f >= ItemId::QuickMatch && f <= ItemId::RecentPlayers) {
                a.kind = ActionKind::OpenLobby;
                a.lobby = static_cast<int>(f) - static_cast<int>(ItemId::QuickMatch);
            }
            else if (f == ItemId::GoOffline) a.kind = ActionKind::DisableOnline;
            else if (f == ItemId::SwitchProfile) { whos_ret_ = page_; page_ = Page::WhosPlaying; }
            else if (f == ItemId::CreateProfile) start_create(page_);
            break;
        }
        default:
            break;
        }
        break;
    case Page::Settings: a = settings_input(in, f); break;
    case Page::WhosPlaying: a = whos_input(in, f); break;
    default: break;
    }
    fix_focus();
    return a;
}

inline void Model::set_online(bool on)
{
    online_ = on;
    if (wait_ == Wait::Online) wait_ = Wait::None;
    if (dlg_ == Dialog::ConfirmGoOnline || dlg_ == Dialog::CantReachServer) dlg_ = Dialog::None;
    if (on) {
        if (page_ == Page::OnlineOff) {
            if (profiles_.empty()) { first_run_ = true; whos_ret_ = Page::Play; start_create(Page::Play); }
            else page_ = Page::Play;
        }
        if (page_ == Page::Settings && settings_ret_ == Page::OnlineOff) settings_ret_ = Page::Play;
    } else {
        if (page_ == Page::Settings) { if (settings_ret_ != Page::OnlineOff) settings_ret_ = Page::OnlineOff; }
        else if (page_ != Page::OnlineOff) { kb_ = Kb{}; page_ = Page::OnlineOff; }
    }
    fix_focus();
}

inline void Model::server_unreachable(const std::string& reason)
{
    if (wait_ != Wait::Online) return;
    wait_ = Wait::None;
    open_dialog(Dialog::CantReachServer, 0, reason);
}

inline void Model::save_result(bool ok, const std::string& reason)
{
    if (wait_ != Wait::Save) return;
    wait_ = Wait::None;
    if (ok) { saved_ = work_; page_ = settings_ret_; fix_focus(); }
    else open_dialog(Dialog::NotSaved, 0, reason);
}

inline void Model::profile_result(bool ok)
{
    if (wait_ != Wait::Profile) return;
    wait_ = Wait::None;
    if (!ok) { kb_.msg = Text::MsgProfileNotSaved; return; }
    kb_ = Kb{};
    if (first_run_) page_ = Page::WhosPlaying;   // first run: Create profile -> Who's playing -> hub
    else page_ = create_ret_;
    fix_focus();
}

inline View Model::view() const
{
    View v;
    v.page = page_;
    v.online = online_;
    v.busy = wait_ != Wait::None;
    v.message = v.busy ? Text::MsgWorking : msg_;
    v.help = help_;
    v.cols = cols();
    switch (page_) {
    case Page::OnlineOff: v.title = Text::OffTitle, v.body = Text::OffBody, v.help_text = Text::HelpOff; break;
    case Page::Play:
    case Page::Profile: v.title = Text::HubTitle, v.help_text = Text::HelpHub; break;
    case Page::Watch: v.title = Text::HubTitle, v.body = Text::WatchBody, v.help_text = Text::HelpSoon; break;
    case Page::Ghosts: v.title = Text::HubTitle, v.body = Text::GhostsBody, v.help_text = Text::HelpSoon; break;
    case Page::Settings: v.title = Text::SettingsTitle, v.status = Text::SettingsStatus, v.help_text = Text::HelpSettings; break;
    case Page::CreateProfile: v.title = Text::CreateTitle, v.help_text = Text::HelpKeyboard; break;
    case Page::WhosPlaying: v.title = Text::WhosTitle, v.body = Text::WhosBody, v.help_text = Text::HelpWhos; break;
    default: break;
    }
    if (kb_.open) v.help_text = Text::HelpKeyboard;
    const bool hub_tabs = is_top(page_) || (page_ == Page::Settings && settings_ret_ != Page::OnlineOff);
    if (hub_tabs) {
        const std::pair<Page, Text> t[] = {{Page::Play, Text::TabPlay}, {Page::Profile, Text::TabProfile}, {Page::Watch, Text::TabWatch},
                                           {Page::Ghosts, Text::TabGhosts}, {Page::Settings, Text::TabSettings}};
        for (const auto& [p, l] : t) v.tabs.push_back(TabView{l, tab_ok(p), p == page_});
    }
    if (page_ == Page::Settings) {
        const Text t[] = {Text::SetTabConnection, Text::SetTabNetcode, Text::SetTabProfile, Text::SetTabAbout};
        for (int k = 0; k < 4; k++) v.sub_tabs.push_back(TabView{t[k], true, k == static_cast<int>(set_tab_)});
    }
    const ItemId f = focus();
    for (const auto& it : items()) {
        ItemView iv;
        iv.id = it.id, iv.label = it.label, iv.desc = it.desc, iv.enabled = it.enabled, iv.soon = it.soon;
        iv.focused = it.id == f && !kb_.open && dlg_ == Dialog::None;
        iv.value_id = it.value_id, iv.value = it.value;
        v.items.push_back(std::move(iv));
    }
    if (dlg_ != Dialog::None) {
        v.dialog.kind = dlg_;
        v.dialog.body = dialog_body();
        v.dialog.detail = dlg_detail_;
        switch (dlg_) {
        case Dialog::ConfirmGoOnline: v.dialog.title = Text::DlgGoOnlineTitle; break;
        case Dialog::NotSaved: v.dialog.title = Text::DlgNotSavedTitle; break;
        case Dialog::RestoreDefaults: v.dialog.title = Text::DlgRestoreTitle; break;
        case Dialog::CantReachServer: v.dialog.title = Text::DlgCantReachTitle; break;
        default: v.dialog.title = Text::DlgSoonTitle; break;
        }
        const auto b = dialog_buttons();
        for (int k = 0; k < static_cast<int>(b.size()); k++) v.dialog.buttons.push_back(ButtonView{b[k], k == dlg_btn_});
    }
    if (kb_.open) {
        KeyboardView& k = v.keyboard;
        k.open = true, k.purpose = kb_.purpose, k.page = kb_.page, k.text = kb_.text, k.length = utf8_len(kb_.text), k.max = kb_max();
        k.message = kb_.msg;
        k.title = kb_.purpose == KbPurpose::Name ? Text::KbTitleName : kb_.purpose == KbPurpose::Server ? Text::KbTitleServer : Text::KbTitleUdp;
        k.pages = {Text::KbLetters, Text::KbAccented, Text::KbSymbols};
        const auto& rows = kb_rows(kb_.page);
        for (int r = 0; r < static_cast<int>(rows.size()); r++) {
            std::vector<KeyView> row;
            for (int c = 0; c < static_cast<int>(rows[r].size()); c++) {
                KeyView kv;
                kv.glyph = rows[r][c], kv.enabled = kb_char_ok(rows[r][c]);
                kv.focused = dlg_ == Dialog::None && r == kb_.row && c == kb_.col;
                row.push_back(std::move(kv));
            }
            k.rows.push_back(std::move(row));
        }
        const Text next_page = k.pages[(static_cast<int>(kb_.page) + 1) % 3];
        const int sr = static_cast<int>(rows.size());
        std::vector<KeyView> special = {KeyView{KeyKind::PageSwitch, {}, next_page, true, false},
                                        KeyView{KeyKind::Space, " ", Text::KbSpace, kb_char_ok(" "), false},
                                        KeyView{KeyKind::Backspace, {}, Text::KbBackspace, true, false},
                                        KeyView{KeyKind::Done, {}, Text::KbDone, true, false}};
        if (kb_.row == sr && dlg_ == Dialog::None) special[kb_.col].focused = true;
        k.rows.push_back(std::move(special));
    }
    return v;
}

inline std::string View::serialize() const
{
    std::string s;
    auto n = [&](long long x) { s += std::to_string(x); s += ','; };
    auto t = [&](const std::string& x) { n(static_cast<long long>(x.size())); s += x; s += ';'; };
    n(static_cast<int>(page)), n(static_cast<int>(title)), n(static_cast<int>(body)), n(static_cast<int>(status)), n(cols);
    s += "T";
    for (const auto& x : tabs) n(static_cast<int>(x.label)), n(x.enabled), n(x.active);
    s += "S";
    for (const auto& x : sub_tabs) n(static_cast<int>(x.label)), n(x.enabled), n(x.active);
    s += "I";
    for (const auto& x : items) {
        n(static_cast<int>(x.id)), n(static_cast<int>(x.label)), n(static_cast<int>(x.desc)), n(x.enabled), n(x.soon), n(x.focused);
        n(static_cast<int>(x.value_id)), t(x.value);
    }
    s += "D";
    n(static_cast<int>(dialog.kind)), n(static_cast<int>(dialog.title)), n(static_cast<int>(dialog.body)), t(dialog.detail);
    for (const auto& b : dialog.buttons) n(static_cast<int>(b.label)), n(b.focused);
    s += "K";
    n(keyboard.open), n(static_cast<int>(keyboard.purpose)), n(static_cast<int>(keyboard.page)), n(static_cast<int>(keyboard.title));
    t(keyboard.text), n(keyboard.length), n(keyboard.max), n(static_cast<int>(keyboard.message));
    for (const auto& r : keyboard.rows) {
        s += '|';
        for (const auto& k : r) n(static_cast<int>(k.kind)), t(k.glyph), n(static_cast<int>(k.label)), n(k.enabled), n(k.focused);
    }
    s += "M";
    n(static_cast<int>(message)), n(help), n(static_cast<int>(help_text)), n(busy), n(online);
    return s;
}

inline uint64_t View::hash() const
{
    uint64_t h = 1469598103934665603ull;   // FNV-1a 64
    for (unsigned char c : serialize()) h = (h ^ c) * 1099511628211ull;
    return h;
}

} // namespace JStars::Online::Hub

#endif
