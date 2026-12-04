// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <thread>

#include <SDL3/SDL_events.h>
#include <httplib.h>
#include <imgui.h>

#include "common/logging/log.h"
#include "common/scm_rev.h"
#include "jstars/mode/mode.h"
#include "jstars/net/glue/match_glue.h"
#include "jstars/online/hub_model.h"
#include "jstars/online/lobby_flow.h"
#include "jstars/overlay/hub_controller.h"
#include "jstars/overlay/hub_painter.h"
#include "jstars/overlay/lobby_controller.h"
#include "jstars/profile/profile_store.h"

namespace JStars::Overlay::LobbyController {

namespace {

namespace L = Online::Lobby;
namespace H = Online::Hub;
namespace fs = std::filesystem;

constexpr int kConnectTimeoutS = 5;
constexpr int kReadTimeoutS = 8;

// ---- HTTP worker: one request at a time, in order ------------------------------------------------------------------
struct Job {
    int id = 0;
    L::Request req;
};
struct Answer {
    int id = 0;
    int status = 0;
    std::string body;
};

// The rooms transport, behind an interface so the screens never see it: today HTTPS polling (the Worker's v1 API); a
// WebSocket to the room's Durable Object (pushed room updates, LOBBY_ROOMS_API follow-up) can replace it and report
// pushes through TakePushed() with FlowConfig::pushed_updates set.
class Transport {
public:
    virtual ~Transport() = default;
    virtual void Send(int id, L::Request req) = 0;
    virtual std::vector<Answer> Take() = 0;
    virtual std::vector<std::string> TakePushed() { return {}; }
    virtual bool Pushes() const { return false; }
};

class Http final : public Transport {
public:
    explicit Http(std::string base) : base_(std::move(base)), thread_([this] { Run(); }) {}
    ~Http() override {
        {
            std::scoped_lock lock{m_};
            stop_ = true;
        }
        cv_.notify_all();
        thread_.join();
    }
    void Send(int id, L::Request req) override {
        {
            std::scoped_lock lock{m_};
            jobs_.push_back(Job{id, std::move(req)});
        }
        cv_.notify_all();
    }
    std::vector<Answer> Take() override {
        std::scoped_lock lock{m_};
        std::vector<Answer> out(answers_.begin(), answers_.end());
        answers_.clear();
        return out;
    }

private:
    void Run() {
        std::unique_ptr<httplib::Client> cli;
        for (;;) {
            Job job;
            {
                std::unique_lock lock{m_};
                cv_.wait(lock, [this] { return stop_ || !jobs_.empty(); });
                if (stop_ && jobs_.empty()) {
                    return;
                }
                job = std::move(jobs_.front());
                jobs_.pop_front();
            }
            if (!cli) {
                cli = std::make_unique<httplib::Client>(base_);
                cli->set_connection_timeout(kConnectTimeoutS, 0);
                cli->set_read_timeout(kReadTimeoutS, 0);
                cli->set_write_timeout(kReadTimeoutS, 0);
                cli->set_keep_alive(true);
            }
            Answer a;
            a.id = job.id;
            if (cli->is_valid()) {
                const httplib::Headers headers{{"User-Agent", "jstars-lobby/1"}};
                auto res = job.req.method == "GET"
                               ? cli->Get(job.req.path, headers)
                               : cli->Post(job.req.path, headers, job.req.body, "application/json");
                if (res) {
                    a.status = res->status;
                    a.body = res->body;
                } else {
                    cli.reset(); // a fresh connection next time
                }
            }
            std::scoped_lock lock{m_};
            answers_.push_back(std::move(a));
        }
    }

    std::string base_;
    std::mutex m_;
    std::condition_variable cv_;
    std::deque<Job> jobs_;
    std::deque<Answer> answers_;
    bool stop_ = false;
    std::thread thread_;
};

struct State {
    std::unique_ptr<L::Flow> flow;
    std::unique_ptr<Transport> http;
    std::string notice;   // the one-time "the online match ended" dialog after a return relaunch
    bool notice_checked = false;
    bool handed_off = false;
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
};

State& Get() {
    static State s;
    return s;
}

const char* Env(const char* k) {
    const char* v = std::getenv(k);
    return v != nullptr && *v != '\0' ? v : nullptr;
}

int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                 Get().t0)
        .count();
}

