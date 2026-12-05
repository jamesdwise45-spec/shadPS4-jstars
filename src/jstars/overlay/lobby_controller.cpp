// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <thread>

#include <SDL3/SDL_clipboard.h>
#include <SDL3/SDL_events.h>
#include <SDL3/SDL_keyboard.h>
#include <httplib.h>
#include <imgui.h>

#include "common/logging/log.h"
#include "common/scm_rev.h"
#include "core/libraries/save_data/save_backup.h"
#include "core/libraries/save_data/save_instance.h"
#include "core/user_settings.h"
#include "jstars/online/session_save.h"
#include "jstars/mode/mode.h"
#include "jstars/net/glue/match_glue.h"
#include "jstars/net/traversal/signal.h"
#include "jstars/online/hub_model.h"
#include "jstars/online/lobby_autopilot.h"
#include "jstars/online/lobby_flow.h"
#include "jstars/overlay/hub_controller.h"
#include "jstars/overlay/hub_painter.h"
#include "jstars/overlay/lobby_controller.h"
#include "jstars/profile/profile_store.h"
#include "video_core/renderdoc.h"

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
// Parsed on the HTTP thread (PRERELEASE S10): the render thread never parses a server answer.
struct Answer {
    int id = 0;
    L::Reply reply;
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
#ifdef _WIN32
    // Windows: the system's WinHTTP, as the match link's signalling already uses. TLS, certificate checks and proxy
    // settings are the OS's, and Windows fetches a trusted root it does not hold yet on demand; the bundled TLS
    // library only trusted roots already in the local store, so some PCs could never reach the lobby (tb1 report).
    void Run() {
        const std::unique_ptr<Net::Traversal::HttpClient> cli = Net::Traversal::MakeSystemHttpClient();
        std::string last_error;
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
            Answer a;
            a.id = job.id;
            Net::Traversal::HttpResponse r;
            if (!cli) {
                r.error = "no system HTTP";
            } else if (job.req.method != "GET" && job.req.body.empty()) {
                r.error = "empty POST"; // never built by lobby_wire: every POST carries a JSON body
            } else {
                r = cli->Request(base_ + job.req.path, job.req.method == "GET" ? std::string() : job.req.body,
                                 (kConnectTimeoutS + kReadTimeoutS) * 1000, {});
            }
            if (r.status != 0) {
                a.reply = L::parse(r.status, r.body);
                last_error.clear();
            } else {
                a.reply = L::parse(0, "");
                if (r.error == "answer too big") {
                    a.reply.err = L::Err::BadAnswer;
                }
                if (r.error != last_error) { // once per kind of failure, plain words, no address
                    LOG_WARNING(Lib_Pad, "jstars lobby: server request failed: {}", r.error);
                    last_error = r.error;
                }
            }
            std::scoped_lock lock{m_};
            answers_.push_back(std::move(a));
        }
    }
#else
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
                // capped while reading (FIX_REVIEW 5): past kMaxAnswerBytes the read stops, nothing more is held, and
                // the answer is not parsed at all (PRERELEASE S10)
                std::string body;
                bool too_big = false;
                const auto receive = [&body, &too_big](const char* data, size_t n) {
                    if (n > L::kMaxAnswerBytes - body.size()) {
                        too_big = true;
                        return false;
                    }
                    body.append(data, n);
                    return true;
                };
                auto res = job.req.method == "GET"
                               ? cli->Get(job.req.path, headers, receive)
                               : cli->Post(job.req.path, headers, job.req.body, "application/json", receive);
                if (too_big) {
                    cli.reset(); // the rest of that answer is still on the connection
                    a.reply = L::parse(res ? res->status : 0, "");
                    a.reply.err = L::Err::BadAnswer;
                } else if (res) {
                    a.reply = L::parse(res->status, body);
                } else {
                    cli.reset(); // a fresh connection next time
                    a.reply = L::parse(0, "");
                }
            } else {
                a.reply = L::parse(0, "");
            }
            std::scoped_lock lock{m_};
            answers_.push_back(std::move(a));
        }
    }
