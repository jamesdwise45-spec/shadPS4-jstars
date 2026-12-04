// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <chrono>
#include <cstring>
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
#include "common/singleton.h"
#include "common/thread.h"
#include "core/cpu_patches.h"
#include "core/libraries/pad/pad.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "core/linker.h"
#include "input/controller.h"
#include "jstars/frame_clock.h"
#include "jstars/m0/m0_internal.h"
#include "jstars/net/det_time.h"
#include "jstars/net/diverge.h"
#include "jstars/net/fixed_layout.h"
#include "jstars/net/media_gate.h"
#include "jstars/net/pace.h"
#include "jstars/net/voice_agree.h"
#include "jstars/net/game_link.h"
#include "jstars/pad_script.h"
#include "jstars/net/handshake.h"
#include "jstars/net/host_loop.h"
#include "jstars/net/join_code.h"
#include "jstars/net/load_sync.h"
#include "jstars/net/state_sync.h"
#include "jstars/net/udp_transport.h"
#include "jstars/mode/mode.h"
#include "jstars/resim/resim_driver.h"
#include "jstars/resim/rewind_common.h"

#ifdef _WIN32
#include <windows.h>
#endif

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
    bool state_sync = true;   // JSTARS_NETPLAY_STATE_SYNC=0 turns it off (A/B runs)
    std::string seed_list;    // JSTARS_NETPLAY_SEED_LIST=<file>; empty = compiled-in v1.02 list
    bool sync_m0 = false;     // JSTARS_NETPLAY_SYNC_M0=1: also check the JSTARS_M0_HASH parts
    int sync_every = 60;      // JSTARS_NETPLAY_SYNC_EVERY=<frames>; 0 = no sync check
    bool det_time = false;    // JSTARS_NETPLAY_DET_TIME=1
    s64 det_period_us = JStars::Net::DetTime::kDefaultPeriodUs;
    // Test-only network impairment (udp_transport.h): JSTARS_NETPLAY_TEST_LAG_MS / _LOSS_PCT / _SEED.
    s64 test_lag_us = 0;
    double test_loss_pct = 0;
    u64 test_seed = 0;
    bool test_lag_resim_only = false; // JSTARS_NETPLAY_TEST_LAG_WHEN=resim: impairment only while predicting
    int max_delay = 0; // JSTARS_NETPLAY_MAX_DELAY=<frames>: cap the adaptive input delay (0 = default)
    // Latency switches (netplay only, all on by default; =0 turns one off for A/B runs):
    bool pace = true;       // JSTARS_NETPLAY_PACE: time sync slews the vblank period (pace.h)
    bool event_wait = true; // JSTARS_NETPLAY_EVENT_WAIT: waits for the other PC's input wake on the socket event
    int resend_us = 8000;   // JSTARS_NETPLAY_RESEND_US: mid-frame resend of unacknowledged inputs (0 = off)
    bool fast_slew = false; // JSTARS_NETPLAY_FAST_SLEW=1: up to 4.5 % slew while >= 1 frame apart (default:
                            // +1 % when behind, -0.5 % when ahead)
    double hold_ahead = 3;  // JSTARS_NETPLAY_HOLD=<frames>: hold one boundary when this far ahead for 60 frames
    bool keep_presses = true; // JSTARS_NETPLAY_KEEP_PRESSES: a delay drop moves a press one frame instead of eating it
    int save_gap = 1;       // JSTARS_NETPLAY_SAVE_GAP: sparse_max_gap (1 = save every predicted frame; 0 = netcore 4)
    bool rx_thread = true;  // JSTARS_NETPLAY_RX_THREAD: receive thread stamps each packet on arrival
    bool suggest = true;    // JSTARS_NETPLAY_SUGGEST: send new presses between boundaries as provisional input
};

constexpr s64 kWaitTimeoutUs = 2000; // event wait: wake at least this often (sends, timeouts, the load gate)

enum class Phase { Setup, Linked, Ended, Off };

