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

#include <fmt/format.h>

#include "common/logging/log.h"
#include "common/scm_rev.h"
#include "common/singleton.h"
#include "common/thread.h"
#include "core/cpu_patches.h"
#include "core/libraries/pad/pad.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "core/linker.h"
#include "input/controller.h"
#include "jstars/net/readable_cache.h"
#include "jstars/net/perf_steps.h"
#include "jstars/frame_clock.h"
#include "jstars/m0/m0_internal.h"
#include "jstars/m0/safe_copy.h"
#include "jstars/net/audio_gate.h"
#include "jstars/net/audio_ring.h"
#include "jstars/net/cri_clock.h"
#include "jstars/net/det_time.h"
#include "jstars/net/diverge.h"
#include "jstars/net/fixed_layout.h"
#include "jstars/net/media_gate.h"
#include "jstars/net/pace.h"
#include "jstars/net/voice_agree.h"
#include "jstars/net/game_link.h"
#include "jstars/net/glue/autostart_glue.h"
#include "jstars/pad_script.h"
#include "jstars/net/handshake.h"
#include "jstars/net/host_effects.h"
#include "jstars/net/host_loop.h"
#include "jstars/net/join_code.h"
#include "jstars/net/load_sync.h"
#include "jstars/net/glue/match_glue.h"
#include "jstars/net/glue/native_glue.h"
#include "jstars/net/native_local.h"
#include "jstars/resim/battle_camera.h"
#include "jstars/net/match_files.h"
#include "jstars/net/netplay_profile.h"
#include "jstars/net/no_pause.h"
#include "jstars/net/replay_file.h"
#include "jstars/net/session_trace.h"
#include "jstars/net/state_sync.h"
#include "jstars/net/udp_transport.h"
#include "jstars/net/traversal/connect.h"
#include "jstars/net/traversal/ladder_code.h"
#include "jstars/net/traversal/signal.h"
#include "jstars/netcore/hash.h"
#include "jstars/mode/mode.h"
#include "jstars/online/ping_meter.h"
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
    s64 test_jitter_us = 0;  // JSTARS_NETPLAY_TEST_JITTER_MS: received packets held 0..N ms more (with the lag switch)
    s64 test_slow_us = 0;    // JSTARS_NETPLAY_TEST_SLOW_US: busy-wait this long at every frame run (a slow PC)
    int max_delay = 0; // JSTARS_NETPLAY_MAX_DELAY=<frames>: cap the adaptive input delay (0 = default)
    // JSTARS_NETPLAY_PAD_MASK (netcore/pad_mask.h): which prediction differences cost a re-run. 0 (default) = every
    // byte, 1 = ignore unread button bits and stick moves inside the game's deadzone, 2 = also left-stick moves that
    // hold no direction. Only this PC's re-run decision; the inputs themselves stay complete.
    Netcore::PadMask pad_mask = Netcore::PadMask::Exact;
    // Frame-paced guest audio (audio_gate.h): JSTARS_NETPLAY_DET_AUDIO (=1 on; off by default, R-QA-02).
    bool det_audio = false;
    AudioGate::Config audio{};
    int audio_pass = 2;        // JSTARS_NETPLAY_DET_AUDIO_PASS: CRI server passes per boundary (0, 1 after, 2 both)
    bool audio_all = false;    // JSTARS_NETPLAY_DET_AUDIO_ADVANCE=all: every boundary is a game frame of audio
    u32 audio_latency = 2400;  // JSTARS_NETPLAY_DET_AUDIO_LATENCY_MS (default 50) in 48 kHz frames
    // Tester build (netplay_profile.h; the launcher's settings).
    bool host_ip_given = false;  // JSTARS_NETPLAY_HOST_IP was set (online hosting needs it)
    bool has_bind = false;       // JSTARS_NETPLAY_BIND_IP: listen on this adapter only (online)
    NetAddress bind_ip{};
    u64 session_nonce = 0;       // JSTARS_NETPLAY_SESSION=<16 hex>: the launcher's nonce (host), 0 = random
    int end_exit_s = 0;          // JSTARS_NETPLAY_END_EXIT_S: close the game this long after the match ended
    bool tester = false;         // JSTARS_NETPLAY_PROFILE=tester: in-match status line
    // Latency switches (netplay only). Pacing and its two-speed slew are on by default (=0 turns one off, A/B runs): both
    // PCs reach each frame at the same moment, so neither builds up input waits (lockstep) or predictions (resim). The
    // others are off by default (=1 / a value turns one on).
    bool pace = true;       // JSTARS_NETPLAY_PACE: time sync slews the vblank period (pace.h)
    bool event_wait = true;  // JSTARS_NETPLAY_EVENT_WAIT (=0 off): waits for the other PC's input wake on the socket
                             // event (1 ms sleeps averaged 1.4 ms per wait)
    int resend_us = 0;      // JSTARS_NETPLAY_RESEND_US: mid-frame resend of unacknowledged inputs (0 = off; 8000)
    bool fast_slew = true;  // JSTARS_NETPLAY_FAST_SLEW: up to 4.5 % slew while >= 1 frame apart (=0: only +1 % when
                            // behind, -0.5 % when ahead; a 4-frame lead then takes several seconds to close)
    double hold_ahead = 2.5; // JSTARS_NETPLAY_HOLD=<frames>: hold one boundary when this far ahead for 60 frames (at
                            // most once per 60, preferably while this PC's input is idle); 0 = off. A fallback: the
                            // pacing brake normally keeps the lead below it.
    bool keep_presses = false; // JSTARS_NETPLAY_KEEP_PRESSES: a delay drop moves a press one frame instead of eating it
    int save_gap = 0;       // JSTARS_NETPLAY_SAVE_GAP: sparse_max_gap (0 = netcore 4; 1 = save every predicted frame)
    bool rx_thread = false; // JSTARS_NETPLAY_RX_THREAD: receive thread stamps each packet on arrival
    bool suggest = false;   // JSTARS_NETPLAY_SUGGEST: send new presses between boundaries as provisional input
    // Connection ladder (traversal/connect.h): online games find their path before the handshake. JSTARS_NETPLAY_LADDER=0
    // turns it off (then the join code holds one address, as before).
    bool ladder = false;
    bool lobby = false;          // JSTARS_NETPLAY=join:lobby, or host with JSTARS_NETPLAY_SID (a lobby session)
    std::string sid;             // JSTARS_NETPLAY_SID: must equal SessionId(nonce)
    std::string signal_url;      // JSTARS_SIGNAL_URL ("" = no meeting server: the ladder's own steps only)
    std::string signal_token;    // JSTARS_NETPLAY_TOKEN: the lobby member token
    std::string signal_key;      // JSTARS_NETPLAY_KEY: this side's role key (API v1.3), proof for lists, GETs and relay
    std::string stun_server;     // JSTARS_STUN_SERVER (default stun.cloudflare.com:3478)
    bool port_map = true;        // JSTARS_NETPLAY_PORT_MAP=0: no router port mapping while hosting
    std::string status_file;     // JSTARS_NETPLAY_STATUS_FILE (default: net_status.txt next to the join code)
    std::string events_file;     // JSTARS_NETPLAY_EVENTS_FILE: one JSON line about the chosen path ("" = none)
    int desync_items = 0;        // JSTARS_NETPLAY_DESYNC_ITEMS: fight_items.csv ring (frames) for a desync; 0 = off
    // Session replay + event log (session_trace.h): JSTARS_REPLAY_RECORD=1 (the tester profile sets it).
    bool record = false;
    int check_every = 60;        // JSTARS_REPLAY_CHECK_EVERY
    u32 flush_frames = 60;       // JSTARS_REPLAY_FLUSH_FRAMES
    u64 events_max_kb = 2048;    // JSTARS_EVENTS_MAX_KB
    // Replay player: JSTARS_NETPLAY=replay (set at process start from JSTARS_REPLAY=<file>, ApplyReplayEnv).
    bool replay = false;
    std::string replay_path;
    bool replay_stop = false;    // JSTARS_REPLAY_STOP=1: end at the first mismatch
    int replay_exit_s = 5;       // JSTARS_REPLAY_EXIT_S: close the game this long after the replay ended (0 = stay)
    // JSTARS_NETPLAY_NO_PAUSE (no_pause.h; the tester profile defaults it to 1): OPTIONS cleared from this PC's input
    // in the battle scene, so the pause menu never opens in an online fight. Linked matches only (not the replay player).
    bool no_pause = false;
};

constexpr s64 kWaitTimeoutUs = 2000; // event wait: wake at least this often (sends, timeouts, the load gate)

enum class Phase { Setup, Linked, Ended, Off };

struct State {
    Options opt;
    // Read by the main thread at exit (OnExit) while the game thread moves it on.
    std::atomic<Phase> phase{Phase::Setup};
    UdpTransport udp;
    std::unique_ptr<HostLoop> loop;
    Netcore::InputFrame current{}; // inputs of the frame being simulated
    Netcore::Input8 local{};       // this PC's pad 1, latest read
    int64_t resim_run_frame = 0;   // resim: the frame of the newest Run (OnResimRun)
    bool resim_run_predicting = false; // resim: that Run's first run was in the resim phase (the replay's: recorded)
    bool have_frame = false;
    std::mutex status_mutex;
    std::string status;
    std::string path_words;        // the connection type in player words ("same network"), "" before / without the ladder
    std::string last_tech_line;    // the developer status line last logged (LinkStatus)
    int64_t last_tech_log_us = 0;
    std::chrono::steady_clock::time_point last_wait_log{};
    // The host loop is used from the game thread and, while the game does not read the pad
    // (loading, saving), from the keep-alive thread; this lock makes the two take turns.
    std::mutex loop_mutex;
    std::atomic<s64> last_game_call_us{0};
    std::thread keepalive;
    bool resim_attached = false;
    u64 ladder_nonce = 0; // the session nonce the connection ladder used
    int pred_limit = -1; // SetPredictionLimit (resim mode); applied when the loop is created
    double resim_sim_ms = 0, resim_budget_ms = 0; // SetResimCost; applied when the loop is created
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
    // Frame-paced audio (audio_gate.h).
    int boundary_player = -1;   // delay-based: the pad of the boundary read being stepped
    s64 load_gate_frame = -1;   // the frame the load gate ran a CRI server pass for last
    s64 load_prev_frame = -1;   // the frame and pad reader of the previous load gate (fast gate: light boundaries)
    int load_prev_player = -1;
    u64 audio_timeout_logs = 0;
    u64 audio_first_logged = 0;
    // Free-run diagnostics (pairs 094318/094325 and 100504/100512: the join free-ran, the host did not).
    u64 audio_free_episodes_seen = 0;
    u64 audio_free_buffers_seen = 0;
    u64 audio_free_logs = 0;
    s64 audio_prev_step_us = 0;
    u64 audio_prev_pushed = 0, audio_prev_popped = 0, audio_prev_overflows = 0;
    s64 audio_engaged_us = 0;
    u64 audio_engaged_popped = 0;
    // Session files (match_files.h) and the on-screen line.
    // rec is fed from the game thread and written by whichever thread ends the match first (game thread at the end of
    // the match, main thread when the window is closed); rec_mutex covers every use after Begin (taken after
    // loop_mutex when both are held). files_gate: one writer, and the exit path waits for it.
    MatchFiles::Recorder rec;
    std::mutex rec_mutex;
    MatchFiles::WriteGate files_gate;
    // Set (release) once `loop` exists; the main thread checks it (acquire) before touching loop or rec at exit.
    std::atomic<bool> loop_ready{false};
    std::string fightstate_label;
    s64 last_overlay_us = 0;
    // The in-match ping readout (every online match, both PCs; overlay only): the link's RTT, averaged over 1 s.
    std::mutex ping_mutex;
    JStars::Online::Ping::Meter ping_meter;
    s64 last_ping_us = 0;
    int ping_shown = -1;
    bool eboot_note_logged = false;
    // Latency counters (LogLatency).
    u64 waits = 0, waits_woken = 0; // waits for the other PC's input; woken by an arriving datagram
    s64 wait_us = 0;
    s64 wait_max_us = 0;
    u64 latency_runs = 0;           // first runs since the last latency line
    std::atomic<u64> local_bytes{0}; // s.local as 8 bytes, for the keep-alive thread (suggestions)
    // Session replay + event log (session_trace.h). trace_* = what went in so far (game thread).
    Trace::Session trace;
    bool trace_on = false;
    Netcore::Frame trace_input = Netcore::kNoFrame, trace_cs = Netcore::kNoFrame;
    Replay::LocalRaw local_raw{};  // this PC's pad 1 as read (before the netplay override), unsent fields included
    bool have_local_raw = false;
    s64 held_us = 0;               // waited inside boundaries since the last boundary (hitch meter)
    // Pacing brake trim (ApplyPace): extra slow-down that builds up while this PC stays ahead, so a PC that is ahead of
    // a peer which cannot hold full speed follows that peer's pace instead of sitting a few frames ahead. <= 0.
    double pace_trim = 0;
    s64 pace_last_us = 0;
    u64 held_frames = 0, held_total_us = 0;
    bool connected_logged = false;
    // Replay player (JSTARS_REPLAY).
    Replay::Parsed replay_data;
    bool replay_loaded = false;
    std::string replay_error;
    std::unique_ptr<Replay::Feed> feed;
    std::vector<SyncItem> seed_items; // delay-based recordings: the item list the recorded seeds index
    bool replay_mismatch_logged = false;
    bool replay_reader_logged = false;
    std::string replay_save_check, replay_users_check, replay_det_check; // start conditions vs. the recording
    std::atomic<bool> replay_done{false};
    std::string replay_end_text = "Replay finished";
    Netcore::Frame trace_ran_max = Netcore::kNoFrame; // newest frame run for the first time (confirmed frames wait)
    // Offline recording (JSTARS_REPLAY_RECORD=1 without JSTARS_NETPLAY): each pad's newest boundary read.
    Netcore::InputFrame offline_in{};
    bool offline_tried = false;
    // No pause in online fights (no_pause.h): the fight gate (game thread, first-run boundaries) and whether it masks
    // now (read by the keep-alive thread's suggestions).
    NoPause::Gate pause_gate;
    std::atomic<bool> pause_masking{false};
    u64 pause_gate_logs = 0;
};

// How long the exit path waits for a session-file writer busy on the game thread.
constexpr auto kExitFilesWait = std::chrono::milliseconds(2000);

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

// The launcher's switches (tester build): bind address, session nonce, close after the end, profile.
void ParseTesterOptions(Options& o) {
    if (const char* v = std::getenv("JSTARS_NETPLAY_BIND_IP"); v != nullptr && *v != '\0') {
        if (ParseIp(v, o.bind_ip)) {
            o.has_bind = true;
        } else {
            LOG_ERROR(Lib_Pad, "jstars netplay: JSTARS_NETPLAY_BIND_IP is not an IPv4 address");
        }
    }
    if (const char* v = std::getenv("JSTARS_NETPLAY_SESSION"); v != nullptr && *v != '\0') {
        char* end = nullptr;
        const u64 n = std::strtoull(v, &end, 16);
        if (end != v && *end == '\0' && n != 0) {
            o.session_nonce = n;
        } else {
            LOG_ERROR(Lib_Pad, "jstars netplay: JSTARS_NETPLAY_SESSION must be 1-16 hex digits (not zero)");
        }
    }
    if (const char* v = std::getenv("JSTARS_NETPLAY_DESYNC_ITEMS"); v != nullptr && *v != '\0') {
        o.desync_items = std::clamp(static_cast<int>(std::strtol(v, nullptr, 10)), 0,
                                    static_cast<int>(MatchFiles::kMaxItemFrames));
    }
    if (const char* v = std::getenv("JSTARS_NETPLAY_END_EXIT_S"); v != nullptr && *v != '\0') {
        o.end_exit_s = std::clamp(static_cast<int>(std::strtol(v, nullptr, 10)), 0, 600);
    }
    o.tester = Profile::TesterActive([](const char* n) -> const char* { return std::getenv(n); });
}