#endif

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
    // Flows replaced by a new Open() while requests were still out: they still get their own answers (a quick-match
    // ticket is cancelled, a room is left), are never drawn and never hand off (PRERELEASE S1).
    std::vector<std::unique_ptr<L::Flow>> retired;
    std::unique_ptr<Transport> http;
    std::string notice;   // the one-time "the online match ended" dialog after a return relaunch
    bool notice_checked = false;
    bool handed_off = false;
    bool rematch_tried = false;
    bool closed_noted = false;           // this flow's "unavailable" already started the back-off
    std::optional<L::Handoff> pending;   // waiting for a save write to finish before quitting (LOBBY_REVIEW F9)
    std::string pending_blob;            // the session's shared save, stashed just before the hand-off
    int64_t pending_since = 0;
    int64_t closed_until = 0;            // the service said "unavailable": no requests until then (F2)
    std::unique_ptr<L::Autopilot> ap;    // TEST ONLY (lobby_autopilot.h): null unless JSTARS_LOBBY_AUTOPILOT is set
    bool ap_checked = false;
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    std::string copied_room;             // the room whose code went to the clipboard (once per room, A9)
};

// Typed keys for Join by Code (A9): written on SDL's event thread, read on the render thread.
struct Typed {
    std::mutex m;
    std::string text;      // letters / digits / pasted text, in order
    int backspaces = 0;
    bool back = false;     // Esc
    std::vector<int> held; // keycodes whose key-down was swallowed (their key-up is too; nothing sticks in the game)
};
Typed& GetTyped() {
    static Typed t;
    return t;
}
std::atomic<bool> g_code_screen{false};   // Join by Code is on screen with the hub open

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
    if (!L::signal_url_ok(s)) {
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

// The launcher's per-launch session folder. No fallback (LOBBY_REVIEW F9): without the launcher nobody reads the hand-off,
// so the lobby stays off (Flow::available, launcher=false) and nothing is written anywhere shared.
std::optional<fs::path> SessionDir() {
    const char* d = Env(L::kEnvSessionDir);
    if (d == nullptr) {
        return std::nullopt;
    }
    return fs::path(std::u8string(reinterpret_cast<const char8_t*>(d)));
}

std::string LaunchId() {
    const char* v = Env(L::kEnvLaunchId);
    return v != nullptr && L::is_hex(v, 16) ? std::string(v) : std::string();
}

bool LauncherStarted() {
    return SessionDir().has_value() && !LaunchId().empty();
}

// The hand-off's made_ms: the PC's steady clock (the launcher reads it on the same PC; LOBBY_REVIEW F9).
int64_t SteadyMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void AppendLog(const std::string& line) {
    // The flow's log lines carry no names (room ids, slots, error keys only).
    LOG_INFO(Lib_Pad, "jstars lobby: {}", line);
    const auto dir = SessionDir();
    if (!dir) {
        return;
    }
    std::ofstream out(*dir / "lobby_events.jsonl", std::ios::app);
    if (out) {
        out << line << '\n';
    }
}

// The shared save of a lobby match (online/session_save.h): this player's own save as a blob. The flow sends it only
// while this player is the host (slot 0). "" = none (no save yet, too large, unreadable; the log says why).
std::string SaveBlob() {
    const auto user = UserManagement.GetDefaultUser().user_id;
    const fs::path dir = Libraries::SaveData::SaveInstance::MakeUserSaveRoot(user);
    std::string why;
    std::string blob = JStars::Online::SessionSave::MakeBlob(dir, "CUSA01593", &why);
    if (blob.empty()) {
        LOG_INFO(Lib_Pad, "jstars lobby: no shared save to offer ({})", why.empty() ? "empty" : why);
    } else {
        LOG_INFO(Lib_Pad, "jstars lobby: shared save ready ({} characters)", blob.size());
    }
    return blob;
}

// The digest of the same blob, for the log only (PRERELEASE S4: the joiner plays the host's save, nothing compares it).
std::string SaveDigest(const std::string& blob) {
    if (blob.empty()) {
        return {};
    }
    uint64_t h = 0xcbf29ce484222325ull;
    for (const char c : blob) {
        h = (h ^ static_cast<uint8_t>(c)) * 0x100000001b3ull;
    }
    char hex[24];
    std::snprintf(hex, sizeof hex, "fnv1a:%016llx", static_cast<unsigned long long>(h));
    return hex;
}

// Writes the hand-off and quits, but never while a save write runs (LOBBY_REVIEW F9): the backup worker must be idle, and
// the write lock is held while the file is written and the quit is queued. Called every frame while pending; after 10 s
// it goes ahead anyway (the launcher's own deadline is kQuitGraceMs after the file appears).
void TryHandoff() {
    auto& s = Get();
    if (!s.pending || s.handed_off) {
        return;
    }
    if (s.flow == nullptr || !s.flow->handoff_wanted()) {
        // the player backed out (Circle may land in the same frame as the save write finishing): nothing is handed off
        s.pending.reset();
        s.pending_blob.clear();
        if (const auto dir = SessionDir()) {
            JStars::Online::SessionSave::DropStash(*dir);
        }
        return;
    }
    namespace B = Libraries::SaveData::Backup;
    const bool saving = B::GetWorkerStatus() == B::WorkerStatus::Running || B::HasPendingEvents();
    if (saving && NowMs() - s.pending_since < 10000) {
        return;
    }
    const auto dir = SessionDir();
    if (!dir) {
        s.pending.reset();
        s.pending_blob.clear();
        if (s.flow != nullptr) {
            s.flow->handoff_failed();
        }
        return;
    }
    L::Handoff h = *s.pending;
    // both PCs start from the same files: the host's save, stashed for the launcher's relaunch of this session
    // (session_save.h; no blob: the launcher gives both PCs an empty session save)
    if (!s.pending_blob.empty()) {
        namespace SS = JStars::Online::SessionSave;
        const bool ok = SS::StashBlob(*dir, h.sid, s.pending_blob);
        LOG_INFO(Lib_Pad, "jstars lobby: shared save {} ({} characters, {})", ok ? "stashed" : "NOT stashed",
                 s.pending_blob.size(), h.host ? "own" : "from the host");
        if (!ok) {
            // the other PC starts from this save: without it here the two PCs would start from different saves
            SS::DropStash(*dir);
            s.pending.reset();
            s.pending_blob.clear();
            if (s.flow != nullptr) {
                s.flow->handoff_failed(SS::kHostSaveUnusableText, SS::kByeReasonSave);
            }
            return;
        }
    } else {
        LOG_INFO(Lib_Pad, "jstars lobby: no shared save for this session; both PCs start from an empty session save");
    }
    h.launch_id = LaunchId();
    h.made_ms = SteadyMs();
    const fs::path file = *dir / L::kHandoffFile;
    const auto lock = B::LockForWrite();
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    if (!Profile::WriteFileAtomic(file, L::handoff_json(h))) {
        LOG_ERROR(Lib_Pad, "jstars lobby: could not write the hand-off file");
        JStars::Online::SessionSave::DropStash(*dir);
        s.pending.reset();
        s.pending_blob.clear();
        // a dialog, the other PC told (bye), OK closes the lobby and the pad goes back to the game (PRERELEASE S2)
        if (s.flow != nullptr) {
            s.flow->handoff_failed();
        }
        return;
    }
    s.pending.reset();
    s.pending_blob.clear();
    s.handed_off = true;
    if (s.flow != nullptr) {
        s.flow->handoff_done();
    }
    LOG_INFO(Lib_Pad, "jstars lobby: hand-off written ({}), quitting for the linked relaunch",
             h.host ? "host" : "join");
    SDL_Event quit{};
    quit.type = SDL_EVENT_QUIT;
    SDL_PushEvent(&quit);
}

void DoHandoff(const L::Handoff& h, const std::string& blob) {
    auto& s = Get();
    if (s.handed_off || s.pending) {
        return;
    }
    s.pending = h;
    s.pending_blob = blob;
    s.pending_since = NowMs();
    TryHandoff();
}

// Keyboard players: Enter is the pad's OPTIONS (input config). Join by Code keeps it ("Enter joins"); on the other
// lobby pages OPTIONS does nothing, so while the Enter key itself is down it chooses the focused item (Cross).
bool EnterKeyDown() {
    const bool* keys = SDL_GetKeyboardState(nullptr);
    return keys != nullptr && (keys[SDL_SCANCODE_RETURN] || keys[SDL_SCANCODE_KP_ENTER]);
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

// Sends a retired flow's own requests (a /cancel, a /leave), writes its log lines; drops the rest (it never hands off,
// never draws). A retired flow with nothing pending goes.
void DrainRetired() {
    auto& s = Get();
    for (auto& f : s.retired) {
        f->tick(NowMs());
        for (int guard = 0; guard < 4; ++guard) {
            auto outs = f->take();
            if (outs.empty()) {
                break;
            }
            for (auto& o : outs) {
                if (o.kind == L::OutKind::Http) {
                    if (s.http) {
                        s.http->Send(o.id, std::move(o.req));
                    } else {
                        f->reply(o.id, L::parse(0, ""));
                    }
                } else if (o.kind == L::OutKind::Log) {
                    AppendLog(o.log);
                }
            }
        }
    }
    std::erase_if(s.retired, [](const std::unique_ptr<L::Flow>& f) { return f->pending() == 0; });
}

} // namespace

bool Enhanced() {
    return JStars::Mode::Current() == JStars::Mode::Mode::Enhanced;
}

bool ServerSet() {
    return !SignalUrl().empty();
}

bool Launcher() {
    return LauncherStarted();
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
    c.launcher = LauncherStarted();
    c.save_blob = SaveBlob();
    c.save_digest = SaveDigest(c.save_blob);
    c.service_closed = NowMs() < s.closed_until;
    if (s.ap != nullptr) {
        c.room_name = L::kAutopilotRoomName; // the test autopilot's rooms
    }
    if (!c.signal_url.empty() && !s.http) {
        s.http = std::make_unique<Http>(c.signal_url);
    }
    c.pushed_updates = s.http && s.http->Pushes();
    if (s.pending && !s.handed_off) {
        // a replaced flow's hand-off never goes out with the new flow (FIX_REVIEW nit)
        s.pending.reset();
        s.pending_blob.clear();
        if (const auto dir = SessionDir()) {
            JStars::Online::SessionSave::DropStash(*dir);
        }
    }
    if (s.flow != nullptr) {
        // the old flow keeps its outstanding requests (ids are process-wide): their answers reach it, not the new one
        if (s.flow->screen() != L::Screen::Closed) {
            s.flow->shutdown();
        }
        if (s.flow->pending() > 0) {
            s.retired.push_back(std::move(s.flow));
            if (s.retired.size() > 4) {
                s.retired.erase(s.retired.begin());
            }
        }
        DrainRetired();
    }
    s.flow = std::make_unique<L::Flow>(std::move(c));
    s.closed_noted = false;
    s.flow->tick(NowMs());
    s.flow->open(static_cast<L::Entry>(entry));
    Poll();
}

void OpenRematch(const Player& player) {
    auto& s = Get();
    const char* sid = Env(L::kEnvLobbyRematch);
    if (sid == nullptr || s.rematch_tried) {
        return;
    }
    s.rematch_tried = true;
    Open(static_cast<int>(L::Entry::Recent), player);   // builds the flow; Recent sends nothing
    if (s.flow != nullptr) {
        // "The online match ended" with Rematch (UX review A2); the previous host makes the room
        const char* host = Env(L::kEnvLobbyRematchHost);
        s.flow->open_rematch_offer(sid, host != nullptr && host[0] == '1');
        Poll();
    }
}

void AutopilotTick() {
    auto& s = Get();
    if (!s.ap_checked) {
        s.ap_checked = true;
        const L::ApConfig c = L::autopilot_config([](const char* k) { return Env(k); });
        if (c.role != L::ApRole::Off) {
            LOG_WARNING(Lib_Pad,
                        "jstars lobby autopilot: TEST ONLY autopilot on: {} {} step {}, folder {}, rematch {}",
                        L::ap_entry_key(c.entry), L::ap_role_key(c.role), c.step, c.dir, c.rematch ? "yes" : "no");
            const fs::path file =
                fs::path(std::u8string(reinterpret_cast<const char8_t*>(c.dir.c_str()))) / L::kAutopilotCodeFile;
            L::Autopilot::Files files;
            files.write_code = [file](const std::string& code) {
                std::error_code ec;
                fs::create_directories(file.parent_path(), ec);
                return Profile::WriteFileAtomic(file, code + "\n");
            };
            const auto read_file = [](const fs::path& f) -> std::optional<std::string> {
                std::ifstream in(f, std::ios::binary);
                if (!in) {
                    return std::nullopt;
                }
                std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                return text;
            };
            files.read_code = [file, read_file]() { return read_file(file); };
            const fs::path room_file = file.parent_path() / L::kAutopilotRoomFile;
            files.write_room = [room_file](const std::string& id) {
                std::error_code ec;
                fs::create_directories(room_file.parent_path(), ec);
                return Profile::WriteFileAtomic(room_file, id + "\n");
            };
            files.read_room = [room_file, read_file]() { return read_file(room_file); };
            s.ap = std::make_unique<L::Autopilot>(c, std::move(files));
        } else if (Env(L::kEnvAutopilot) != nullptr) {
            LOG_WARNING(Lib_Pad,
                        "jstars lobby autopilot: {} is set but unusable (host, join, quick or list with {} host|join, "
                        "and {} needed); off",
                        L::kEnvAutopilot, L::kEnvAutopilotSide, L::kEnvAutopilotDir);
        }
    }
    if (s.ap == nullptr || s.ap->done()) {
        return;
    }
    if (!s.notice.empty()) {
        // the return's "The online match ended" notice: read into the log, then closed as a player would
        LOG_INFO(Lib_Pad, "jstars lobby autopilot: notice \"{}\" closed", s.notice);
        s.notice.clear();
    }
    const Player player{std::string("autotest-") + L::ap_role_key(s.ap->config().role)};
    switch (s.ap->tick(NowMs(), s.flow.get())) {
    case L::ApDo::OpenCreate:
        Open(static_cast<int>(L::Entry::CreateRoom), player);
        break;
    case L::ApDo::OpenJoin:
        Open(static_cast<int>(L::Entry::JoinCode), player);
        break;
    case L::ApDo::OpenQuick:
        Open(static_cast<int>(L::Entry::QuickMatch), player);
        break;
    case L::ApDo::OpenList:
        Open(static_cast<int>(L::Entry::RoomList), player);
        break;
    case L::ApDo::OpenRematch:
        s.rematch_tried = true; // the hub's own JSTARS_LOBBY_REMATCH path stays out of the way
        Open(static_cast<int>(L::Entry::Recent), player);
        if (s.flow != nullptr) {
            // the previous host asks first and makes the room; the joiner joins it (two at once made two rooms)
            s.flow->open_rematch(s.ap->config().sid, s.ap->config().role == L::ApRole::Host);
            Poll();
        }
        break;
    case L::ApDo::OpenRematchOffer:
        s.rematch_tried = true;
        Open(static_cast<int>(L::Entry::Recent), player);
        if (s.flow != nullptr) {
            // rematch late (host): the match-ended dialog, as a player sees it after a match
            s.flow->open_rematch_offer(s.ap->config().sid, true);
            Poll();
        }
        break;
    default:
        break;
    }
    for (const auto& name : s.ap->take_shots()) {
        // TEST ONLY: the room page with the overlays drawn (the lobby is an overlay; game-only shots miss it)
        VideoCore::RequestScreenshot(VideoCore::ScreenshotRequest::WithOverlays);
        LOG_INFO(Lib_Pad, "jstars lobby autopilot: with-overlays shot requested for {}", name);
    }
    for (const auto& line : s.ap->take_log()) {
        if (line.rfind("FAILED", 0) == 0) {
            LOG_ERROR(Lib_Pad, "jstars lobby autopilot: {}", line);
        } else {
            LOG_INFO(Lib_Pad, "jstars lobby autopilot: {}", line);
        }
    }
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
    if (auto in = ToLobby(input)) {
        if (*in == L::In::Options && s.flow->screen() != L::Screen::JoinCode && EnterKeyDown()) {
            in = L::In::Cross; // Enter chooses the focused item
        }
        s.flow->input(*in);
    }
    Poll();
}

// A9: the keys typed on Join by Code (OnKeyEvent), and the new room's code to the clipboard.
void TypedAndClipboard() {
    auto& s = Get();
    g_code_screen.store(s.flow->screen() == L::Screen::JoinCode && s.notice.empty() && Bridge::IsOpen());
    std::string text;
    int backspaces = 0;
    bool back = false;
    {
        auto& t = GetTyped();
        std::scoped_lock lock{t.m};
        text.swap(t.text);
        std::swap(backspaces, t.backspaces);
        std::swap(back, t.back);
    }
    for (int i = 0; i < backspaces; ++i) {
        s.flow->code_backspace();
    }
    if (!text.empty()) {
        s.flow->type_code(text);
    }
    if (back) {
        s.flow->input(L::In::Circle);
    }
    const std::string code = s.flow->room_code();
    if (!code.empty() && s.flow->room().you == 0 && s.copied_room != s.flow->room().id) {
        s.copied_room = s.flow->room().id;
        if (SDL_SetClipboardText(code.c_str())) {
            s.flow->code_copied();
            LOG_INFO(Lib_Pad, "jstars lobby: room code copied to the clipboard");
        }
    }
}

void Poll() {
    auto& s = Get();
    if (s.flow == nullptr) {
        g_code_screen.store(false);
        return;
    }
    TypedAndClipboard();
    TryHandoff();
    s.flow->tick(NowMs());
    if (s.http) {
        for (const auto& a : s.http->Take()) {
            // to the flow that sent it; an answer nobody waits for is dropped (PRERELEASE S1)
            if (s.flow->owns(a.id)) {
                s.flow->reply(a.id, a.reply);
                continue;
            }
            for (auto& f : s.retired) {
                if (f->owns(a.id)) {
                    f->reply(a.id, a.reply);
                    break;
                }
            }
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
                DoHandoff(o.handoff, o.save_blob);
                break;
            case L::OutKind::HandoffCancel:
                // backed out of Connecting before the file was written: nothing is handed off, no stash is left
                if (s.pending && !s.handed_off) {
                    s.pending.reset();
                    s.pending_blob.clear();
                    if (const auto dir = SessionDir()) {
                        JStars::Online::SessionSave::DropStash(*dir);
                    }
                }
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
    DrainRetired();
    if (s.flow->unavailable() && !s.closed_noted) {
        s.closed_noted = true;
        s.closed_until = NowMs() + 5 * 60 * 1000; // F2: five minutes without asking again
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

bool OnKeyEvent(const void* sdl_event) {
    const auto& e = *static_cast<const SDL_Event*>(sdl_event);
    if (e.type != SDL_EVENT_KEY_DOWN && e.type != SDL_EVENT_KEY_UP) {
        return false;
    }
    auto& t = GetTyped();
    const int id = static_cast<int>(e.key.key);
    std::scoped_lock lock{t.m};
    if (e.type == SDL_EVENT_KEY_UP) {
        const auto it = std::find(t.held.begin(), t.held.end(), id);
        if (it == t.held.end()) {
            return false;
        }
        t.held.erase(it);
        return true; // its key-down never reached the game either
    }
    if (!g_code_screen.load() || !Bridge::IsOpen()) {
        return false;
    }
    const SDL_Keycode k = e.key.key;
    const bool ctrl = (e.key.mod & SDL_KMOD_CTRL) != 0;
    if (ctrl && k == SDLK_V) {
        if (!e.key.repeat) {
            if (char* clip = SDL_GetClipboardText()) {
                t.text += std::string(clip).substr(0, 64);
                SDL_free(clip);
            }
        }
    } else if (!ctrl && k >= SDLK_A && k <= SDLK_Z) {
        if (!e.key.repeat) {
            t.text += static_cast<char>('A' + (k - SDLK_A));
        }
    } else if (!ctrl && k >= SDLK_0 && k <= SDLK_9) {
        if (!e.key.repeat) {
            t.text += static_cast<char>('0' + (k - SDLK_0));
        }
    } else if (k == SDLK_BACKSPACE) {
        t.backspaces++;
    } else if (k == SDLK_ESCAPE) {
        t.back = !e.key.repeat || t.back;
    } else {
        return false; // arrows, Enter (Done), the pad keys: as always
    }
    if (std::find(t.held.begin(), t.held.end(), id) == t.held.end()) {
        t.held.push_back(id);
    }
    return true;
}

void Shutdown() {
    g_code_screen.store(false);
    auto& s = Get();
    if (s.flow != nullptr && !s.handed_off) {
        s.flow->shutdown();
        Poll();
    }
    HubPainter::SetNetplay(HubPainter::NetplayView{});
}

} // namespace JStars::Overlay::LobbyController