struct State {
    Options opt;
    Phase phase = Phase::Setup;
    UdpTransport udp;
    std::unique_ptr<HostLoop> loop;
    Netcore::InputFrame current{}; // inputs of the frame being simulated
    Netcore::Input8 local{};       // this PC's pad 1, latest read
    int64_t resim_run_frame = 0;   // resim: the frame of the newest Run (OnResimRun)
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
    int pred_limit = -1; // SetPredictionLimit (resim mode); applied when the loop is created
    std::unique_ptr<StateSync> sync;
    bool det_time_logged = false;
    // Load sync (load_sync.h): the frame barrier and the per-frame load-progress exchange. Null when off.
    std::unique_ptr<LoadSync::Barrier> load_barrier;
    std::unique_ptr<LoadSync::Exchange> load_x;
    int load_mode = 0;
    LoadSync::BarrierStats load_logged{}; // stats at the last summary line
    s32 load_window_start = 0;
    u64 load_timeout_logs = 0;
    u64 load_blocked_logs = 0;
    bool load_first_logged = false;
    bool load_degraded = false;
    u64 agree_waits = 0, agree_catchups = 0, agree_timeouts = 0;
    s64 agree_wait_us = 0;
    // Divergence finder (diverge.h): JSTARS_DIVERGE_DIR.
    bool diverge_tried = false;
    std::unique_ptr<Diverge::Writer> diverge;
    std::vector<uint32_t> diverge_dumps;
    u64 diverge_from = 0, diverge_to = UINT64_MAX;
    u64 media_windows_logged = 0;
    // Latency counters (LogLatency).
    u64 waits = 0, waits_woken = 0; // waits for the other PC's input; woken by an arriving datagram
    s64 wait_us = 0;
    s64 wait_max_us = 0;
    u64 latency_runs = 0;           // first runs since the last latency line
    std::atomic<u64> local_bytes{0}; // s.local as 8 bytes, for the keep-alive thread (suggestions)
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
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_STATE_SYNC"); v2 != nullptr && v2[0] == '0') {
        o.state_sync = false;
    }
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_SEED_LIST"); v2 != nullptr && *v2 != '\0') {
        o.seed_list = v2;
    }
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_SYNC_M0"); v2 != nullptr && v2[0] == '1') {
        o.sync_m0 = true;
    }
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_SYNC_EVERY"); v2 != nullptr && *v2 != '\0') {
        o.sync_every = std::clamp(static_cast<int>(std::strtol(v2, nullptr, 10)), 0, 100000);
    }
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_DET_TIME"); v2 != nullptr && v2[0] == '1') {
        o.det_time = true;
    }
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_DET_TIME_US"); v2 != nullptr && *v2 != '\0') {
        o.det_period_us = std::clamp<s64>(std::strtoll(v2, nullptr, 10), 1000, 1000000);
    }
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_TEST_LAG_MS"); v2 != nullptr && *v2 != '\0') {
        o.test_lag_us = std::clamp<s64>(std::strtoll(v2, nullptr, 10), 0, 2000) * 1000;
    }
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_TEST_LOSS_PCT"); v2 != nullptr && *v2 != '\0') {
        o.test_loss_pct = std::clamp(std::strtod(v2, nullptr), 0.0, 50.0);
    }
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_TEST_SEED"); v2 != nullptr && *v2 != '\0') {
        o.test_seed = std::strtoull(v2, nullptr, 0);
    }
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_TEST_LAG_WHEN"); v2 != nullptr && std::string_view(v2) == "resim") {
        o.test_lag_resim_only = true;
    }
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_MAX_DELAY"); v2 != nullptr && *v2 != '\0') {
        o.max_delay = std::clamp(static_cast<int>(std::strtol(v2, nullptr, 10)), 1, 8);
    }
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_PACE"); v2 != nullptr && v2[0] == '0') {
        o.pace = false;
    }
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_EVENT_WAIT"); v2 != nullptr && v2[0] == '0') {
        o.event_wait = false;
    }
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_RESEND_US"); v2 != nullptr && *v2 != '\0') {
        o.resend_us = std::clamp(static_cast<int>(std::strtol(v2, nullptr, 10)), 0, 50000);
    }
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_FAST_SLEW"); v2 != nullptr && v2[0] == '1') {
        o.fast_slew = true;
    }
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_HOLD"); v2 != nullptr && *v2 != '\0') {
        o.hold_ahead = std::clamp(std::strtod(v2, nullptr), 0.0, 30.0);
    }
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_KEEP_PRESSES"); v2 != nullptr && v2[0] == '0') {
        o.keep_presses = false;
    }
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_SAVE_GAP"); v2 != nullptr && *v2 != '\0') {
        o.save_gap = std::clamp(static_cast<int>(std::strtol(v2, nullptr, 10)), 0, 16);
    }
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_RX_THREAD"); v2 != nullptr && v2[0] == '0') {
        o.rx_thread = false;
    }
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_SUGGEST"); v2 != nullptr && v2[0] == '0') {
        o.suggest = false;
    }
    LOG_INFO(Lib_Pad,
             "jstars netplay: latency switches: vblank pacing by time sync {} (JSTARS_NETPLAY_PACE; slew {}, "
             "JSTARS_NETPLAY_FAST_SLEW), hold when {:.0f}+ frames ahead (JSTARS_NETPLAY_HOLD, 0 = off), event wait {} "
             "(JSTARS_NETPLAY_EVENT_WAIT), receive thread {} (JSTARS_NETPLAY_RX_THREAD), mid-frame resend {} "
             "(JSTARS_NETPLAY_RESEND_US={}), input suggestions {} (JSTARS_NETPLAY_SUGGEST), keep presses on a delay "
             "drop {} (JSTARS_NETPLAY_KEEP_PRESSES), save gap {} (JSTARS_NETPLAY_SAVE_GAP)",
             o.pace ? "on" : "OFF", o.fast_slew ? "up to 4.5 %" : "+1 % / -0.5 %", o.hold_ahead,
             o.event_wait ? "on" : "OFF", o.rx_thread ? "on" : "OFF", o.resend_us > 0 ? "on" : "OFF", o.resend_us,
             o.suggest ? "on" : "OFF", o.keep_presses ? "on" : "OFF", o.save_gap);
    // Movie clock (media_gate.h): resim mode opens the movie window on first runs only (never on a re-run frame).
    MediaGate::SetFrame(JStars::FrameClock::Frame(), u64(o.det_period_us));
    {
        const auto layout = FixedLayout::FromEnv();
        LOG_INFO(Lib_Pad,
                 "jstars netplay: determinism switches: fixed layout {} (floor {:#x}), wall clock {} (epoch {} s, "
                 "UTC), movie frame clock {}",
                 layout.on ? "on" : "off", layout.floor, DetTime::WallOn() ? "on" : "off",
                 DetTime::WallEpochUs() / 1'000'000, MediaGate::On() ? "on" : "off");
    }
    // Deterministic main-thread time: switched on here (first pad read), used from the next boundary on.
    DetTime::Configure(o.det_time, o.det_period_us, DetTime::kDefaultBaseUs);
    if (o.det_time) {
        LOG_WARNING(Lib_Pad,
                    "jstars netplay: frame-derived process time on the main thread (JSTARS_NETPLAY_DET_TIME=1, "
                    "{} us per frame, base {} us); other threads keep the real clock",
                    o.det_period_us, DetTime::kDefaultBaseUs);
    }
    return o;
}

// ---- state sync glue: guest memory as the sync sees it (guest address == host address) ----

#ifdef _WIN32
bool HostAccessible(u64 addr, u64 size, bool write) {
    while (size != 0) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof mbi) == 0 ||
            mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) {
            return false;
        }
        const DWORD p = mbi.Protect & 0xFF;
        const bool readable = p == PAGE_READONLY || p == PAGE_READWRITE || p == PAGE_WRITECOPY ||
                              p == PAGE_EXECUTE_READ || p == PAGE_EXECUTE_READWRITE ||
                              p == PAGE_EXECUTE_WRITECOPY;
        const bool writable = p == PAGE_READWRITE || p == PAGE_EXECUTE_READWRITE;
        if (!(write ? writable : readable)) {
            return false;
        }
        const u64 end = reinterpret_cast<u64>(mbi.BaseAddress) + mbi.RegionSize;
        const u64 n = std::min<u64>(end - addr, size);
        addr += n;
        size -= n;
    }
    return true;
}
#endif

bool GuestRead(u64 addr, void* dst, size_t n) {
    if (addr == 0 || addr + n < addr) {
        return false;
    }
#ifdef _WIN32
    // Readable ranges seen this frame (VirtualQuery is slow over the emulator's huge reservation: answering every
    // small read with it cost the main thread ~35 ms per fight frame, pair run 20261204-033424). A range that gets
    // protected later in the frame (GPU tracking) faults into the emulator's handler like a game read would.
    struct Readable {
        u64 lo, hi;
    };
    thread_local u64 cache_frame = UINT64_MAX;
    thread_local std::vector<Readable> cache;
    const u64 frame = JStars::FrameClock::Frame();
    if (frame != cache_frame) {
        cache_frame = frame;
        cache.clear();
    }
    for (const Readable& r : cache) {
        if (addr >= r.lo && addr + n <= r.hi) {
            std::memcpy(dst, reinterpret_cast<const void*>(addr), n);
            return true;
        }
    }
    if (HostAccessible(addr, n, false)) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof mbi) != 0) {
            const u64 lo = reinterpret_cast<u64>(mbi.BaseAddress);
            const u64 hi = lo + mbi.RegionSize;
            if (addr + n <= hi) {
                if (cache.size() >= 64) {
                    cache.erase(cache.begin());
                }
                cache.push_back({lo, hi});
            }
        }
        std::memcpy(dst, reinterpret_cast<const void*>(addr), n);
        return true;
    }
#endif
    // Not host-readable as is (protected for tracking, or backed elsewhere): the M0 reader knows the backing.
    JStars::M0::ReadGuest(addr, static_cast<u8*>(dst), n);
    return true;
}

