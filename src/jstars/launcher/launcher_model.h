// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "jstars/launcher/display_settings.h"
#include "jstars/launcher/game_check.h"
#include "jstars/launcher/launcher_session.h"
#include "jstars/launcher/launcher_settings.h"
#include "jstars/net/traversal/status.h"

// The launcher's pages as a pure state machine: inputs in, a View and Actions out. The app
// (launcher_app.cpp) paints the View in the game's art (or plainly before the art exists), turns
// keyboard, mouse and pad into Inputs, and carries out the Actions. Host tests drive it directly.
//
// Pages: Welcome (first run: choose the game folder), Main (Play, Host a match, Join a match,
// Online, Enhanced mode, Game folder, Settings, Make a support bundle, Quit), Settings (frame
// timing, display, resolution, rebuild the menu art, Check this PC, Back), Host (address, port, Start
// hosting), Join (join code, Paste, Connect), Hosting / Joining (the game is starting: the join
// code, Copy, Go to the game, Stop), Doctor (Check this PC: game files, graphics, network port).
// Dialogs: turn online on, game folder problems, notes, the game closed unexpectedly, bundle saved
// or failed, hosting for this PC only, the online match ended.
//
// Online stays off until the player picks Host a match or Join a match (or turns Online on): both
// ask first while it is off.
namespace JStars::Launcher {

enum class Input : std::uint8_t { Up, Down, Left, Right, Confirm, Back };

enum class Action : std::uint8_t {
    None,
    Play,             // start the game with Settings()
    PickFolder,       // show the folder picker, then call FolderPicked/FolderChecked
    SaveSettings,     // write Settings() to launcher.json (and online to the emulator config)
    MakeBundle,       // run the support bundle tool, then call BundleMade
    RebuildArt,       // delete the menu art and start again
    SaveDisplay,      // write GetDisplay() to the emulator config (the game reads it when it starts); match this window
    Quit,
    HostStart,        // start the game as host on HostIp(), then call NetplayStarted
    JoinStart,        // start the game as joiner with JoinCode(), then call NetplayStarted
    CopyCode,         // put HostCode() on the clipboard
    PasteCode,        // read the clipboard, then call PasteText
    ShowGame,         // hide the launcher until the game ends
    StopGame,         // close the game (the player stopped hosting / joining)
    RunDoctor,        // run the PC checks, then call DoctorDone
    LinkAnyway,       // FirewallBlocked dialog: start the linked match anyway
    LinkBack,         // FirewallBlocked dialog: don't start it (back to the launcher)
    AllowFirewall,    // add the Windows Firewall rule (one UAC prompt), then call FirewallDone
    LinkCheck,        // a lobby match waits: continue it through the fallback firewall checks (firewall_prime.h)
    LobbyStart,       // "Online lobby": save the settings (online may just have been turned on), then start the game
                      // into the in-game lobby (as --lobby does, without any test autopilot)
    ShowBundle,       // BundleDone dialog: open the folder of BundlePath() with the zip selected
};

enum class Page : std::uint8_t { Welcome, Main, Settings, Host, Join, Hosting, Joining, Doctor };

enum class RowId : std::uint8_t {
    Play,
    Online,
    Enhanced,
    GameFolder,
    OpenSettings,
    Bundle,
    Quit,
    ChooseFolder,
    RecordPerf,
    Display,    // Windowed / Full screen / Borderless full screen
    Resolution, // the game's window size, or its full screen resolution
    RebuildArt,
    Back,
    HostMatch,
    JoinMatch,
    HostAddress,
    HostPort,
    StartHosting,
    JoinCode,
    PasteCode,
    Connect,
    CopyCode,
    ShowGame,
    StopGame,
    CheckPc,
    CheckGame,
    CheckVulkan,
    CheckUdp,
    CheckAgain,
    LinkPath, // Hosting / Joining with the connection ladder: how the PCs are connected
    OnlineLobby, // Main: start the game into the in-game lobby (rooms, join by code, room list, quick match)
};

enum class DialogKind : std::uint8_t {
    None,
    ConfirmOnline,
    FolderProblems,
    Note,       // warnings after a good folder check, or a plain message
    Crashed,
    BundleDone,
    BundleFailed,
    ConfirmThisPc, // hosting on 127.0.0.1: only this PC can join
    NetplayEnded,  // the online match ended or could not start: the reason
    FirewallBlocked, // a lobby match is about to start and a firewall rule blocks the game
    ConfirmFirewall, // "Allow J-Stars through Windows Firewall?" (once, before the first Host / Join)
};

/// One line of the PC check ("" text = not checked yet).
struct DoctorLine {
    bool ok = false;
    std::string text;
};
struct DoctorReport {
    DoctorLine game, vulkan, udp;
};

/// Checks a typed join code: "" when it is good (*pretty = the code as it is shown), else the
/// reason in plain words. The app passes JoinCheck (join_check.h, Net::DecodeJoinCode).
using CodeCheck = std::string (*)(const std::string& typed, std::string* pretty);

struct RowView {
    RowId id{};
    std::string label, value, desc;
    bool focused = false;
    bool enabled = true;
    bool toggle = false; // Left / Right change it
};

struct ButtonView {
    std::string label;
    bool focused = false;
};

struct GuideView {
    std::vector<std::string> icons; // the game's pad icon sprites
    std::string label;
};

struct View {
    Page page = Page::Welcome;
    std::string key; // changes when the page changes
    std::string title, status, body;
    std::vector<RowView> rows;
    DialogKind dialog = DialogKind::None;
    std::string dialog_title;
    std::vector<std::string> dialog_text;
    std::vector<ButtonView> buttons;
    std::string busy; // "" = not busy
    std::string help;
    bool notice = false;
    std::vector<GuideView> guide;
    bool typing = false; // the focused row takes typed text (the app starts text input)
};

struct ModelConfig {
    bool online_available = true; // false in setup-check builds (tb0)
    Display::Config display; // the emulator's window settings as they are now
    Display::Size screen;    // this PC's screen size (0 x 0 = unknown)
    std::string build_label;        // e.g. "tb1-1a2b3c4"
    CodeCheck check_code = nullptr; // null: any non-empty code is taken
    // The connection ladder (net/traversal): the game finds the path itself, so the Host page has no address row and
    // the Hosting / Joining pages show "Connecting..." / "Connected" from the game's status file.
    bool ladder = false;
};

class Model {
public:
    Model(const Settings& settings, const ModelConfig& config);

