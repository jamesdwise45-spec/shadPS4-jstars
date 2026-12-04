// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <atomic>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <span>
#include <thread>
#include <vector>

#include "common/logging/log.h"
#include "common/scm_rev.h"
#include "core/cpu_patches.h"
#include "core/libraries/pad/pad.h"
#include "jstars/net/game_link.h"
#include "jstars/pad_script.h"
#include "jstars/net/handshake.h"
#include "jstars/net/host_loop.h"
#include "jstars/net/join_code.h"
#include "jstars/net/udp_transport.h"
#include "jstars/mode/mode.h"
#include "jstars/resim/resim_driver.h"

namespace JStars::Net::GameLink {

namespace {

using Libraries::Pad::OrbisPadData;

struct Options {
    bool on = false;
    Role role = Role::Host;
    u16 port = kDefaultPort;
    std::string code; // joiner
    bool online = false;
    NetAddress host_ip = NetAddress::Loopback4(0);
    std::string code_file;
    int window = 0; // resim mode when > 0
};

enum class Phase { Setup, Linked, Ended, Off };

struct State {
    Options opt;
    Phase phase = Phase::Setup;
    UdpTransport udp;
    std::unique_ptr<HostLoop> loop;
    Netcore::InputFrame current{}; // inputs of the frame being simulated
    Netcore::Input8 local{};       // this PC's pad 1, latest read
    bool have_frame = false;
    std::mutex status_mutex;
    std::string status;
    std::chrono::steady_clock::time_point last_wait_log{};
    // The host loop is used from the game thread and, while the game does not read the pad
    // (loading, saving), from the keep-alive thread; this lock makes the two take turns.
    std::mutex loop_mutex;
    std::atomic<s64> last_game_call_us{0};
    std::thread keepalive;
    bool resim_attached = false;
};

thread_local bool tl_boundary = false;
thread_local int tl_player = -1;

State& Get() {
    static State s;
    return s;
}

bool ParseIp(const std::string& text, NetAddress& out) {
    unsigned a, b, c, d;
    char tail;
    if (std::sscanf(text.c_str(), "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) != 4 || a > 255 ||
        b > 255 || c > 255 || d > 255) {
        return false;
    }
    out = NetAddress::V4(u8(a), u8(b), u8(c), u8(d), 0);
    return true;
}

Options ParseOptions() {
    Options o;
    const char* v = std::getenv("JSTARS_NETPLAY");
    if (v == nullptr || *v == '\0' || std::string_view(v) == "0") {
        return o;
    }
    const std::string text = v;
    if (text.rfind("host", 0) == 0) {
        o.role = Role::Host;
        if (text.size() > 5 && text[4] == ':') {
            o.port = static_cast<u16>(std::strtoul(text.c_str() + 5, nullptr, 10));
        }
    } else if (text.rfind("join:", 0) == 0) {
        o.role = Role::Join;
        o.code = text.substr(5);
        if (!o.code.empty() && o.code[0] == '@') {
            std::ifstream in(o.code.substr(1));
            std::getline(in, o.code);
        }
    } else {
        LOG_ERROR(Lib_Pad, "jstars netplay: JSTARS_NETPLAY must be host, host:<port> or join:<code>");
        return o;
    }
    o.on = true;
    if (const char* on = std::getenv("JSTARS_NETPLAY_ONLINE"); on != nullptr && on[0] == '1') {
        o.online = true;
    }
    if (const char* ip = std::getenv("JSTARS_NETPLAY_HOST_IP"); ip != nullptr) {
        if (!ParseIp(ip, o.host_ip)) {
            LOG_ERROR(Lib_Pad, "jstars netplay: JSTARS_NETPLAY_HOST_IP is not an IPv4 address");
        }
    }
    const char* f = std::getenv("JSTARS_NETPLAY_CODE_FILE");
    o.code_file = f != nullptr ? f : "user/jstars/join_code.txt";
    if (const char* w = std::getenv("JSTARS_NETPLAY_WINDOW"); w != nullptr) {
        o.window = std::clamp(static_cast<int>(std::strtol(w, nullptr, 10)), 0,
                              Netcore::kMaxPredictionLimit);
    }
    return o;
}

u64 Random64() {
    std::random_device rd;
    return (u64(rd()) << 32) ^ u64(rd()) ^ (u64(rd()) << 16);
}

s64 NowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

u64 BuildId() {
    // FNV-1a of the source revision: both PCs must run the same build.
    u64 h = 0xcbf29ce484222325ull;
    for (const char* p = Common::g_scm_rev; *p != '\0'; ++p) {
        h = (h ^ u8(*p)) * 0x100000001b3ull;
    }
    return h;
}

// Opens the socket and starts the handshake (game thread, first boundary).
bool Setup(State& s) {
    std::string err;
    UdpConfig cfg;
    cfg.port = s.opt.role == Role::Host ? s.opt.port : 0;
    cfg.online = s.opt.online;
    if (!s.udp.Open(cfg, &err)) {
        LOG_ERROR(Lib_Pad, "jstars netplay: could not open the network port: {}", err);
        return false;
    }
    HandshakeInfo info;
    info.role = s.opt.role;
    info.core_protocol = Netcore::kProtocolVersion;
    info.build_id = BuildId();
    info.build_label = std::string(Common::g_scm_rev).substr(0, 8);
    info.game_version = 102;
    info.determinism_digest = DeterminismDigest(&Core::AmdReciprocalEstimate);
    info.mxcsr = ReadMxcsr();
    info.input_delay = s.opt.window > 0 ? 1 : 2;
    info.config_digest = JStars::Mode::FoldConfigDigest(info.config_digest, JStars::Mode::Current());

    HostLoopConfig lc;
    if (s.opt.role == Role::Host) {
        info.session_nonce = Random64();
        JoinInfo ji;
        ji.host = s.opt.host_ip;
        ji.host.port = s.udp.BoundPort();
        ji.nonce = info.session_nonce;
        const std::string code = EncodeJoinCode(ji);
        std::error_code ec;
        std::filesystem::create_directories(
            std::filesystem::path(s.opt.code_file).parent_path(), ec);
        std::ofstream(s.opt.code_file, std::ios::trunc) << code << "\n";
        LOG_INFO(Lib_Pad, "jstars netplay: hosting; join code written to {}", s.opt.code_file);
        lc.peer_address = 1;
        lc.handshake_timeout_ms = 0; // wait for the joiner
    } else {
        JoinInfo ji;
        const JoinCodeError e = DecodeJoinCode(s.opt.code, ji);
        if (e != JoinCodeError::Ok) {
            LOG_ERROR(Lib_Pad, "jstars netplay: {}", JoinCodeErrorText(e));
            return false;
        }
        info.session_nonce = ji.nonce;
        s.udp.SetPeer(0, ji.host);
        lc.peer_address = 0;
        LOG_INFO(Lib_Pad, "jstars netplay: joining");
    }
    lc.info = info;
    lc.process_nonce = Random64();
    lc.max_prediction = s.opt.window; // 0 = delay-based
    if (s.opt.window > 0) {
        lc.min_delay = 1;
    }
    HostLoopHooks hooks;
    hooks.now_us = &NowUs;
    hooks.adopter = s.opt.role == Role::Host ? &s.udp : nullptr;
    // Sync check: needs the fight-state region list; until then only the inputs are compared.
    lc.disconnect_ms = 8000; // the other copy may be busy loading for a few seconds
    s.loop = std::make_unique<HostLoop>(lc, s.udp, std::move(hooks));
    // Keeps answering the other PC while this game is not reading the pad (loading, saving),
    // so a long load is not mistaken for a lost connection.
    s.keepalive = std::thread([&s] {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            if (NowUs() - s.last_game_call_us.load(std::memory_order_relaxed) < 20000) {
                continue;
            }
            std::lock_guard lk(s.loop_mutex);
            if (s.loop) {
                s.loop->Poll();
            }
        }
    });
    s.keepalive.detach();
    return true;
}

Netcore::Input8 ToInput(const OrbisPadData& d) {
    Netcore::Input8 i;
    i.buttons = static_cast<u16>(static_cast<u32>(d.buttons) & 0xFFFF);
    i.lx = d.leftStick.x;
    i.ly = d.leftStick.y;
    i.rx = d.rightStick.x;
    i.ry = d.rightStick.y;
    i.flags = Netcore::kInputFlagConnected;
    return i;
}

void Apply(const Netcore::Input8& in, OrbisPadData* data, int count) {
    for (int k = 0; k < count; ++k) {
        auto& d = data[k];
        const u32 keep = static_cast<u32>(d.buttons) & ~0xFFFFu; // touch pad click stays local
        d.buttons = static_cast<Libraries::Pad::OrbisPadButtonDataOffset>(keep | in.buttons);
        d.leftStick = {in.lx, in.ly};
        d.rightStick = {in.rx, in.ry};
        d.analogButtons.l2 = (in.buttons & 0x100) ? 255 : 0;
        d.analogButtons.r2 = (in.buttons & 0x200) ? 255 : 0;
        d.touchData.touchNum = 0;
        d.connected = true;
    }
}

void SetStatus(State& s, std::string text) {
    std::lock_guard lk(s.status_mutex);
    s.status = std::move(text);
}

void Finish(State& s) {
    EndInfo e;
    {
        std::lock_guard lk(s.loop_mutex);
        e = s.loop->End();
    }
    LOG_WARNING(Lib_Pad, "jstars netplay: match ended at frame {}: {}", e.frame, e.message);
    SetStatus(s, e.message);
    s.phase = Phase::Ended;
}

// One gameplay frame: waits until both players' inputs for it are known.
void Step(State& s) {
    const s64 step_start = NowUs();
    struct PauseScript {
        s64 start;
        ~PauseScript() {
            // Waiting longer than a frame is time the game did not run.
            const double waited = (NowUs() - start) / 1e6 - 1.0 / 30.0;
            if (waited > 0.0) {
                JStars::PadScript::PauseClock(waited);
            }
        }
    } pause_script{step_start};
    for (;;) {
        s.last_game_call_us.store(NowUs(), std::memory_order_relaxed);
        TickResult r;
        {
            std::lock_guard lk(s.loop_mutex);
            r = s.loop->Tick(s.local);
        }
        s.last_game_call_us.store(NowUs(), std::memory_order_relaxed);
        switch (r.kind) {
        case TickKind::Run:
            s.current = r.inputs;
            s.have_frame = true;
            SetStatus(s, s.loop->StatusLine());
            return;
        case TickKind::Ended:
            Finish(s);
            return;
        case TickKind::Handshaking:
        case TickKind::Wait: {
            const auto now = std::chrono::steady_clock::now();
            if (now - s.last_wait_log > std::chrono::seconds(5)) {
                s.last_wait_log = now;
                LOG_INFO(Lib_Pad, "jstars netplay: {}",
                         r.kind == TickKind::Handshaking ? "waiting for the other player"
                                                         : "waiting for the other player's input");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            s.last_game_call_us.store(NowUs(), std::memory_order_relaxed);
            break;
        }
        }
    }
}

} // namespace

bool Enabled() {
    static const bool on = [] {
        auto& s = Get();
        s.opt = ParseOptions();
        return s.opt.on;
    }();
    return on;
}

void OnPadRead(int player, bool boundary, OrbisPadData* data, int count) {
    if (!Enabled()) {
        return;
    }
    if (data == nullptr || count < 0) {
        count = 0;
    }
    auto& s = Get();
    if (player == 0 && count > 0) {
        s.local = ToInput(data[count - 1]);
    }
    if (s.opt.window > 0) {
        // Resim mode: the boundary hook runs the match after this read returns.
        if (!s.resim_attached) {
            if (s.phase != Phase::Off) {
                LOG_ERROR(Lib_Pad, "jstars netplay: JSTARS_NETPLAY_WINDOW needs the pad read "
                                   "through the boundary thunk; netplay is off");
                s.phase = Phase::Off;
            }
            return;
        }
        if (boundary) {
            tl_boundary = true;
            tl_player = player;
        }
        if (s.phase == Phase::Linked && s.have_frame && count > 0 && (player == 0 || player == 1)) {
            Apply(s.current[player], data, count);
        }
        return;
    }
    if (boundary) {
        if (s.phase == Phase::Setup) {
            s.phase = Setup(s) ? Phase::Linked : Phase::Off;
        }
        if (s.phase == Phase::Linked) {
            Step(s);
        } else if (s.phase == Phase::Ended && s.loop) {
            std::lock_guard lk(s.loop_mutex);
            s.loop->Poll(); // answer the other PC, resend the end notice
        }
    }
    if (s.phase == Phase::Linked && s.have_frame && count > 0 && (player == 0 || player == 1)) {
        Apply(s.current[player], data, count);
    }
}

namespace {

// The match as seen by the resim driver: same socket, handshake and keep-alive as delay-based.
class LinkSource final : public Resim::RequestSource {
public:
    Kind Next(const Netcore::Input8& local, std::vector<Netcore::Request>& out) override {
        auto& s = Get();
        out.clear();
        if (s.phase == Phase::Setup) {
            s.phase = Setup(s) ? Phase::Linked : Phase::Off;
        }
        if (s.phase == Phase::Off || !s.loop) {
            return Kind::Ended;
        }
        s.last_game_call_us.store(NowUs(), std::memory_order_relaxed);
        if (s.phase == Phase::Ended) {
            std::lock_guard lk(s.loop_mutex);
            s.loop->Poll(); // answer the other PC, resend the end notice
            return Kind::Ended;
        }
        TickKind k;
        {
            std::lock_guard lk(s.loop_mutex);
            k = s.loop->TickRequests(local, out);
        }
        s.last_game_call_us.store(NowUs(), std::memory_order_relaxed);
        switch (k) {
        case TickKind::Run:
            SetStatus(s, s.loop->StatusLine());
            return Kind::Requests;
        case TickKind::Wait:
            return Kind::Wait;
        case TickKind::Handshaking:
            return Kind::Handshaking;
        case TickKind::Ended:
            Finish(s);
            return Kind::Ended;
        }
        return Kind::Ended;
    }
    void SetChecksum(Netcore::Frame frame, u64 value, std::span<const u64> regions) override {
        auto& s = Get();
        if (!s.loop) {
            return;
        }
        ChecksumResult c;
        c.value = value;
        c.region_count = static_cast<int>(std::min<size_t>(regions.size(), Netcore::kMaxRegions));
        for (int i = 0; i < c.region_count; ++i) {
            c.regions[static_cast<size_t>(i)] = regions[static_cast<size_t>(i)];
        }
        std::lock_guard lk(s.loop_mutex);
        s.loop->SetChecksum(frame, c);
    }
    void Abort(const std::string& reason) override {
        auto& s = Get();
        if (!s.loop) {
            LOG_ERROR(Lib_Pad, "jstars netplay: {}", reason);
            SetStatus(s, reason);
            s.phase = Phase::Off;
            return;
        }
        {
            std::lock_guard lk(s.loop_mutex);
            s.loop->Fail(reason);
        }
        if (s.phase == Phase::Linked) {
            Finish(s);
        }
    }
    std::string EndText() const override {
        auto& s = Get();
        if (!s.loop) {
            return "Netplay could not start (see the log).";
        }
        std::lock_guard lk(s.loop_mutex);
        return s.loop->End().message;
    }
};

} // namespace

int ResimWindow() {
    return Enabled() ? Get().opt.window : 0;
}

void AttachResim() {
    Get().resim_attached = true;
}

Resim::RequestSource& ResimSource() {
    static LinkSource source;
    return source;
}

bool TakeBoundary(int* player) {
    const bool b = tl_boundary;
    tl_boundary = false;
    if (player != nullptr) {
        *player = tl_player;
    }
    return b;
}

Netcore::Input8 LocalInput() {
    return Get().local;
}

void SetFrameInputs(const Netcore::InputFrame& inputs) {
    auto& s = Get();
    s.current = inputs;
    s.have_frame = true;
}

void ApplyInput(const Netcore::Input8& in, OrbisPadData* data, int count) {
    if (data != nullptr && count > 0) {
        Apply(in, data, count);
    }
}

std::string StatusLine() {
    auto& s = Get();
    std::lock_guard lk(s.status_mutex);
    return s.status;
}

} // namespace JStars::Net::GameLink