bool GuestWrite(u64 addr, const void* src, size_t n) {
#ifdef _WIN32
    if (addr == 0 || addr + n < addr || !HostAccessible(addr, n, true)) {
        return false;
    }
    std::memcpy(reinterpret_cast<void*>(addr), src, n);
    return true;
#else
    (void)addr;
    (void)src;
    (void)n;
    return false;
#endif
}

bool ModuleBase(const std::string& mod, u64& base) {
    auto* linker = Common::Singleton<Core::Linker>::Instance();
    for (s32 i = 0;; ++i) {
        Core::Module* m = linker->GetModule(i);
        if (m == nullptr) {
            return false;
        }
        if (m->name == mod || m->file.stem().string() == mod || m->file.filename().string() == mod) {
            base = m->GetBaseAddress();
            return true;
        }
    }
}

bool ReadTextFile(const std::string& path, std::string& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return false;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    out = ss.str();
    return true;
}

// The item list: compiled-in v1.02, or JSTARS_NETPLAY_SEED_LIST; plus the M0 hash parts on request.
bool LoadSyncItems(const Options& o, std::vector<SyncItem>& items) {
    std::string err;
    if (o.seed_list.empty()) {
        items = DefaultItemsV102();
        LOG_INFO(Lib_Pad, "jstars netplay: state sync items: compiled-in v1.02 list ({} items)",
                 items.size());
    } else {
        std::string text;
        if (!ReadTextFile(o.seed_list, text)) {
            LOG_ERROR(Lib_Pad, "jstars netplay: cannot read JSTARS_NETPLAY_SEED_LIST {}; state sync off",
                      o.seed_list);
            return false;
        }
        if (!ParseItemList(text, items, err)) {
            LOG_ERROR(Lib_Pad, "jstars netplay: {}: {}; state sync off", o.seed_list, err);
            return false;
        }
        LOG_INFO(Lib_Pad, "jstars netplay: state sync items from {} ({} items)", o.seed_list,
                 items.size());
    }
    if (o.sync_m0) {
        const char* m0 = std::getenv("JSTARS_M0_HASH");
        std::string text;
        std::vector<SyncItem> more;
        if (m0 == nullptr || !ReadTextFile(m0, text) || !ParseItemList(text, more, err)) {
            LOG_ERROR(Lib_Pad, "jstars netplay: JSTARS_NETPLAY_SYNC_M0=1 needs a readable "
                               "JSTARS_M0_HASH list {}",
                      err);
        } else {
            const size_t n = AppendCheckItems(items, more);
            LOG_INFO(Lib_Pad, "jstars netplay: sync check also hashes {} M0 parts from {}", n, m0);
        }
    }
    return true;
}

