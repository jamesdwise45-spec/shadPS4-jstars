// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>

#include "jstars/launcher/launcher_model.h"

namespace JStars::Launcher {

namespace {

const char* OnOff(bool on) {
    return on ? "On" : "Off";
}

bool IsToggle(RowId id) {
    return id == RowId::Online || id == RowId::Enhanced || id == RowId::RecordPerf ||
           id == RowId::Fullscreen;
}

} // namespace

Model::Model(const Settings& settings, const ModelConfig& config)
    : s_(settings), c_(config), fullscreen_(config.fullscreen) {
    if (!c_.online_available) {
        s_.online = false;
    }
    Open(s_.game_dir.empty() ? Page::Welcome : Page::Main);
}

std::vector<RowId> Model::Rows() const {
    switch (page_) {
    case Page::Welcome:
        return {RowId::ChooseFolder, RowId::Quit};
    case Page::Main:
        return {RowId::Play,         RowId::Online, RowId::Enhanced, RowId::GameFolder,
                RowId::OpenSettings, RowId::Bundle, RowId::Quit};
    case Page::Settings:
        return {RowId::RecordPerf, RowId::Fullscreen, RowId::RebuildArt, RowId::Back};
    }
    return {};
}

bool Model::Enabled(RowId id) const {
    if (id == RowId::Play) {
        return !s_.game_dir.empty();
    }
    return true;
}

void Model::Open(Page p) {
    page_ = p;
    focus_ = 0;
}

void Model::OpenDialog(DialogKind k, std::string title, std::vector<std::string> text,
                       std::vector<std::string> buttons, int focus) {
    dialog_ = k;
    dialog_title_ = std::move(title);
    dialog_text_ = std::move(text);
    dialog_buttons_ = std::move(buttons);
    dialog_focus_ = std::clamp(focus, 0, static_cast<int>(dialog_buttons_.size()) - 1);
}

void Model::Move(int dir) {
    const auto rows = Rows();
    const int n = static_cast<int>(rows.size());
    for (int step = 0; step < n; ++step) {
        focus_ = (focus_ + dir + n) % n;
        if (Enabled(rows[static_cast<size_t>(focus_)])) {
            return;
        }
    }
}

void Model::Notice(std::string text) {
    notice_ = std::move(text);
}

void Model::SetBusy(std::string text) {
    busy_ = std::move(text);
}

Action Model::Activate(RowId id, int dir) {
    switch (id) {
    case RowId::Play:
        return dir == 0 && Enabled(id) ? Action::Play : Action::None;
    case RowId::Online:
        if (!c_.online_available) {
            notice_ = "Online play comes in a later test build.";
            return Action::None;
        }
        if (s_.online) {
            s_.online = false;
            return Action::SaveSettings;
        }
        OpenDialog(DialogKind::ConfirmOnline, "Turn online on?",
                   {"Online lets you play friends over the internet. While it is on, the game "
                    "opens a network port."},
                   {"Turn on", "Cancel"}, 1);
        return Action::None;
    case RowId::Enhanced:
        s_.mode = s_.mode == Mode::Mode::Enhanced ? Mode::Mode::Base : Mode::Mode::Enhanced;
        return Action::SaveSettings;
    case RowId::GameFolder:
    case RowId::ChooseFolder:
        return dir == 0 ? Action::PickFolder : Action::None;
    case RowId::OpenSettings:
        if (dir != 0) {
            return Action::None;
        }
        main_focus_ = focus_;
        Open(Page::Settings);
        return Action::None;
    case RowId::Bundle:
        return dir == 0 ? Action::MakeBundle : Action::None;
    case RowId::Quit:
        return dir == 0 ? Action::Quit : Action::None;
    case RowId::RecordPerf:
        s_.record_perf = !s_.record_perf;
        return Action::SaveSettings;
    case RowId::Fullscreen:
        return Action::ToggleFullscreen;
    case RowId::RebuildArt:
        return dir == 0 ? Action::RebuildArt : Action::None;
    case RowId::Back:
        if (dir != 0) {
            return Action::None;
        }
        Open(Page::Main);
        focus_ = main_focus_;
        return Action::None;
    }
    return Action::None;
}

Action Model::DialogPick(int b) {
    const DialogKind k = dialog_;
    dialog_ = DialogKind::None;
    switch (k) {
    case DialogKind::ConfirmOnline:
        if (b == 0) {
            s_.online = true;
            return Action::SaveSettings;
        }
        return Action::None;
    case DialogKind::FolderProblems:
        return b == 0 ? Action::PickFolder : Action::None;
    case DialogKind::Crashed:
        return b == 0 ? Action::MakeBundle : Action::None;
    default:
        return Action::None;
    }
}

Action Model::Feed(Input in) {
    if (Busy()) {
        return Action::None;
    }
    notice_.clear();
    if (dialog_ != DialogKind::None) {
        const int n = static_cast<int>(dialog_buttons_.size());
        switch (in) {
        case Input::Left:
        case Input::Up:
            dialog_focus_ = std::max(0, dialog_focus_ - 1);
            return Action::None;
        case Input::Right:
        case Input::Down:
            dialog_focus_ = std::min(n - 1, dialog_focus_ + 1);
            return Action::None;
        case Input::Confirm:
            return DialogPick(dialog_focus_);
        case Input::Back:
            return DialogPick(n - 1);
        }
        return Action::None;
    }
    const auto rows = Rows();
    const RowId id = rows[static_cast<size_t>(focus_)];
    switch (in) {
    case Input::Up:
        Move(-1);
        return Action::None;
    case Input::Down:
        Move(+1);
        return Action::None;
    case Input::Left:
    case Input::Right:
        return IsToggle(id) ? Activate(id, in == Input::Left ? -1 : 1) : Action::None;
    case Input::Confirm:
        return Activate(id, 0);
    case Input::Back:
        if (page_ == Page::Settings) {
            Open(Page::Main);
            focus_ = main_focus_;
            return Action::None;
        }
        // Back walks to Quit first, so a stray press never closes the launcher
        if (id == RowId::Quit) {
            return Action::Quit;
        }
        focus_ = static_cast<int>(rows.size()) - 1;
        return Action::None;
    }
    return Action::None;
}

void Model::Point(int row) {
    if (Busy() || dialog_ != DialogKind::None) {
        return;
    }
    const auto rows = Rows();
    if (row >= 0 && row < static_cast<int>(rows.size()) && Enabled(rows[static_cast<size_t>(row)])) {
        focus_ = row;
    }
}

void Model::PointButton(int button) {
    if (Busy() || dialog_ == DialogKind::None) {
        return;
    }
    if (button >= 0 && button < static_cast<int>(dialog_buttons_.size())) {
        dialog_focus_ = button;
    }
}

Action Model::Click(int row) {
    if (Busy() || dialog_ != DialogKind::None) {
        return Action::None;
    }
    const auto rows = Rows();
    if (row < 0 || row >= static_cast<int>(rows.size()) || !Enabled(rows[static_cast<size_t>(row)])) {
        return Action::None;
    }
    notice_.clear();
    focus_ = row;
    return Activate(rows[static_cast<size_t>(row)], 0);
}

Action Model::ClickButton(int button) {
    if (Busy() || dialog_ == DialogKind::None || button < 0 ||
        button >= static_cast<int>(dialog_buttons_.size())) {
        return Action::None;
    }
    dialog_focus_ = button;
    return DialogPick(button);
}

Action Model::FolderChecked(const std::string& dir, const GameCheck& check) {
    busy_.clear();
    if (!check.ok) {
        OpenDialog(DialogKind::FolderProblems, "This folder can't be used", check.problems,
                   {"Choose another", "Back"});
        return Action::None;
    }
    s_.game_dir = dir;
    s_.game = GameStamp{check.title_id, check.app_ver, check.eboot_sha256, check.eboot_known,
                        check.npbind};
    if (page_ == Page::Welcome) {
        Open(Page::Main);
    }
    if (!check.warnings.empty()) {
        OpenDialog(DialogKind::Note, "Game folder OK", check.warnings, {"OK"});
    } else {
        notice_ = "Game folder OK: " + check.title_id + " version " + check.app_ver + ".";
    }
    return Action::SaveSettings;
}

void Model::FolderCancelled() {
    busy_.clear();
    notice_ = "No folder chosen.";
}

void Model::GameEnded(bool crashed, const std::string& exit_hex) {
    if (crashed) {
        OpenDialog(DialogKind::Crashed, "The game closed unexpectedly",
                   {"The game closed unexpectedly (code " + exit_hex + ").",
                    "A support bundle tells the team what happened. Names and addresses inside "
                    "are replaced."},
                   {"Make a support bundle", "Not now"});
    }
}

void Model::BundleMade(const std::string& path, const std::string& error) {
    busy_.clear();
    if (!path.empty()) {
        OpenDialog(DialogKind::BundleDone, "Support bundle saved",
                   {"Send this file to the team:", path}, {"OK"});
    } else {
        OpenDialog(DialogKind::BundleFailed, "Couldn't make the support bundle",
                   {error.empty() ? std::string("The bundle tool did not finish.") : error},
                   {"OK"});
    }
}

View Model::BuildView() const {
    View v;
    v.page = page_;
    v.status = c_.build_label;
    switch (page_) {
    case Page::Welcome:
        v.key = "welcome";
        v.title = "Welcome";
        v.body = "Pick the folder with your own unpacked copy of J-Stars Victory VS+ (CUSA01593, "
                 "version 1.02). It holds eboot.bin, sce_sys and sce_module. Nothing is copied "
                 "from it.";
        break;
    case Page::Main:
        v.key = "main";
        v.title = "J-Stars Victory VS+";
        break;
    case Page::Settings:
        v.key = "settings";
        v.title = "Settings";
        break;
    }
    const bool enhanced = s_.mode == Mode::Mode::Enhanced;
    const auto rows = Rows();
    for (size_t i = 0; i < rows.size(); ++i) {
        RowView r;
        r.id = rows[i];
        r.focused = static_cast<int>(i) == focus_ && dialog_ == DialogKind::None;
        r.enabled = Enabled(r.id);
        r.toggle = IsToggle(r.id);
        switch (r.id) {
        case RowId::Play:
            r.label = "Play";
            r.desc = std::string("Start the game in ") + Mode::Name(s_.mode) + " mode" +
                     (s_.online ? ", online on." : ".");
            break;
        case RowId::Online:
            r.label = "Online";
            r.value = c_.online_available ? OnOff(s_.online) : "Not in this build";
            r.enabled = true;
            r.desc = !c_.online_available ? "Online play comes in a later test build."
                     : s_.online ? "On: host or join a match with a friend from the online menu."
                                 : "Off: the game opens no network ports.";
            break;
        case RowId::Enhanced:
            r.label = "Enhanced mode";
            r.value = OnOff(enhanced);
            r.desc = enhanced ? "On: adds HD textures, the new fighter and the extra online menus. "
                                "Online, both players need the same mode."
                              : "Off: the original game plus online play.";
            break;
        case RowId::GameFolder:
            r.label = "Game folder";
            r.value = s_.game_dir;
            r.desc = "Your own unpacked copy of the game. Nothing is copied from it.";
            break;
        case RowId::OpenSettings:
            r.label = "Settings";
            r.desc = "Frame timing, full screen and the menu art.";
            break;
        case RowId::Bundle:
            r.label = "Make a support bundle";
            r.desc = "Saves a small report to send to the team.";
            break;
        case RowId::Quit:
            r.label = "Quit";
            r.desc = "Close the launcher.";
            break;
        case RowId::ChooseFolder:
            r.label = "Choose the game folder";
            r.desc = "You can also drop the folder onto this window.";
            break;
        case RowId::RecordPerf:
            r.label = "Record frame timing";
            r.value = OnOff(s_.record_perf);
            r.desc = "Keeps one line per frame for bug reports.";
            break;
        case RowId::Fullscreen:
            r.label = "Full screen";
            r.value = OnOff(fullscreen_);
            r.desc = "The game and this screen fill the whole screen.";
            break;
        case RowId::RebuildArt:
            r.label = "Rebuild the menu art";
            r.desc = "Makes the menu art again from your game copy (about a minute).";
            break;
        case RowId::Back:
            r.label = "Back";
            r.desc = "Back to the main page.";
            break;
        }
        if (r.focused) {
            v.help = r.desc;
        }
        v.rows.push_back(std::move(r));
    }
    if (!notice_.empty()) {
        v.help = notice_;
        v.notice = true;
    }
    v.dialog = dialog_;
    if (dialog_ != DialogKind::None) {
        v.dialog_title = dialog_title_;
        v.dialog_text = dialog_text_;
        for (size_t i = 0; i < dialog_buttons_.size(); ++i) {
            v.buttons.push_back(ButtonView{dialog_buttons_[i], static_cast<int>(i) == dialog_focus_});
        }
    }
    v.busy = busy_;
    if (busy_.empty()) {
        bool toggle = false;
        for (const auto& r : v.rows) {
            toggle = toggle || (r.focused && r.toggle);
        }
        if (dialog_ == DialogKind::None && toggle) {
            v.guide.push_back(GuideView{{"pad_left", "pad_right"}, "Change"});
        }
        v.guide.push_back(GuideView{{"pad_cross"}, "Confirm"});
        v.guide.push_back(GuideView{{"pad_circle"}, "Back"});
    }
    return v;
}

} // namespace JStars::Launcher
