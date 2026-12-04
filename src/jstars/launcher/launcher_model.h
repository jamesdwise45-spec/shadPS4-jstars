// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "jstars/launcher/game_check.h"
#include "jstars/launcher/launcher_settings.h"

// The launcher's pages as a pure state machine: inputs in, a View and Actions out. The app
// (launcher_app.cpp) paints the View in the game's art (or plainly before the art exists), turns
// keyboard, mouse and pad into Inputs, and carries out the Actions. Host tests drive it directly.
//
// Pages: Welcome (first run: choose the game folder), Main (Play, Online, Enhanced mode, Game
// folder, Settings, Make a support bundle, Quit), Settings (frame timing, full screen, rebuild the
// menu art, Back). Dialogs: turn online on, game folder problems, notes, the game closed
// unexpectedly, bundle saved or failed.
namespace JStars::Launcher {

enum class Input : std::uint8_t { Up, Down, Left, Right, Confirm, Back };

enum class Action : std::uint8_t {
    None,
    Play,             // start the game with Settings()
    PickFolder,       // show the folder picker, then call FolderPicked/FolderChecked
    SaveSettings,     // write Settings() to launcher.json (and online to the emulator config)
    MakeBundle,       // run the support bundle tool, then call BundleMade
    RebuildArt,       // delete the menu art and start again
    ToggleFullscreen, // flip the window's full screen setting, then call SetFullscreen
    Quit,
};

enum class Page : std::uint8_t { Welcome, Main, Settings };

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
    Fullscreen,
    RebuildArt,
    Back,
};

enum class DialogKind : std::uint8_t {
    None,
    ConfirmOnline,
    FolderProblems,
    Note,       // warnings after a good folder check, or a plain message
    Crashed,
    BundleDone,
    BundleFailed,
};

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
};

struct ModelConfig {
    bool online_available = true; // false in setup-check builds (tb0)
    bool fullscreen = false;
    std::string build_label;      // e.g. "tb1-1a2b3c4"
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
    /// The game exited; `crashed` offers a support bundle.
    void GameEnded(bool crashed, const std::string& exit_hex);
    /// The bundle tool finished: path of the zip, or "" and a reason.
    void BundleMade(const std::string& path, const std::string& error);
    void SetFullscreen(bool on) {
        fullscreen_ = on;
    }
    /// The menu art folder was built (kept in launcher.json for the console launcher).
    void SetArtBuilt(bool built) {
        s_.art_built = built;
    }
    /// A one-line notice in the help band until the next input.
    void Notice(std::string text);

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

    Settings s_;
    ModelConfig c_;
    Page page_ = Page::Welcome;
    int focus_ = 0;
    int main_focus_ = 0; // where Main's focus was before Settings
    bool fullscreen_ = false;
    std::string busy_;
    std::string notice_;
    DialogKind dialog_ = DialogKind::None;
    std::string dialog_title_;
    std::vector<std::string> dialog_text_;
    std::vector<std::string> dialog_buttons_;
    int dialog_focus_ = 0;
};

} // namespace JStars::Launcher