std::string EnvText(const char* n) {
    const char* v = std::getenv(n);
    return v != nullptr ? std::string(v) : std::string();
}

// The connection ladder's switches (online only).
void ParseLadderOptions(Options& o) {
    o.ladder = o.online && !o.replay && EnvText("JSTARS_NETPLAY_LADDER") != "0";
    if (const std::string v = EnvText("JSTARS_NETPLAY_NONCE"); !v.empty()) {
        char* end = nullptr;
        const u64 n = std::strtoull(v.c_str(), &end, 16);
        if (end != v.c_str() && *end == '\0' && n != 0) {
            o.session_nonce = n;
        } else {
            LOG_ERROR(Lib_Pad, "jstars netplay: JSTARS_NETPLAY_NONCE must be 1-16 hex digits (not zero)");
        }
    }
    o.sid = EnvText("JSTARS_NETPLAY_SID");
    if (!o.sid.empty()) {
        o.lobby = true;
    }
    o.signal_url = EnvText("JSTARS_SIGNAL_URL");
    o.signal_token = EnvText("JSTARS_NETPLAY_TOKEN");
    o.signal_key = EnvText("JSTARS_NETPLAY_KEY");
    if (!o.signal_key.empty() &&
        (o.signal_key.size() != 32 || o.signal_key.find_first_not_of("0123456789abcdef") != std::string::npos)) {
        LOG_ERROR(Lib_Pad, "jstars netplay: JSTARS_NETPLAY_KEY must be 32 lower-case hex digits; not used");
        o.signal_key.clear();
    }
    o.stun_server = EnvText("JSTARS_STUN_SERVER");
    o.port_map = EnvText("JSTARS_NETPLAY_PORT_MAP") != "0";
    o.status_file = EnvText("JSTARS_NETPLAY_STATUS_FILE");
    if (o.status_file.empty()) {
        o.status_file = (std::filesystem::path(o.code_file).parent_path() / "net_status.txt").string();
    }
    o.events_file = EnvText("JSTARS_NETPLAY_EVENTS_FILE");
}

long EnvLong(const char* name, long fallback, long lo, long hi) {
    const char* v = std::getenv(name);
    if (v == nullptr || *v == '\0') {
        return fallback;
    }
    char* end = nullptr;
    const long x = std::strtol(v, &end, 10);
    return end == v ? fallback : std::clamp(x, lo, hi);
}