    /// Keyboard and pad.
    Action Feed(Input in);
    /// Mouse over a row (index into View().rows) or a dialog button: focus only.
    void Point(int row);
    void PointButton(int button);
    /// Mouse click on a row or a dialog button: focus and confirm.
    Action Click(int row);
    Action ClickButton(int button);

    /// A long job is running (folder check, bundle): inputs wait. "" clears it.
    void SetBusy(std::string text);
    bool Busy() const {
        return !busy_.empty();
    }
    /// The folder check finished. Returns SaveSettings when the folder was taken.
    Action FolderChecked(const std::string& dir_utf8, const GameCheck& check);
    /// The player closed the folder picker without choosing.
    void FolderCancelled();
    /// The game exited; `crashed` offers a support bundle. `cause`: plain words for the likely cause
    /// (Session::CrashCause), shown above the offer, or "".
    void GameEnded(bool crashed, const std::string& exit_hex, const std::string& cause = {});
    /// The bundle tool finished: path of the zip, or "" and a reason.
    void BundleMade(const std::string& path, const std::string& error);
    /// The last bundle made ("" before any).
    const std::string& BundlePath() const {
        return bundle_path_;
    }
    /// The screen size, known once the window system is up (0 x 0 = unknown: every size is offered).
    void SetScreen(Display::Size screen) {
        c_.screen = screen;
    }
    /// The display settings as the player left them (Action::SaveDisplay writes them).
    const Display::Config& GetDisplay() const {
        return display_;
    }
    /// The menu art folder was built (kept in launcher.json for the console launcher).
    void SetArtBuilt(bool built) {
        s_.art_built = built;
    }
    /// A one-line notice in the help band until the next input.
    void Notice(std::string text);