std::string SignalUrl() {
    const char* v = Env(L::kEnvSignal);
    std::string s = v != nullptr ? v : "";
    if (s.rfind("https://", 0) != 0 && s.rfind("http://127.0.0.1", 0) != 0) {
        return {};
    }
    while (!s.empty() && s.back() == '/') {
        s.pop_back();
    }
    return s;
}

bool IsHex32(const std::string& s) {
    return s.size() == 32 && s.find_first_not_of("0123456789abcdef") == std::string::npos;
}

// The anonymous install id: the launcher's (launcher.json install_id, passed as JSTARS_INSTALL_ID), else one kept
// next to the hub's own files.
std::string InstallId() {
    if (const char* v = Env("JSTARS_INSTALL_ID"); v != nullptr && IsHex32(v)) {
        return v;
    }
    const fs::path file = HubController::Root() / "install_id.txt";
    {
        std::ifstream in(file);
        std::string id;
        if (in >> id && IsHex32(id)) {
            return id;
        }
    }
    std::random_device rd;
    std::string id;
    static const char* hex = "0123456789abcdef";
    for (int i = 0; i < 32; ++i) {
        id += hex[rd() & 15];
    }
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    Profile::WriteFileAtomic(file, id + "\n");
    return id;
}

// The compatibility digest rooms are matched on: the build label and the source revision (both PCs must run the same
// build; the handshake still compares every setting and names the one that differs).
std::string BuildDigest() {
    uint64_t h = 0xcbf29ce484222325ull;
    for (const char* p = Common::g_scm_rev; *p != '\0'; ++p) {
        h = (h ^ static_cast<uint8_t>(*p)) * 0x100000001b3ull;
    }
    std::string label = Net::Glue::BuildLabel();
    std::string out;
    for (char c : label) {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                        c == '.' || c == '_' || c == '-';
        out += ok ? c : '-';
    }
    if (out.size() > 40) {
        out.resize(40);
    }
    char hex[20];
    std::snprintf(hex, sizeof hex, ":%016llx", static_cast<unsigned long long>(h));
    return out + hex;
}

fs::path SessionDir() {
    if (const char* d = Env("JSTARS_SESSION_DIR")) {
        return fs::path(std::u8string(reinterpret_cast<const char8_t*>(d)));
    }
    return HubController::Root();
}

void AppendLog(const std::string& line) {
    LOG_INFO(Lib_Pad, "jstars lobby: {}", line);
    // Own small log until the shared events.jsonl lands (input-replay / bundle-data lanes).
    std::ofstream out(SessionDir() / "lobby_events.jsonl", std::ios::app);
    if (out) {
        out << line << '\n';
    }
}

void DoHandoff(const L::Handoff& h) {
    auto& s = Get();
    if (s.handed_off) {
        return;
    }
    const fs::path file = SessionDir() / L::kHandoffFile;
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    if (!Profile::WriteFileAtomic(file, L::handoff_json(h))) {
        LOG_ERROR(Lib_Pad, "jstars lobby: could not write the hand-off file");
        return; // stays on Connecting; the room's 120 s start window then closes it on the server
    }
    s.handed_off = true;
    LOG_INFO(Lib_Pad, "jstars lobby: hand-off written ({}), quitting for the linked relaunch",
             h.host ? "host" : "join");
    SDL_Event quit{};
    quit.type = SDL_EVENT_QUIT;
    SDL_PushEvent(&quit);
}

std::optional<L::In> ToLobby(Bridge::Input in) {
    switch (in) {
    case Bridge::Input::Up:
        return L::In::Up;
    case Bridge::Input::Down:
        return L::In::Down;
    case Bridge::Input::Left:
        return L::In::Left;
    case Bridge::Input::Right:
        return L::In::Right;
    case Bridge::Input::Cross:
        return L::In::Cross;
    case Bridge::Input::Circle:
        return L::In::Circle;
    case Bridge::Input::Square:
        return L::In::Square;
    case Bridge::Input::Triangle:
        return L::In::Triangle;
    case Bridge::Input::L1:
        return L::In::L1;
    case Bridge::Input::R1:
        return L::In::R1;
    case Bridge::Input::Options:
        return L::In::Options;
    default:
        return std::nullopt;
    }
}

void CheckNotice() {
    auto& s = Get();
    if (s.notice_checked) {
        return;
    }
    s.notice_checked = true;
    if (const char* r = Env(L::kEnvLobbyReason)) {
        s.notice = r;
        if (s.notice.size() > 200) {
            s.notice.resize(200);
        }
    }
}