// Session replay + event log switches (session_trace.h) and the replay player's.
void ParseTraceOptions(Options& o) {
    const char* r = std::getenv("JSTARS_REPLAY_RECORD");
    o.record = r != nullptr && r[0] == '1' && !o.replay;
    o.check_every = int(EnvLong("JSTARS_REPLAY_CHECK_EVERY", 60, 1, 100000));
    o.flush_frames = u32(EnvLong("JSTARS_REPLAY_FLUSH_FRAMES", 60, 1, 100000));
    o.events_max_kb = u64(EnvLong("JSTARS_EVENTS_MAX_KB", 2048, 16, 1 << 20));
    const char* st = std::getenv("JSTARS_REPLAY_STOP");
    o.replay_stop = st != nullptr && st[0] == '1';
    o.replay_exit_s = int(EnvLong("JSTARS_REPLAY_EXIT_S", 5, 0, 3600));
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
    } else if (text == "join:lobby") {
        o.role = Role::Join;
        o.lobby = true;
    } else if (text.rfind("join:", 0) == 0) {
        o.role = Role::Join;
        o.code = text.substr(5);
        if (!o.code.empty() && o.code[0] == '@') {
            std::ifstream in(o.code.substr(1));
            std::getline(in, o.code);
        }
    } else if (text == "replay") {
        // The replay player (ApplyReplayEnv set this from JSTARS_REPLAY): the recorded side, no network.
        o.replay = true;
        const char* rp = std::getenv("JSTARS_REPLAY");
        o.replay_path = rp != nullptr ? rp : "";
        const auto& h = Get().replay_data.header;
        o.role = h.side == "join" ? Role::Join : Role::Host;
    } else {
        LOG_ERROR(Lib_Pad, "jstars netplay: JSTARS_NETPLAY must be host, host:<port> or join:<code>");
        return o;
    }
    o.on = true;
    if (const char* on = std::getenv("JSTARS_NETPLAY_ONLINE"); on != nullptr && on[0] == '1') {
        o.online = true;
    }
    if (const char* ip = std::getenv("JSTARS_NETPLAY_HOST_IP"); ip != nullptr && *ip != '\0') {
        if (!ParseIp(ip, o.host_ip)) {
            LOG_ERROR(Lib_Pad, "jstars netplay: JSTARS_NETPLAY_HOST_IP is not an IPv4 address");
        } else {
            o.host_ip_given = true;
        }
    }
    ParseTesterOptions(o);
    ParseTraceOptions(o);
    o.no_pause = !o.replay && NoPause::SettingOn(std::getenv(NoPause::kEnvVar));
    const char* f = std::getenv("JSTARS_NETPLAY_CODE_FILE");
    o.code_file = f != nullptr ? f : "user/jstars/join_code.txt";
    ParseLadderOptions(o);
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
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_TEST_JITTER_MS"); v2 != nullptr && *v2 != '\0') {
        o.test_jitter_us = std::clamp<s64>(std::strtoll(v2, nullptr, 10), 0, 500) * 1000;
    }
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_TEST_SLOW_US"); v2 != nullptr && *v2 != '\0') {
        o.test_slow_us = std::clamp<s64>(std::strtoll(v2, nullptr, 10), 0, 30000);
    }
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_MAX_DELAY"); v2 != nullptr && *v2 != '\0') {
        o.max_delay = std::clamp(static_cast<int>(std::strtol(v2, nullptr, 10)), 1, 8);
    }
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_PAD_MASK"); v2 != nullptr && *v2 != '\0') {
        o.pad_mask = static_cast<Netcore::PadMask>(std::clamp(static_cast<int>(std::strtol(v2, nullptr, 10)), 0, 2));
    }
    // Frame-paced guest audio (audio_gate.h).
    o.det_audio = AudioGate::ParseOn(v, std::getenv("JSTARS_NETPLAY_DET_AUDIO"));
    o.audio.period_us = u64(o.det_period_us);
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_DET_AUDIO_WAIT_MS"); v2 != nullptr && *v2 != '\0') {
        o.audio.max_wait_us = std::clamp<s64>(std::strtoll(v2, nullptr, 10), 1, 1000) * 1000;
    }
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_DET_AUDIO_FREE_MS"); v2 != nullptr && *v2 != '\0') {
        o.audio.free_run_us = std::clamp<s64>(std::strtoll(v2, nullptr, 10), 0, 60000) * 1000;
    }
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_DET_AUDIO_HOLD_MS"); v2 != nullptr && *v2 != '\0') {
        o.audio.ticker_hold_us = std::clamp<s64>(std::strtoll(v2, nullptr, 10), 0, 10000) * 1000;
    }
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_DET_AUDIO_PASS"); v2 != nullptr && *v2 != '\0') {
        o.audio_pass = std::clamp(static_cast<int>(std::strtol(v2, nullptr, 10)), 0, 2);
    }
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_DET_AUDIO_ADVANCE"); v2 != nullptr && std::string_view(v2) == "all") {
        o.audio_all = true;
    }
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_DET_AUDIO_LATENCY_MS"); v2 != nullptr && *v2 != '\0') {
        o.audio_latency = u32(std::clamp<s64>(std::strtoll(v2, nullptr, 10), 20, 500) * 48);
    }
    AudioGate::SetRingLatency(o.audio_latency);
    AudioGate::Configure(o.det_audio, o.audio);
    LOG_INFO(Lib_Pad,
             "jstars netplay: frame-paced audio {} (JSTARS_NETPLAY_DET_AUDIO): {} samples per game frame per port, "
             "wait cap {} ms, paced free run after {} ms, CRI server held between boundaries (valve {} ms), {} CRI server "
             "passes, advance on {}, host ring {} ms",
             o.det_audio ? "on" : "OFF", 48000 * o.audio.period_us / 1'000'000, o.audio.max_wait_us / 1000,
             o.audio.free_run_us / 1000, o.audio.ticker_hold_us / 1000, o.audio_pass, o.audio_all ? "every boundary" : "player 1's reads",
             o.audio_latency / 48);
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_PACE"); v2 != nullptr && *v2 != '\0') {
        o.pace = v2[0] == '1';
    }
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_EVENT_WAIT"); v2 != nullptr && *v2 != '\0') {
        o.event_wait = v2[0] == '1';
    }
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_RESEND_US"); v2 != nullptr && *v2 != '\0') {
        o.resend_us = std::clamp(static_cast<int>(std::strtol(v2, nullptr, 10)), 0, 50000);
    }
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_FAST_SLEW"); v2 != nullptr && *v2 != '\0') {
        o.fast_slew = v2[0] == '1';
    }
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_HOLD"); v2 != nullptr && *v2 != '\0') {
        o.hold_ahead = std::clamp(std::strtod(v2, nullptr), 0.0, 30.0);
    }
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_KEEP_PRESSES"); v2 != nullptr && *v2 != '\0') {
        o.keep_presses = v2[0] == '1';
    }
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_SAVE_GAP"); v2 != nullptr && *v2 != '\0') {
        o.save_gap = std::clamp(static_cast<int>(std::strtol(v2, nullptr, 10)), 0, 16);
    }
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_RX_THREAD"); v2 != nullptr && *v2 != '\0') {
        o.rx_thread = v2[0] == '1';
    }
    if (const char* v2 = std::getenv("JSTARS_NETPLAY_SUGGEST"); v2 != nullptr && *v2 != '\0') {
        o.suggest = v2[0] == '1';
    }
    LOG_INFO(Lib_Pad,
             "jstars netplay: latency switches: vblank pacing by time sync {} (JSTARS_NETPLAY_PACE=0 off; slew {}, "
             "JSTARS_NETPLAY_FAST_SLEW=0 gentle only), hold when {:.0f}+ frames ahead (JSTARS_NETPLAY_HOLD, 0 = off), event wait {} "
             "(JSTARS_NETPLAY_EVENT_WAIT), receive thread {} (JSTARS_NETPLAY_RX_THREAD), mid-frame resend {} "
             "(JSTARS_NETPLAY_RESEND_US={}), input suggestions {} (JSTARS_NETPLAY_SUGGEST), keep presses on a delay "
             "drop {} (JSTARS_NETPLAY_KEEP_PRESSES), save gap {} (JSTARS_NETPLAY_SAVE_GAP)",
             o.pace ? "on" : "OFF", o.fast_slew ? "+1 % / -0.5 %; 1+ frame apart: brake up to 4.5 % plus a trim up to 15 %, speed-up 1 %"
                         : "+1 % / -0.5 %",
             o.hold_ahead,
             o.event_wait ? "on" : "OFF", o.rx_thread ? "on" : "OFF", o.resend_us > 0 ? "on" : "OFF", o.resend_us,
             o.suggest ? "on" : "OFF", o.keep_presses ? "on" : "OFF", o.save_gap);
    // Movie clock (media_gate.h): resim mode opens the movie window on first runs only (never on a re-run frame).
    MediaGate::SetFrame(JStars::FrameClock::Frame(), u64(o.det_period_us));
    {
        const auto layout = FixedLayout::FromEnv();
        const bool wall_on = DetTime::WallOn(); // reads JSTARS_NETPLAY_EPOCH first: the epoch below is the one in use
        LOG_INFO(Lib_Pad,
                 "jstars netplay: determinism switches: fixed layout {} (floor {:#x}), wall clock {} (epoch {} s, "
                 "UTC), movie frame clock {}",
                 layout.on ? "on" : "off", layout.floor, wall_on ? "on" : "off",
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
        if (ReadableCache::Query(addr, &mbi) == 0 ||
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
    // A stale pointer chain can point outside the guest address space (host memory, different on the two
    // copies): unresolved, never read.
    if (!JStars::M0::InGuestSpace(addr, n)) {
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
    if (ReadableCache::On()) {
        // Readable ranges kept across frames, dropped by MapEpoch (readable_cache.h): the same answer as a fresh
        // VirtualQuery. Ranges spanning regions and pages protected for tracking take the paths below.
        if (ReadableCache::Readable(addr, n)) {
            if (JStars::M0::SafeCopy(dst, reinterpret_cast<const void*>(addr), n)) {
                return true;
            }
            ReadableCache::Forget(); // unmapped since it was cached: ask again below
        }
        cache_frame = UINT64_MAX;
    }
    const u64 frame = JStars::FrameClock::Frame();
    if (frame != cache_frame) {
        cache_frame = frame;
        cache.clear();
    }
    for (const Readable& r : cache) {
        if (addr >= r.lo && addr + n <= r.hi) {
            // Cached this frame; a loader thread can have unmapped it since.
            if (!JStars::M0::SafeCopy(dst, reinterpret_cast<const void*>(addr), n)) {
                cache.clear();
                return false;
            }
            return true;
        }
    }
    if (HostAccessible(addr, n, false)) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (ReadableCache::Query(addr, &mbi) != 0) {
            const u64 lo = reinterpret_cast<u64>(mbi.BaseAddress);
            const u64 hi = lo + mbi.RegionSize;
            if (addr + n <= hi) {
                if (cache.size() >= 64) {
                    cache.erase(cache.begin());
                }
                cache.push_back({lo, hi});
            }
        }
        if (!JStars::M0::SafeCopy(dst, reinterpret_cast<const void*>(addr), n)) {
            cache.clear();
            return false;
        }
        return true;
    }
#endif
    // Not host-readable as is (protected for tracking, or backed elsewhere): the M0 reader knows the backing.
    JStars::M0::ReadGuest(addr, static_cast<u8*>(dst), n);
    return true;
}

bool GuestWrite(u64 addr, const void* src, size_t n) {
#ifdef _WIN32
    if (addr == 0 || addr + n < addr || !JStars::M0::InGuestSpace(addr, n) || !HostAccessible(addr, n, true)) {
        return false;
    }
    return JStars::M0::SafeWrite(reinterpret_cast<void*>(addr), src, n); // no zero-fill of the guest page
#else
    (void)addr;
    (void)src;
    (void)n;
    return false;
#endif
}

// The delay-based sync's view of guest memory: this PC's per-PC bytes (native_local.h; none unless native online is on)
// read as 0 for the sync check, and a seed from the other PC never overwrites them.
bool SyncRead(u64 addr, void* dst, size_t n) {
    if (!GuestRead(addr, dst, n)) {
        return false;
    }
    NativeLocal::MaskCurrent(addr, static_cast<u8*>(dst), n);
    return true;
}

bool SyncWrite(u64 addr, const void* src, size_t n) {
    const auto set = NativeLocal::Current();
    if (set->Empty()) {
        return GuestWrite(addr, src, n);
    }
    return NativeLocal::PreservingWrite(*set, &GuestRead, &GuestWrite, addr, src, n);
}

bool ModuleBase(const std::string& mod, u64& base) {
    const PerfSteps::Scope ps(PerfSteps::kModuleBase);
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

// ---- tester build: handshake facts, session files, on-screen line (netplay_profile.h, match_files.h) ----

const char* Env(const char* n) {
    return std::getenv(n);
}

void SetStatus(State& s, std::string text);
std::string PathPlainWords(const std::string& path);

// Online hosting must put a reachable address in the join code: never loopback by default.
bool HostAddressOk(State& s) {
    if (s.opt.role != Role::Host || !s.opt.online) {
        return true;
    }
    if (!s.opt.host_ip_given && !s.opt.has_bind) {
        LOG_ERROR(Lib_Pad, "jstars netplay: hosting online needs this PC's address for the join code "
                           "(JSTARS_NETPLAY_HOST_IP); not hosting with 127.0.0.1");
        SetStatus(s, "Hosting needs this PC's network address. Choose it on the Host page and try again.");
        return false;
    }
    const NetAddress& a = s.opt.host_ip_given ? s.opt.host_ip : s.opt.bind_ip;
    if (!a.v6 && a.ip[0] == 127) {
        LOG_WARNING(Lib_Pad, "jstars netplay: the join code holds a loopback address: only a copy on this PC can join");
    }
    return true;
}

// Build label, eboot hash, region-list version and the config text/digest of this PC.
void FillMatchInfo(State& s, HandshakeInfo& info, HostLoopConfig& lc) {
    info.build_label = Glue::BuildLabel();
    const s64 t0 = NowUs();
    if (Glue::EbootSha256(info.eboot_sha256)) {
        LOG_INFO(Lib_Pad, "jstars netplay: game file hash computed in {} ms (compared with the other PC, not logged)",
                 (NowUs() - t0) / 1000);
    } else {
        info.eboot_sha256 = kEbootUnknown; // sent as "unknown": the other PC skips the game file check
        LOG_WARNING(Lib_Pad, "jstars netplay: could not hash this PC's eboot.bin; sending 'unknown', so the game file "
                             "check is skipped for this match");
    }
    s.fightstate_label = "none";
    if (s.opt.window > 0) {
        const char* fsv = Env("JSTARS_FIGHTSTATE");
        std::string text, label, err;
        if (Profile::LoadFightStateList(fsv != nullptr ? fsv : "", text, label, err)) {
            s.fightstate_label = label;
            lc.region_list_hash = Profile::Fnv64(text);
        } else {
            LOG_ERROR(Lib_Pad, "jstars netplay: fight-state list: {}", err);
        }
    }
    const JStars::Mode::Mode mode = JStars::Mode::Current();
    info.config_text = Profile::ConfigText(&Env, JStars::Mode::Key(mode), info.build_label, s.fightstate_label);
    info.config_digest = JStars::Mode::FoldConfigDigest(Profile::Fnv64(info.config_text), mode);
    LOG_INFO(Lib_Pad, "jstars netplay: match settings: {}", info.config_text);
}

void BeginMatchFiles(State& s, const HandshakeInfo& info) {
    MatchFiles::Facts f;
    f.side = s.opt.role == Role::Host ? "host" : "join";
    f.session_id = info.session_nonce;
    f.build = info.build_label;
    f.mode = JStars::Mode::Key(JStars::Mode::Current());
    f.config_text = info.config_text;
    f.window = s.opt.window;
    f.players = 2;
    // Both PCs log the same session id: the support-bundle tools pair the host's and the joiner's bundles by it.
    LOG_INFO(Lib_Pad, "jstars netplay: session {:016x}, side {}, build {}", f.session_id, f.side, f.build);
    std::lock_guard lk(s.rec_mutex);
    s.rec.Begin(f);
    s.rec.SetItemRing(static_cast<size_t>(s.opt.window > 0 ? s.opt.desync_items : 0));
}

// Once, when the match runs: say so in the log when the game file check was skipped because a PC sent "unknown".
// Called with loop_mutex held.
void LogEbootCheck(State& s) {
    if (s.eboot_note_logged || !s.loop) {
        return;
    }
    s.eboot_note_logged = true;
    const Handshake& hs = s.loop->GetHandshake();
    const bool mine = EbootKnown(hs.Local().eboot_sha256);
    const bool theirs = hs.HaveRemote() && EbootKnown(hs.Remote().eboot_sha256);
    if (!mine || !theirs) {
        LOG_WARNING(Lib_Pad, "jstars netplay: game file check skipped: the eboot hash is unknown on {}",
                    !mine && !theirs ? "both PCs" : !mine ? "this PC" : "the other PC");
    }
    // Both PCs' handshake words in the log too (handshake.log is written only when the match ends).
    const auto words = [](const HandshakeInfo& i) {
        return fmt::format("build {} word {:016x} game {} cpu_math {:016x} mxcsr {:08x} config {:016x} delay {}",
                           i.build_label.empty() ? "-" : i.build_label, i.build_id, i.game_version,
                           i.determinism_digest, i.mxcsr, i.config_digest, unsigned(i.input_delay));
    };
    LOG_INFO(Lib_Pad, "jstars netplay: handshake this PC: {}", words(hs.Local()));
    if (hs.HaveRemote()) {
        LOG_INFO(Lib_Pad, "jstars netplay: handshake other PC: {}; config: {}", words(hs.Remote()),
                 hs.Remote().config_text.empty() ? "(not sent)" : hs.Remote().config_text);
    }
}

// ---- session replay + event log (session_trace.h, replay_file.h) ----

// Every variable of this process (UTF-8 "name", "value"), for the recorded switches (CaptureEnv keeps only the
// netplay switches, without addresses or paths).
Replay::EnvList AllEnv() {
    Replay::EnvList out;
#ifdef _WIN32
    wchar_t* block = GetEnvironmentStringsW();
    if (block == nullptr) {
        return out;
    }
    for (const wchar_t* p = block; *p != L'\0'; p += std::wcslen(p) + 1) {
        const int n = WideCharToMultiByte(CP_UTF8, 0, p, -1, nullptr, 0, nullptr, nullptr);
        if (n <= 1) {
            continue;
        }
        std::string kv(size_t(n - 1), '\0');
        WideCharToMultiByte(CP_UTF8, 0, p, -1, kv.data(), n, nullptr, nullptr);
        const size_t eq = kv.find('=', 1); // "=C:=C:\..." entries start with '='
        if (eq != std::string::npos && kv.rfind("JSTARS_", 0) == 0) {
            out.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
        }
    }
    FreeEnvironmentStringsW(block);
#else
    extern char** environ;
    for (char** e = environ; e != nullptr && *e != nullptr; ++e) {
        const std::string kv(*e);
        const size_t eq = kv.find('=');
        if (eq != std::string::npos && kv.rfind("JSTARS_", 0) == 0) {
            out.emplace_back(kv.substr(0, eq), kv.substr(eq + 1));
        }
    }
#endif
    return out;
}

void PutEnv(const std::string& k, const std::string& v) {
#ifdef _WIN32
    _putenv_s(k.c_str(), v.c_str()); // "" removes the variable
#else
    if (v.empty()) {
        unsetenv(k.c_str());
    } else {
        setenv(k.c_str(), v.c_str(), 1);
    }
#endif
}

std::string UtcNow() {
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    char b[32];
    std::strftime(b, sizeof b, "%Y-%m-%dT%H:%M:%SZ", &tm);
    return b;
}

// The effective determinism switches in words (for people reading the event log / replay.md).
std::string DetText(const Options& o) {
    const LoadSync::Config& l = LoadSync::GlobalConfig();
    return fmt::format("window={} det_time={} det_us={} load_sync={} audio={} voice={} movie={} wall={} layout={} "
                       "cri={} state_sync={} pad_mask={}",
                       o.window, o.det_time ? 1 : 0, o.det_period_us, l.mode, o.det_audio ? 1 : 0, Voice::On() ? 1 : 0,
                       MediaGate::On() ? 1 : 0, DetTime::WallOn() ? 1 : 0, FixedLayout::FromEnv().on ? 1 : 0,
                       CriClock::On() ? 1 : 0, o.state_sync && o.window == 0 ? 1 : 0, static_cast<int>(o.pad_mask));
}

Replay::LocalRaw ToRaw(const OrbisPadData& d) {
    Replay::LocalRaw r;
    r.buttons = static_cast<u32>(d.buttons);
    r.lx = d.leftStick.x;
    r.ly = d.leftStick.y;
    r.rx = d.rightStick.x;
    r.ry = d.rightStick.y;
    r.l2 = d.analogButtons.l2;
    r.r2 = d.analogButtons.r2;
    r.touch = d.touchData.touchNum;
    r.flags = d.connected ? 1 : 0;
    return r;
}

// Opens replay.jrp + events.jsonl for this session (netplay: at setup; offline: at the first boundary).
void OpenTrace(State& s, const HandshakeInfo& info, bool netplay) {
    if (!s.opt.record || s.trace_on) {
        return;
    }
    Trace::Config c;
    Replay::Header& h = c.header;
    h.build_label = info.build_label.empty() ? Glue::BuildLabel() : info.build_label;
    h.build_id = BuildId();
    h.mode = JStars::Mode::Key(JStars::Mode::Current());
    h.side = !netplay ? "local" : s.opt.role == Role::Host ? "host" : "join";
    h.session_id = netplay ? info.session_nonce : Random64();
    h.game_version = 102;
    h.config_text = info.config_text;
    h.config_digest = info.config_digest;
    h.env = Replay::CaptureEnv(AllEnv(), netplay);
    h.epoch_us = DetTime::WallOn() ? DetTime::WallEpochUs() : 0;
    h.window = u32(netplay ? s.opt.window : 0);
    h.local_player = u8(netplay && s.opt.role == Role::Join ? 1 : 0);
    h.check_every = u32(s.opt.check_every);
    h.clock_at_start = JStars::FrameClock::Frame();
    h.netplay = netplay ? 1 : 0;
    h.created = UtcNow();
    h.fightstate = s.fightstate_label;
    h.det = netplay ? DetText(s.opt) : std::string("offline (no netplay switches)");
    if (s.sync) {
        h.seed_list_hash = ItemListHash(s.sync->Items());
    }
    // Start conditions the replay must have too: the users (pads) the game can open, the save data.
    h.pad_users = u8(std::clamp(Glue::LoggedInUsers(), 0, 4));
    {
        const Replay::SaveDigestInfo sd = Replay::DigestSaves(Glue::HomeDir());
        h.has_save = true;
        h.save_digest = sd.digest;
        h.save_files = sd.files;
    }
    const char* dir = std::getenv("JSTARS_REPLAY_DIR");
    c.dir = Replay::SessionDir(dir != nullptr ? dir : "", Glue::UserDir(), h.session_id, h.side);
    c.check_every = s.opt.check_every;
    c.writer.flush_frames = s.opt.flush_frames;
    c.events.max_file_bytes = s.opt.events_max_kb * 1024;
    std::string err;
    s.trace_on = s.trace.Open(c, NowUs(), &err);
    if (s.trace_on) {
        LOG_INFO(Lib_Pad,
                 "jstars session replay: recording to the session folder sessions/{}-{} (replay.jrp, events.jsonl; "
                 "checksum every {} frames, a block every {} frames){}",
                 Replay::Hex16(h.session_id), h.side, s.opt.check_every, s.opt.flush_frames,
                 err.empty() ? std::string() : "; " + err);
    } else {
        LOG_WARNING(Lib_Pad, "jstars session replay: not recording: {}", err);
    }
}

// Delay-based / offline: the fight-state checksum of the state right after `after` (we are at the boundary of
// after + 1), the same hash the resim driver computes. Recorded (`feed` null) or compared (replay).
bool FightChecksum(u64& value, std::array<u64, Netcore::kMaxRegions>& parts, int& nparts) {
    const std::vector<u64> h = Resim::Rewind::FightHashes();
    if (h.empty()) {
        return false;
    }
    value = Netcore::HashBytes(h.data(), h.size() * sizeof(u64));
    nparts = Resim::Driver::FoldRegions(h.data(), u32(h.size()), parts);
    return true;
}

void TraceFightChecksum(State& s, Netcore::Frame after) {
    if (!s.trace_on || after < 0 || after % s.opt.check_every != 0) {
        return;
    }
    u64 value = 0;
    std::array<u64, Netcore::kMaxRegions> parts{};
    int n = 0;
    if (FightChecksum(value, parts, n)) {
        s.trace.Checksum(after, Replay::CheckKind::Fight, value, std::span<const u64>(parts.data(), size_t(n)));
    }
}

// Confirmed inputs and finalized checksums since the last call (frames not run yet wait: their local pad and miss
// marks come with the run). Called with loop_mutex held.
void TraceFrames(State& s, const Netcore::Session& ses) {
    const Netcore::Frame conf = std::min(ses.ConfirmedFrame(), s.trace_ran_max);
    for (Netcore::Frame f = std::max<Netcore::Frame>(s.trace_input + 1, conf - 64); f <= conf; ++f) {
        Netcore::InputFrame in{};
        if (!ses.ConfirmedInput(f, 0, in[0]) || !ses.ConfirmedInput(f, 1, in[1])) {
            break;
        }
        s.trace.Confirmed(f, in);
        s.trace_input = f;
    }
    std::vector<std::pair<Netcore::Frame, u64>> cs;
    ses.FinalizedChecksums(s.trace_cs + 1, cs);
    for (const auto& [f, v] : cs) {
        s.trace.Checksum(f, Replay::CheckKind::Session, v, {});
        s.trace_cs = f;
    }
}

// Once, when the match runs: the handshake facts both PCs agreed on (no addresses, no eboot hash). loop_mutex held.
void TraceConnected(State& s) {
    if (s.connected_logged || !s.loop) {
        return;
    }
    s.connected_logged = true;
    const Handshake& hs = s.loop->GetHandshake();
    const HandshakeInfo& l = hs.Local();
    Events::Json j;
    j.Str("verdict", "agreed").Str("local_build", l.build_label).Int("delay", l.input_delay);
    j.Hex("config_digest", l.config_digest).Hex("determinism_digest", l.determinism_digest);
    std::string text = "agreed";
    if (hs.HaveRemote()) {
        const HandshakeInfo& r = hs.Remote();
        const bool same_cfg = r.config_text == l.config_text;
        const char* eboot = !EbootKnown(l.eboot_sha256) || !EbootKnown(r.eboot_sha256) ? "unknown"
                            : l.eboot_sha256 == r.eboot_sha256                           ? "same"
                                                                                         : "differs";
        j.Str("remote_build", r.build_label).Bool("config_same", same_cfg).Str("eboot", eboot);
        if (!same_cfg) {
            j.Str("remote_config", r.config_text).Str("difference", ConfigDifferenceDetail(l.config_text, r.config_text));
        }
        text += fmt::format("; other PC build {}, config {}, game file {}", r.build_label,
                            same_cfg ? "same" : "differs", eboot);
    }
    s.trace.Event(NowUs(), 0, "connected", j, true, int(Replay::EventKind::Handshake), text);
}

// Once a second: the net line (ping, jitter, loss estimate, held frames, time sync, resims); voice / audio changes.
// loop_mutex held.
void TraceNet(State& s, const Netcore::Session& ses, Netcore::Frame frame) {
    Trace::NetSample n;
    const auto& st = ses.Stats();
    n.rtt_ms = ses.RttMs(s.opt.role == Role::Host ? 1 : 0);
    n.delay = ses.InputDelay();
    n.rate = s.loop->RateMultiplier();
    const auto& u = s.udp.Stats();
    n.sent = u.sent;
    n.received = u.received;
    n.bytes_sent = u.bytes_sent;
    n.bytes_received = u.bytes_received;
    n.held_frames = s.held_frames;
    n.held_us = s.held_total_us;
    n.resims = st.resims;
    n.resim_frames = st.resim_frames;
    n.mispredicted = st.mispredicted_inputs;
    n.predicted = st.predicted_inputs;
    if (s.sync) {
        n.resends = s.sync->Stats().seed_packets - std::min(s.sync->Stats().seed_packets, s.sync->Stats().seeds_sent);
    }
    n.confirmed = ses.ConfirmedFrame();
    n.current = ses.CurrentFrame();
    n.interrupted = s.loop->Status().interrupted;
    n.prediction_limit = ses.PredictionLimit();
    const s64 now = NowUs();
    s.trace.Net(now, frame, n);
    const auto v = Voice::GetStats();
    s.trace.Voice(now, frame, {v.ends_seen, v.ends_released, v.timeouts, v.cancelled}, s.current[0].aux,
                  s.current[1].aux);
    if (AudioGate::On()) {
        const auto a = AudioGate::Global().GetStats();
        s.trace.Audio(now, frame, {a.free_episodes, a.timeouts, a.rewinds, s64(a.free_last_gap_us)});
    }
}

// The end of the session: the last frames, the end record, the rename, the last event lines. Once.
void TraceEnd(State& s, const EndInfo& e, bool flush_frames) {
    if (!s.trace_on || s.trace.Ended()) {
        return;
    }
    if (flush_frames && s.loop) {
        std::lock_guard lk(s.loop_mutex);
        if (const Netcore::Session* ses = s.loop->GetSession(); ses != nullptr) {
            TraceFrames(s, *ses);
        }
    }
    Trace::Session::EndInfo t;
    t.frame = e.frame >= 0 ? e.frame : std::max(s.trace_input, s.trace_ran_max);
    t.code = u8(e.kind);
    t.reason = e.kind == EndKind::None ? std::string("closed") : std::string(EndKindName(e.kind));
    t.message = e.message;
    t.part = e.region;
    if (e.region >= 0 && s.opt.window > 0) {
        t.part_names = Resim::Rewind::FightPartNames(e.region, Netcore::kMaxRegions);
    }
    t.local_value = e.local_value;
    t.remote_value = e.remote_value;
    t.by_peer = e.by_peer;
    s.trace.End(NowUs(), t);
    LOG_INFO(Lib_Pad,
             "jstars session replay: {} frames, {} KiB, {} prediction misses, {} rewinds recorded (sessions/{}); event "
             "log closed",
             s.trace.FramesWritten(), s.trace.ReplayBytes() / 1024, s.trace.Misses(), s.trace.Rewinds(),
             std::filesystem::path(std::u8string(s.trace.Dir().begin(), s.trace.Dir().end())).filename().string());
}

// The in-match ping readout: every sample into the 1 s average, the overlay told 4 times a second (and at once when
// the link stops). Drawn by the overlay only; nothing here reaches the game.
void ShowPing(State& s, bool running, double rtt_ms, s64 now_us) {
    std::lock_guard lk(s.ping_mutex);
    const double t = static_cast<double>(now_us) / 1e6;
    if (!running) {
        s.ping_meter.Clear();
        if (s.ping_shown >= 0) {
            s.ping_shown = -1;
            Glue::ShowPing(-1);
        }
        return;
    }
    s.ping_meter.Add(t, rtt_ms);
    if (now_us - s.last_ping_us < 250'000) {
        return;
    }
    s.last_ping_us = now_us;
    const int ms = s.ping_meter.Shown(t);
    const int shown = JStars::Online::Ping::Visible(true, running, ms) ? ms : -1;
    if (shown != s.ping_shown) {
        s.ping_shown = shown;
        Glue::ShowPing(shown);
    }
}

// After every Run: the newly confirmed inputs and finalized checksums into the recorder, and the status line.
void RecordFrames(State& s) {
    HostLoopStatus st;
    {
        std::lock_guard lk(s.loop_mutex);
        const Netcore::Session* ses = s.loop ? s.loop->GetSession() : nullptr;
        if (ses == nullptr) {
            return;
        }
        LogEbootCheck(s);
        if (s.trace_on) {
            TraceConnected(s);
            TraceFrames(s, *ses);
            TraceNet(s, *ses, ses->CurrentFrame());
        }
        if (s.files_gate.Claimed()) {
            return; // files already being written: nothing more goes in
        }
        std::lock_guard rk(s.rec_mutex);
        if (!s.rec.Begun() || s.files_gate.Claimed()) {
            return; // not begun, or claimed by the other thread meanwhile
        }
        const Netcore::Frame conf = ses->ConfirmedFrame();
        for (Netcore::Frame f = std::max<Netcore::Frame>(s.rec.LastInput() + 1, conf - 64); f <= conf; ++f) {
            Netcore::InputFrame in{};
            if (!ses->ConfirmedInput(f, 0, in[0]) || !ses->ConfirmedInput(f, 1, in[1])) {
                break;
            }
            s.rec.Input(f, in);
        }
        std::vector<std::pair<Netcore::Frame, u64>> cs;
        ses->FinalizedChecksums(s.rec.LastChecksum() + 1, cs);
        for (const auto& [f, v] : cs) {
            s.rec.Checksum(f, v, nullptr, 0);
        }
        st = s.loop->Status();
    }
    const s64 now = NowUs();
    ShowPing(s, st.running, st.ping_ms, now);
    if (s.opt.tester && st.running && now - s.last_overlay_us > 500'000) {
        s.last_overlay_us = now;
        Glue::ShowLinkStatus(static_cast<int>(st.ping_ms + 0.5), st.delay, st.interrupted);
    }
}

// The short line shown when the match is over.
std::string EndLine(const EndInfo& e) {
    switch (e.kind) {
    case EndKind::Desync:
        return "Match stopped: the two games went out of sync";
    case EndKind::PeerLeft:
        return "The other player left the match";
    case EndKind::ConnectionLost:
        return "Connection lost: match stopped";
    case EndKind::LocalQuit:
        return "You left the match";
    default:
        return e.message.empty() ? std::string("The online match ended") : e.message;
    }
}

// Once per process: the session files (netplay.json, report, checksums.csv, inputs.bin, handshake.log). Game thread
// (match end) or main thread (window closed), whichever comes first; the other returns at once (OnExit then waits).
void EndMatchFiles(State& s, const EndInfo& e) {
    if (!s.loop_ready.load(std::memory_order_acquire)) {
        return;
    }
    {
        std::lock_guard rk(s.rec_mutex);
        if (!s.rec.Begun()) {
            return;
        }
    }
    if (!s.files_gate.Claim()) {
        return;
    }
    struct DoneOnExit {
        MatchFiles::WriteGate& g;
        ~DoneOnExit() {
            g.Done();
        }
    } done{s.files_gate};
    {
        std::lock_guard lk(s.loop_mutex);
        std::lock_guard rk(s.rec_mutex);
        const Handshake& hs = s.loop->GetHandshake();
        s.rec.Handshake(hs.Local(), hs.HaveRemote() ? &hs.Remote() : nullptr,
                        e.kind == EndKind::Refused || e.kind == EndKind::Timeout ? e.message : std::string());
        const auto& u = s.udp.Stats();
        s.rec.Total("largest_datagram_bytes", std::to_string(u.largest_sent));
        s.rec.Total("datagrams_over_1200", std::to_string(u.over_vpn_size));
        s.rec.Total("datagrams_sent", std::to_string(u.sent));
        s.rec.Total("datagrams_received", std::to_string(u.received));
        if (const Netcore::Session* ses = s.loop->GetSession(); ses != nullptr) {
            const auto& st = ses->Stats();
            s.rec.Total("frames", std::to_string(st.frames));
            s.rec.Total("resims", std::to_string(st.resims));
            s.rec.Total("max_resim_depth", std::to_string(st.max_resim_depth));
            s.rec.Total("mispredicted_inputs", std::to_string(st.mispredicted_inputs));
            s.rec.Total("checkpoints_agreed", std::to_string(st.checkpoints_agreed));
            s.rec.Total("input_delay", std::to_string(ses->InputDelay()));
        }
    }
    MatchFiles::EndFacts ef;
    ef.kind = e.kind == EndKind::None ? std::string() : EndKindName(e.kind);
    ef.message = e.message;
    ef.frame = e.frame;
    ef.by_peer = e.by_peer;
    ef.part = e.region;
    if (e.region >= 0 && s.opt.window > 0) {
        ef.part_names = Resim::Rewind::FightPartNames(e.region, Netcore::kMaxRegions);
    }
    ef.local_value = e.local_value;
    ef.remote_value = e.remote_value;
    ef.local_part = e.local_part;
    ef.remote_part = e.remote_part;
    if (e.kind == EndKind::Desync && s.opt.window > 0 && s.opt.desync_items > 0) {
        const size_t n = Resim::Rewind::FightItemCount();
        for (size_t i = 0; i < n; ++i) {
            ef.item_names.push_back(Resim::Rewind::FightPartNames(static_cast<int>(i), 1 << 20));
        }
    }
    std::string err, names;
    bool ok;
    {
        std::lock_guard rk(s.rec_mutex);
        const std::string dir = MatchFiles::SessionDir(Env("JSTARS_SESSION_DIR"), Glue::UserDir(),
                                                       Glue::LocalStamp(), s.rec.GetFacts().side);
        ok = s.rec.Write(dir, ef, &err);
        for (const auto& n : s.rec.WrittenFiles()) {
            names += (names.empty() ? "" : ", ") + n;
        }
    }
    if (ok) {
        LOG_INFO(Lib_Pad, "jstars netplay: match files written to the session folder: {}", names);
    } else {
        LOG_WARNING(Lib_Pad, "jstars netplay: match files: {}", err);
    }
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
    // The linked autostart masks the player's pad until character select: no live press may leak past it.
    if (pad != nullptr && !AutostartGlue::MaskingLocalPad()) {
        const u32 live = static_cast<u32>(pad->ReadState().buttonsState) & 0xFFFF;
        in.buttons = static_cast<u16>(in.buttons | live);
    }
    if (s.pause_masking.load(std::memory_order_relaxed)) {
        in.buttons = static_cast<u16>(in.buttons & ~NoPause::kOptions); // no early pause press either
    }
    return in;
}

bool SetupLink(State& s);

// Setup, and when it fails: the reason on screen and (tester build) the game closes after a while.
bool Setup(State& s) {
    if (SetupLink(s)) {
        return true;
    }
    std::string why;
    {
        std::lock_guard lk(s.status_mutex);
        why = s.status;
    }
    Glue::ShowEnd(why.empty() ? std::string("The online match could not start (see the log)") : why, true);
    AutostartGlue::OnLinkFailed(why, s.opt.end_exit_s);
    Glue::CloseGameAfter(s.opt.end_exit_s);
    return false;
}

// Online: the connection ladder finds the path (traversal/connect.h) and says where the game's socket goes. Fills
// cfg and, for a joiner, *peer. False with the reason in the status line.
bool RunLadder(State& s, UdpConfig& cfg, NetAddress* peer) {
    namespace T = Traversal;
    T::ConnectOptions co;
    co.joiner = s.opt.role == Role::Join;
    co.lobby = s.opt.lobby;
    if (co.joiner && !s.opt.lobby) {
        T::LadderCode code;
        const JoinCodeError e = T::DecodeLadderCode(s.opt.code, code);
        if (e != JoinCodeError::Ok) {
            LOG_ERROR(Lib_Pad, "jstars netplay: {}", JoinCodeErrorText(e));
            SetStatus(s, JoinCodeErrorText(e));
            return false;
        }
        co.nonce = code.nonce;
        co.remote = code.cands;
    } else {
        if (s.opt.session_nonce == 0) {
            if (s.opt.lobby) {
                SetStatus(s, "The lobby did not pass the match details to the game. Start the match again.");
                return false;
            }
            s.opt.session_nonce = Random64();
        }
        co.nonce = s.opt.session_nonce;
    }
    if (s.opt.lobby) {
        if (s.opt.sid != T::SessionId(co.nonce)) {
            LOG_ERROR(Lib_Pad, "jstars netplay: the lobby session id does not match its nonce; not connecting");
            SetStatus(s, "The lobby's match details do not match. Start the match again.");
            return false;
        }
        if (s.opt.signal_url.empty()) {
            SetStatus(s, "The lobby server is not set. Start the match from the lobby again.");
            return false;
        }
    }
    co.port = co.joiner ? 0 : s.opt.port;
    co.signal_url = s.opt.signal_url;
    co.token = s.opt.signal_token;
    co.key = s.opt.signal_key;
    if (!s.opt.stun_server.empty()) {
        co.stun_server = s.opt.stun_server;
    }
    co.code_file = s.opt.code_file;
    co.status_file = s.opt.status_file;
    co.events_file = s.opt.events_file;
    co.port_map = s.opt.port_map;
    co.on_status = [&s](const std::string& line) { SetStatus(s, line); };
    LOG_INFO(Lib_Pad, "jstars netplay: connecting ({}{}; meeting server {})", co.joiner ? "joining" : "hosting",
             s.opt.lobby ? ", lobby" : "", co.signal_url.empty() ? "not set" : "set");
    const T::ConnectPlan plan = T::Connect(co);
    LOG_INFO(Lib_Pad, "jstars netplay: paths: {}", plan.detail);
    LOG_INFO(Lib_Pad, "jstars net event: {}", plan.event_json);
    if (!plan.ok) {
        LOG_ERROR(Lib_Pad, "jstars netplay: {}", plan.reason); // the launcher shows this line as is
        SetStatus(s, plan.reason);
        return false;
    }
    LOG_INFO(Lib_Pad, "jstars netplay: connected by {} ({} ms)", plan.path, plan.rtt_ms);
    s.path_words = PathPlainWords(plan.path);
    if (!co.joiner) {
        s.opt.session_nonce = co.nonce;
    }
    s.ladder_nonce = co.nonce;
    cfg.port = plan.port;
    cfg.online = !plan.loopback;
    cfg.ipv6 = plan.ipv6;
    cfg.allow_fallback = false;
    cfg.has_bind = false;
    *peer = plan.peer;
    return true;
}

bool SetupLink(State& s) {
    std::string err;
    UdpConfig cfg;
    cfg.port = s.opt.role == Role::Host ? s.opt.port : 0;
    cfg.online = s.opt.online;
    cfg.has_bind = s.opt.has_bind;
    cfg.bind = s.opt.bind_ip;
    NetAddress ladder_peer;
    if (s.opt.ladder) {
        if (!RunLadder(s, cfg, &ladder_peer)) {
            return false;
        }
    } else if (!HostAddressOk(s)) {
        return false;
    }
    if (!s.udp.Open(cfg, &err)) {
        LOG_ERROR(Lib_Pad, "jstars netplay: could not open the network port: {}", err);
        SetStatus(s, err);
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
        if (s.opt.test_jitter_us > 0) {
            s.udp.SetTestJitter(s.opt.test_jitter_us, seed);
            LOG_WARNING(Lib_Pad,
                        "jstars netplay: TEST network jitter on: each received packet held 0-{} ms more, order kept "
                        "(JSTARS_NETPLAY_TEST_JITTER_MS)",
                        s.opt.test_jitter_us / 1000);
        }
    }
    if (s.opt.test_slow_us > 0) {
        LOG_WARNING(Lib_Pad,
                    "jstars netplay: TEST slow PC: {} us of extra work at every frame this PC runs "
                    "(JSTARS_NETPLAY_TEST_SLOW_US)",
                    s.opt.test_slow_us);
    }
    HandshakeInfo info;
    info.role = s.opt.role;
    info.core_protocol = Netcore::kProtocolVersion;
    info.build_id = BuildId();
    info.game_version = 102;
    {
        // Only result-relevant parts: the digest of the path the guest takes, and sites left native
        // (CpuMathHandshakeValue; patch / trap / sweep counts stay out, they differ between AMD and Intel).
        const auto st = Core::GetReciprocalStatus();
        info.determinism_digest =
            CpuMathHandshakeValue(&Core::AmdReciprocalEstimate, st.path != 0,
                                  st.sites_left_native + st.sweep_rejected);
        LOG_INFO(Lib_Pad,
                 "jstars netplay: CPU maths digest {:016x} (reciprocal estimates via {}, canonical {}, {} sites left "
                 "native, {} found by the sweep, {} look-alikes left alone)",
                 info.determinism_digest, st.path_name ? st.path_name : "?", st.canonical, st.sites_left_native,
                 st.sites_missed_patched, st.sweep_rejected);
    }
    info.mxcsr = ReadMxcsr();
    info.input_delay = s.opt.window > 0 ? 1 : 2;
    HostLoopConfig lc;
    FillMatchInfo(s, info, lc);
    if (s.opt.ladder) {
        // The ladder wrote the join code (host) and found the other PC (joiner).
        info.session_nonce = s.ladder_nonce;
        if (s.opt.role == Role::Host) {
            lc.peer_address = 1;
            lc.handshake_timeout_ms = 0;
            LOG_INFO(Lib_Pad, "jstars netplay: hosting; linked, starting the handshake");
        } else {
            s.udp.SetPeer(0, ladder_peer);
            lc.peer_address = 0;
            LOG_INFO(Lib_Pad, "jstars netplay: joining; linked, starting the handshake");
        }
    } else if (s.opt.role == Role::Host) {
        info.session_nonce = s.opt.session_nonce != 0 ? s.opt.session_nonce : Random64();
        JoinInfo ji;
        // The address the joiner dials: JSTARS_NETPLAY_HOST_IP (the launcher's pick), else the bound adapter.
        ji.host = !s.opt.host_ip_given && s.opt.has_bind ? s.opt.bind_ip : s.opt.host_ip;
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
            SetStatus(s, JoinCodeErrorText(e));
            return false;
        }
        info.session_nonce = ji.nonce;
        s.udp.SetPeer(0, ji.host);
        lc.peer_address = 0;
        LOG_INFO(Lib_Pad, "jstars netplay: joining");
    }
    lc.info = info;
    BeginMatchFiles(s, info);
    lc.process_nonce = Random64();
    lc.max_prediction = s.opt.window; // 0 = delay-based
    lc.pad_mask = s.opt.pad_mask;
    lc.resend_unacked_us = s.opt.resend_us;
    Pace::Global().SetEnabled(s.opt.pace);
    lc.time_sync_max_fast = 0.01;  // behind: up to 1 % faster
    lc.time_sync_max_slow = 0.005; // ahead: up to 0.5 % slower
    // While 1+ frame apart: the leading PC brakes up to 4.5 % by the offset (the brake trim in ApplyPace adds more when
    // the other PC cannot keep up); the PC behind speeds up at most 1 % (it is usually the slow one).
    lc.time_sync_far_max = s.opt.fast_slew ? 0.045 : 0.0;
    lc.time_sync_far_max_fast = s.opt.fast_slew ? 0.01 : 0.0;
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
        static constexpr const char* kMaskName[] = {"every byte", "deadzone + unread buttons",
                                                    "deadzone + unread buttons + left stick without direction"};
        LOG_INFO(Lib_Pad, "jstars netplay: prediction check (JSTARS_NETPLAY_PAD_MASK={}): {}",
                 static_cast<int>(s.opt.pad_mask), kMaskName[static_cast<int>(s.opt.pad_mask)]);
        lc.min_delay = 1;
        // Session frames are pad reads, ~16.7 ms apart (not the 33.3 ms fight tick): the delay policy sizes the trip
        // cover and the change lead with this. Before resim arms (lockstep) the delay alone covers the trip, so it may
        // rise to 6 frames (100 ms); armed, the normal cap applies and the coordinator drops it at the arm.
        lc.frame_ms = 1000.0 / 60.0;
        lc.lockstep_max_delay = 6;
    }
    if (s.opt.max_delay > 0) {
        lc.max_delay = std::max(lc.min_delay, s.opt.max_delay);
        LOG_INFO(Lib_Pad, "jstars netplay: input delay capped at {} frames (JSTARS_NETPLAY_MAX_DELAY)", lc.max_delay);
    }
    HostLoopHooks hooks;
    hooks.now_us = &NowUs;
    hooks.adopter = s.opt.role == Role::Host ? &s.udp : nullptr;
    // Start-state sync + sync check: delay-based matches only. A resim match (JSTARS_NETPLAY_WINDOW > 0) is driven by the
    // resim driver (lockstep until the fight clock runs, then prediction + resim) and compares the game state through the
    // session's checkpoint hashes, so the seed / check exchange is not used there.
    if (s.opt.state_sync && s.opt.window == 0) {
        StateSyncConfig sc;
        if (LoadSyncItems(s.opt, sc.items)) {
            sc.host = s.opt.role == Role::Host;
            sc.nonce = info.session_nonce;
            sc.peer_address = lc.peer_address;
            sc.check_interval = s.opt.sync_every;
            GuestAccess g;
            g.module_base = &ModuleBase;
            g.read = &SyncRead;
            g.write = &SyncWrite;
            s.sync = std::make_unique<StateSync>(std::move(sc), s.udp, std::move(g), &SyncLog);
            hooks.sync = s.sync.get();
        }
    } else if (s.opt.state_sync) {
        LOG_INFO(Lib_Pad,
                 "jstars netplay: resim match (window {}): lockstep until the fight clock runs, then prediction + resim; "
                 "game state compared by checkpoint hashes (the delay-based start-state sync is not used)",
                 s.opt.window);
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
                 "passes {}, fast gate {} (JSTARS_NETPLAY_LOAD_FAST); tracking {}",
                 lcfg.mode, lcfg.mode == 2 ? "agreed release" : "barrier + compare", lcfg.barrier.settle_us,
                 lcfg.barrier.max_wait_us / 1000,
                 lcfg.barrier.ticker_pass ? (lcfg.barrier.pass_every_frame ? "every frame" : "after file I/O") : "off",
                 lcfg.barrier.fast ? "on" : "off", tracker->Describe());
    } else {
        LOG_INFO(Lib_Pad, "jstars netplay: load sync off (JSTARS_NETPLAY_LOAD_SYNC=0)");
    }
    // Session replay + event log (JSTARS_REPLAY_RECORD=1; the tester profile sets it).
    OpenTrace(s, info, true);
    if (s.trace_on && s.sync) {
        s.sync->SetSeedObserver([&s](int32_t frame, uint8_t item, const std::vector<uint8_t>& bytes, bool sent) {
            s.trace.Seed(frame, item, bytes, sent);
        });
    }
    // Sync check: needs the fight-state region list; until then only the inputs are compared.
    lc.disconnect_ms = 8000; // the other copy may be busy loading for a few seconds
    {
        std::lock_guard lk(s.loop_mutex);
        s.loop = std::make_unique<HostLoop>(lc, s.udp, std::move(hooks));
        if (s.pred_limit >= 0) {
            s.loop->SetPredictionLimit(s.pred_limit);
        }
    }
    s.loop->SetResimCost(s.resim_sim_ms, s.resim_budget_ms);
    s.loop_ready.store(true, std::memory_order_release);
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
        // Offline recordings keep the pad's connection (netplay inputs are always connected).
        d.connected = (in.flags & Netcore::kInputFlagConnected) != 0 || !Get().opt.replay;
    }
}