void SyncLog(StateSync::Level l, const std::string& msg) {
    switch (l) {
    case StateSync::Level::Info:
        LOG_INFO(Lib_Pad, "jstars netplay: [clock frame {}] {}", JStars::FrameClock::Frame(), msg);
        break;
    case StateSync::Level::Warning:
        LOG_WARNING(Lib_Pad, "jstars netplay: [clock frame {}] {}", JStars::FrameClock::Frame(), msg);
        break;
    case StateSync::Level::Error:
        LOG_ERROR(Lib_Pad, "jstars netplay: [clock frame {}] {}", JStars::FrameClock::Frame(), msg);
        break;
    }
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
// Suggestions: the pad state of the newest boundary read (pad scripts included) plus any button the real pad has
// pressed since. Only new presses are suggested early; releases and sticks wait for the next boundary.
Netcore::Input8 LivePad(State& s) {
    const u64 v = s.local_bytes.load(std::memory_order_relaxed);
    u8 b[8];
    std::memcpy(b, &v, 8);
    Netcore::Input8 in = Netcore::Input8::FromBytes(b);
    auto* pad = (*Common::Singleton<Input::GameControllers>::Instance())[0];
    if (pad != nullptr) {
        const u32 live = static_cast<u32>(pad->ReadState().buttonsState) & 0xFFFF;
        in.buttons = static_cast<u16>(in.buttons | live);
    }
    return in;
}

bool Setup(State& s) {
    std::string err;
    UdpConfig cfg;
    cfg.port = s.opt.role == Role::Host ? s.opt.port : 0;
    cfg.online = s.opt.online;
    if (!s.udp.Open(cfg, &err)) {
        LOG_ERROR(Lib_Pad, "jstars netplay: could not open the network port: {}", err);
        return false;
    }
    if (s.opt.test_lag_us > 0 || s.opt.test_loss_pct > 0) {
        const u64 seed = s.opt.test_seed != 0 ? s.opt.test_seed
                                              : (s.opt.role == Role::Host ? 0x5151ull : 0x7373ull);
        if (!s.opt.test_lag_resim_only) {
            s.udp.SetTestImpairment(s.opt.test_lag_us, s.opt.test_loss_pct, seed);
        }
        LOG_WARNING(Lib_Pad,
                    "jstars netplay: TEST network impairment {}: every received packet held {} ms, {:.1f} % of sent "
                    "packets dropped (JSTARS_NETPLAY_TEST_LAG_MS / _LOSS_PCT; seed {:#x})",
                    s.opt.test_lag_resim_only ? "while predicting" : "on", s.opt.test_lag_us / 1000,
                    s.opt.test_loss_pct, seed);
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
    lc.resend_unacked_us = s.opt.resend_us;
    Pace::Global().SetEnabled(s.opt.pace);
    lc.time_sync_max_fast = 0.01;  // behind: up to 1 % faster
    lc.time_sync_max_slow = 0.005; // ahead: up to 0.5 % slower
    lc.time_sync_far_max = s.opt.fast_slew ? 0.045 : 0.0;
    lc.hold_ahead_frames = s.opt.hold_ahead;
    lc.keep_dropped_presses = s.opt.keep_presses;
    lc.sparse_max_gap = s.opt.save_gap;
    lc.suggestions = s.opt.suggest;
    if (s.opt.rx_thread) {
        lc.arrival_time = s.udp.StartReceiveThread();
        if (!lc.arrival_time) {
            LOG_WARNING(Lib_Pad, "jstars netplay: the receive thread could not start; reading the socket at frames");
        }
    }
    if (s.opt.window > 0) {
        lc.min_delay = 1;
    }
    if (s.opt.max_delay > 0) {
        lc.max_delay = std::max(lc.min_delay, s.opt.max_delay);
        LOG_INFO(Lib_Pad, "jstars netplay: input delay capped at {} frames (JSTARS_NETPLAY_MAX_DELAY)", lc.max_delay);
    }
    HostLoopHooks hooks;
    hooks.now_us = &NowUs;
    hooks.adopter = s.opt.role == Role::Host ? &s.udp : nullptr;
    // Start-state sync + sync check (delay-based only; the resim driver has its own frame boundaries).
    if (s.opt.state_sync && s.opt.window == 0) {
        StateSyncConfig sc;
        if (LoadSyncItems(s.opt, sc.items)) {
            sc.host = s.opt.role == Role::Host;
            sc.nonce = info.session_nonce;
            sc.peer_address = lc.peer_address;
            sc.check_interval = s.opt.sync_every;
            GuestAccess g;
            g.module_base = &ModuleBase;
            g.read = &GuestRead;
            g.write = &GuestWrite;
            s.sync = std::make_unique<StateSync>(std::move(sc), s.udp, std::move(g), &SyncLog);
            hooks.sync = s.sync.get();
        }
    } else if (s.opt.state_sync) {
        LOG_WARNING(Lib_Pad, "jstars netplay: state sync is delay-based only; off with JSTARS_NETPLAY_WINDOW");
    }
    // Load sync: hold each frame until the loader threads are quiet, compare load progress with the other PC.
    const LoadSync::Config& lcfg = LoadSync::GlobalConfig();
    if (LoadSync::Tracker* tracker = LoadSync::GlobalTracker(); tracker != nullptr && lcfg.mode > 0) {
        s.load_mode = lcfg.mode;
        s.load_barrier = std::make_unique<LoadSync::Barrier>(lcfg.barrier, *tracker);
        LoadSync::ExchangeConfig xc;
        xc.nonce = info.session_nonce;
        xc.peer_address = lc.peer_address;
        s.load_x = std::make_unique<LoadSync::Exchange>(xc, s.udp, [](bool warning, const std::string& m) {
            if (warning) {
                LOG_WARNING(Lib_Pad, "jstars netplay: [clock frame {}] {}", JStars::FrameClock::Frame(), m);
            } else {
                LOG_INFO(Lib_Pad, "jstars netplay: [clock frame {}] {}", JStars::FrameClock::Frame(), m);
            }
        });
        hooks.extra_packet = [&s](const uint8_t* p, size_t n, int64_t now) {
            if (!LoadSync::IsLoadPacket(p, n)) {
                return false;
            }
            if (s.load_x) {
                s.load_x->OnPacket(p, n, now); // under loop_mutex (the host loop's Tick / Poll)
            }
            return true;
        };
        LOG_INFO(Lib_Pad,
                 "jstars netplay: load sync on (JSTARS_NETPLAY_LOAD_SYNC={}, {}): settle {} us, cap {} ms, ticker "
                 "passes {}; tracking {}",
                 lcfg.mode, lcfg.mode == 2 ? "agreed release" : "barrier + compare", lcfg.barrier.settle_us,
                 lcfg.barrier.max_wait_us / 1000,
                 lcfg.barrier.ticker_pass ? (lcfg.barrier.pass_every_frame ? "every frame" : "after file I/O") : "off",
                 tracker->Describe());
    } else {
        LOG_INFO(Lib_Pad, "jstars netplay: load sync off (JSTARS_NETPLAY_LOAD_SYNC=0)");
    }
    // Sync check: needs the fight-state region list; until then only the inputs are compared.
    lc.disconnect_ms = 8000; // the other copy may be busy loading for a few seconds
    s.loop = std::make_unique<HostLoop>(lc, s.udp, std::move(hooks));
    if (s.pred_limit >= 0) {
        s.loop->SetPredictionLimit(s.pred_limit);
    }
    // Keeps answering the other PC while this game is not reading the pad (loading, saving),
    // so a long load is not mistaken for a lost connection.
    // With the mid-frame resend on it also wakes every 4 ms (high-resolution timer) while the game runs and resends
    // this PC's unacknowledged inputs once they are resend_us old, so one lost packet costs ~8 ms, not a whole frame.
    s.keepalive = std::thread([&s] {
        const bool resend = s.opt.resend_us > 0;
        Common::SetCurrentThreadName("jstars:NetKeepAlive");
        for (;;) {
            if (resend || s.opt.suggest) {
                Common::AccurateSleep(std::chrono::microseconds(4000), nullptr, false);
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            if (NowUs() - s.last_game_call_us.load(std::memory_order_relaxed) < 20000) {
                if (resend || s.opt.suggest) {
                    std::unique_lock lk(s.loop_mutex, std::try_to_lock); // never hold up the game thread
                    if (lk.owns_lock() && s.loop) {
                        if (s.opt.suggest) {
                            s.loop->SuggestLocal(LivePad(s));
                        }
                        if (resend) {
                            s.loop->ResendUnacked();
                        }
                    }
                }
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

// The local input as sent: the pad plus the voice-line agreement byte (voice_agree.h).
Netcore::Input8 WithAux(Netcore::Input8 in) {
    in.aux = Voice::LocalAux();
    return in;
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
    // JSTARS_NETPLAY_DET_TIME=1: sample timestamps follow the frame clock too (newest = the frame's time, older
    // samples 1 ms apart), so a hold/repeat timer driven by them sees the same time on both PCs.
    const u64 frame_us = DetTime::FrameTimeUs();
    for (int k = 0; k < count; ++k) {
        auto& d = data[k];
        if (frame_us != 0) {
            d.timestamp = frame_us - static_cast<u64>(count - 1 - k) * 1000;
        }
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

// After every Tick / TickRequests (caller holds loop_mutex): hand the session's time-sync rate to the present thread.
void ApplyPace(State& s) {
    Pace::Global().SetRate(s.loop->Ended() ? 1.0 : s.loop->RateMultiplier());
}

// The stats line of the latency switches: every 900 first runs, and at the end of the match.
void LogLatency(State& s, bool force) {
    ++s.latency_runs;
    if (!force && s.latency_runs % 30 == 0 && s.latency_runs < 900 && s.loop) {
        // About once a second: the time-sync offset and the applied rate (pair runs show it reaching 0).
        double offset = 0, rate = 1.0;
        {
            std::lock_guard lk(s.loop_mutex);
            offset = s.loop->FrameOffset();
            rate = s.loop->RateMultiplier();
        }
        LOG_INFO(Lib_Pad, "jstars netplay: sync: ahead {:+.2f} frames, rate {:+.3f} % (vblank pacing {})", offset,
                 (rate - 1.0) * 100.0, s.opt.pace ? "on" : "OFF");
        return;
    }
    if (!force && s.latency_runs < 900) {
        return;
    }
    s.latency_runs = 0;
    if (!s.loop) {
        return;
    }
    double offset = 0, rate = 1.0;
    u64 resends = 0, suggested = 0, suggest_used = 0, carried = 0;
    std::string line;
    NetStats ns;
    {
        std::lock_guard lk(s.loop_mutex); // callers never hold it here
        offset = s.loop->FrameOffset();
        rate = s.loop->RateMultiplier();
        if (const Netcore::Session* ses = s.loop->GetSession(); ses != nullptr) {
            resends = ses->Stats().resends;
            suggested = ses->Stats().suggestions_sent;
            suggest_used = ses->Stats().suggested_predictions;
            carried = ses->Stats().carried_presses;
        }
        ns = s.loop->GetNetStats();
        line = s.loop->NetStatsLine();
    }
    const auto ps = Pace::Global().GetStats();
    LOG_INFO(Lib_Pad,
             "jstars netplay: latency: time sync offset {:+.2f} frames, rate {:+.3f} %, vblank pacing {} ({} vblanks "
             "adjusted, {:.1f} ms added, {:.1f} ms removed); {} input waits ({} woken by a packet, {:.1f} ms total, "
             "longest {:.1f} ms, {}); {} mid-frame resends",
             offset, (rate - 1.0) * 100.0, s.opt.pace ? "on" : "OFF", ps.vblanks_adjusted, ps.slowed_ns / 1e6,
             ps.hurried_ns / 1e6, s.waits, s.waits_woken, s.wait_us / 1000.0, s.wait_max_us / 1000.0,
             s.opt.event_wait ? "event wait" : "1 ms sleeps", resends);
    LOG_INFO(Lib_Pad,
             "jstars netplay: latency: {} holds, {} suggestions sent, {} predictions from the other PC's suggestions, "
             "{} presses kept on a delay drop ({} inputs dropped); stats: {}",
             ns.holds, suggested, suggest_used, carried, ns.dropped_inputs, line);
}

// The frame waits for the other PC's input: sleep until a datagram arrives (or kWaitTimeoutUs passed).
void WaitForRemoteInput(State& s) {
    const s64 t0 = NowUs();
    bool woken = false;
    if (s.opt.event_wait && s.udp.IsOpen()) {
        s64 timeout = kWaitTimeoutUs;
        {
            std::lock_guard lk(s.loop_mutex);
            if (const s64 due = s.udp.HeldDueInUs(); due >= 0) {
                timeout = std::min(timeout, due); // TEST lag: held datagrams do not signal the socket
            }
        }
        woken = s.udp.WaitReadable(timeout);
    } else {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const s64 waited = NowUs() - t0;
    ++s.waits;
    s.waits_woken += woken ? 1 : 0;
    s.wait_us += waited;
    s.wait_max_us = std::max(s.wait_max_us, waited);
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
    Pace::Global().Clear();
    LogLatency(s, true);
    Voice::LogStats();
    if (e.region >= 0 && s.opt.window > 0) {
        LOG_WARNING(Lib_Pad,
                    "jstars netplay: first differing checksum part {} = fight item(s) {} (here {:#018x}, other PC "
                    "{:#018x} for the whole frame)",
                    e.region, Resim::Rewind::FightPartNames(e.region, Netcore::kMaxRegions), e.local_value,
                    e.remote_value);
    }
    if (s.sync) {
        std::lock_guard lk(s.loop_mutex);
        const auto& st = s.sync->Stats();
        LOG_INFO(Lib_Pad,
                 "jstars netplay: state sync totals: events {}, seeds sent {} acked {} received {} applied {}, "
                 "frame mismatches {}, timeouts {}, rejects {}, held boundaries {}, checks {} compared {} OK {} "
                 "mismatched {}, first desync frame {} ({})",
                 st.events, st.seeds_sent, st.seeds_acked, st.seeds_received, st.seeds_applied,
                 st.seed_frame_mismatches, st.seed_timeouts, st.seed_rejects, st.holds, st.checks_local,
                 st.checks_compared, st.checks_ok, st.check_mismatches, st.first_desync_frame,
                 st.first_desync_parts);
    }
    if (s.load_barrier) {
        const auto& b = s.load_barrier->Stats();
        LOG_INFO(Lib_Pad,
                 "jstars netplay: load sync totals: {} boundaries, {} held, {} ms waited (max {} ms at frame {}), "
                 "{} ticker passes, {} kicks, {} ticker-blocked, {} timeouts, {} degraded entries",
                 b.boundaries, b.gated, b.total_wait_us / 1000, b.max_wait_us / 1000, b.max_wait_frame, b.passes,
                 b.kicks, b.ticker_blocked, b.timeouts, b.degraded_entries);
        std::lock_guard lk(s.loop_mutex);
        const auto& x = s.load_x->Stats();
        LOG_INFO(Lib_Pad,
                 "jstars netplay: load sync compare: {} frames compared, {} same, {} different (first {}, last {}), "
                 "{} same reads in another order (first {}), {} missing; agreed release: {} waits ({} ms), {} "
                 "catch-ups, {} timeouts",
                 x.compared, x.matched, x.mismatched, x.first_mismatch_frame, x.last_mismatch_frame, x.order_only,
                 x.first_order_frame, x.missing, s.agree_waits, s.agree_wait_us / 1000, s.agree_catchups,
                 s.agree_timeouts);
    }
    if (DetTime::On()) {
        LOG_INFO(Lib_Pad,
                 "jstars netplay: frame-derived time reads {}, base moves {}; main-thread monotonic "
                 "clock_gettime reads (real time) {}, newest at frame {}",
                 DetTime::DeterministicReads(), DetTime::BaseMoves(), DetTime::RealMonotonicReads(),
                 DetTime::LastRealMonotonicFrame());
    }
    if (DetTime::WallOn()) {
        LOG_INFO(Lib_Pad, "jstars netplay: wall clock reads {} (epoch {} s)", DetTime::WallReads(),
                 DetTime::WallEpochUs() / 1'000'000);
    }
    if (MediaGate::On()) {
        const auto& m = MediaGate::GlobalStats();
        LOG_INFO(Lib_Pad,
                 "jstars netplay: movie frame clock: {} movies, {} controller windows ({} timeouts), {} decode "
                 "waits ({} ms, {} timeouts)",
                 m.movies.load(), MediaGate::Global().Windows(), MediaGate::Global().Timeouts(),
                 m.decode_waits.load(), m.decode_wait_us.load() / 1000, m.decode_timeouts.load());
    }
    if (s.loop && s.loop->GetSession() != nullptr && s.opt.window > 0) {
        std::lock_guard lk(s.loop_mutex);
        const auto& st = s.loop->GetSession()->Stats();
        LOG_INFO(Lib_Pad,
                 "jstars netplay: resim session totals: {} frames, {} re-run frames, {} corrections (max depth {}), "
                 "{} saves, {} checksums; predicted remote inputs {} ({} wrong); checkpoints agreed {} (newest "
                 "frame {}), final frame {}",
                 st.frames, st.resim_frames, st.resims, st.max_resim_depth, st.saves, st.checksums,
                 st.predicted_inputs, st.mispredicted_inputs, st.checkpoints_agreed, st.agreed_frame,
                 s.loop->GetSession()->FinalizedFrame());
    }
    if (s.opt.test_lag_us > 0 || s.opt.test_loss_pct > 0) {
        std::lock_guard lk(s.loop_mutex);
        LOG_INFO(Lib_Pad, "jstars netplay: TEST impairment totals: {} packets held, {} dropped",
                 s.udp.Impairment().held, s.udp.Impairment().dropped);
    }
    if (s.diverge) {
        LOG_INFO(Lib_Pad, "jstars netplay: divergence finder: {} frames hashed ({} MiB read)",
                 s.diverge->FramesWritten(), s.diverge->BytesHashed() >> 20);
    }
    SetStatus(s, e.message);
    s.phase = Phase::Ended;
}

// While the load gate holds the main thread: keep answering the other PC (the keep-alive thread stays out of the way
// because last_game_call_us keeps moving).
void KeepLinkAlive(State& s, s64 now, s64& last_poll) {
    if (now - last_poll < 2000) {
        return;
    }
    last_poll = now;
    std::lock_guard lk(s.loop_mutex);
    s.loop->Poll();
    s.last_game_call_us.store(now, std::memory_order_relaxed);
}

// Runs the barrier for `frame` until it opens (bounded inside the barrier).
void HoldForLoaders(State& s, s32 frame) {
    s64 last_poll = NowUs();
    while (s.load_barrier->Step(frame, NowUs()) == LoadSync::Verdict::Hold) {
        KeepLinkAlive(s, NowUs(), last_poll);
        Common::AccurateSleep(std::chrono::microseconds(100), nullptr, false);
    }
    s.last_game_call_us.store(NowUs(), std::memory_order_relaxed);
}

void LogLoadGate(State& s, const LoadSync::Release& rel) {
    auto* tracker = LoadSync::GlobalTracker();
    const auto& st = s.load_barrier->Stats();
    if (rel.gated && !s.load_first_logged) {
        s.load_first_logged = true;
        LOG_INFO(Lib_Pad, "jstars netplay: load sync: first held frame {} ({} reads, {} us, {} ticker passes)",
                 rel.frame, rel.fp.reads, rel.waited_us, rel.passes);
    }
    if (rel.timed_out && (++s.load_timeout_logs <= 10 || s.load_timeout_logs % 100 == 0)) {
        LOG_WARNING(Lib_Pad,
                    "jstars netplay: load sync: frame {} went after {} ms without the loader threads going quiet "
                    "(busy: {}{}); timeout {} of this run",
                    rel.frame, rel.waited_us / 1000,
                    rel.busy_slot >= 0 && tracker != nullptr ? tracker->SlotName(rel.busy_slot) : std::string("none"),
                    rel.in_flight ? ", a file read in flight" : "", st.timeouts);
    }
    if (rel.ticker_blocked && ++s.load_blocked_logs <= 5) {
        LOG_INFO(Lib_Pad, "jstars netplay: load sync: frame {}: the ticker was blocked mid-pass, frame let go after {} us",
                 rel.frame, rel.waited_us);
    }
    if (s.load_barrier->Degraded() != s.load_degraded) {
        s.load_degraded = s.load_barrier->Degraded();
        LOG_WARNING(Lib_Pad, "jstars netplay: load sync: {} at frame {}",
                    s.load_degraded ? "timeouts in a row, cap lowered to the degraded wait" : "back to the normal cap",
                    rel.frame);
    }
    // One summary line per 300 frames with held frames in them.
    if (rel.frame - s.load_window_start >= 300) {
        const auto& l = s.load_logged;
        if (st.gated != l.gated) {
            LOG_INFO(Lib_Pad,
                     "jstars netplay: load sync: frames {}-{}: {} held, {} ms waited (max so far {} ms at frame {}), "
                     "{} ticker passes, {} timeouts",
                     s.load_window_start, rel.frame, st.gated - l.gated, (st.total_wait_us - l.total_wait_us) / 1000,
                     st.max_wait_us / 1000, st.max_wait_frame, st.passes - l.passes, st.timeouts - l.timeouts);
        }
        s.load_logged = st;
        s.load_window_start = rel.frame;
    }
}

// Agreed release (JSTARS_NETPLAY_LOAD_SYNC=2): the frame goes once the other PC's fingerprint for it is here and this
// PC has finished at least as many reads; late local reads are counted into the frame by running the barrier again.
void AgreeRelease(State& s, s32 frame, LoadSync::FrameReport rep) {
    const s64 t0 = NowUs();
    const s64 deadline = t0 + s64(LoadSync::GlobalConfig().strict_wait_ms) * 1000;
    auto* tracker = LoadSync::GlobalTracker();
    bool waited = false;
    for (;;) {
        const s64 now = NowUs();
        LoadSync::Agree a;
        {
            std::lock_guard lk(s.loop_mutex);
            s.loop->Poll();
            s.load_x->Poll(now);
            a = LoadSync::Decide(rep, s.load_x->Remote(frame));
        }
        s.last_game_call_us.store(now, std::memory_order_relaxed);
        if (a == LoadSync::Agree::Go) {
            break;
        }
        waited = true;
        if (now >= deadline) {
            if (++s.agree_timeouts <= 10) {
                LOG_WARNING(Lib_Pad, "jstars netplay: load sync: frame {}: no agreement after {} ms ({}); frame goes",
                            frame, (now - t0) / 1000,
                            a == LoadSync::Agree::Wait ? "no report from the other PC"
                                                       : "the other PC finished more reads");
            }
            break;
        }
        if (a == LoadSync::Agree::CatchUp && tracker != nullptr) {
            const LoadSync::Sample cur = tracker->Read();
            if (cur.reads_done > s.load_barrier->Last().total_reads || cur.reads_in_flight > 0) {
                ++s.agree_catchups;
                s.load_barrier->Reopen();
                HoldForLoaders(s, frame);
                rep.fp = s.load_barrier->Last().fp;
                rep.flags = s.load_barrier->Last().timed_out ? 1 : 0;
                std::lock_guard lk(s.loop_mutex);
                s.load_x->Report(rep, NowUs());
                continue;
            }
        }
        Common::AccurateSleep(std::chrono::microseconds(200), nullptr, false);
    }
    if (waited) {
        ++s.agree_waits;
        s.agree_wait_us += NowUs() - t0;
    }
}

// The load gate for `frame` (about to run): barrier, report, agreed release in mode 2.
void LoadGate(State& s, s32 frame) {
    HoldForLoaders(s, frame);
    const LoadSync::Release& rel = s.load_barrier->Last();
    LoadSync::FrameReport rep;
    rep.frame = frame;
    rep.fp = rel.fp;
    rep.flags = rel.timed_out ? 1 : 0;
    {
        std::lock_guard lk(s.loop_mutex);
        s.load_x->Report(rep, NowUs());
    }
    if (s.load_mode == 2) {
        AgreeRelease(s, frame, rep);
    }
    LogLoadGate(s, s.load_barrier->Last());
}

// ---- divergence finder glue (diverge.h) ----

std::vector<std::string> SplitList(const std::string& text) {
    std::vector<std::string> out;
    std::stringstream ss(text);
    std::string item;
    while (std::getline(ss, item, ',')) {
        if (!item.empty()) {
            out.push_back(item);
        }
    }
    return out;
}

// Writable PT_LOAD segments (.data/.bss) of `mod`, plus every module image (for pointer folding).
void ModuleRanges(const std::vector<std::string>& wanted, std::vector<Diverge::Range>& ranges,
                  std::vector<Diverge::Image>& images) {
    auto* linker = Common::Singleton<Core::Linker>::Instance();
    for (s32 i = 0;; ++i) {
        Core::Module* m = linker->GetModule(i);
        if (m == nullptr) {
            break;
        }
        const std::string fname = m->file.filename().string();
        images.push_back({fname, m->GetBaseAddress(), m->aligned_base_size});
        if (std::find(wanted.begin(), wanted.end(), fname) == wanted.end() &&
            std::find(wanted.begin(), wanted.end(), m->name) == wanted.end()) {
            continue;
        }
        int seg = 0;
        for (const auto& ph : m->elf.GetProgramHeader()) {
            if (ph.p_type != PT_LOAD || (static_cast<u32>(ph.p_flags) & 0x2) == 0 || ph.p_memsz == 0) {
                continue;
            }
            ranges.push_back({fname + ".w" + std::to_string(seg++), m->GetBaseAddress() + ph.p_vaddr, ph.p_memsz});
        }
    }
}

bool DivergeRead(u64 addr, void* dst, size_t n) {
#ifdef _WIN32
    if (!HostAccessible(addr, n, false)) {
        // Protected for write tracking or not committed: the M0 reader knows the backing; unmapped reads as zero.
        std::memset(dst, 0, n);
        JStars::M0::ReadGuest(addr, static_cast<u8*>(dst), n);
        return true;
    }
#endif
    std::memcpy(dst, reinterpret_cast<const void*>(addr), n);
    return true;
}

void OpenDiverge(State& s, u64 frame) {
    const char* dir = std::getenv("JSTARS_DIVERGE_DIR");
    if (dir == nullptr || *dir == '\0') {
        s.diverge_tried = true;
        return;
    }
    // JSTARS_DIVERGE_FIGHT=<object bytes> (1 = 0x2000): also hash the heap objects behind the fight-state items. The
    // finder then opens at the first boundary from JSTARS_DIVERGE_FROM on where at least one item resolves.
    std::vector<Resim::Rewind::ItemRange> fight;
    if (const char* fv = std::getenv("JSTARS_DIVERGE_FIGHT"); fv != nullptr && *fv != '\0' && fv[0] != '0') {
        u64 obj = std::strtoull(fv, nullptr, 0);
        if (obj <= 1) {
            obj = 0x2000;
        }
        u64 from = 0;
        if (const char* v = std::getenv("JSTARS_DIVERGE_FROM"); v != nullptr) {
            from = std::strtoull(v, nullptr, 10);
        }
        if (frame < from) {
            return;
        }
        fight = Resim::Rewind::FightItemRanges(obj);
        // Every item's block (not only the RNG and the timer, which exist before the fighters).
        const size_t blocks = size_t(std::count_if(fight.begin(), fight.end(), [](const auto& r) {
            return r.name.find(".o") == std::string::npos;
        }));
        if (blocks < Resim::Rewind::FightItemCount()) {
            return;
        }
    }
    s.diverge_tried = true;
    const char* mods = std::getenv("JSTARS_DIVERGE_MODULES");
    const std::vector<std::string> wanted = SplitList(mods != nullptr && *mods != '\0' ? mods : "eboot.bin");
    std::vector<Diverge::Range> ranges;
    std::vector<Diverge::Image> images;
    ModuleRanges(wanted, ranges, images);
    std::string err;
    if (const char* extra = std::getenv("JSTARS_DIVERGE_RANGES"); extra != nullptr && *extra != '\0') {
        if (!Diverge::ParseRanges(extra, ranges, err)) {
            LOG_ERROR(Lib_Pad, "jstars netplay: JSTARS_DIVERGE_RANGES: {}", err);
        }
    }
    if (const char* st = std::getenv("JSTARS_DIVERGE_STACK"); st != nullptr && st[0] == '1') {
        const auto* td = Libraries::Kernel::g_curthread;
        if (td != nullptr && td->attr.stackaddr_attr != nullptr) {
            const u64 top = reinterpret_cast<u64>(td->attr.stackaddr_attr) + td->attr.stacksize_attr;
            int marker = 0;
            const u64 sp = reinterpret_cast<u64>(&marker) & ~(Diverge::kPage - 1);
            if (sp < top && top - sp <= 64ull << 20) {
                ranges.push_back({"main_stack", sp, top - sp});
            }
        }
    }
    {
        std::vector<u64> seen;
        for (const auto& r : fight) {
            if (std::find(seen.begin(), seen.end(), r.addr) != seen.end()) {
                continue; // objects shared by several chains (the battle object, ...)
            }
            seen.push_back(r.addr);
            ranges.push_back({r.name, r.addr, r.size});
        }
        if (!fight.empty()) {
            LOG_INFO(Lib_Pad, "jstars netplay: divergence finder: {} fight-state ranges at frame {}", seen.size(),
                     frame);
        }
    }
    if (const char* d = std::getenv("JSTARS_DIVERGE_DUMP_FRAME"); d != nullptr) {
        s.diverge_dumps = Diverge::ParseFrames(d);
    }
    if (const char* v = std::getenv("JSTARS_DIVERGE_FROM"); v != nullptr) {
        s.diverge_from = std::strtoull(v, nullptr, 10);
    }
    if (const char* v = std::getenv("JSTARS_DIVERGE_TO"); v != nullptr) {
        s.diverge_to = std::strtoull(v, nullptr, 10);
    }
    auto w = std::make_unique<Diverge::Writer>();
    if (!w->Open(dir, std::move(ranges), std::move(images), err)) {
        LOG_ERROR(Lib_Pad, "jstars netplay: divergence finder off: {}", err);
        return;
    }
    u64 bytes = 0;
    for (const auto& r : w->Ranges()) {
        bytes += r.size;
        LOG_INFO(Lib_Pad, "jstars netplay: divergence finder range {} {:#x} +{:#x}", r.name, r.base, r.size);
    }
    LOG_INFO(Lib_Pad, "jstars netplay: divergence finder on: {} ranges, {} KiB per frame, writing {}; {} raw dump "
                      "frame(s){}",
             w->Ranges().size(), bytes >> 10, dir, s.diverge_dumps.size(),
             s.diverge_dumps.empty() ? std::string() : " from " + std::to_string(s.diverge_dumps.front()));
    s.diverge = std::move(w);
}

// Every boundary (main thread, after the frame's inputs and the load gate): the movie controllers' window, then the
// page hashes of the state the frame starts from.
void AfterBoundary(State& s, u64 frame, bool diverge = true) {
    Resim::Rewind::SoundProbe(frame); // JSTARS_NETPLAY_SOUNDLOG diagnostic (off by default)
    if (MediaGate::On()) {
        MediaGate::SetFrame(frame, u64(s.opt.det_period_us));
        if (!MediaGate::Global().Open(250'000) && ++s.media_windows_logged <= 10) {
            LOG_WARNING(Lib_Pad, "jstars netplay: frame {}: a movie controller did not finish its pass in 250 ms",
                        frame);
        }
    }
    if (!diverge) {
        return;
    }
    if (!s.diverge_tried && s.phase == Phase::Linked) {
        OpenDiverge(s, frame);
    }
    if (s.diverge && frame >= s.diverge_from && frame <= s.diverge_to) {
        s.diverge->Frame(static_cast<uint32_t>(frame), &DivergeRead);
        if (std::binary_search(s.diverge_dumps.begin(), s.diverge_dumps.end(), static_cast<uint32_t>(frame))) {
            std::string err;
            if (s.diverge->Dump(static_cast<uint32_t>(frame), &DivergeRead, err)) {
                LOG_INFO(Lib_Pad, "jstars netplay: divergence finder: raw dump of frame {} written", frame);
            } else {
                LOG_ERROR(Lib_Pad, "jstars netplay: divergence finder: {}", err);
            }
        }
    }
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
            r = s.loop->Tick(WithAux(s.local));
            ApplyPace(s);
        }
        s.last_game_call_us.store(NowUs(), std::memory_order_relaxed);
        switch (r.kind) {
        case TickKind::Run:
            s.current = r.inputs;
            s.have_frame = true;
            LogLatency(s, false);
            Voice::Install();
            Voice::OnFrame(r.frame, r.inputs[0].aux, r.inputs[1].aux, s.opt.role == Role::Host ? 0 : 1);
            SetStatus(s, s.loop->StatusLine());
            if (s.load_barrier) {
                // Last thing before the game runs the frame: everything loaded so far is finished on both PCs.
                LoadGate(s, static_cast<s32>(r.frame));
            }
            if (!s.det_time_logged && DetTime::DeterministicReads() != 0) {
                s.det_time_logged = true;
                LOG_INFO(Lib_Pad, "jstars netplay: first frame-derived time read answered (frame {})",
                         r.frame);
            }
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
            WaitForRemoteInput(s);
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
        u8 b[8];
        s.local.ToBytes(b);
        u64 v = 0;
        std::memcpy(&v, b, 8);
        s.local_bytes.store(v, std::memory_order_relaxed);
    }
    if (boundary && s.opt.window == 0) {
        // Marks this (the main) thread for the frame-derived clock; no-op unless JSTARS_NETPLAY_DET_TIME=1.
        // Resim mode: OnResimRun sets it from the session frame (re-runs read the same times).
        DetTime::OnBoundary(JStars::FrameClock::Frame());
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
        AfterBoundary(s, JStars::FrameClock::Frame());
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
            ApplyPace(s);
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
    return WithAux(Get().local);
}

void SetFrameInputs(const Netcore::InputFrame& inputs) {
    auto& s = Get();
    s.current = inputs;
    s.have_frame = true;
    // Resim: OnResimRun stored the frame just before (re-runs included: a lower frame is a rewind).
    // The agreement reads the aux bytes of a frame far enough back to be confirmed on both PCs (the
    // prediction never runs more than the window ahead of the confirmed frame), so a predicted aux
    // byte never decides anything and an aux change never costs a re-run.
    Voice::Install();
    {
        const Netcore::Frame lagged = Netcore::Frame(s.resim_run_frame) - Netcore::Frame(s.opt.window + 8);
        Netcore::Input8 a0, a1;
        bool known = false;
        if (lagged >= 0 && s.loop) {
            std::lock_guard lk(s.loop_mutex);
            const Netcore::Session* ses = s.loop->GetSession();
            known = ses != nullptr && ses->ConfirmedInput(lagged, 0, a0) && ses->ConfirmedInput(lagged, 1, a1);
        }
        if (known) {
            Voice::OnFrame(s.resim_run_frame, a0.aux, a1.aux, s.opt.role == Role::Host ? 0 : 1);
        } else {
            Voice::OnFrameUnknown(s.resim_run_frame);
        }
    }
}

void ApplyInput(const Netcore::Input8& in, OrbisPadData* data, int count) {
    if (data != nullptr && count > 0) {
        Apply(in, data, count);
    }
}

void SetPredictionLimit(int frames) {
    auto& s = Get();
    s.pred_limit = frames;
    if (!s.loop) {
        return;
    }
    std::lock_guard lk(s.loop_mutex);
    s.loop->SetPredictionLimit(frames);
    if (s.opt.test_lag_resim_only && (s.opt.test_lag_us > 0 || s.opt.test_loss_pct > 0)) {
        const u64 seed = s.opt.test_seed != 0 ? s.opt.test_seed
                                              : (s.opt.role == Role::Host ? 0x5151ull : 0x7373ull);
        s.udp.SetTestImpairment(frames > 0 ? s.opt.test_lag_us : 0, frames > 0 ? s.opt.test_loss_pct : 0.0,
                                seed + u64(frames));
        LOG_WARNING(Lib_Pad, "jstars netplay: TEST network impairment {}", frames > 0 ? "on" : "off");
    }
}

bool ResimNet(ResimNetInfo* out) {
    auto& s = Get();
    if (!s.loop) {
        return false;
    }
    std::lock_guard lk(s.loop_mutex);
    const Netcore::Session* ses = s.loop->GetSession();
    if (ses == nullptr) {
        return false;
    }
    const auto& st = ses->Stats();
    out->confirmed = ses->ConfirmedFrame();
    out->finalized = ses->FinalizedFrame();
    out->current = ses->CurrentFrame();
    out->agreed = st.agreed_frame;
    out->checkpoints_agreed = st.checkpoints_agreed;
    out->predicted = st.predicted_inputs;
    out->mispredicted = st.mispredicted_inputs;
    out->resims = st.resims;
    out->max_depth = st.max_resim_depth;
    out->delay = ses->InputDelay();
    out->rtt_ms = ses->RttMs(s.opt.role == Role::Host ? 1 : 0);
    out->limit = ses->PredictionLimit();
    out->correction_pending = ses->CorrectionPending();
    return true;
}

void OnResimRun(Netcore::Frame frame, bool resim, bool predicting) {
    auto& s = Get();
    s.resim_run_frame = frame;
    // Session frame f runs as boundary f + 1 of the frame-derived clock (equal on both PCs, re-runs included).
    DetTime::OnBoundary(static_cast<u64>(frame) + 1);
    if (resim) {
        return;
    }
    LogLatency(s, false);
    if (!s.det_time_logged && DetTime::DeterministicReads() != 0) {
        s.det_time_logged = true;
        LOG_INFO(Lib_Pad, "jstars netplay: first frame-derived time read answered (frame {})", frame);
    }
    if (!predicting && s.load_barrier && s.phase == Phase::Linked) {
        // Lockstep (no prediction): the load gate as in delay-based play.
        LoadGate(s, static_cast<s32>(frame));
    }
    AfterBoundary(s, static_cast<u64>(frame) + 1, !predicting);
}

bool GetNetStats(NetStats* out) {
    auto& s = Get();
    if (out == nullptr || !s.loop) {
        return false;
    }
    std::lock_guard lk(s.loop_mutex);
    *out = s.loop->GetNetStats();
    return out->running;
}

std::string NetStatsLine() {
    auto& s = Get();
    if (!s.loop) {
        return {};
    }
    std::lock_guard lk(s.loop_mutex);
    return s.loop->NetStatsLine();
}

void WaitForRemote() {
    auto& s = Get();
    s.last_game_call_us.store(NowUs(), std::memory_order_relaxed);
    WaitForRemoteInput(s);
    s.last_game_call_us.store(NowUs(), std::memory_order_relaxed);
}

std::string StatusLine() {
    auto& s = Get();
    std::lock_guard lk(s.status_mutex);
    return s.status;
}

} // namespace JStars::Net::GameLink