HubPainter::PageView ToPage(const L::FlowView& v) {
    HubPainter::PageView p;
    p.key = v.key;
    p.title = v.title;
    p.status = v.status;
    p.body = v.body;
    for (const auto& r : v.rows) {
        p.rows.push_back(HubPainter::PageRow{r.label, r.value, r.focused, r.enabled});
    }
    p.help = v.help;
    p.notice = v.notice;
    p.dialog = v.dialog;
    p.dialog_title = v.dialog_title;
    p.dialog_text = v.dialog_text;
    for (const auto& b : v.buttons) {
        p.dialog_buttons.push_back(HubPainter::NetplayButton{b.label, b.focused});
    }
    p.busy = v.busy;
    if (v.dialog) {
        p.guide = {{{"pad_cross"}, "Confirm"}, {{"pad_circle"}, "Back"}};
    } else {
        p.guide = {{{"pad_cross"}, "Select"}, {{"pad_circle"}, "Back"}};
        if (v.screen == L::Screen::RoomList) {
            p.guide.push_back({{"pad_triangle"}, "Refresh"});
        }
    }
    return p;
}

HubPainter::NetplayView ToNetplay(const L::FlowView& v) {
    HubPainter::NetplayView n;
    if (v.screen == L::Screen::Connecting) {
        n.screen = HubPainter::NetplayView::Screen::Connecting;
        n.detail = v.connecting;
        n.message = "The game restarts into the online match.";
        return n;
    }
    n.screen = HubPainter::NetplayView::Screen::Join;
    n.code = v.code;
    n.message = v.help;
    H::KeyboardView& k = n.keyboard;
    k.open = true;
    k.text = v.code;
    k.length = static_cast<int>(v.code.size());
    k.max = L::kCodeLen;
    for (int r = 0; r < static_cast<int>(v.keys.size()); ++r) {
        std::vector<H::KeyView> row;
        const bool special = r == static_cast<int>(v.keys.size()) - 1;
        for (int c = 0; c < static_cast<int>(v.keys[r].size()); ++c) {
            H::KeyView key;
            if (special) {
                key.kind = c == 0 ? H::KeyKind::Backspace : H::KeyKind::Done;
                key.label = c == 0 ? H::Text::KbBackspace : H::Text::KbDone;
            } else {
                key.glyph = v.keys[r][c];
            }
            key.focused = r == v.key_row && c == v.key_col;
            row.push_back(std::move(key));
        }
        k.rows.push_back(std::move(row));
    }
    return n;
}

// Plain fallback while the art folder is not built (development only).
void PaintPlain(const HubPainter::PageView& p) {
    auto& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always,
                            ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowBgAlpha(0.9f);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                   ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav |
                                   ImGuiWindowFlags_AlwaysAutoResize;
    if (ImGui::Begin("##jstars_lobby", nullptr, flags)) {
        ImGui::Text("%s   %s", p.title.c_str(), p.status.c_str());
        if (!p.body.empty()) {
            ImGui::TextWrapped("%s", p.body.c_str());
        }
        for (const auto& r : p.rows) {
            ImGui::Text("%s %s  %s%s", r.focused ? ">" : " ", r.label.c_str(), r.value.c_str(),
                        r.enabled ? "" : " (-)");
        }
        if (!p.busy.empty()) {
            ImGui::Text("%s", p.busy.c_str());
        }
        if (p.dialog) {
            ImGui::Separator();
            ImGui::Text("%s", p.dialog_title.c_str());
            for (const auto& t : p.dialog_text) {
                ImGui::TextWrapped("%s", t.c_str());
            }
            for (const auto& b : p.dialog_buttons) {
                ImGui::Text("%s %s", b.focused ? ">" : " ", b.label.c_str());
            }
        }
        if (!p.help.empty()) {
            ImGui::TextDisabled("%s", p.help.c_str());
        }
    }
    ImGui::End();
}

} // namespace

bool Enhanced() {
    return JStars::Mode::Current() == JStars::Mode::Mode::Enhanced;
}

bool ServerSet() {
    return !SignalUrl().empty();
}

bool QuickInBase() {
    return false; // owner decision D2 (INGAME_LOBBY_DESIGN section 7)
}