// After every Tick / TickRequests (caller holds loop_mutex): hand the session's time-sync rate to the present thread.
// The rate is time sync's slew (proportional to the offset) plus a brake trim (the offset integrated over time, only
// ever slowing this PC). The slew alone settles a PC that runs ahead of a slower peer at an offset of gap / gain frames
// (a 10 % slower peer: 4 frames, all predicted or waited); the trim removes that standing lead. Presentation timing
// only: the vblank period changes, game state never does.
void ApplyPace(State& s) {
    constexpr double kTrimPerFrameSecond = 0.015; // trim change per second per frame of offset
    constexpr double kTrimDeadband = 0.2;         // frames: closer than this, the trim holds
    constexpr double kTrimMax = 0.15;             // at most 15 % slower from the trim
    const s64 now = NowUs();
    const s64 dt_us = s.pace_last_us != 0 ? std::clamp<s64>(now - s.pace_last_us, 0, 100'000) : 0;
    s.pace_last_us = now;
    if (s.loop->Ended() || !s.opt.pace) {
        s.pace_trim = 0;
        Pace::Global().SetRate(1.0);
        return;
    }
    const double rate = s.loop->RateMultiplier();
    const double offset = s.loop->FrameOffset();
    if (s.opt.fast_slew && std::fabs(offset) > kTrimDeadband) {
        s.pace_trim = std::clamp(s.pace_trim - kTrimPerFrameSecond * offset * double(dt_us) * 1e-6, -kTrimMax, 0.0);
    }
    Pace::Global().SetRate(rate + s.pace_trim);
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
        LOG_INFO(Lib_Pad,
                 "jstars netplay: sync: ahead {:+.2f} frames, rate {:+.3f} % + brake trim {:+.3f} %, applied {:+.3f} % "
                 "(vblank pacing {})",
                 offset, (rate - 1.0) * 100.0, s.pace_trim * 100.0, (Pace::Global().Rate() - 1.0) * 100.0,
                 s.opt.pace ? "on" : "OFF");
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
             "jstars netplay: latency: time sync offset {:+.2f} frames, rate {:+.3f} % + brake trim {:+.3f} %, vblank "
             "pacing {} ({} vblanks adjusted, {:.1f} ms added, {:.1f} ms removed); {} input waits ({} woken by a "
             "packet, {:.1f} ms total, longest {:.1f} ms, {}); {} mid-frame resends",
             offset, (rate - 1.0) * 100.0, s.pace_trim * 100.0, s.opt.pace ? "on" : "OFF", ps.vblanks_adjusted,
             ps.slowed_ns / 1e6,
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

// The connection type in player words for the Connecting cover (the guide asks testers to note it).
std::string PathPlainWords(const std::string& path) {
    if (path == "lan") return "same network";
    if (path == "vpn") return "VPN";
    if (path == "relay") return "through the server";
    if (path.empty()) return {};
    return "direct";
}

// The link's on-screen status in plain words; the developer line (mode, delay, sync) goes to the log only, when its
// wording changes (ping aside) or every 30 s.
void LinkStatus(State& s) {
    SetStatus(s, s.loop->PlayerLine(s.path_words));
    std::string tech = s.loop->StatusLine();
    std::string key = tech;
    if (const size_t ms = key.find(" ms - "); ms != std::string::npos) {
        const size_t dash = key.rfind(" - ", ms);
        key.erase(dash == std::string::npos ? 0 : dash, ms + 3 - (dash == std::string::npos ? 0 : dash));
    }
    const int64_t now = NowUs();
    if (key != s.last_tech_line || now - s.last_tech_log_us >= 30'000'000) {
        s.last_tech_line = std::move(key);
        s.last_tech_log_us = now;
        LOG_INFO(Lib_Pad, "jstars netplay: status: {}", tech);
    }
}

void Finish(State& s) {
    EndInfo e;
    {
        std::lock_guard lk(s.loop_mutex);
        e = s.loop->End();
    }
    LOG_WARNING(Lib_Pad, "jstars netplay: match ended at frame {}: {}", e.frame, e.message);
    NativeGlue::OnEnd();
    Pace::Global().Clear();
    LogLatency(s, true);
    Voice::LogStats();
    CriClock::LogStats();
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
    if (AudioGate::On()) {
        AudioGate::Global().Disengage(); // back to the stock path once the rings play out
        const auto a = AudioGate::Global().GetStats();
        const auto& t = AudioGate::GlobalTickerStats();
        const auto& r = AudioRing::GlobalTotals();
        LOG_INFO(Lib_Pad,
                 "jstars netplay: frame-paced audio: {} boundaries, {} game frames of budget, {} waits ({} ms, max {} "
                 "ms), {} timeouts, {} idle writers, {} writers; rewinds {} ({} past the history); buffers played {} "
                 "muted {} free-run {} in {} stalls, bypassed {}; CRI server sleeps held to a boundary {}, released "
                 "by the valve {}; CRI server passes {} ({} blocked, {} timeouts, {} ms); host rings: "
                 "{} underruns ({} silent frames), {} overflows ({} frames dropped), {} joins",
                 a.steps, a.units, a.waits, a.wait_us / 1000, a.max_wait_us / 1000, a.timeouts, a.idle_marks,
                 a.writers, a.rewinds, a.rewind_misses, a.played, a.muted, a.free_run, a.free_episodes, a.bypassed,
                 a.ticker_held, a.ticker_valve, t.passes.load(),
                 t.blocked.load(), t.timeouts.load(), t.wait_us.load() / 1000, r.underruns.load(),
                 r.silent_frames.load(), r.overflows.load(), r.dropped_frames.load(), r.joins.load());
        if (s.audio_engaged_us != 0) {
            const s64 dt = std::max<s64>(NowUs() - s.audio_engaged_us, 1);
            LOG_INFO(Lib_Pad,
                     "jstars netplay: frame-paced audio: host device played {} frames in {} s ({} frames/s; 48000 per "
                     "playing port = real time); free run: {} stalls, longest {} ms",
                     r.popped_frames.load() - s.audio_engaged_popped, dt / 1'000'000,
                     (r.popped_frames.load() - s.audio_engaged_popped) * 1'000'000 / u64(dt), a.free_episodes,
                     a.free_max_gap_us / 1000);
        }
    }
    {
        auto& fx = HostEffects::Global();
        fx.Flush();
        if (fx.Held() != 0) {
            LOG_INFO(Lib_Pad,
                     "jstars netplay: host effects held during re-run frames: {} (pad vibration / light bar), {} "
                     "replaced by a newer one, {} run at the next first-run frame",
                     fx.Held(), fx.Replaced(), fx.Ran());
        }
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
                 "{} saves, {} checksums; predicted remote inputs {} ({} wrong, {} differed only in unread pad "
                 "fields); checkpoints agreed {} (newest frame {}), final frame {}",
                 st.frames, st.resim_frames, st.resims, st.max_resim_depth, st.saves, st.checksums,
                 st.predicted_inputs, st.mispredicted_inputs, st.masked_predictions, st.checkpoints_agreed,
                 st.agreed_frame,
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
    LOG_INFO(Lib_Pad, "jstars netplay: largest datagram sent {} bytes ({} above 1200)", s.udp.Stats().largest_sent,
             s.udp.Stats().over_vpn_size);
    SetStatus(s, e.message);
    s.phase = Phase::Ended;
    // Both PCs end here (the end notice keeps going out from Poll): files, the line on screen, the close.
    EndMatchFiles(s, e);
    TraceEnd(s, e, true);
    Glue::ShowEnd(EndLine(e), e.kind != EndKind::LocalQuit);
    // Lobby session: the return hand-off and a close even when end_exit_s is 0 (first CloseGameAfter wins).
    AutostartGlue::OnLinkEnded(static_cast<int>(e.kind), e.kind == EndKind::LocalQuit, EndLine(e), s.opt.end_exit_s);
    Glue::CloseGameAfter(s.opt.end_exit_s);
}

// While the load gate holds the main thread: keep answering the other PC (the keep-alive thread stays out of the way
// because last_game_call_us keeps moving).
void KeepLinkAlive(State& s, s64 now, s64& last_poll) {
    if (now - last_poll < 2000) {
        return;
    }
    last_poll = now;
    if (!s.loop) {
        return; // the replay player: no link
    }
    std::lock_guard lk(s.loop_mutex);
    s.loop->Poll();
    s.last_game_call_us.store(now, std::memory_order_relaxed);
}

// Runs the barrier for `frame` until it opens (bounded inside the barrier).
void HoldForLoaders(State& s, s32 frame, bool light = false) {
    s64 last_poll = NowUs();
    while (s.load_barrier->Step(frame, NowUs(), light) == LoadSync::Verdict::Hold) {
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
                     "{} ticker passes ({} early), {} light, {} timeouts",
                     s.load_window_start, rel.frame, st.gated - l.gated, (st.total_wait_us - l.total_wait_us) / 1000,
                     st.max_wait_us / 1000, st.max_wait_frame, st.passes - l.passes,
                     st.early_passes - l.early_passes, st.light - l.light, st.timeouts - l.timeouts);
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

// The load gate for `frame` (about to run): barrier, report, agreed release in mode 2. `player`: whose pad this
// boundary reads (0/1); player 2's read right after player 1's is a light boundary (load_sync.h, fast gate).
void LoadGate(State& s, s32 frame, int player) {
    const bool light = player == 1 && s.load_prev_player == 0 && s.load_prev_frame == s64(frame) - 1;
    s.load_prev_frame = frame;
    s.load_prev_player = player;
    HoldForLoaders(s, frame, light);
    const LoadSync::Release& rel = s.load_barrier->Last();
    if (rel.passes > 0) {
        s.load_gate_frame = frame;
    }
    LoadSync::FrameReport rep;
    rep.frame = frame;
    rep.fp = rel.fp;
    rep.flags = rel.timed_out ? 1 : 0;
    if (s.load_x) { // the replay player has the barrier only (no other PC to compare with)
        {
            std::lock_guard lk(s.loop_mutex);
            s.load_x->Report(rep, NowUs());
        }
        if (s.load_mode == 2) {
            AgreeRelease(s, frame, rep);
        }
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
    JStars::M0::SafeCopy(dst, reinterpret_cast<const void*>(addr), n); // zero-filled if unmapped since the check
#else
    std::memcpy(dst, reinterpret_cast<const void*>(addr), n);
#endif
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
        // Every chain item's block (not only the RNG and the timer, which exist before the fighters). The battle
        // cameras (cam2_f*) do not count: COM fighters and empty fighter slots have none.
        const size_t blocks = size_t(std::count_if(fight.begin(), fight.end(), [](const auto& r) {
            return r.name.find(".o") == std::string::npos && r.name.rfind("cam2_f", 0) != 0;
        }));
        if (blocks + size_t(Resim::BattleCamera::kInFightHash ? Resim::BattleCamera::kFighters : 0) <
            Resim::Rewind::FightItemCount()) {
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

// ---- frame-paced guest audio (audio_gate.h)

void TickerPassFor(State& s, s64 frame, const char* when) {
    LoadSync::Tracker* tracker = LoadSync::GlobalTracker();
    if (tracker == nullptr) {
        return;
    }
    AudioGate::TickerPassConfig tc;
    const auto r = AudioGate::TickerPass(
        *tracker, tc, [] { return NowUs(); },
        [](int64_t us) { Common::AccurateSleep(std::chrono::microseconds(us), nullptr, false); });
    if ((r.timed_out || r.blocked) && ++s.audio_timeout_logs <= 10) {
        LOG_WARNING(Lib_Pad, "jstars netplay: frame {}: the CRI server pass {} the audio step {} after {} us", frame,
                    when, r.blocked ? "was blocked mid-pass" : "timed out", r.waited_us);
    }
}

// The boundary of `frame`, after the load gate and before the frame runs: raise the audio budget by the frame's
// game frames (a read of player 2's pad is the second read of the same game frame in a 2P match), wait until the
// guest's audio threads are parked at it, then let the CRI server publish the result (player status).
void AudioStep(State& s, s64 frame, bool rerun, int player) {
    if (!AudioGate::On()) {
        return;
    }
    const u32 units = (s.opt.audio_all || player <= 0) ? 1u : 0u;
    // With the CRI frame clock the server runs only on kicks: always the same passes per boundary (the load gate's
    // passes come on top; they all see the same clock, so a status flip needs no particular count).
    if (units != 0 && s.opt.audio_pass >= 2 && (s.load_gate_frame != frame || CriClock::Installed())) {
        TickerPassFor(s, frame, "before"); // requests the frame queued (play / stop) reach the mixer first
    }
    const auto r = AudioGate::Global().Step(frame, rerun, units);
    if (units != 0 && s.opt.audio_pass >= 1) {
        TickerPassFor(s, frame, "after");
    }
    const s64 now = NowUs();
    const auto& rt = AudioRing::GlobalTotals();
    const u64 pushed = rt.pushed_frames.load(), popped = rt.popped_frames.load(), over = rt.overflows.load();
    if (s.audio_first_logged == 0) {
        s.audio_first_logged = 1;
        s.audio_engaged_us = now;
        s.audio_engaged_popped = popped;
        LOG_INFO(Lib_Pad, "jstars netplay: frame-paced audio engaged at frame {} ({} live audio writer(s))", frame,
                 r.live);
    }
    {
        // A free-run episode: the main thread was outside a boundary for longer than free_run_us. Say how long, how
        // many buffers it granted, and whether the host device drained the rings at real time meanwhile (48000
        // frames per second per playing port) or at once.
        const auto st = AudioGate::Global().GetStats();
        if (st.free_episodes != s.audio_free_episodes_seen && ++s.audio_free_logs <= 20) {
            const s64 dt = std::max<s64>(now - s.audio_prev_step_us, 1);
            LOG_WARNING(Lib_Pad,
                        "jstars netplay: frame {}: audio free run #{}: the main thread was outside a frame boundary "
                        "{} ms (threshold {} ms; longest so far {} ms; port {} first); {} buffers granted since the "
                        "last boundary ({} in all); since the last boundary ({} ms) the host rings took {} frames, "
                        "played {} ({} frames/s; 48000 per playing port = real time), {} overflows",
                        frame, st.free_episodes, st.free_last_gap_us / 1000, s.opt.audio.free_run_us / 1000,
                        st.free_max_gap_us / 1000, st.free_last_port, st.free_run - s.audio_free_buffers_seen,
                        st.free_run, dt / 1000, pushed - s.audio_prev_pushed, popped - s.audio_prev_popped,
                        (popped - s.audio_prev_popped) * 1'000'000 / u64(dt), over - s.audio_prev_overflows);
        }
        s.audio_free_episodes_seen = st.free_episodes;
        s.audio_free_buffers_seen = st.free_run;
    }
    s.audio_prev_step_us = now;
    s.audio_prev_pushed = pushed;
    s.audio_prev_popped = popped;
    s.audio_prev_overflows = over;
    if (r.timed_out && ++s.audio_timeout_logs <= 10) {
        LOG_WARNING(Lib_Pad,
                    "jstars netplay: frame {}: an audio thread did not reach the frame budget in {} us ({} live)",
                    frame, r.waited_us, r.live);
    }
}

// One gameplay frame: waits until both players' inputs for it are known.
void Step(State& s) {
    const AudioGate::BoundaryScope audio_boundary; // waiting here is not a stuck main thread: no audio free run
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
    // Time inside the boundary is not a hitch (session_trace.h); waiting for the other PC is a held frame.
    struct HeldMeter {
        State& s;
        s64 start;
        bool waited = false;
        ~HeldMeter() {
            const s64 d = NowUs() - start;
            s.held_us += d;
            if (waited) {
                ++s.held_frames;
                s.held_total_us += u64(d);
            }
        }
    } held{s, step_start};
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
            NativeGlue::OnFrame(r.frame, r.inputs);
            LogLatency(s, false);
            Voice::Install();
            CriClock::Install();
            Voice::OnFrame(r.frame, r.inputs[0].aux, r.inputs[1].aux, s.opt.role == Role::Host ? 0 : 1);
            LinkStatus(s);
            if (s.trace_on) {
                // The fight state right after the previous frame (the replay checks the same point), this run.
                TraceFightChecksum(s, r.frame - 1);
                s.trace.Ran(r.frame, r.inputs, false, &s.local_raw, s.boundary_player);
                s.trace_ran_max = std::max(s.trace_ran_max, r.frame);
            }
            RecordFrames(s);
            if (s.load_barrier) {
                // Last thing before the game runs the frame: everything loaded so far is finished on both PCs.
                LoadGate(s, static_cast<s32>(r.frame), s.boundary_player);
            }
            AudioStep(s, static_cast<s64>(r.frame), false, s.boundary_player);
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
            held.waited = true;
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

// ---- the replay player (JSTARS_REPLAY=<replay.jrp>; replay_file.h) ----

std::filesystem::path U8Path(const std::string& s) {
    return std::filesystem::path(std::u8string(s.begin(), s.end()));
}

std::string ReplayFileName(const State& s) {
    return U8Path(s.opt.replay_path).filename().string();
}

// What the replay found, as a word for replay_result.json.
std::string ReplayStatus(const State& s) {
    if (!s.feed) {
        return "error";
    }
    if (s.feed->Mismatches() > 0 || s.feed->ReaderMismatches() > 0) {
        return "mismatch";
    }
    return s.feed->Stopped() == Replay::Feed::Stop::Gap ? "gap" : "ok";
}

// The end of a replay (once): replay_result.json (JSTARS_REPLAY_RESULT, default <replay>.result.json), the log line,
// the line on screen and the close (JSTARS_REPLAY_EXIT_S; not at exit).
void ReplayEnd(State& s, const std::string& status, const std::string& note, bool at_exit = false) {
    if (s.replay_done.exchange(true)) {
        return;
    }
    s.phase = Phase::Ended;
    const Replay::Feed none(s.replay_data, Replay::CheckKind::Fight);
    const Replay::Feed& f = s.feed ? *s.feed : none;
    Replay::ResultFacts r;
    r.file = ReplayFileName(s);
    r.status = status;
    r.note = note;
    r.frames_run = u64(std::max<Netcore::Frame>(f.Played(), 0));
    if (f.FirstMismatchPart() >= 0) {
        r.first_parts = Resim::Rewind::FightPartNames(f.FirstMismatchPart(), Netcore::kMaxRegions);
    }
    r.save_check = s.replay_save_check;
    r.users_check = s.replay_users_check;
    r.det_check = s.replay_det_check;
    const char* rv = std::getenv("JSTARS_REPLAY_RESULT");
    const std::string out = rv != nullptr && *rv != '\0' ? std::string(rv) : s.opt.replay_path + ".result.json";
    {
        std::ofstream o(U8Path(out), std::ios::binary | std::ios::trunc);
        o << Replay::ResultJson(s.replay_data, f, r);
    }
    std::string line;
    if (status == "ok") {
        line = fmt::format("Replay finished: {} frames, {} of {} checksums matched", f.Played(), f.Compared(),
                           f.Expected());
    } else if (status == "mismatch") {
        const Netcore::Frame rf = f.FirstReaderMismatch();
        const Netcore::Frame cf = f.FirstMismatch();
        const Netcore::Frame first = rf == Netcore::kNoFrame ? cf : cf == Netcore::kNoFrame ? rf : std::min(rf, cf);
        line = fmt::format("Replay: the game went a different way at frame {} ({} mismatches)", first,
                           f.Mismatches() + f.ReaderMismatches());
    } else if (status == "gap") {
        line = fmt::format("Replay stopped at frame {}: frames missing in the file", f.Played());
    } else {
        line = "Replay: " + (note.empty() ? status : note);
    }
    s.replay_end_text = line;
    SetStatus(s, line);
    LOG_INFO(Lib_Pad,
             "jstars replay: {} ({}): {} frames run, {} checksums compared of {} recorded, {} mismatches (first at "
             "frame {}{}); pad reads compared {}, {} in another order (first at frame {}); start: save {}, users {}, "
             "switches {}; result written to {}",
             status, note.empty() ? "-" : note, f.Played(), f.Compared(), f.Expected(), f.Mismatches(),
             f.FirstMismatch(), r.first_parts.empty() ? std::string() : ", fight item(s) " + r.first_parts,
             f.ReadersCompared(), f.ReaderMismatches(), f.FirstReaderMismatch(),
             r.save_check.empty() ? "-" : r.save_check, r.users_check.empty() ? "-" : r.users_check,
             r.det_check.empty() ? "-" : r.det_check, U8Path(out).filename().string());
    if (!at_exit) {
        Glue::ShowEnd(line, status != "ok");
        if (s.opt.replay_exit_s > 0) {
            Glue::CloseGameAfter(s.opt.replay_exit_s);
        }
    }
}

// A replayed checksum against the recorded one (resim: the session checksum; delay-based / offline: the fight state).
void ReplayCompare(State& s, Netcore::Frame f, u64 value, std::span<const u64> parts) {
    if (!s.feed || s.replay_done.load()) {
        return;
    }
    if (!s.feed->Compare(f, value, parts) && !s.replay_mismatch_logged) {
        s.replay_mismatch_logged = true;
        const int part = s.feed->FirstMismatchPart();
        LOG_ERROR(Lib_Pad,
                  "jstars replay: FIRST MISMATCH at frame {}: recorded {:#018x}, replayed {:#018x}; first differing "
                  "part {} ({}). Next: JSTARS_DIVERGE_DIR with JSTARS_DIVERGE_FROM/TO around this frame "
                  "(Replay-Session.ps1 -Diverge)",
                  f, s.feed->FirstExpected(), s.feed->FirstActual(), part,
                  part >= 0 ? Resim::Rewind::FightPartNames(part, Netcore::kMaxRegions) : std::string("unknown"));
        if (s.opt.replay_stop) {
            ReplayEnd(s, "mismatch", "stopped at the first mismatch (JSTARS_REPLAY_STOP=1)");
        }
    }
}

// The pad the game read at the boundary of `f` against the recording's (first runs). A difference means the game
// is already on another path, often long before a fight checksum can tell (e.g. one user logged in where the
// recording had two: the game reads one pad per frame instead of two).
void ReplayReader(State& s, Netcore::Frame f, int reader) {
    if (!s.feed || s.replay_done.load()) {
        return;
    }
    if (!s.feed->CompareReader(f, reader) && !s.replay_reader_logged) {
        s.replay_reader_logged = true;
        LOG_ERROR(Lib_Pad,
                  "jstars replay: FIRST PAD-READ MISMATCH at frame {}: the recording read pad {} at this boundary, the "
                  "replay read pad {}; the game is on another path from here (start conditions: save {}, users {})",
                  f, s.feed->FirstReaderExpected() + 1, s.feed->FirstReaderActual() + 1,
                  s.replay_save_check.empty() ? "-" : s.replay_save_check,
                  s.replay_users_check.empty() ? "-" : s.replay_users_check);
        if (s.opt.replay_stop) {
            ReplayEnd(s, "mismatch", "stopped at the first pad-read mismatch (JSTARS_REPLAY_STOP=1)");
        }
    }
}

void ReplayProgress(State& s, Netcore::Frame f) {
    if (f % 1800 == 0) {
        LOG_INFO(Lib_Pad, "jstars replay: frame {} of {}: {} checksums compared, {} mismatches", f,
                 s.feed->LastFrame(), s.feed->Compared(), s.feed->Mismatches());
        SetStatus(s, fmt::format("Replay - frame {} of {}", f, s.feed->LastFrame()));
    }
}

// Start-state sync seeds the joiner wrote (delay-based recordings): written again before the same frame.
void ReplaySeeds(State& s, Netcore::Frame f) {
    if (s.seed_items.empty()) {
        return;
    }
    for (const Replay::SeedRec* r : s.feed->SeedsAt(f)) {
        if (r->item >= s.seed_items.size() || r->bytes.size() != s.seed_items[r->item].size) {
            LOG_WARNING(Lib_Pad, "jstars replay: seed item {} at frame {} does not match the item list", r->item, f);
            continue;
        }
        const SyncItem& it = s.seed_items[r->item];
        Chain c;
        GuestAccess g;
        g.module_base = &ModuleBase;
        g.read = &GuestRead;
        g.write = &GuestWrite;
        u64 a = 0;
        if (!ParseChain(it.chain, c) || !ResolveChain(c, g, a) || !GuestWrite(a, r->bytes.data(), r->bytes.size())) {
            LOG_WARNING(Lib_Pad, "jstars replay: seed {} could not be written before frame {}", it.name, f);
            continue;
        }
        LOG_INFO(Lib_Pad, "jstars replay: seed {} written before frame {} (as recorded)", it.name, f);
    }
}

// First boundary of a replay: the feed, the seeds, the load barrier (no exchange: there is no other PC).
bool SetupReplay(State& s) {
    if (!s.replay_loaded) {
        ReplayEnd(s, "error", s.replay_error.empty() ? std::string("the replay could not be read") : s.replay_error);
        return false;
    }
    const Replay::Header& h = s.replay_data.header;
    const Replay::CheckKind kind = s.opt.window > 0 ? Replay::CheckKind::Session : Replay::CheckKind::Fight;
    s.feed = std::make_unique<Replay::Feed>(s.replay_data, kind);
    LOG_INFO(Lib_Pad,
             "jstars replay: playing {} ({} side, {}): {} frames, {} {} checksums to compare, {} rewinds and {} "
             "events recorded{}",
             ReplayFileName(s), h.side, h.netplay != 0 ? (s.opt.window > 0 ? "resim netplay" : "delay-based netplay")
                                                       : "offline",
             s.feed->LastFrame() + 1, s.feed->Expected(), kind == Replay::CheckKind::Session ? "session" : "fight-state",
             s.replay_data.rewinds.size(), s.replay_data.events.size(),
             s.replay_data.truncated ? "; the file was cut short (a crash): it plays up to the last whole block" : "");
    if (s.feed->Expected() == 0) {
        LOG_WARNING(Lib_Pad, "jstars replay: no checksums recorded: the replay runs but cannot be checked");
    }
    // Start conditions: the replay goes the same way only from the same save data, with as many users (pads) and
    // the same effective determinism switches as the recording.
    {
        const int want = Replay::PadUsersFor(s.replay_data);
        const int have = Glue::LoggedInUsers();
        s.replay_users_check = want == 0 ? fmt::format("not recorded ({} here)", have)
                               : want == have ? fmt::format("same ({})", have)
                                              : fmt::format("different (recorded {}, here {})", want, have);
        if (want != 0 && want != have) {
            LOG_ERROR(Lib_Pad,
                      "jstars replay: the recording had {} user(s) logged in, this run has {}: the game reads another "
                      "number of pads per frame and goes another way (JSTARS_PAD_USERS; disconnect extra controllers)",
                      want, have);
        }
        if (h.has_save) {
            const Replay::SaveDigestInfo sd = Replay::DigestSaves(Glue::HomeDir());
            const bool same = sd.digest == h.save_digest && sd.files == h.save_files;
            s.replay_save_check =
                same ? fmt::format("same ({} files)", sd.files)
                     : fmt::format("different (recorded {} files {}, here {} files {})", h.save_files,
                                   Replay::Hex16(h.save_digest), sd.files, Replay::Hex16(sd.digest));
            if (!same) {
                LOG_ERROR(Lib_Pad,
                          "jstars replay: the save data differs from the recording's ({}); restore the save the "
                          "session started from (Replay-Session.ps1 -Save; none when the recording had 0 files)",
                          s.replay_save_check);
            }
        } else {
            s.replay_save_check = "not recorded";
        }
        const std::string det = h.netplay != 0 ? DetText(s.opt) : std::string("offline (no netplay switches)");
        s.replay_det_check = h.det.empty() ? "not recorded"
                             : det == h.det  ? "same"
                                             : fmt::format("different (recorded '{}', here '{}')", h.det, det);
        if (!h.det.empty() && det != h.det) {
            LOG_ERROR(Lib_Pad, "jstars replay: determinism switches differ from the recording: recorded '{}', here '{}'",
                      h.det, det);
        }
        LOG_INFO(Lib_Pad, "jstars replay: start conditions: users {}, save {}, switches {}; resim phases {}",
                 s.replay_users_check, s.replay_save_check, s.replay_det_check,
                 (h.frame_flags & Replay::kFrameFlagPredicting) != 0 ? "recorded per frame"
                                                                       : "taken from the phase events (older file)");
    }
    if (s.opt.window == 0 && h.netplay != 0 && h.side == "join" && !s.replay_data.seeds.empty()) {
        if (LoadSyncItems(s.opt, s.seed_items) && ItemListHash(s.seed_items) != h.seed_list_hash) {
            LOG_WARNING(Lib_Pad, "jstars replay: the recording used another seed item list; seeds not written");
            s.seed_items.clear();
        }
    }
    const LoadSync::Config& lcfg = LoadSync::GlobalConfig();
    if (LoadSync::Tracker* tracker = LoadSync::GlobalTracker(); tracker != nullptr && lcfg.mode > 0) {
        s.load_mode = lcfg.mode;
        s.load_barrier = std::make_unique<LoadSync::Barrier>(lcfg.barrier, *tracker);
        LOG_INFO(Lib_Pad, "jstars replay: load sync barrier on (mode {} recorded; no other PC to agree with)",
                 lcfg.mode);
    }
    return true;
}

// Delay-based / offline recordings: one boundary of the replay (the netplay Step without the network).
void ReplayStep(State& s) {
    const AudioGate::BoundaryScope audio_boundary;
    // The fight state right after the previous frame: the point the recorder hashed.
    const Netcore::Frame prev = s.feed->Played() - 1;
    if (prev >= 0 && s.feed->Expects(prev)) {
        u64 value = 0;
        std::array<u64, Netcore::kMaxRegions> parts{};
        int n = 0;
        if (FightChecksum(value, parts, n)) {
            ReplayCompare(s, prev, value, std::span<const u64>(parts.data(), size_t(n)));
        }
    }
    if (s.replay_done.load()) {
        return;
    }
    Netcore::Frame f = 0;
    Netcore::InputFrame in{};
    if (!s.feed->Next(f, in)) {
        ReplayEnd(s, ReplayStatus(s),
                  s.feed->Stopped() == Replay::Feed::Stop::Gap ? "frames missing in the file" : "end of the recording");
        return;
    }
    ReplayReader(s, f, s.boundary_player);
    ReplaySeeds(s, f);
    s.current = in;
    s.have_frame = true;
    NativeGlue::OnFrame(f, in);
    Voice::Install();
    CriClock::Install();
    Voice::OnFrame(f, in[0].aux, in[1].aux, s.opt.role == Role::Host ? 0 : 1);
    if (s.load_barrier) {
        LoadGate(s, static_cast<s32>(f), s.boundary_player);
    }
    AudioStep(s, static_cast<s64>(f), false, s.boundary_player);
    ReplayProgress(s, f);
}

// ---- offline recording (JSTARS_REPLAY_RECORD=1 without JSTARS_NETPLAY) ----

void OpenOfflineTrace(State& s) {
    s.offline_tried = true;
    ParseTraceOptions(s.opt);
    if (!s.opt.record) {
        return;
    }
    HandshakeInfo info;
    info.build_label = Glue::BuildLabel();
    const JStars::Mode::Mode mode = JStars::Mode::Current();
    info.config_text = Profile::ConfigText(&Env, JStars::Mode::Key(mode), info.build_label, "none");
    info.config_digest = JStars::Mode::FoldConfigDigest(Profile::Fnv64(info.config_text), mode);
    OpenTrace(s, info, false);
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

// No pause in online fights: this boundary's fight facts (no_pause.h Sample), guest reads only.
// JSTARS_NETPLAY_FAST_PAUSE_SAMPLE=0: search the fight clock owner in every scene and look the eboot base up every
// boundary (as before). Default: the owner only in the battle scene (the gate ignores it elsewhere: same decision) and
// the eboot base cached once found (the main module never moves).
bool FastPauseSample() {
    static const bool on = [] {
        const char* v = std::getenv("JSTARS_NETPLAY_FAST_PAUSE_SAMPLE");
        return v == nullptr || *v != '0';
    }();
    return on;
}

NoPause::Sample PauseSample() {
    static u64 cached_eboot = 0;
    u64 eboot = FastPauseSample() ? cached_eboot : 0;
    if (eboot == 0) {
        if (!ModuleBase("eboot", eboot)) {
            return {};
        }
        if (FastPauseSample()) {
            cached_eboot = eboot;
        }
    }
    return NoPause::ReadSample(
        [](u64 addr, u64* v) {
            *v = 0;
            return GuestRead(addr, v, sizeof(*v));
        },
        eboot, !FastPauseSample());
}

// First-run boundaries of a linked match: battle scene and fight state (no_pause.h Gate). Changes are logged (64 at
// most).
void UpdatePauseGate(State& s) {
    const bool was = s.pause_gate.InFight();
    s.pause_gate.Update(PauseSample());
    const bool now = s.pause_gate.InFight();
    s.pause_masking.store(now, std::memory_order_relaxed);
    if (was != now && s.pause_gate_logs < 64) {
        ++s.pause_gate_logs;
        LOG_INFO(Lib_Pad, "jstars netplay: no pause: {} at frame {}",
                 now ? "battle, OPTIONS masked"
                     : (s.pause_gate.Ended() ? "fight ended, OPTIONS back (post-fight menu)" : "no battle"),
                 JStars::FrameClock::Frame());
    }
}

void OnPadRead(int player, bool boundary, OrbisPadData* data, int count) {
    if (!Enabled()) {
        return;
    }
    if (data == nullptr || count < 0) {
        count = 0;
    }
    auto& s = Get();
    if (s.opt.no_pause && boundary && s.phase == Phase::Linked && !Resim::InResim()) {
        const PerfSteps::Scope ps(PerfSteps::kPauseGate);
        UpdatePauseGate(s);
    }
    if (boundary && s.phase == Phase::Linked && !Resim::InResim() && NativeGlue::On()) {
        // native Online Battle (native_online.h): the scene, the sink's slots, the takeover, the ownership line
        const PerfSteps::Scope ps(PerfSteps::kNativeBound);
        NativeGlue::OnBoundary(JStars::FrameClock::Frame(), s.opt.role == Role::Host ? 0 : 1, 2);
    }
    if (player == 0 && count > 0) {
        // native online: rx / ry inverted per this PC's camera options before anything reads s.local (sent, run and
        // recorded post-invert, as the game's own online sender does); unchanged otherwise
        s.local = NativeGlue::SenderInput(ToInput(data[count - 1]));
        if (s.opt.no_pause) {
            // Before anything reads s.local (delay-based Tick, resim LocalInput, suggestions): the input is sent, run
            // and recorded masked, so both PCs see the same value.
            if (s.pause_gate.NoteBlocked(s.local.buttons)) {
                LOG_INFO(Lib_Pad, "jstars netplay: pause blocked in online fight (frame {})",
                         JStars::FrameClock::Frame());
            }
            s.local.buttons = s.pause_gate.Mask(s.local.buttons);
        }
        u8 b[8];
        s.local.ToBytes(b);
        u64 v = 0;
        std::memcpy(&v, b, 8);
        s.local_bytes.store(v, std::memory_order_relaxed);
        s.local_raw = ToRaw(data[count - 1]); // before the netplay override: the session replay's local pad
    }
    if (boundary && s.trace_on) {
        // Hitch meter: main-thread time between boundaries, minus the time held inside them.
        s.trace.Boundary(NowUs(), Netcore::Frame(JStars::FrameClock::Frame()) - 1, s.held_us);
        s.held_us = 0;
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
            ApplyRead(s.current, player, data, count);
        }
        return;
    }
    if (s.opt.replay) {
        // The replay player (delay-based / offline recordings): the recorded inputs at the same boundaries.
        if (boundary) {
            if (s.phase == Phase::Setup) {
                s.phase = SetupReplay(s) ? Phase::Linked : Phase::Off;
            }
            if (s.phase == Phase::Linked) {
                s.boundary_player = player;
                ReplayStep(s);
            }
            AfterBoundary(s, JStars::FrameClock::Frame());
        }
        if (s.phase == Phase::Linked && s.have_frame && count > 0 && (player == 0 || player == 1)) {
            ApplyRead(s.current, player, data, count);
        }
        return;
    }
    if (boundary) {
        if (s.phase == Phase::Setup) {
            s.phase = Setup(s) ? Phase::Linked : Phase::Off;
        }
        if (s.phase == Phase::Linked) {
            s.boundary_player = player;
            Step(s);
        } else if (s.phase == Phase::Ended && s.loop) {
            std::lock_guard lk(s.loop_mutex);
            s.loop->Poll(); // answer the other PC, resend the end notice
        }
        AfterBoundary(s, JStars::FrameClock::Frame());
    }
    if (s.phase == Phase::Linked && s.have_frame && count > 0 && (player == 0 || player == 1)) {
        ApplyRead(s.current, player, data, count);
    }
}

namespace {

// The match as seen by the resim driver: same socket, handshake and keep-alive as delay-based.
class LinkSource final : public Resim::RequestSource {
public:
    Kind Next(const Netcore::Input8& local, std::vector<Netcore::Request>& out) override {
        const PerfSteps::Scope ps_next(PerfSteps::kNext);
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
            const PerfSteps::Scope ps(PerfSteps::kTick);
            std::lock_guard lk(s.loop_mutex);
            k = s.loop->TickRequests(local, out);
            ApplyPace(s);
        }
        s.last_game_call_us.store(NowUs(), std::memory_order_relaxed);
        switch (k) {
        case TickKind::Run: {
            if (s.opt.test_slow_us > 0) {
                // TEST slow PC: extra main-thread work per frame (timing only; nothing the game sees changes)
                const s64 until = NowUs() + s.opt.test_slow_us;
                while (NowUs() < until) {
                }
            }
            const PerfSteps::Scope ps(PerfSteps::kStatus);
            LinkStatus(s);
            RecordFrames(s);
            return Kind::Requests;
        }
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
        if (s.trace_on) {
            s.trace.Parts(frame, value, regions); // the session keeps the value only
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

// Resim recordings: the recorded confirmed inputs as the driver's requests (Advance, and Checksum where one was
// recorded); the driver never rewinds (nothing is predicted).
class ReplaySource final : public Resim::RequestSource {
public:
    Kind Next(const Netcore::Input8&, std::vector<Netcore::Request>& out) override {
        auto& s = Get();
        out.clear();
        if (s.phase == Phase::Setup) {
            s.phase = SetupReplay(s) ? Phase::Linked : Phase::Off;
        }
        if (s.phase != Phase::Linked || !s.feed) {
            return Kind::Ended;
        }
        if (!s.feed->NextRequests(out)) {
            ReplayEnd(s, ReplayStatus(s),
                      s.feed->Stopped() == Replay::Feed::Stop::Gap ? "frames missing in the file"
                                                                     : "end of the recording");
            return Kind::Ended;
        }
        if (!out.empty()) {
            ReplayProgress(s, out.front().frame);
        }
        return Kind::Requests;
    }
    void SetChecksum(Netcore::Frame frame, u64 value, std::span<const u64> regions) override {
        ReplayCompare(Get(), frame, value, regions);
    }
    void Abort(const std::string& reason) override {
        ReplayEnd(Get(), "error", reason);
    }
    std::string EndText() const override {
        return Get().replay_end_text;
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
    static ReplaySource replay;
    if (Enabled() && Get().opt.replay) {
        return replay;
    }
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
    NativeGlue::OnFrame(Netcore::Frame(s.resim_run_frame), inputs);
    // Resim: OnResimRun stored the frame just before (re-runs included: a lower frame is a rewind).
    // The agreement reads the aux bytes of a frame far enough back to be confirmed on both PCs (the
    // prediction never runs more than the window ahead of the confirmed frame), so a predicted aux
    // byte never decides anything and an aux change never costs a re-run.
    Voice::Install();
    CriClock::Install();
    {
        const Netcore::Frame lagged = Netcore::Frame(s.resim_run_frame) - Netcore::Frame(s.opt.window + 8);
        Netcore::Input8 a0, a1;
        bool known = false;
        if (lagged >= 0 && s.loop) {
            std::lock_guard lk(s.loop_mutex);
            const Netcore::Session* ses = s.loop->GetSession();
            known = ses != nullptr && ses->ConfirmedInput(lagged, 0, a0) && ses->ConfirmedInput(lagged, 1, a1);
        } else if (lagged >= 0 && s.feed) {
            Netcore::InputFrame in{};
            known = s.feed->InputsOf(lagged, in); // the replay: the same frame's recorded aux bytes
            a0 = in[0];
            a1 = in[1];
        }
        const PerfSteps::Scope ps(PerfSteps::kVoice);
        if (known) {
            Voice::OnFrame(s.resim_run_frame, a0.aux, a1.aux, s.opt.role == Role::Host ? 0 : 1);
        } else {
            Voice::OnFrameUnknown(s.resim_run_frame);
        }
    }
}

void ApplyRead(const Netcore::InputFrame& inputs, int reader, OrbisPadData* data, int count) {
    Netcore::Input8 in;
    if (data != nullptr && count > 0 && NativeGlue::PadRead(reader, inputs, &in)) {
        Apply(in, data, count);
    }
}

void ApplyInput(const Netcore::Input8& in, OrbisPadData* data, int count) {
    if (data != nullptr && count > 0) {
        Apply(in, data, count);
    }
}

void SetResimCost(double sim_ms, double budget_ms) {
    auto& s = Get();
    if (sim_ms > 0) {
        s.resim_sim_ms = sim_ms;
    }
    if (budget_ms > 0) {
        s.resim_budget_ms = budget_ms;
    }
    if (!s.loop) {
        return;
    }
    std::lock_guard lk(s.loop_mutex);
    s.loop->SetResimCost(sim_ms, budget_ms);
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

void RecordFightItems(Netcore::Frame frame, const std::vector<u64>& hashes) {
    auto& s = Get();
    if (s.opt.desync_items <= 0 || hashes.empty()) {
        return;
    }
    std::lock_guard rk(s.rec_mutex);
    if (s.rec.Begun() && !s.files_gate.Claimed()) {
        s.rec.Items(frame, hashes.data(), hashes.size());
    }
}

bool ResimNet(ResimNetInfo* out) {
    auto& s = Get();
    if (s.opt.replay) {
        // The replay: every frame handed out is final (no prediction, nothing to rewind).
        if (!s.feed) {
            return false;
        }
        out->current = s.feed->Played();
        out->confirmed = out->finalized = out->agreed = s.feed->Played() - 1;
        return true;
    }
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
    out->masked = st.masked_predictions;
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
    if (s.opt.replay && s.feed) {
        // The replay never predicts; the live run skipped the load gate on frames it first ran predicted: so does
        // the replay (the gate's passes and waits are part of what the game saw).
        predicting = s.feed->PredictingAt(frame);
    }
    if (resim && frame <= s.resim_run_frame && !s.opt.replay) {
        // A rewind: the match report lists it ([resims]); the first re-run frame after the newest run.
        std::lock_guard rk(s.rec_mutex);
        if (s.rec.Begun() && !s.files_gate.Claimed()) {
            s.rec.Resim(s.resim_run_frame, static_cast<uint32_t>(s.resim_run_frame - frame + 1));
        }
    }
    s.resim_run_frame = frame;
    if (!resim) {
        s.resim_run_predicting = predicting;
    }
    // Session frame f runs as boundary f + 1 of the frame-derived clock (equal on both PCs, re-runs included).
    {
        const PerfSteps::Scope ps(PerfSteps::kDetTime);
        DetTime::OnBoundary(static_cast<u64>(frame) + 1);
    }
    if (resim) {
        return;
    }
    {
        const PerfSteps::Scope ps(PerfSteps::kLatency);
        LogLatency(s, false);
    }
    if (!s.det_time_logged && DetTime::DeterministicReads() != 0) {
        s.det_time_logged = true;
        LOG_INFO(Lib_Pad, "jstars netplay: first frame-derived time read answered (frame {})", frame);
    }
    if (!predicting && s.load_barrier && s.phase == Phase::Linked) {
        // Lockstep (no prediction): the load gate as in delay-based play.
        const PerfSteps::Scope ps(PerfSteps::kLoadGate);
        LoadGate(s, static_cast<s32>(frame), tl_player);
    }
    const PerfSteps::Scope ps_after(PerfSteps::kAfter);
    AfterBoundary(s, static_cast<u64>(frame) + 1, !predicting || s.opt.replay); // the replay: every frame final
}

void OnResimAudio(Netcore::Frame frame, bool resim, bool predicting, int reader) {
    auto& s = Get();
    if (s.phase != Phase::Linked) {
        return;
    }
    if (!resim) {
        HostEffects::Global().Flush(); // what re-run frames asked of the pad, once, with the newest values
    }
    AudioStep(s, static_cast<s64>(frame), resim, reader);
}

bool Leave() {
    if (!Enabled()) {
        return false;
    }
    auto& s = Get();
    if (!s.loop_ready.load(std::memory_order_acquire) || s.phase.load() != Phase::Linked) {
        return false;
    }
    LOG_INFO(Lib_Pad, "jstars netplay: the local player leaves the session");
    std::lock_guard lk(s.loop_mutex);
    s.loop->Quit(); // the game thread's next tick ends the match (Finish)
    return true;
}

void OnExit() {
    auto& s = Get();
    if (OfflineRecordOn()) {
        EndInfo e;
        e.message = "the game was closed";
        TraceEnd(s, e, false); // offline recording: the end record, replay.jrp.part -> replay.jrp
        return;
    }
    const char* np = std::getenv("JSTARS_NETPLAY");
    if (np != nullptr && std::string_view(np) == "replay" && Enabled()) {
        ReplayEnd(s, s.feed ? ReplayStatus(s) : std::string("error"), "the game was closed before the replay ended",
                  true);
        return;
    }
    if (!Profile::NetplayRole(np) || !Enabled()) {
        return;
    }
    // Stops a ladder still connecting, the relay proxy and the router port mapping; says bye to the meeting server.
    // Runs after the match notice below would be too late for a ladder that never linked, so it goes first for those;
    // a linked match keeps its relay until the end notice went out.
    if (!s.loop_ready.load(std::memory_order_acquire)) {
        Traversal::Shutdown();
        return;
    }
    struct ShutdownAfter {
        ~ShutdownAfter() { Traversal::Shutdown(); }
    } shutdown_after;
    if (s.phase.load() == Phase::Linked) {
        // The player closed the window mid-match: tell the other PC (it ends there at once instead of waiting for
        // the link to time out), and keep the files of this side.
        {
            std::lock_guard lk(s.loop_mutex);
            s.loop->Quit();
        }
        for (int k = 0; k < 4; ++k) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            std::lock_guard lk(s.loop_mutex);
            s.loop->Poll(); // resends the end notice
        }
        LOG_WARNING(Lib_Pad, "jstars netplay: the game was closed during the match; the other PC was told");
        s.phase = Phase::Ended;
    }
    EndInfo e;
    {
        std::lock_guard lk(s.loop_mutex);
        e = s.loop->End();
    }
    // Writes the files here unless the game thread got there first (its next tick after Quit ends the match too);
    // then wait for that writer before the process quick_exits. Files are renamed into place only when complete, so
    // even a writer cut off after the wait leaves no short file under a real name.
    EndMatchFiles(s, e);
    TraceEnd(s, e, true);
    if (!s.files_gate.WaitDone(kExitFilesWait)) {
        LOG_WARNING(Lib_Pad, "jstars netplay: the match files were still being written after {} ms; closing anyway",
                    kExitFilesWait.count());
    }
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

// ---- session replay + event log: the resim hook's part (resim_link.cpp) ----

void TraceRun(Netcore::Frame frame, const Netcore::InputFrame& in, bool resim, int reader, bool rewound,
              Netcore::Frame was_at) {
    auto& s = Get();
    if (s.opt.replay && !resim) {
        ReplayReader(s, frame, reader);
    }
    if (!s.trace_on) {
        return;
    }
    if (rewound) {
        s.trace.Rewind(NowUs(), was_at, frame, in);
    }
    s.trace.Ran(frame, in, resim, resim ? nullptr : &s.local_raw, reader, s.resim_run_predicting);
    if (!resim) {
        s.trace_ran_max = std::max(s.trace_ran_max, frame);
    }
}

void NoteHeld(s64 us, bool waited) {
    auto& s = Get();
    s.held_us += us;
    if (waited) {
        ++s.held_frames;
        s.held_total_us += u64(us);
    }
}

void TraceNote(const char* ev, const std::string& text) {
    auto& s = Get();
    if (!s.trace_on) {
        return;
    }
    s.trace.Event(NowUs(), Netcore::Frame(s.resim_run_frame), ev, Events::Json().Str("text", text), true,
                  int(Replay::EventKind::Phase), text);
}

bool ApplyReplayEnv() {
    const char* rp = std::getenv("JSTARS_REPLAY");
    if (rp == nullptr || *rp == '\0') {
        return false;
    }
    auto& s = Get();
    std::string err;
    s.replay_loaded = Replay::ReadFile(rp, s.replay_data, &err);
    if (!s.replay_loaded) {
        s.replay_error = "the replay file could not be read: " + err;
        LOG_ERROR(Lib_Pad, "jstars replay: {} ({})", s.replay_error, rp);
        PutEnv("JSTARS_NETPLAY", "replay"); // the first boundary writes the error result and closes
        return true;
    }
    const Replay::Header& h = s.replay_data.header;
    const Replay::EnvList plan = Replay::PlanReplayEnv(h, AllEnv(), Replay::PadUsersFor(s.replay_data));
    std::string set;
    for (const auto& [k, v] : plan) {
        PutEnv(k, v);
        set += (set.empty() ? "" : " ") + k + "=" + (v.empty() ? std::string("(unset)") : v);
    }
    LOG_INFO(Lib_Pad,
             "jstars replay: {} recorded {} by build {} ({} side, mode {}, window {}, {} frames, {} blocks{}); "
             "switches from the recording: {}",
             U8Path(rp).filename().string(), h.created, h.build_label, h.side, h.mode, h.window,
             s.replay_data.frames.size(), s.replay_data.blocks_ok,
             s.replay_data.blocks_bad != 0 ? fmt::format(", {} damaged", s.replay_data.blocks_bad) : std::string(),
             set);
    // The load sync configuration was read before main() from the start-up environment (no JSTARS_NETPLAY then):
    // read it again with the recorded switches, before any guest thread starts.
    if (!LoadSync::ReloadFromEnv()) {
        LOG_ERROR(Lib_Pad, "jstars replay: load sync could not take the recorded switches (threads already tracked)");
    }
    if (h.build_id != BuildId()) {
        LOG_WARNING(Lib_Pad,
                    "jstars replay: recorded with another build ({}); this build may run the game differently, so a "
                    "mismatch may only mean the builds differ",
                    h.build_label);
    }
    return true;
}

bool OfflineRecordOn() {
    static const bool on = [] {
        const char* np = std::getenv("JSTARS_NETPLAY");
        if (np != nullptr && *np != '\0' && std::string_view(np) != "0") {
            return false;
        }
        const char* r = std::getenv("JSTARS_REPLAY_RECORD");
        return r != nullptr && r[0] == '1';
    }();
    return on;
}

void OnOfflinePadRead(int player, bool boundary, OrbisPadData* data, int count) {
    if (!OfflineRecordOn()) {
        return;
    }
    auto& s = Get();
    if (data == nullptr || count < 0) {
        count = 0;
    }
    if (player == 0 && count > 0) {
        s.local_raw = ToRaw(data[count - 1]);
    }
    if (!boundary) {
        return;
    }
    const Netcore::Frame f = Netcore::Frame(JStars::FrameClock::Frame()) - 1;
    if (f < 0) {
        return;
    }
    if (!s.offline_tried) {
        OpenOfflineTrace(s);
    }
    if (!s.trace_on || s.trace.Ended()) {
        return;
    }
    s.trace.Boundary(NowUs(), f, 0);
    if ((player == 0 || player == 1) && count > 0) {
        Netcore::Input8 i = ToInput(data[count - 1]);
        i.flags = data[count - 1].connected ? Netcore::kInputFlagConnected : 0;
        s.offline_in[size_t(player)] = i;
    }
    TraceFightChecksum(s, f - 1);
    s.trace.Ran(f, s.offline_in, false, &s.local_raw, player);
    s.trace.Confirmed(f, s.offline_in);
    s.trace_ran_max = f;
}

std::string StatusLine() {
    auto& s = Get();
    std::lock_guard lk(s.status_mutex);
    return s.status;
}

} // namespace JStars::Net::GameLink
