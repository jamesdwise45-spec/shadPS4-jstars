// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cctype>

#include "jstars/launcher/launcher_model.h"
#include "jstars/launcher/firewall_prime.h"

namespace JStars::Launcher {

namespace {

const char* OnOff(bool on) {
    return on ? "On" : "Off";
}

bool IsToggle(RowId id) {
    return id == RowId::Online || id == RowId::Enhanced || id == RowId::RecordPerf ||
           id == RowId::Display || id == RowId::Resolution || id == RowId::HostAddress;
}

constexpr size_t kMaxCode = 340; // format 2 with 8 IPv6 addresses: 265 symbols + dashes
constexpr size_t kMaxIp = 15;

std::string PortText() {
    return std::to_string(Session::kNetplayPort);
}

} // namespace

Model::Model(const Settings& settings, const ModelConfig& config)
    : s_(settings), c_(config), display_(config.display) {
    // online is always on in a build that has it (owner 2026-12-04: no switch anywhere; it lives only in the game, and
    // nothing contacts a server until the player opens the in-game lobby); setup-check builds (tb0) have none
    s_.online = c_.online_available;
    Open(s_.game_dir.empty() ? Page::Welcome : Page::Main);
}

std::vector<RowId> Model::Rows() const {
    switch (page_) {
    case Page::Welcome:
        return {RowId::ChooseFolder, RowId::Quit};
    case Page::Main:
        // owner 2026-12-04: online lives only in the game (the hub: hold the touchpad or press F2; turn online on and
        // off there). No online row here; the Host / Join pages stay for tests and command-line paths (OpenHostJoin).
        return {RowId::Play, RowId::Enhanced, RowId::GameFolder, RowId::OpenSettings, RowId::Bundle, RowId::Quit};
    case Page::Settings:
        return {RowId::RecordPerf, RowId::Display, RowId::Resolution, RowId::RebuildArt, RowId::CheckPc,
                RowId::Back};
    case Page::Host:
        if (c_.ladder) {
            return {RowId::StartHosting, RowId::Back};
        }
        return {RowId::HostAddress, RowId::HostPort, RowId::StartHosting, RowId::Back};
    case Page::Join:
        return {RowId::JoinCode, RowId::PasteCode, RowId::Connect, RowId::Back};
    case Page::Hosting:
        if (c_.ladder) {
            return {RowId::CopyCode, RowId::LinkPath, RowId::ShowGame, RowId::StopGame};
        }
        return {RowId::CopyCode, RowId::ShowGame, RowId::StopGame};
    case Page::Joining:
        if (c_.ladder) {
            return {RowId::LinkPath, RowId::ShowGame, RowId::StopGame};
        }
        return {RowId::ShowGame, RowId::StopGame};
    case Page::Doctor:
        return {RowId::CheckGame, RowId::CheckVulkan, RowId::CheckUdp, RowId::CheckAgain,
                RowId::Back};
    }
    return {};
}

bool Model::Enabled(RowId id) const {
    switch (id) {
    case RowId::Play:
    case RowId::OnlineLobby: // without a lobby server: greyed, but it can be focused to read why
    case RowId::HostMatch:
    case RowId::JoinMatch:
        return !s_.game_dir.empty();
    case RowId::StartHosting:
        return c_.ladder || !HostIp().empty();
    case RowId::Connect:
        return CodeProblem().empty();
    case RowId::CopyCode:
        return !host_code_.empty();
    case RowId::CheckAgain:
        return !doctor_running_;
    default:
        return true;
    }
}

RowId Model::FocusedRow() const {
    const auto rows = Rows();
    if (focus_ < 0 || focus_ >= static_cast<int>(rows.size())) {
        return RowId::Back;
    }
    return rows[static_cast<size_t>(focus_)];
}

void Model::Open(Page p) {
    page_ = p;
    focus_ = 0;
    const auto rows = Rows();
    for (size_t i = 0; i < rows.size(); ++i) {
        if (Enabled(rows[i])) {
            focus_ = static_cast<int>(i);
            break;
        }
    }
}

void Model::FocusRow(RowId id) {
    const auto rows = Rows();
    for (size_t i = 0; i < rows.size(); ++i) {
        if (rows[i] == id) {
            focus_ = static_cast<int>(i);
            return;
        }
    }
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

// ---- online 1v1 ---------------------------------------------------------------------------------

Action Model::OpenOnline(Page target) {
    if (!c_.online_available) {
        notice_ = "Online play comes in a later test build.";
        return Action::None;
    }
    if (!s_.online) {
        online_target_ = target;
        OpenDialog(DialogKind::ConfirmOnline, "Turn online on?",
                   {"Hosting and joining a match use online play. While it is on, the game "
                    "opens a network port."},
                   {"Turn on", "Cancel"}, 1);
        return Action::None;
    }
    return OpenOnlinePage(target);
}

Action Model::OpenOnlinePage(Page target) {
    if (page_ == Page::Main) {
        main_focus_ = focus_;
    }
    if (target == Page::Host && !c_.ladder) {
        wants_addresses_ = true;
    }
    Open(target);
    return Action::None;
}

bool Model::TypedAddress() const {
    return address_ >= static_cast<int>(addresses_.size());
}

std::string Model::HostIp() const {
    if (!TypedAddress()) {
        return addresses_[static_cast<size_t>(address_)].ip;
    }
    return Session::IsIpv4(typed_ip_) ? typed_ip_ : std::string();
}

void Model::SetAddresses(std::vector<Session::AddressChoice> choices) {
    addresses_ = std::move(choices);
    wants_addresses_ = false;
    address_ = 0;
    // never start on this PC's own address: with nothing else, the player types one
    if (!addresses_.empty() && addresses_[0].kind == Session::AddressKind::ThisPc) {
        address_ = static_cast<int>(addresses_.size());
    }
}

std::string Model::CodeProblem(std::string* pretty) const {
    if (code_typed_.empty()) {
        return "Type or paste the host's join code.";
    }
    if (c_.check_code == nullptr) {
        if (pretty != nullptr) {
            *pretty = code_typed_;
        }
        return {};
    }
    return c_.check_code(code_typed_, pretty);
}

bool Model::Typing() const {
    if (dialog_ != DialogKind::None || Busy()) {
        return false;
    }
    const RowId id = FocusedRow();
    return (page_ == Page::Join && id == RowId::JoinCode) ||
           (page_ == Page::Host && id == RowId::HostAddress && TypedAddress());
}

void Model::TypeText(const std::string& text) {
    if (!Typing()) {
        return;
    }
    notice_.clear();
    for (char c : text) {
        if (page_ == Page::Join) {
            if (std::isalnum(static_cast<unsigned char>(c)) || c == '-') {
                if (code_typed_.size() < kMaxCode) {
                    code_typed_.push_back(
                        static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
                }
            }
        } else if ((c >= '0' && c <= '9') || c == '.') {
            if (typed_ip_.size() < kMaxIp) {
                typed_ip_.push_back(c);
            }
        }
    }
}

void Model::Erase() {
    if (!Typing()) {
        return;
    }
    notice_.clear();
    std::string& s = page_ == Page::Join ? code_typed_ : typed_ip_;
    if (!s.empty()) {
        s.pop_back();
    }
}

void Model::PasteText(const std::string& text) {
    if (page_ == Page::Join) {
        code_typed_.clear();
        FocusRow(RowId::JoinCode);
    } else if (page_ == Page::Host && Typing()) {
        typed_ip_.clear();
    } else {
        return;
    }
    TypeText(text);
    if (page_ == Page::Join) {
        std::string pretty;
        const std::string problem = CodeProblem(&pretty);
        notice_ = problem.empty() ? "Code pasted. It looks right: choose Connect." : problem;
        if (problem.empty()) {
            FocusRow(RowId::Connect);
        }
    }
}

void Model::NetplayStarted(bool ok) {
    if (!ok) {
        return;
    }
    host_code_.clear();
    link_ = {};
    net_ = {};
    net_seconds_ = 0;
    Open(page_ == Page::Host ? Page::Hosting : Page::Joining);
}

Action Model::StartOnline(Action start) {
    if (firewall_needed_ && !firewall_asked_) {
        firewall_asked_ = true;
        pending_start_ = start;
        OpenDialog(DialogKind::ConfirmFirewall, "Allow J-Stars through Windows Firewall?",
                   {"So your friend's game can reach yours, Windows Firewall needs to let J-Stars receive "
                    "online match traffic. Windows asks you to confirm once. Nothing else on this PC changes."},
                   {"Allow", "Not now"}, 0);
        return Action::None;
    }
    return start;
}

Action Model::FirewallDone(bool ok) {
    if (ok) {
        firewall_needed_ = false;
    } else {
        notice_ = "Windows Firewall was not changed. Connecting may still work; if it does not, try Allow next time.";
        firewall_asked_ = false; // ask again next time
    }
    const Action a = pending_start_;
    pending_start_ = Action::None;
    return a;
}

void Model::SetNetStatus(const Net::Traversal::NetStatus& st, int seconds) {
    net_ = st;
    net_seconds_ = seconds;
}

bool Model::LobbyServerSet() const {
    return !EffectiveSignalUrl(s_).empty();
}

bool Model::Connected() const {
    return link_.linked || net_.state == "connected";
}

void Model::SetHostCode(std::string code) {
    const bool first = host_code_.empty() && !code.empty();
    host_code_ = std::move(code);
    if (first && page_ == Page::Hosting) {
        FocusRow(RowId::CopyCode);
    }
}

void Model::SetLink(const Session::NetplayLog& log) {
    link_ = log;
}

void Model::NetplayEnded(const std::string& text, bool stopped_by_player) {
    const bool hosting = page_ == Page::Hosting;
    const bool linked = link_.linked;
    if (page_ == Page::Hosting || page_ == Page::Joining) {
        Open(Page::Main);
        focus_ = main_focus_;
    }
    host_code_.clear();
    link_ = {};
    const Net::Traversal::NetStatus net = net_;
    net_ = {};
    if (stopped_by_player) {
        notice_ = hosting ? "Hosting stopped." : "Joining cancelled.";
        return;
    }
    const std::string why = !text.empty() ? text : net.state == "failed" ? net.reason : std::string();
    if (!why.empty()) {
        OpenDialog(DialogKind::NetplayEnded,
                   linked ? "The online match ended" : "The match could not start", {why}, {"OK"});
    }
}

void Model::DoctorDone(const DoctorReport& r) {
    doctor_ = r;
    doctor_running_ = false;
}

// ---- input ----------------------------------------------------------------------------------------

Action Model::Activate(RowId id, int dir) {
    switch (id) {
    case RowId::Play:
        return dir == 0 && Enabled(id) ? Action::Play : Action::None;
    case RowId::OnlineLobby:
        if (dir != 0 || !Enabled(id)) {
            return Action::None;
        }
        if (!c_.online_available) {
            notice_ = "Online play comes in a later test build.";
            return Action::None;
        }
        if (!LobbyServerSet()) {
            notice_ = "No lobby server is set in this build.";
            return Action::None;
        }
        if (!s_.online) {
            online_target_ = Page::Main;
            lobby_after_online_ = true;
            OpenDialog(DialogKind::ConfirmOnline, "Turn online on?",
                       {"The online lobby uses online play. While it is on, the game opens a network port."},
                       {"Turn on", "Cancel"}, 1);
            return Action::None;
        }
        return StartOnline(Action::LobbyStart);
    case RowId::HostMatch:
        return dir == 0 && Enabled(id) ? OpenOnline(Page::Host) : Action::None;
    case RowId::JoinMatch:
        return dir == 0 && Enabled(id) ? OpenOnline(Page::Join) : Action::None;
    case RowId::Online:
        if (!c_.online_available) {
            notice_ = "Online play comes in a later test build.";
            return Action::None;
        }
        if (s_.online) {
            s_.online = false;
            return Action::SaveSettings;
        }
        online_target_ = Page::Main;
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
    case RowId::Display:
        Display::SetMode(display_, Display::NextMode(Display::ModeOf(display_), dir));
        return Action::SaveDisplay;
    case RowId::Resolution: {
        if (Display::ModeOf(display_) == Display::Mode::Borderless) {
            return Action::None; // the screen's own size
        }
        const Display::Size now{display_.width, display_.height};
        const Display::Size next = Display::NextSize(c_.screen, now, dir);
        if (next == now) {
            return Action::None;
        }
        display_.width = next.w;
        display_.height = next.h;
        return Action::SaveDisplay;
    }
    case RowId::RebuildArt:
        return dir == 0 ? Action::RebuildArt : Action::None;
    case RowId::Back:
        if (dir != 0) {
            return Action::None;
        }
        if (page_ == Page::Doctor) {
            Open(Page::Settings);
            FocusRow(RowId::CheckPc);
        } else {
            Open(Page::Main);
            focus_ = main_focus_;
        }
        return Action::None;
    case RowId::HostAddress: {
        if (dir == 0 && TypedAddress()) {
            return Action::None; // typing
        }
        const int n = static_cast<int>(addresses_.size()) + 1; // + the typed one
        address_ = (address_ + (dir == 0 ? 1 : dir) + n) % n;
        return Action::None;
    }
    case RowId::HostPort:
        return Action::None;
    case RowId::StartHosting: {
        if (dir != 0) {
            return Action::None;
        }
        if (c_.ladder) {
            return StartOnline(Action::HostStart);
        }
        const std::string ip = HostIp();
        if (ip.empty()) {
            notice_ = "Choose or type the address your friend can reach first.";
            return Action::None;
        }
        if (ip.rfind("127.", 0) == 0) {
            OpenDialog(DialogKind::ConfirmThisPc, "Only this PC can join",
                       {"This address works only for a second copy of the game on this PC. To play "
                        "a friend, choose your Tailscale, ZeroTier or home network address, or type "
                        "your internet address."},
                       {"Host anyway", "Back"}, 1);
            return Action::None;
        }
        return Action::HostStart;
    }
    case RowId::JoinCode:
    case RowId::Connect: {
        if (dir != 0) {
            return Action::None;
        }
        const std::string problem = CodeProblem();
        if (!problem.empty()) {
            notice_ = problem;
            return Action::None;
        }
        return c_.ladder ? StartOnline(Action::JoinStart) : Action::JoinStart;
    }
    case RowId::PasteCode:
        return dir == 0 ? Action::PasteCode : Action::None;
    case RowId::CopyCode:
        if (dir != 0 || host_code_.empty()) {
            return Action::None;
        }
        notice_ = "Join code copied. Paste it into a chat with your friend.";
        return Action::CopyCode;
    case RowId::ShowGame:
        return dir == 0 ? Action::ShowGame : Action::None;
    case RowId::StopGame:
        return dir == 0 ? Action::StopGame : Action::None;
    case RowId::LinkPath:
        return Action::None;
    case RowId::CheckPc:
    case RowId::CheckAgain:
        if (dir != 0 || doctor_running_) {
            return Action::None;
        }
        if (page_ != Page::Doctor) {
            Open(Page::Doctor);
        }
        doctor_ = {};
        doctor_running_ = true;
        FocusRow(RowId::Back);
        return Action::RunDoctor;
    case RowId::CheckGame:
    case RowId::CheckVulkan:
    case RowId::CheckUdp:
        return Action::None;
    }
    return Action::None;
}

void Model::FirewallBlocked() {
    busy_.clear();
    OpenDialog(DialogKind::FirewallBlocked, Firewall::BlockedTitle(), {Firewall::BlockedText()},
               {"Try anyway", "Back"}, 0); // always allow (owner 2026-12-04): Try anyway is the default
}

Action Model::DialogPick(int b) {
    const DialogKind k = dialog_;
    dialog_ = DialogKind::None;
    switch (k) {
    case DialogKind::ConfirmOnline: {
        const Page target = online_target_;
        online_target_ = Page::Main;
        const bool lobby = lobby_after_online_;
        lobby_after_online_ = false;
        if (b == 0) {
            s_.online = true;
            if (lobby) {
                return StartOnline(Action::LobbyStart); // LobbyStart saves the settings first
            }
            if (target == Page::Host || target == Page::Join) {
                OpenOnlinePage(target);
            }
            return Action::SaveSettings;
        }
        return Action::None;
    }
    case DialogKind::FolderProblems:
        return b == 0 ? Action::PickFolder : Action::None;
    case DialogKind::Crashed:
        return b == 0 ? Action::MakeBundle : Action::None;
    case DialogKind::BundleDone:
        return b == 0 && !bundle_path_.empty() ? Action::ShowBundle : Action::None;
    case DialogKind::ConfirmThisPc:
        return b == 0 ? Action::HostStart : Action::None;
    case DialogKind::FirewallBlocked:
        return b == 0 ? Action::LinkAnyway : Action::LinkBack;
    case DialogKind::ConfirmFirewall: {
        if (b == 0) {
            return Action::AllowFirewall; // FirewallDone carries on with pending_start_
        }
        const Action a = pending_start_;
        pending_start_ = Action::None;
        return a;
    }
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
        switch (page_) {
        case Page::Settings:
        case Page::Host:
        case Page::Join:
            Open(Page::Main);
            focus_ = main_focus_;
            return Action::None;
        case Page::Doctor:
            Open(Page::Settings);
            FocusRow(RowId::CheckPc);
            return Action::None;
        case Page::Hosting:
        case Page::Joining:
            // the game is running: Back only walks to Stop, a stray press never closes it
            FocusRow(RowId::StopGame);
            return Action::None;
        case Page::Welcome:
        case Page::Main:
            break;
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
    // one line in the help band: the warnings (trophies) are harmless and need no dialog
    notice_ = "Game folder OK: " + check.title_id + " version " + check.app_ver +
              (check.update_dir.empty() ? std::string() : " (with the update folder next to it)") + ".";
    for (const auto& w : check.warnings) {
        notice_ += " " + w;
    }
    return Action::SaveSettings;
}

void Model::FolderCancelled() {
    busy_.clear();
    notice_ = "No folder chosen.";
}

void Model::GameEnded(bool crashed, const std::string& exit_hex, const std::string& cause) {
    if (crashed) {
        std::vector<std::string> text{"The game closed unexpectedly (code " + exit_hex + ")."};
        if (!cause.empty()) {
            text.push_back(cause);
        }
        text.push_back("A support bundle tells the team what happened. Names and addresses inside "
                       "are replaced.");
        OpenDialog(DialogKind::Crashed, "The game closed unexpectedly", std::move(text),
                   {"Make a support bundle", "Not now"});
    }
}

void Model::BundleMade(const std::string& path, const std::string& error) {
    busy_.clear();
    bundle_path_ = path;
    if (!path.empty()) {
        OpenDialog(DialogKind::BundleDone, "Support bundle saved",
                   {"Send this file to the team:", path}, {"Show in folder", "OK"});
    } else {
        OpenDialog(DialogKind::BundleFailed, "Couldn't make the support bundle",
                   {error.empty() ? std::string("The bundle tool did not finish.") : error},
                   {"OK"});
    }
}

// ---- the view -------------------------------------------------------------------------------------

void Model::BuildOnlineRow(RowView& r) const {
    const bool typing = r.focused && Typing();
    const std::string caret = typing ? "_" : "";
    const std::string mode = Mode::Name(s_.mode);
    switch (r.id) {
    case RowId::HostAddress:
        r.label = "Your address";
        if (wants_addresses_) {
            r.value = "Looking...";
            r.desc = "Looking for this PC's network addresses.";
        } else if (TypedAddress()) {
            r.value = (typed_ip_.empty() && !typing ? std::string("Type an address") : typed_ip_) +
                      caret;
            r.desc = !typed_ip_.empty() && !Session::IsIpv4(typed_ip_)
                         ? "That is not an address like 203.0.113.25. Check it."
                         : "Type the address your friend can reach, for example your internet "
                           "address after you forwarded the port on your router (a \"what is my "
                           "IP\" web search shows it). Left / Right picks a found address.";
        } else {
            const auto& a = addresses_[static_cast<size_t>(address_)];
            r.value = a.label;
            switch (a.kind) {
            case Session::AddressKind::Tailscale:
            case Session::AddressKind::ZeroTier:
            case Session::AddressKind::Radmin:
                r.desc = std::string("Your ") + Session::AddressKindName(a.kind) +
                         " address. Your friend must be on the same " +
                         Session::AddressKindName(a.kind) + " network. Best choice.";
                break;
            case Session::AddressKind::Lan:
                r.desc = "Your home network address. It works when your friend is on the same "
                         "network (same router). Left / Right picks another.";
                break;
            case Session::AddressKind::Internet:
                r.desc = "An internet address of this PC. Your friend can reach it if UDP port " +
                         PortText() + " is open.";
                break;
            case Session::AddressKind::ThisPc:
                r.desc = "Only a second copy of the game on this PC can join (for testing).";
                break;
            case Session::AddressKind::Typed:
                break;
            }
        }
        break;
    case RowId::HostPort:
        r.label = "Port";
        r.value = PortText() + " (UDP)";
        r.desc = "Over the internet without Tailscale or ZeroTier, forward UDP port " + PortText() +
                 " on your router to this PC. Only the host needs to. If Windows Firewall asks "
                 "about shadps4.exe, choose Allow.";
        break;
    case RowId::StartHosting:
        r.label = "Start hosting";
        r.desc = "Starts the game and shows your join code. Both players need the same mode (you "
                 "are in " + mode + " mode).";
        break;
    case RowId::JoinCode: {
        r.label = "Join code";
        r.value = (code_typed_.empty() && !typing ? std::string("Type or paste it") : code_typed_) +
                  caret;
        const std::string problem = CodeProblem();
        r.desc = code_typed_.empty() ? "Type the code your friend sent you, or paste it (Ctrl+V)."
                 : problem.empty()   ? "The code looks right. Choose Connect."
                                     : problem;
        break;
    }
    case RowId::PasteCode:
        r.label = "Paste the code";
        r.desc = "Pastes the code you copied from the chat.";
        break;
    case RowId::Connect:
        r.label = "Connect";
        r.desc = r.enabled ? "Starts the game and connects to the host. Both players need the "
                             "same mode (you are in " + mode + " mode)."
                           : CodeProblem();
        break;
    case RowId::CopyCode:
        r.label = "Copy the join code";
        r.value = host_code_.empty() ? std::string("Waiting for the game") : host_code_;
        r.desc = host_code_.empty() ? "The code appears when the game has started."
                                    : "Copies the code. Paste it into a chat with your friend.";
        break;
    case RowId::ShowGame:
        r.label = "Go to the game";
        r.desc = "Hides this window. It comes back when the game closes.";
        break;
    case RowId::StopGame:
        r.label = page_ == Page::Hosting ? "Stop hosting" : "Cancel";
        r.desc = "Closes the game.";
        break;
    case RowId::LinkPath:
        r.label = "Connection";
        if (Connected() && !net_.path.empty()) {
            std::string w = Net::Traversal::PathWords(net_.path);
            w[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(w[0])));
            r.value = w + (net_.rtt_ms >= 0 ? ", " + std::to_string(net_.rtt_ms) + " ms" : std::string());
        } else if (net_.state == "failed") {
            r.value = "Not connected";
        } else {
            r.value = Connected() ? "Connected" : "Connecting...";
        }
        r.desc = net_.state == "failed" && !net_.reason.empty() ? net_.reason
                 : !net_.detail.empty()                         ? "Paths: " + net_.detail
                                                                : "The game tries every way to reach the other PC at once.";
        break;
    case RowId::CheckGame:
    case RowId::CheckVulkan:
    case RowId::CheckUdp: {
        const DoctorLine& d = r.id == RowId::CheckGame     ? doctor_.game
                              : r.id == RowId::CheckVulkan ? doctor_.vulkan
                                                           : doctor_.udp;
        r.label = r.id == RowId::CheckGame     ? "Game files"
                  : r.id == RowId::CheckVulkan ? "Graphics (Vulkan)"
                                               : "Network port";
        r.value = d.text.empty() ? (doctor_running_ ? "Checking..." : "") : (d.ok ? "OK" : "Problem");
        r.desc = d.text.empty() ? "Checking..." : d.text;
        break;
    }
    case RowId::CheckAgain:
        r.label = "Check again";
        r.desc = "Runs the checks again.";
        break;
    default:
        break;
    }
}

View Model::BuildView() const {
    View v;
    v.page = page_;
    v.status = c_.build_label;
    const std::string mode = Mode::Name(s_.mode);
    const std::string problem = Session::NetplayEndText(link_, mode);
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
    case Page::Host:
        v.key = "host";
        v.title = "Host a match";
        if (c_.ladder) {
            v.body = "Starts the game and makes a join code for your friend. The game finds the way to connect "
                     "by itself: the same home network, a VPN app, IPv6, a router port it opens automatically" +
                     std::string(s_.signal_url.empty() ? "." : ", or a direct route through both routers.");
            break;
        }
        v.body = "Your friend connects to this PC. Choose the address they can reach: your "
                 "Tailscale or ZeroTier address if you both use one, your home network address on "
                 "the same router, or your internet address after a port forward.";
        break;
    case Page::Join:
        v.key = "join";
        v.title = "Join a match";
        v.body = "Type or paste the join code your friend sent you. The code holds the host's "
                 "address and port, so nothing else is needed. Wait until the host's launcher "
                 "shows the code before you connect.";
        break;
    case Page::Hosting:
        if (c_.ladder) {
            v.key = "hosting";
            v.title = Connected() ? "Connected" : "Connecting...";
            if (!problem.empty()) {
                v.body = problem;
            } else if (net_.state == "failed") {
                v.body = net_.reason;
            } else if (Connected()) {
                v.body = "Your friend is connected. Go to the game.";
            } else if (host_code_.empty()) {
                v.body = "Starting the game. Your join code appears here in a few seconds.";
            } else if (net_.peer_seen) {
                v.body = "Your join code: " + host_code_ + " . Your friend's game is answering; connecting now.";
            } else {
                v.body = "Your join code: " + host_code_ + " . Send it to your friend (copy it into a chat). "
                         "It holds this PC's network addresses, so only send it to the friend you play with. "
                         "Leave the game running: the match starts when your friend connects.";
                if (net_seconds_ >= 90) {
                    v.body += s_.signal_url.empty()
                                  ? " Still waiting? If your friend is not on your home network, both of you can "
                                    "install the same VPN app (Tailscale, ZeroTier or Radmin VPN) and host again."
                                  : " Still waiting? Check that your friend pasted the newest code.";
                }
            }
            break;
        }
        v.key = "hosting";
        v.title = link_.linked ? "Opponent connected" : "Waiting for opponent";
        if (!problem.empty()) {
            v.body = problem;
        } else if (link_.linked) {
            v.body = "Your friend is connected and the match is running. Go to the game.";
        } else if (host_code_.empty()) {
            v.body = "Starting the game. Your join code appears here in a few seconds.";
        } else {
            v.body = "Your join code: " + host_code_ + " . Send it to your friend (copy it into a "
                     "chat). It holds your address and port (UDP " + PortText() + "), so only "
                     "send it to the friend you play with. Leave the game running: the match "
                     "starts when your friend connects. If your friend cannot connect, check "
                     "the port forward (or the VPN) and that Windows Firewall allows shadps4.exe.";
        }
        break;
    case Page::Joining:
        if (c_.ladder) {
            v.key = "joining";
            v.title = Connected() ? "Connected" : "Connecting...";
            if (!problem.empty()) {
                v.body = problem;
            } else if (net_.state == "failed") {
                v.body = net_.reason;
            } else if (Connected()) {
                v.body = "Connected to the host. Go to the game.";
            } else {
                v.body = "Connecting to the host. The game tries every way to reach it at once; this takes up to "
                         "20 seconds.";
            }
            break;
        }
        v.key = "joining";
        v.title = link_.linked ? "Connected" : "Connecting";
        if (!problem.empty()) {
            v.body = problem;
        } else if (link_.linked) {
            v.body = "Connected to the host. The match is running. Go to the game.";
        } else {
            v.body = "Connecting to the host. The game starts, then waits up to 15 seconds for the "
                     "host's game to answer.";
        }
        break;
    case Page::Doctor:
        v.key = "doctor";
        v.title = "Check this PC";
        v.body = doctor_running_ ? "Checking this PC..."
                                 : "Checks your game files, the graphics driver and the game's "
                                   "network port. Nothing is sent anywhere.";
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
            r.desc = std::string("Start the game in ") + Mode::Name(s_.mode) + " mode.";
            break;
        case RowId::OnlineLobby:
            r.label = "Online lobby";
            if (!LobbyServerSet()) {
                r.enabled = false; // greyed; still focusable so the reason shows
                r.desc = "No lobby server is set in this build.";
            } else {
                r.desc = "Find a match: create a room, join by code, room list, quick match.";
            }
            break;
        case RowId::HostMatch:
            r.label = "Host a match";
            r.desc = "Play a friend online: you host, your friend joins with your code.";
            break;
        case RowId::JoinMatch:
            r.label = "Join a match";
            r.desc = "Join a friend's match with the join code they sent you.";
            break;
        case RowId::Online:
            r.label = "Online";
            r.value = c_.online_available ? OnOff(s_.online) : "Not in this build";
            r.enabled = true;
            r.desc = !c_.online_available ? "Online play comes in a later test build."
                     : s_.online ? "On: play online from the Online lobby."
                                 : "Off: the game opens no network ports. Online lobby turns it on.";
            break;
        case RowId::Enhanced:
            r.label = "Mode";
            r.value = enhanced ? "Enhanced" : "Base";
            // owner 2026-12-04: say that both players need the same mode
            r.desc = "Base is the original game. Enhanced adds every improvement. Both players need the same mode "
                     "to play each other.";
            break;
        case RowId::GameFolder:
            r.label = "Game folder";
            r.value = s_.game_dir;
            r.desc = "Your own unpacked copy of the game. Nothing is copied from it.";
            break;
        case RowId::OpenSettings:
            r.label = "Settings";
            r.desc = "Frame timing, display, resolution, the menu art and a check of this PC.";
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
        case RowId::Display:
            r.label = "Display";
            r.value = Display::ModeName(Display::ModeOf(display_));
            r.desc = "Windowed, full screen, or borderless full screen (fills the screen, quick to switch apps).";
            break;
        case RowId::Resolution: {
            const Display::Mode dm = Display::ModeOf(display_);
            r.label = "Resolution";
            r.value = Display::SizeText(Display::ShownSize(display_, c_.screen), c_.screen);
            if (dm == Display::Mode::Borderless) {
                r.enabled = false; // greyed; still focusable so the reason shows
                r.toggle = false;
                r.desc = "Borderless full screen always uses your screen's size.";
            } else {
                r.desc = dm == Display::Mode::Fullscreen ? "The screen resolution while the game runs."
                                                         : "The size of the game window.";
            }
            break;
        }
        case RowId::RebuildArt:
            r.label = "Rebuild the menu art";
            r.desc = "Makes the menu art again from your game copy (about a minute).";
            break;
        case RowId::CheckPc:
            r.label = "Check this PC";
            r.desc = "Checks the game files, the graphics driver and the network port.";
            break;
        case RowId::Back:
            r.label = "Back";
            r.desc = page_ == Page::Doctor ? "Back to the settings." : "Back to the main page.";
            break;
        default:
            BuildOnlineRow(r);
            break;
        }
        if (r.id == RowId::CheckGame || r.id == RowId::CheckVulkan || r.id == RowId::CheckUdp) {
            r.enabled = true;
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
    v.typing = Typing();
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