    // ---- online 1v1 ----
    /// The Host page wants this PC's addresses (call SetAddresses).
    bool WantsAddresses() const {
        return wants_addresses_;
    }
    /// The candidates, best first (Session::RankAddresses). The first is chosen.
    void SetAddresses(std::vector<Session::AddressChoice> choices);
    /// The focused row takes text: typed characters go to TypeText, Backspace to Erase.
    bool Typing() const;
    void TypeText(const std::string& text);
    void Erase();
    /// Clipboard text for the focused text row (the join code, or the typed host address).
    void PasteText(const std::string& text);
    /// The address the host puts in the join code ("" = none chosen, or typed wrong).
    std::string HostIp() const;
    /// The joiner's code as typed (the game reads it the same forgiving way).
    const std::string& JoinCode() const {
        return code_typed_;
    }
    /// The game started (Hosting / Joining page), or could not start (`ok` false: stay).
    void NetplayStarted(bool ok);
    /// The host's join code, read from the file the game writes.
    void SetHostCode(std::string code);
    const std::string& HostCode() const {
        return host_code_;
    }
    /// What the game's log says so far.
    void SetLink(const Session::NetplayLog& log);
    /// The Host / Join pages (join-by-code). No row opens them (owner 2026-12-04: online lives only in the game, the
    /// launcher has no online row); tests and command-line paths only. Asks to turn online on first, as before.
    Action OpenHostJoin(Page target) {
        return target == Page::Host || target == Page::Join ? OpenOnline(target) : Action::None;
    }
    /// The online session's game closed: back to Main; `text` (if any) in a dialog.
    void NetplayEnded(const std::string& text, bool stopped_by_player);
    /// The game's connection status file (traversal/status.h) and the seconds since the game started.
    void SetNetStatus(const Net::Traversal::NetStatus& st, int seconds);
    /// Whether Windows Firewall would block the game's incoming online traffic (the app checks for its rule).
    void SetFirewallNeeded(bool needed) {
        firewall_needed_ = needed;
    }
    /// The firewall rule was added (ok) or not (the player said no at the Windows prompt): carries on with the
    /// Host / Join start that asked.
    Action FirewallDone(bool ok);
    /// The PC checks finished.
    void DoctorDone(const DoctorReport& r);
    /// The one firewall question is still due (no rule, not asked yet).
    bool FirewallAskDue() const {
        return firewall_needed_ && !firewall_asked_;
    }
    /// Asks the firewall question before `next` (a lobby match: Action::LinkCheck), or returns `next` when not due.
    Action AskFirewallBefore(Action next) {
        return StartOnline(next);
    }
    /// A lobby match is about to start but Windows Firewall blocks the game: one message, Try anyway / Back.
    void FirewallBlocked();

    const Settings& GetSettings() const {
        return s_;
    }
    Page GetPage() const {
        return page_;
    }
    DialogKind GetDialog() const {
        return dialog_;
    }
    View BuildView() const;

private:
    std::vector<RowId> Rows() const;
    void Open(Page p);
    void OpenDialog(DialogKind k, std::string title, std::vector<std::string> text,
                    std::vector<std::string> buttons, int focus = 0);
    void Move(int dir);
    Action Activate(RowId id, int dir); // dir: 0 = confirm, -1 / +1 = left / right
    Action DialogPick(int button);
    bool Enabled(RowId id) const;
    RowId FocusedRow() const;
    Action OpenOnline(Page target); // Host / Join: asks to turn online on first
    Action OpenOnlinePage(Page target);
    Action StartOnline(Action start); // asks about the firewall first (once)
    bool Connected() const;
    bool LobbyServerSet() const;
    void FocusRow(RowId id);
    std::string CodeProblem(std::string* pretty = nullptr) const;
    bool TypedAddress() const;
    void BuildOnlineRow(RowView& r) const;

    Settings s_;
    ModelConfig c_;
    Page page_ = Page::Welcome;
    int focus_ = 0;
    int main_focus_ = 0; // where Main's focus was before another page
    Display::Config display_;
    std::string busy_;
    std::string notice_;
    std::string bundle_path_;
    DialogKind dialog_ = DialogKind::None;
    std::string dialog_title_;
    std::vector<std::string> dialog_text_;
    std::vector<std::string> dialog_buttons_;
    int dialog_focus_ = 0;
    // online 1v1
    Page online_target_ = Page::Main; // Host or Join after "Turn online on?"
    bool lobby_after_online_ = false; // "Online lobby" asked to turn online on first
    bool wants_addresses_ = false;
    std::vector<Session::AddressChoice> addresses_;
    int address_ = 0; // index into addresses_; addresses_.size() = the typed one
    std::string typed_ip_;
    std::string code_typed_;
    std::string host_code_;
    Session::NetplayLog link_;
    Net::Traversal::NetStatus net_;
    int net_seconds_ = 0;
    bool firewall_needed_ = false;
    bool firewall_asked_ = false;
    Action pending_start_ = Action::None;
    DoctorReport doctor_;
    bool doctor_running_ = false;
};

/// The launcher's opening swallows the press that ends it: while `intro_playing`, only `skip()` runs and the
/// model never sees the press (nullopt), so mashing Cross through the opening cannot also start the game.
/// Otherwise the model's action for the press.
template <class Skip>
std::optional<Action> FeedPastIntro(Model& m, Input in, bool intro_playing, Skip&& skip) {
    if (intro_playing) {
        skip();
        return std::nullopt;
    }
    return m.Feed(in);
}

} // namespace JStars::Launcher