bool AutoOpen() {
    // Called from the pad thread: reads only the environment.
    const char* v = Env(L::kEnvLobbyOpen);
    return v != nullptr && v[0] == '1';
}

bool Active() {
    auto& s = Get();
    CheckNotice();
    return !s.notice.empty() ||
           (s.flow != nullptr && s.flow->screen() != L::Screen::Closed);
}

void Open(int entry, const Player& player) {
    auto& s = Get();
    if (entry < 0 || entry > static_cast<int>(L::Entry::Recent)) {
        return;
    }
    L::FlowConfig c;
    c.who.pid = InstallId();
    c.who.name = player.name.empty() ? std::string("Player") : player.name;
    c.who.mode = Enhanced() ? L::Mode::Enhanced : L::Mode::Base;
    c.who.build = BuildDigest();
    c.signal_url = SignalUrl();
    c.quick_in_base = QuickInBase();
    c.recent_on = false; // Recent Players stays opt-in; the store is not wired to online matches yet
    if (!c.signal_url.empty() && !s.http) {
        s.http = std::make_unique<Http>(c.signal_url);
    }
    c.pushed_updates = s.http && s.http->Pushes();
    s.flow = std::make_unique<L::Flow>(std::move(c));
    s.flow->tick(NowMs());
    s.flow->open(static_cast<L::Entry>(entry));
    Poll();
}

void Feed(Bridge::Input input) {
    auto& s = Get();
    if (!s.notice.empty()) {
        if (input == Bridge::Input::Cross || input == Bridge::Input::Circle) {
            s.notice.clear();
        }
        return;
    }
    if (s.flow == nullptr) {
        return;
    }
    if (const auto in = ToLobby(input)) {
        s.flow->input(*in);
    }
    Poll();
}

void Poll() {
    auto& s = Get();
    if (s.flow == nullptr) {
        return;
    }
    s.flow->tick(NowMs());
    if (s.http) {
        for (const auto& a : s.http->Take()) {
            s.flow->reply(a.id, a.status, a.body);
        }
        for (const auto& body : s.http->TakePushed()) {
            s.flow->push_room(body);
        }
    }
    for (int guard = 0; guard < 8; ++guard) {
        auto outs = s.flow->take();
        if (outs.empty()) {
            break;
        }
        for (auto& o : outs) {
            switch (o.kind) {
            case L::OutKind::Http:
                if (s.http) {
                    s.http->Send(o.id, std::move(o.req));
                } else {
                    s.flow->reply(o.id, 0, {});
                }
                break;
            case L::OutKind::Handoff:
                DoHandoff(o.handoff);
                break;
            case L::OutKind::Close:
                HubPainter::SetNetplay(HubPainter::NetplayView{});
                break;
            case L::OutKind::Log:
                AppendLog(o.log);
                break;
            }
        }
    }
}

bool Paint(double now) {
    auto& s = Get();
    CheckNotice();
    HubPainter::PageView page;
    if (!s.notice.empty()) {
        page.key = "lobby_notice";
        page.title = "J-Stars Online";
        page.dialog = true;
        page.dialog_title = "The online match ended";
        page.dialog_text = {s.notice};
        page.dialog_buttons = {HubPainter::NetplayButton{"OK", true}};
        page.guide = {{{"pad_cross"}, "Confirm"}};
    } else if (s.flow != nullptr && s.flow->screen() != L::Screen::Closed) {
        const L::FlowView v = s.flow->view();
        if ((v.screen == L::Screen::JoinCode || v.screen == L::Screen::Connecting) && !v.dialog &&
            v.busy.empty() && HubPainter::Ready()) {
            HubPainter::SetNetplay(ToNetplay(v));
            HubPainter::PaintNetplay(now);
            return true;
        }
        HubPainter::SetNetplay(HubPainter::NetplayView{});
        page = ToPage(v);
        if (v.screen == L::Screen::Connecting && page.busy.empty()) {
            page.busy = v.connecting;
        }
    } else {
        return false;
    }
    if (HubPainter::Ready()) {
        HubPainter::PaintPage(page, now);
    } else {
        PaintPlain(page);
    }
    return true;
}

void Shutdown() {
    auto& s = Get();
    if (s.flow != nullptr && !s.handed_off) {
        s.flow->shutdown();
        Poll();
    }
    HubPainter::SetNetplay(HubPainter::NetplayView{});
}

} // namespace JStars::Overlay::LobbyController
