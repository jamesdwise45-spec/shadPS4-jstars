// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>

#include "common/logging/log.h"
#include "jstars/frame_clock.h"
#include "jstars/latency_probe.h"
#include "jstars/latency_probe_core.h"
#include "jstars/net/game_link.h"
#include "jstars/pad_script.h"
#include "jstars/resim/present_gate.h"
#include "jstars/resim/rewind_common.h"

namespace JStars::LatencyProbe {

namespace {

using Clock = std::chrono::steady_clock;

struct State {
    std::mutex mutex;
    Detector det;
    std::ofstream out;
    Clock::time_point t0 = Clock::now();
    int local_player = -1; // netplay: the player this PC's pad 1 drives (-1 offline: pad N = player N-1)
    u32 read_mask = (1u << kMaxFighters) - 1; // fighters read at each game frame
    u64 rows = 0;

    explicit State(const Config& c) : det(c) {}

    double Ms(Clock::time_point t) const {
        return std::chrono::duration<double, std::milli>(t - t0).count();
    }
    static double AbsMs(Clock::time_point t) {
        return std::chrono::duration<double, std::milli>(t.time_since_epoch()).count();
    }
    void WriteRows() {
        for (const Row& r : det.TakeRows()) {
            out << Detector::CsvLine(r) << '\n';
            ++rows;
            LOG_INFO(Lib_Pad,
                     "jstars latency: {} press {} player {} fighter {} ({}): reaction game frame {} ({} frames, {}), "
                     "{:.1f} ms press to present, {} pad reads per frame{}",
                     r.kind, r.id, r.player + 1, r.fighter, r.owner_source, r.reaction_frame, r.latency_frames,
                     SignalNames(r.signals), r.latency_ms, r.reads_per_frame,
                     r.quiet ? "" : " (fighter not idle at the press)");
        }
        out.flush();
    }
};

std::atomic<State*> g_state{nullptr};
std::atomic<bool> g_decided{false};
std::mutex g_decide_mutex;
int g_probe_steps = 0;
u32 g_probe_buttons = 0;
// Flips and presents since process start (both sides of the FIFO pairing must start at the same point).
std::atomic<u64> g_submits{0};
std::atomic<u64> g_presents{0};

std::string Env(const char* name) {
    const char* v = std::getenv(name);
    return v != nullptr ? std::string(v) : std::string();
}

void Decide() {
    if (g_decided.load(std::memory_order_acquire)) {
        return;
    }
    std::scoped_lock lock{g_decide_mutex};
    if (g_decided.load(std::memory_order_relaxed)) {
        return;
    }
    g_decided.store(true, std::memory_order_release);
    const std::string probe = Env("JSTARS_LATENCY_PROBE");
    const std::string frame_log = Env("JSTARS_FRAME_LOG");
    std::string path;
    if (probe == "0") {
        return;
    }
    if (probe.empty() || probe == "1") {
        if (probe.empty() && (frame_log.empty() || g_probe_steps == 0)) {
            return; // off by default
        }
        path = frame_log.empty()
                   ? std::string("latency.csv")
                   : (std::filesystem::path(frame_log).parent_path() / "latency.csv").string();
    } else {
        path = probe;
    }
    Config cfg;
    if (const std::string f = Env("JSTARS_LATENCY_FIGHTERS"); !f.empty()) {
        std::istringstream ss(f);
        std::string part;
        for (size_t p = 0; p < cfg.fighter_of_player.size() && std::getline(ss, part, ','); ++p) {
            try {
                cfg.fighter_of_player[p] = std::stoi(part);
            } catch (...) {
            }
        }
    }
    if (const std::string s = Env("JSTARS_LATENCY_SIGNALS"); !s.empty()) {
        if (const u32 m = ParseSignals(s); m != 0) {
            cfg.triggers = m;
        }
    }
    // Netplay's frame clock makes every main-thread pad read a boundary (unless JSTARS_NETPLAY_BOUNDARY=flip): group
    // one game frame's reads (pad 1, pad 2) into one sample. Offline boundaries are one per frame already.
    if (const std::string np = Env("JSTARS_NETPLAY"); !np.empty() && np != "0") {
        cfg.group_pad_reads = Env("JSTARS_NETPLAY_BOUNDARY") != "flip";
    }
    cfg.probe_buttons = g_probe_buttons;
    if (const std::string b = Env("JSTARS_LATENCY_BUTTONS"); !b.empty()) {
        cfg.probe_buttons = PadScript::ParseButtons(b);
    }
    if (cfg.probe_buttons == 0) {
        cfg.probe_buttons = PadScript::ParseButtons("CROSS+SQUARE+TRIANGLE");
    }
    auto* s = new State(cfg);
    s->out.open(path, std::ios::out | std::ios::trunc);
    if (!s->out) {
        LOG_ERROR(Lib_Pad, "jstars latency: cannot open {}", path);
        delete s;
        return;
    }
    // JSTARS_LATENCY_FIGHTERS: only the pinned fighters are read (the watched ones; fired / first_fighters then list
    // only those). Auto owner: all of them (every fighter can be a candidate, and the 2P owner rule needs them all).
    u32 pinned = 0;
    for (const int f : cfg.fighter_of_player) {
        if (f >= 0 && f < kMaxFighters) {
            pinned |= 1u << f;
        }
    }
    if (pinned != 0) {
        s->read_mask = pinned;
    }
    const std::string np = Env("JSTARS_NETPLAY");
    if (!np.empty() && np != "0") {
        s->local_player = np.rfind("join", 0) == 0 ? 1 : 0;
    }
    const auto owner = [&](int p) {
        const int f = cfg.fighter_of_player[size_t(p)];
        return f < 0 ? std::string("auto") : std::to_string(f);
    };
    s->out << "# jstars latency probe: fighters " << owner(0) << ',' << owner(1)
           << "; triggers " << SignalNames(cfg.triggers) << "; seen buttons 0x" << std::hex << cfg.probe_buttons
           << std::dec << "; script probe steps " << g_probe_steps << "; local player "
           << (s->local_player < 0 ? std::string("pad") : std::to_string(s->local_player + 1))
           << "; frames are game frames" << (cfg.group_pad_reads ? " (pad reads of one frame grouped)" : "")
           << "; fighters read " << (pinned != 0 ? "pinned only" : "all") << '\n';
    s->out << Detector::CsvHeader() << '\n';
    s->out.flush();
    LOG_INFO(Lib_Pad, "jstars latency: probe on, writing {} ({} probe steps in the pad script; triggers {})", path,
             g_probe_steps, SignalNames(cfg.triggers));
    g_state.store(s, std::memory_order_release);
}

State* Get() {
    return g_state.load(std::memory_order_acquire);
}

} // namespace

bool Enabled() {
    return Get() != nullptr;
}

void OnScriptLoaded(int probe_steps, u32 probe_buttons) {
    std::scoped_lock lock{g_decide_mutex};
    g_probe_steps = probe_steps;
    g_probe_buttons = probe_buttons;
}

void OnScriptPress(int pad, u32 buttons) {
    State* s = Get();
    if (s == nullptr) {
        return;
    }
    const auto now = Clock::now();
    std::scoped_lock lock{s->mutex};
    // Netplay: this PC's pad 1 is the local player (the joiner is player 2).
    const int player = (s->local_player >= 0 && pad == 1) ? s->local_player : pad - 1;
    s->det.OnPress(player, buttons, s->Ms(now), State::AbsMs(now));
}

void OnBoundary(int pad) {
    if (!g_decided.load(std::memory_order_acquire)) {
        (void)PadScript::Enabled(); // loads the script first (its probe steps decide the default)
        Decide();
    }
    State* s = Get();
    if (s == nullptr) {
        return;
    }
    Sample smp;
    smp.rerun = Resim::InResim(); // still true at the boundary that ends a re-run frame
    smp.read_pad = pad;
    bool continues = false;
    {
        std::scoped_lock lock{s->mutex};
        continues = s->det.ContinuesFrame(pad);
    }
    if (continues) {
        // Pad 2's read in the same game frame: nothing ran since pad 1's; the detector only counts the read.
        std::scoped_lock lock{s->mutex};
        smp.t_ms = s->Ms(Clock::now());
        s->det.OnSample(smp);
        return;
    }
    // Chains parsed once, readable ranges cached across frames (Resim::FighterReader); re-run frames read nothing.
    for (int i = 0; i < kMaxFighters && !smp.rerun; ++i) {
        Resim::Rewind::FighterProbe fp;
        FighterSample& f = smp.fighters[size_t(i)];
        if ((s->read_mask & (1u << i)) != 0 && Resim::Rewind::ReadFighterProbe(i, &fp) && std::isfinite(fp.pos[0]) &&
            std::isfinite(fp.pos[1]) && std::isfinite(fp.pos[2]) && std::isfinite(fp.anim_t)) {
            f.valid = true;
            f.state = fp.state;
            f.anim_t = fp.anim_t;
            f.x = fp.pos[0];
            f.y = fp.pos[1];
            f.z = fp.pos[2];
            f.vx = fp.vel[0];
            f.vy = fp.vel[1];
            f.vz = fp.vel[2];
        }
    }
    bool watching = false;
    {
        std::scoped_lock lock{s->mutex};
        watching = s->det.Watching();
    }
    // Netplay state at this frame, read only while a press waits for its reaction (outside our lock: it takes
    // the session's own lock).
    if (watching && Net::GameLink::Enabled()) {
        Net::GameLink::ResimNetInfo n;
        if (Net::GameLink::ResimNet(&n)) {
            smp.net.netplay = true;
            smp.net.delay = n.delay;
            smp.net.rtt_ms = n.rtt_ms;
            smp.net.resims = n.resims;
            smp.net.max_depth = n.max_depth;
            smp.net.mispredicted = n.mispredicted;
        }
    }
    const auto now = Clock::now();
    std::scoped_lock lock{s->mutex};
    smp.t_ms = s->Ms(now);
    s->det.OnSample(smp);
    s->WriteRows();
}

void OnGameInput(int player, u32 buttons) {
    State* s = Get();
    if (s == nullptr) {
        return;
    }
    const auto now = Clock::now();
    const bool rerun = Resim::InResim();
    std::scoped_lock lock{s->mutex};
    s->det.OnGameInput(player, buttons, rerun, s->Ms(now), State::AbsMs(now));
}

void OnFlipSubmitted() {
    const u64 seq = g_submits.fetch_add(1, std::memory_order_relaxed) + 1;
    if (State* s = Get()) {
        std::scoped_lock lock{s->mutex};
        s->det.OnFlipSubmitted(seq);
    }
}

void OnFramePresented() {
    const u64 seq = g_presents.fetch_add(1, std::memory_order_relaxed) + 1;
    if (State* s = Get()) {
        const auto now = Clock::now();
        std::scoped_lock lock{s->mutex};
        s->det.OnPresent(seq, s->Ms(now), State::AbsMs(now));
        s->WriteRows();
    }
}

} // namespace JStars::LatencyProbe
