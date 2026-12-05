// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <functional>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>

#include "common/logging/log.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "core/libraries/libs.h"
#include "core/libraries/pad/pad.h"
#include "core/tls.h"
#include "jstars/net/perf_steps.h"
#include "jstars/net/audio_gate.h"
#include "jstars/net/det_time.h"
#include "core/cpu_patches.h"
#include "jstars/m0/m0.h"
#include "jstars/m0/m0_internal.h"
#include "jstars/mode/mode.h"
#include "jstars/net/game_link.h"
#include "jstars/net/host_effects.h"
#include "jstars/net/netplay_profile.h"
#include "jstars/net/pace.h"
#include "jstars/pad_script.h"
#include "jstars/resim/present_gate.h"
#include "jstars/resim/fight_clock.h"
#include "jstars/resim/park.h"
#include "jstars/resim/resim_driver.h"
#include "jstars/resim/resim_link.h"
#include "jstars/resim/stall_watch.h"
#include "jstars/resim/rewind_common.h"
#include "jstars/resim/run_ahead.h"
#include "jstars/resim/synctest_glue.h"
#include "jstars/resim/synctest_regions.h"
#include "jstars/net/glue/native_glue.h"
#include "jstars/net/native_local.h"
#include "jstars/snapshot/boundary.h"
#include "jstars/snapshot/gpu_cow.h"
#include "jstars/snapshot/snapshot.h"
#include "video_core/amdgpu/liverpool.h"

extern std::unique_ptr<AmdGpu::Liverpool> liverpool;

namespace JStars::Resim::Link {

namespace {

using Snapshot::Status;
namespace SR = SynctestRegions;

// Start: nothing yet. Lockstep: the session runs with prediction 0 (no saves, no rewinds) until the
// fight-state region list resolves. Resim: saves and rewinds. Draining: prediction back to 0 (the
// fight ended or mappings changed), waiting until every frame run is confirmed.
enum class Phase { Start, Lockstep, Resim, Draining, Off };

const char* PhaseName(Phase p) {
    switch (p) {
    case Phase::Start:
        return "start";
    case Phase::Lockstep:
        return "lockstep";
    case Phase::Resim:
        return "resim";
    case Phase::Draining:
        return "draining";
    case Phase::Off:
        return "off";
    }
    return "?";
}

struct SavedStack {
    int id = -1;
    u64 hash = 0, lo = 0, hi = 0, site = 0;
    std::vector<u8> bytes;
};

// What a rewind to a saved frame needs besides the region memory: the frame-derived clock and the
// guest part of every parked thread's stack (shared with the previous frame when unchanged).
struct FrameSide {
    Snapshot::Frame frame = 0;
    Net::DetTime::MainState clock{};
    std::vector<std::shared_ptr<const SavedStack>> stacks;
};

constexpr int kFighters = 9;
constexpr int kOwnRing = 512;

struct OwnRec {
    Netcore::Frame frame = Netcore::kNoFrame;
    Netcore::InputFrame inputs{};
    std::array<float, kFighters * 2> pos{};
    u16 valid = 0; // bit i: fighter i's position read
};

struct Options {
    bool park = true;      // JSTARS_NETPLAY_RESIM_PARK=0: other threads keep running during save/load
    bool gpu = true;       // JSTARS_NETPLAY_RESIM_GPU=0: GPU-mapped memory is not rewound
    bool gate = true;      // JSTARS_NETPLAY_RESIM_GATE=0: re-run frames submit GPU work and flips
    bool settle = true;    // JSTARS_NETPLAY_RESIM_SETTLE=0: saves do not wait for the parked threads' idle waits
    u64 park_ms = 50;
    u64 gpu_max_mb = 1024;
    u64 retry_frames = 30; // how often the region list is tried in lockstep / checked in resim
    // JSTARS_NETPLAY_RESIM_CLOCK_STOP=<frames> (0 = off): prediction stops when the fight clock item
    // has not changed for this many first runs (the fight ended or paused; in 2P the battle object
    // outlives the fight, so the gate items alone never say so), and starts only while it runs.
    u64 clock_stop = 60;
    // JSTARS_NETPLAY_RESIM_DIRTY=1: saves/loads compare only pages the dirty-page hint saw written. Off by default
    // (every save/load compares the whole region set): pair 20261204-111645 crashed with it on.
    bool dirty = false;
    // JSTARS_NETPLAY_RESIM_VERIFY=<n>: every n-th hinted save/load runs the full detection and counts what
    // the hint missed (must stay 0). 0 = never.
    u32 verify = 60;
    // JSTARS_NETPLAY_RESIM_SETTLE_FAST=0: settled saves always pay the full settle pause.
    bool settle_fast = true;
    // JSTARS_NETPLAY_RESIM_REFUSE_UNSETTLED=0: keep the checkpoint of a save whose threads did not settle.
    bool refuse_unsettled = true;
    // JSTARS_NETPLAY_RESIM_DRIFT=<n>: every n-th save/load compares the copied regions with live memory again
    // while the other threads are still parked (a full hash pass, tens of ms): any change was written by a thread
    // that is not parked. 0 = never (default).
    u32 drift = 0;
    // JSTARS_NETPLAY_RESIM_WORKERS=auto|<n>: compare helper threads beside the saving thread for the
    // hinted saves/loads (auto: 0-2 by the bytes to compare). Full and verified ones use all 8.
    u32 workers = Snapshot::EngineConfig::kAutoHelpers;
    // JSTARS_NETPLAY_RESIM_SIM_MS / _BUDGET_MS: start value of the re-run frame cost fed to the delay policy
    // (replaced by the measured one) and the re-run time affordable per 33.3 ms tick.
    double sim_ms = 8.0;
    double budget_ms = 18.0;
};

// Sum / max / count of one cost, reset at every stats line.
struct Cost {
    double sum = 0, max = 0;
    u64 n = 0;
    void Add(double v) {
        sum += v;
        max = std::max(max, v);
        ++n;
    }
    double Avg() const {
        return n ? sum / double(n) : 0.0;
    }
};

// Run-ahead (JSTARS_RUNAHEAD=N, offline, Enhanced; run_ahead.h): the same snapshot session, parked hook, GPU-mapped
// journal and dirty-page hint as resim netplay, driven by RunAhead::Scheduler instead of the netplay session.
struct RaState {
    RunAhead::Options opt;
    RunAhead::Gate gate = RunAhead::Gate::NotSet;
    bool on = false;          // registered: every pad read goes through RunAheadRead
    bool engaged = false;     // a Driver + Scheduler run the frames
    bool session_off = false; // turned off for the rest of the session (budget, refusal)
    bool paced_audio = false; // the frame-paced audio gate steps every boundary
    bool warned = false;      // an engage refusal (audio gate off, threads not parked) was logged
    RunAhead::BoundaryRule rule;
    RunAhead::InputLatch latch;
    std::unique_ptr<RunAhead::Scheduler> sched;
    RunAhead::BudgetGuard guard;
    Netcore::Frame next = 1;  // the frame the next idle boundary runs
    u64 next_try = 0;
    Park::EventCounts ev_chain{};
    // timing: the phase that runs since `run_t`, the start of the newest real frame
    std::chrono::steady_clock::time_point run_t{}, real_t{};
    bool have_run = false, have_real = false, run_real = false;
    Cost c_frame, c_real, c_spec;
    u64 shown_since_log = 0;
    // totals over the session
    u64 engages = 0, stops = 0, loads = 0, commits = 0, frames = 0, shown = 0, refusals = 0;
    u64 commit_effects = 0, commit_kernel = 0, commit_stop = 0;
    u64 held_ran = 0, held_dropped = 0, fx_discarded = 0, latched_reads = 0;
    u64 over_budget = 0;
    std::string off_reason;
};

struct State {
    Options opt;
    std::atomic<u64> pad_reads{0}; // every hooked pad read (stall watch beat)
    RaState ra;
    Phase phase = Phase::Start;
    std::string list_text;
    bool list_ok = false;
    Snapshot::RegionSet regions;
    Snapshot::Session snap;
    std::unique_ptr<Driver> driver;
    u64 boundaries = 0; // boundaries handed to the driver (any phase)
    u64 configs = 0, drains = 0, pending_logs = 0;
    Park::EventCounts ev_config{};
    std::chrono::steady_clock::time_point last_wait_log{};
    u64 last_stats_frame = 0;
    std::chrono::steady_clock::time_point fps_t0{};
    u64 fps_f0 = 0;

    // per saved frame
    std::deque<FrameSide> side;
    u64 stack_bytes = 0, stacks_restored = 0, stack_copies = 0;
    u64 settled_saves = 0, unsettled_saves = 0;

    // GPU-mapped memory, journaled per saved frame
    std::unique_ptr<Snapshot::CowJournal> gpu;
    std::vector<Snapshot::CowJournal::Range> gpu_ranges;
    u64 gpu_range_bytes = 0, gpu_restored = 0, gpu_skipped_other = 0, gpu_idle_timeouts = 0;
    u64 gpu_writes_back = 0, gpu_unnoted = 0;
    // parking coverage (Configure): game threads that could not be parked; log rate limit
    u64 unparked_mark = 0, unparked_logs = 0;
    bool hle_logged = false;
    u64 drift_logged = 0; // drift hits already warned about (JSTARS_NETPLAY_RESIM_DRIFT)
    u64 gpu_peak = 0;

    // ownership: which fighter each player's stick moves (finalized frames only)
    std::array<OwnRec, kOwnRing> own{};
    Netcore::Frame own_done = -1;
    std::array<std::array<double, kFighters>, 3> moved{}; // [2]: frames where nobody holds the stick
    std::array<u64, 3> solo_frames{};
    // JSTARS_NETPLAY_RESIM_ITEMLOG=A-B: the per-item fight-state hashes of every checksum taken while
    // the newest run frame is in A..B (to compare the two copies' logs after a mismatch)
    u64 itemlog_from = 1, itemlog_to = 0;
    Netcore::Frame last_run = Netcore::kNoFrame;
    bool last_resim = false;
    // which player's pad each run frame read (frame % kOwnRing)
    std::array<Netcore::Frame, kOwnRing> reader_frame{};
    std::array<s8, kOwnRing> reader{};
    u64 reader_fixups = 0;
    u64 hashed_live = 0; // checksums with at least one fight item resolved
    // fight clock (the "timer" item once proven; no owner or no proven timer: lockstep; fight_clock.h)
    int timer_item = -1, grng_item = -1;
    FightClock clock;
    u64 scene_mark = 0; // clock.scene_changes at the last configuration
    u64 local_mark = 0; // Net::NativeGlue::LocalGeneration() at the last configuration (per-PC ranges)
    // the arm decision both PCs share (fight_clock.h ArmAgreement): fed with confirmed frames from this ring
    static constexpr size_t kRecRing = 256;
    std::array<FrameRecord, kRecRing> rec{};
    ArmAgreement agree;
    u64 agree_offs_mark = 0; // agree.offs at the last configuration
    // per-PC re-join back-off (local only): after each local drain or failed re-join within one agreement the wait
    // before the next re-join doubles (30, 60, 120, ... frames, capped at kRejoinCap)
    static constexpr u64 kRejoinCap = 600;
    u64 rejoin_arms = ~u64{0};  // agree.arms the back-off belongs to
    u64 rejoin_step = 0;
    u64 rejoin_not_before = 0;  // netcore frame
    // armed, prediction still off: waiting for the new session's anchor save (Driver::BeginSession)
    bool await_anchor = false;
    u64 armed_at = 0;           // boundary of the configuration
    bool armed_agreed = false;  // the configuration was the agreed frame (not a re-join)
    u64 rec_missing = 0;     // confirmed frames fed without a record (ring overrun; should stay 0)

    // CPU regions: dirty-page hint (write protection through the shared arbiter)
    std::unique_ptr<Snapshot::RegionDirtyTracker> dirty;
    // per-frame costs (ms) since the last stats line
    Cost c_save, c_save_park, c_save_engine, c_load, c_load_park, c_load_engine, c_rerun;
    u64 full_saves = 0, hinted_pages = 0, hinted_ops = 0, seen_saves = 0, seen_loads = 0;
    bool hint_off_logged = false; // the dirty-page hint turned itself off after a verified miss
    // measured re-run frame cost fed to the delay policy
    std::chrono::steady_clock::time_point last_run_t{};
    bool last_run_timed = false;
    double rerun_ewma = 0;
    u64 rerun_samples = 0;
    double cost_sent = 0;
    // Prediction depth cap while a save costs more than a frame (PredictionCap): every predicted frame then needs a
    // save that overruns the frame, and a deep rewind replays many of them, so this PC waits instead.
    double save_ewma = 0;
    u64 save_samples = 0;
    int pred_applied = -1; // the limit handed to the session since prediction went on (-1 = not on)
};

// Saves costlier than one pad read (16.7 ms): prediction capped at kSlowSaveCap frames; cheaper (measured over 20+
// saves): the full window.
constexpr int kSlowSaveCap = 4;
constexpr double kFrameMs = 1000.0 / 60.0;

int PredictionCap(const State& s, int window) {
    // 1 ms either side of the frame time, so a save cost near 16.7 ms does not flip the cap back and forth
    const bool capped = s.pred_applied < window; // also before prediction is on (-1)
    if (s.save_samples >= 20 && s.save_ewma <= (capped ? kFrameMs - 1.0 : kFrameMs + 1.0)) {
        return window;
    }
    return std::min(window, kSlowSaveCap);
}

// Guest map / unmap / mprotect count: the dirty tracker re-arms (full save) when it moves.
u64 MappingGeneration(void*) {
    const Park::EventCounts e = Park::Events();
    using K = Park::KEvent;
    return e.n[size_t(K::Map)] + e.n[size_t(K::Unmap)] + e.n[size_t(K::Protect)];
}

State& Get() {
    static State s;
    return s;
}

bool EnvOff(const char* name) {
    const char* v = std::getenv(name);
    return v != nullptr && v[0] == '0';
}

// Write faults on tracked pages are safe for guest code only with the guest red-zone static patching on Windows:
// the kernel builds the exception frame right below the faulting thread's rsp (with live AVX state from rsp-0x10),
// over the System V red zone a leaf function keeps its locals in (CRI's HCA decoder, eboot .text+0x526170).
// Elsewhere the kernel skips the red zone for signal frames.
bool RedZoneSafe() {
#ifdef _WIN32
    return Core::WindowsGuestRedZoneProtection::IsStaticPatchingEnabled();
#else
    return true;
#endif
}

bool EnvOn(const char* name) {
    const char* v = std::getenv(name);
    return v != nullptr && v[0] == '1';
}

Options ParseOptions() {
    Options o;
    o.park = !EnvOff("JSTARS_NETPLAY_RESIM_PARK");
    o.gpu = !EnvOff("JSTARS_NETPLAY_RESIM_GPU");
    o.gate = !EnvOff("JSTARS_NETPLAY_RESIM_GATE");
    o.settle = !EnvOff("JSTARS_NETPLAY_RESIM_SETTLE");
    if (const char* v = std::getenv("JSTARS_NETPLAY_RESIM_CLOCK_STOP"); v != nullptr && *v != '\0') {
        o.clock_stop = std::strtoull(v, nullptr, 10);
    }
    o.dirty = DirtyHintRequested();
    o.settle_fast = !EnvOff("JSTARS_NETPLAY_RESIM_SETTLE_FAST");
    o.refuse_unsettled = !EnvOff("JSTARS_NETPLAY_RESIM_REFUSE_UNSETTLED");
    if (const char* v = std::getenv("JSTARS_NETPLAY_RESIM_VERIFY"); v != nullptr && *v != '\0') {
        o.verify = static_cast<u32>(std::strtoul(v, nullptr, 10));
    }
    if (const char* v = std::getenv("JSTARS_NETPLAY_RESIM_DRIFT"); v != nullptr && *v != ' ') {
        o.drift = static_cast<u32>(std::strtoul(v, nullptr, 10));
    }
    if (const char* v = std::getenv("JSTARS_NETPLAY_RESIM_WORKERS");
        v != nullptr && *v != '\0' && std::strcmp(v, "auto") != 0) {
        o.workers = static_cast<u32>(std::min<unsigned long>(std::strtoul(v, nullptr, 10), 63));
    }
    if (const char* v = std::getenv("JSTARS_NETPLAY_RESIM_SIM_MS"); v != nullptr && *v != '\0') {
        o.sim_ms = std::clamp(std::strtod(v, nullptr), 0.5, 33.0);
    }
    if (const char* v = std::getenv("JSTARS_NETPLAY_RESIM_BUDGET_MS"); v != nullptr && *v != '\0') {
        o.budget_ms = std::clamp(std::strtod(v, nullptr), 1.0, 30.0);
    }
    return o;
}

bool LoadList(State& s) {
    const char* path = std::getenv("JSTARS_FIGHTSTATE");
    if ((path == nullptr || *path == '\0') && s.ra.on) {
        path = "builtin:v102"; // run-ahead: the list in the exe unless JSTARS_FIGHTSTATE names another
    }
    if (path == nullptr || *path == '\0') {
        LOG_ERROR(Lib_Pad, "jstars resim: JSTARS_FIGHTSTATE (the fight-state region list) is not set; "
                           "the match stays in lockstep (no prediction)");
        return false;
    }
    // A file path, or builtin:v102 (the list in the exe; the default under netplay, net/netplay_profile.h).
    std::string label, err;
    if (!Net::Profile::LoadFightStateList(path, s.list_text, label, err)) {
        LOG_ERROR(Lib_Pad, "jstars resim: fight-state list: {}; the match stays in lockstep", err);
        return false;
    }
    LOG_INFO(Lib_Pad, "jstars resim: fight-state list {}", label);
    return true;
}

bool MappingsChanged(const Park::EventCounts& a, const Park::EventCounts& b) {
    using K = Park::KEvent;
    for (K k : {K::Map, K::Unmap, K::Protect}) {
        if (a.n[static_cast<size_t>(k)] != b.n[static_cast<size_t>(k)]) {
            return true;
        }
    }
    return false;
}

// ---- parked hook: per-frame side state ---------------------------------------------------------

const SavedStack* LastStack(const State& s, int id) {
    if (s.side.empty()) {
        return nullptr;
    }
    for (const auto& p : s.side.back().stacks) {
        if (p->id == id) {
            return p.get();
        }
    }
    return nullptr;
}

Status OnSave(State& s, Snapshot::Frame frame, const Snapshot::Quiescence::Token& token) {
    ++(s.snap.LastSettled() ? s.settled_saves : s.unsettled_saves);
    const Snapshot::Frame oldest = s.snap.GetEngine().Oldest();
    // Native online's per-PC SaveLocal bytes (native_local.h; none otherwise): this PC's own copy, first (it can refuse).
    if (oldest != Snapshot::kNoFrame) {
        Net::NativeGlue::DiscardLocalBefore(static_cast<s32>(oldest));
    }
    if (!Net::NativeGlue::SaveLocal(static_cast<s32>(frame))) {
        LOG_WARNING(Lib_Pad, "jstars resim: save of frame {} refused: per-PC bytes not readable", frame);
        return Status::BadRegion;
    }
    while (!s.side.empty() && s.side.front().frame < oldest) {
        s.side.pop_front();
    }
    while (!s.side.empty() && s.side.back().frame >= frame) {
        s.side.pop_back();
    }
    if (s.gpu && s.opt.gpu) {
        if (oldest != Snapshot::kNoFrame) {
            s.gpu->DiscardEpochsBefore(static_cast<u64>(oldest));
        }
        if (!s.gpu->Armed()) {
            const auto t0 = std::chrono::steady_clock::now();
            s.gpu->ArmEpochs(s.gpu_ranges, static_cast<u64>(frame));
            LOG_INFO(Lib_Pad, "jstars resim: GPU-mapped memory armed at frame {}: {} pages, {:.2f} ms", frame,
                     s.gpu->armed_pages,
                     std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        } else {
            s.gpu->NewEpoch(static_cast<u64>(frame));
        }
    }
    FrameSide fs;
    fs.frame = frame;
    fs.clock = Net::DetTime::SaveMain();
    if (s.opt.park) {
        // Event-flag bits / semaphore tokens, and the wake ledger's tick (no wake-up is in flight
        // here: Session::Save settled them, wake_ledger.h).
        if (oldest != Snapshot::kNoFrame) {
            Park::SyncDiscardBefore(oldest);
        }
        Park::SyncSaved(frame);
    }
    if (s.opt.park) {
        for (u32 i = 0; i < token.workers; ++i) {
            if (static_cast<int>(i) == token.self || (token.seq[i] & 1) == 0) {
                continue;
            }
            const int id = static_cast<int>(i);
            const u64 h = Park::StackHash(id);
            if (const SavedStack* last = LastStack(s, id); last != nullptr && h != 0 && last->hash == h) {
                for (const auto& p : s.side.back().stacks) {
                    if (p->id == id) {
                        fs.stacks.push_back(p);
                        break;
                    }
                }
                continue;
            }
            auto c = std::make_shared<SavedStack>();
            c->id = id;
            c->hash = h;
            if (h != 0 && Park::GuestStack(id, &c->lo, &c->hi, &c->site)) {
                c->bytes.assign(reinterpret_cast<const u8*>(c->lo), reinterpret_cast<const u8*>(c->hi));
                s.stack_bytes += c->bytes.size();
                ++s.stack_copies;
            }
            fs.stacks.push_back(std::move(c));
        }
    }
    s.side.push_back(std::move(fs));
    return Status::Ok;
}

Status OnLoad(State& s, Snapshot::Frame frame) {
    // Everything that can refuse runs before anything is written: a refused load leaves memory as
    // it was (the session's contract), so the match stops cleanly instead of running on half-rewound.
    const FrameSide* fs = nullptr;
    for (const auto& x : s.side) {
        if (x.frame == frame) {
            fs = &x;
        }
    }
    if (fs == nullptr) {
        LOG_ERROR(Lib_Pad, "jstars resim: no side state (clock, stacks) for frame {}", frame);
        return Status::FrameNotSaved;
    }
    // Wait objects go back after memory (OnLoaded); their saved values must be there now.
    if (s.opt.park && !Park::SyncHas(frame)) {
        LOG_ERROR(Lib_Pad, "jstars resim: rewind to frame {} refused: wait objects not saved with it", frame);
        return Status::FrameNotSaved;
    }
    if (!Net::NativeGlue::CanRestoreLocal(static_cast<s32>(frame))) {
        LOG_ERROR(Lib_Pad, "jstars resim: rewind to frame {} refused: per-PC bytes not saved with it", frame);
        return Status::FrameNotSaved;
    }
    // The region set and the GPU-mapped ranges were resolved at Configure: a guest map, unmap or
    // protect since then can leave saved bytes pointing at memory that moved (the 30-frame check in
    // the Resim phase only stops prediction; loads must not wait for it).
    if (s.opt.park && MappingsChanged(s.ev_config, Park::Events())) {
        LOG_ERROR(Lib_Pad, "jstars resim: rewind to frame {} refused: guest mappings changed since configure ({})",
                  frame, Park::EventDiff(s.ev_config, Park::Events(), false));
        return Status::BadRegion;
    }
    // Parked stacks: every one that differs from the saved frame goes back (same slot and call
    // site, else refused before memory is touched).
    std::vector<const SavedStack*> todo;
    for (const auto& p : fs->stacks) {
        if (p->hash == 0 || Park::StackHash(p->id) == p->hash) {
            continue;
        }
        u64 lo = 0, hi = 0, site = 0;
        if (p->bytes.empty() || !Park::GuestStack(p->id, &lo, &hi, &site) || lo != p->lo || hi != p->hi ||
            site != p->site) {
            LOG_WARNING(Lib_Pad,
                        "jstars resim: rewind to frame {}: cannot restore the stack of {} (guest stack {:#x} vs "
                        "saved {:#x})",
                        frame, s.snap.Workers().Name(p->id), lo, p->lo);
            return Status::WorkerSiteMismatch;
        }
        todo.push_back(p.get());
    }
    const bool gpu = s.gpu && s.opt.gpu && s.gpu->Armed();
    if (gpu) {
        const auto t0 = std::chrono::steady_clock::now();
        bool idle = liverpool == nullptr || liverpool->IsGpuIdle();
        while (!idle && std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(200)) {
            std::this_thread::yield();
            idle = liverpool->IsGpuIdle();
        }
        if (!idle) {
            ++s.gpu_idle_timeouts;
        }
        if (!s.gpu->CanRestore(static_cast<u64>(frame))) {
            LOG_ERROR(Lib_Pad,
                      "jstars resim: rewind to frame {}: GPU-mapped memory cannot go back (no epoch, or the "
                      "pre-image store was full)",
                      frame);
            return Status::FrameNotSaved;
        }
        // The only write that can still fail (a GPU-thread page dropped since the check): first.
        s.gpu_peak = std::max<u64>(s.gpu_peak, s.gpu->PagesSince(static_cast<u64>(frame)));
        Snapshot::CowJournal::RestoreResult rr;
        if (!s.gpu->RestoreToEpoch(static_cast<u64>(frame), false, &rr)) {
            LOG_ERROR(Lib_Pad, "jstars resim: rewind to frame {}: GPU-mapped memory changed during the check",
                      frame);
            return Status::FrameNotSaved;
        }
        s.gpu_restored += rr.restored;
        s.gpu_skipped_other += rr.skipped_other;
        s.gpu_writes_back += rr.gpu_writes;
        if (rr.unnoted_other != 0 && s.gpu_unnoted < 8) {
            LOG_WARNING(Lib_Pad,
                        "jstars resim: rewind to frame {}: {} GPU-thread page(s) without a noted GPU write "
                        "(first fault at {:#x}); their GPU bytes kept by comparison",
                        frame, rr.unnoted_other, rr.unnoted_addr);
        }
        s.gpu_unnoted += rr.unnoted_other;
    }
    for (const SavedStack* p : todo) {
        std::memcpy(reinterpret_cast<void*>(p->lo), p->bytes.data(), p->bytes.size());
        ++s.stacks_restored;
    }
    Net::DetTime::RestoreMain(fs->clock);
    // this PC's own per-PC bytes back (excluded from the engine's copy, hash and compare)
    if (!Net::NativeGlue::RestoreLocal(static_cast<s32>(frame))) {
        LOG_ERROR(Lib_Pad, "jstars resim: rewind to frame {}: a per-PC range could not be written back", frame);
    }
    while (!s.side.empty() && s.side.back().frame > frame) {
        s.side.pop_back();
    }
    return Status::Ok;
}

// Session::Load, after memory went back to `frame` (threads still parked, gate closed).
void OnLoaded(void* user, Snapshot::Frame frame) {
    auto& s = *static_cast<State*>(user);
    if (!s.opt.park) {
        return;
    }
    // Wait objects back to the frame; wake-ups handed out since its save become void (a thread
    // woken in the frames taken back waits again instead of running into the restored memory).
    u32 objects = 0;
    const bool synced = Park::SyncLoaded(frame, &objects);
    const auto held = s.snap.Workers().LastRestoreHeld();
    const auto st = Park::GetSyncStats();
    LOG_WARNING(Lib_Pad,
                "jstars resim: rewind to frame {}: wait objects {} ({} put back); threads woken and held at "
                "the load {} ({} gate retries, {} still held: they wait again); waits that waited again so "
                "far {}; saves that waited for a woken thread {}",
                frame, synced ? "restored" : "NOT SAVED with this frame", objects, held.seen, held.retries,
                held.left, st.void_wakes, s.snap.WakeSettles());
}

Status ParkedHook(void* user, bool load, Snapshot::Frame frame, const Snapshot::Quiescence::Token& token) {
    auto& s = *static_cast<State*>(user);
    return load ? OnLoad(s, frame) : OnSave(s, frame, token);
}

// ---- configuration -----------------------------------------------------------------------------

// Resolves the region list at this boundary and configures the snapshot session. True: ready to
// predict. False: not yet (before the fight) or refused.
bool Configure(State& s, u64 boundary_rsp) {
    std::string note;
    if (!Rewind::RequirementsMet(s.list_text, &note)) {
        if (s.pending_logs++ % 20 == 0) {
            LOG_INFO(Lib_Pad, "jstars resim: boundary {}: fight state not there yet ({}); lockstep", s.boundaries,
                     note);
        }
        return false;
    }
    if (s.opt.park) {
        // Every thread that runs game code must be parked during the save and load copies: one that is not writes
        // into the copy (a torn checkpoint) and keeps running on the dropped frames after a rewind.
        std::vector<std::string> hle;
        const std::vector<std::string> unparked = Park::UnparkedGuest(&hle);
        if (!unparked.empty()) {
            if (s.unparked_logs++ % 20 == 0) {
                LOG_ERROR(Lib_Pad, "jstars resim: boundary {}: game thread(s) not registered for parking: {}; lockstep",
                          s.boundaries, fmt::format("{}", fmt::join(unparked, ", ")));
            }
            return false;
        }
        if (!s.hle_logged) {
            s.hle_logged = true;
            LOG_INFO(Lib_Pad, "jstars resim: every game thread is parked ({}); HLE service threads not parked: {}",
                     Park::Registered().size(), hle.empty() ? std::string("none") : fmt::format("{}", fmt::join(hle, ", ")));
        }
        s.unparked_mark = Park::UnparkedStarts();
    }
    Rewind::RegionLoad rl;
    rl.boundary_rsp = boundary_rsp;
    rl.tag = "resim";
    std::string error;
    if (!Rewind::Parse(rl, s.list_text, &error)) {
        LOG_WARNING(Lib_Pad, "jstars resim: region list not usable now: {}{}{}", error,
                    rl.note.empty() ? "" : " - ", rl.note);
        return false;
    }
    std::vector<std::string> notes;
    s.regions = SR::RemoveOverlaps(rl.regions, &notes);
    // Native online's per-PC ranges (native_local.h): never copied, hashed or compared by the engine (SaveLocal ones
    // are saved and restored as this PC's own by the parked hook instead).
    s.local_mark = Net::NativeGlue::LocalGeneration();
    if (const auto local = Net::NativeLocal::Current(); !local->Empty()) {
        for (const auto& r : local->Ranges()) {
            s.regions.ExcludeRange(reinterpret_cast<const void*>(r.addr), r.size);
        }
        LOG_INFO(Lib_Pad, "jstars resim: per-PC ranges left out of the fight state: {}", local->Describe());
    }
    if (s.regions.Finalize() != Status::Ok) {
        LOG_ERROR(Lib_Pad, "jstars resim: region list rejected");
        return false;
    }
    Snapshot::SessionConfig cfg;
    // Run-ahead keeps one saved real frame at a time (a few more slots for the ring's own bookkeeping).
    cfg.engine.max_frames = static_cast<u32>(s.ra.on ? s.ra.opt.depth + 4 : Net::GameLink::ResimWindow() + 6);
    cfg.engine.hinted_helpers = s.opt.workers;
    if (s.opt.park) {
        cfg.park_timeout_us = s.opt.park_ms * 1000;
        s.snap.SetBoundaryWorker(Park::SelfId());
    }
    cfg.settle_fast = s.opt.settle_fast;
    cfg.drift_every = s.opt.drift;
    // Dirty-page hint: needs the guest arbiter (shared with the GPU page manager and the GPU-mapped
    // journal) and parking (guest mapping changes are counted only then).
    const char* dirty_off = nullptr;
    if (!s.opt.dirty) {
        dirty_off = "off (JSTARS_NETPLAY_RESIM_DIRTY=1 turns it on)";
    } else if (!s.opt.park) {
        dirty_off = "off (needs parking)";
    } else if (Snapshot::ActiveGuestArbiter() == nullptr) {
        dirty_off = "off (no guest arbiter)";
    } else if (!RedZoneSafe()) {
        // Every handled write fault in a guest leaf function could overwrite its red-zone locals.
        dirty_off = "OFF (needs the Windows guest red-zone patching, which was not on when the game loaded)";
    }
    if (dirty_off == nullptr) {
        if (!s.dirty) {
            s.dirty = std::make_unique<Snapshot::RegionDirtyTracker>(*Snapshot::ActiveGuestArbiter());
            s.dirty->SetGeneration(&MappingGeneration, nullptr);
            s.dirty->SetVerifyEvery(s.opt.verify);
            Snapshot::SetGuestCpuTracker(s.dirty.get());
        }
        // The page holding the boundary rsp is shared with this thread's own host frames (hook,
        // driver, Save run just below rsp): protecting it while the arbiter lock is held could
        // fault on this thread and spin on its own lock. Never protected, always compared.
        s.dirty->SetUntracked(static_cast<uintptr_t>(boundary_rsp), 1);
        s.snap.SetDirtyTracker(s.dirty.get());
    } else {
        s.snap.SetDirtyTracker(nullptr);
    }
    const auto t0 = std::chrono::steady_clock::now();
    const Status st = s.snap.Configure(s.regions, cfg);
    if (st != Status::Ok) {
        LOG_ERROR(Lib_Pad, "jstars resim: snapshot configure refused: {}", Snapshot::StatusName(st));
        return false;
    }
    s.side.clear();
    if (s.opt.gpu && Snapshot::ActiveGuestArbiter() != nullptr) {
        if (!s.gpu) {
            s.gpu = std::make_unique<Snapshot::CowJournal>(*Snapshot::ActiveGuestArbiter(), s.opt.gpu_max_mb << 20);
            Snapshot::SetGuestJournal(s.gpu.get());
        }
        s.gpu->Disarm();
        s.gpu_ranges = Rewind::GpuRanges(&s.gpu_range_bytes);
    } else if (s.opt.gpu) {
        LOG_ERROR(Lib_Pad, "jstars resim: the GPU page manager has no arbiter; GPU-mapped memory is NOT rewound");
        s.opt.gpu = false;
    }
    s.ev_config = Park::Events();
    ++s.configs;
    {
        // Proof that this fight's state is checked: how many fight-state items resolve now.
        const std::vector<u64> items = Rewind::FightHashes();
        const size_t live = size_t(std::count_if(items.begin(), items.end(), [](u64 h) { return h != 0; }));
        s.scene_mark = s.clock.scene_changes;
        VAddr owner = 0;
        const bool have_owner = M0::FightOwner(&owner);
        LOG_INFO(Lib_Pad,
                 "jstars resim: configuration {}: fight state: {}/{} items resolve; fight clock owner {}; clock {}; "
                 "scene {:#x}; {} guest reads outside the guest address space so far",
                 s.configs, live, items.size(), have_owner ? fmt::format("{:#x}", owner) : std::string("not found"),
                 s.clock.UsesTimer() ? "timer" : "fighter motion", s.clock.scene_key, M0::OutsideReads());
        M0::ResetOutsideLog();
    }
    LOG_INFO(Lib_Pad,
             "jstars resim: configured at boundary {}: {} regions, {} MiB, main stack {:#x}-{:#x}; GPU-mapped {} "
             "({} ranges, {} MiB, per-frame journal); parking {}; ring {} frames; dirty-page hint {} ({} pages, "
             "verify every {}); hinted compare helpers {}; settle fast path {}; {:.1f} ms",
             s.boundaries, s.regions.Regions().size(), s.regions.IncludedBytes() >> 20, boundary_rsp,
             rl.main_stack_top, s.opt.gpu ? "rewound" : "NOT rewound", s.gpu_ranges.size(),
             s.gpu_range_bytes >> 20, s.opt.park ? "on" : "OFF", cfg.engine.max_frames,
             dirty_off != nullptr               ? dirty_off
             : s.dirty && s.dirty->HintOff() ? "OFF (a verified save found a missed change earlier)"
                                               : "on",
             s.dirty ? s.dirty->Stats().tracked_pages : 0, s.opt.verify,
             s.opt.workers == Snapshot::EngineConfig::kAutoHelpers ? std::string("auto (0-2)")
                                                                   : std::to_string(s.opt.workers),
             s.opt.settle_fast ? "on" : "OFF",
             std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    return true;
}

// ---- logging / ownership -----------------------------------------------------------------------

// True when the fight clock item has not changed for `frames` first runs (or does not resolve).
// Without the item (another region list) the clock never counts as stopped.
bool FightClockStopped(const State& s, u64 frames) {
    if (s.timer_item < 0) {
        return false;
    }
    return s.clock.Stopped(frames);
}

std::string ClockText(const State& s) {
    return fmt::format("{} still for {} frames", s.clock.UsesTimer() ? "fight clock" : "fighter motion",
                       s.clock.Still() == FightClock::kNever ? std::string("ever") : std::to_string(s.clock.Still()));
}

// The current scene (scene manager, fight_root.h): id << 32 | vtable offset of the scene object. 0 parts when
// they do not resolve. Guest state only.
u64 SceneKey() {
    double id = 0, vt = -1;
    if (!M0::ReadWatchValue("eboot+0x7e7060->0x214", "u32", &id)) {
        id = 0;
    }
    if (!M0::ReadWatchValue("eboot+0x7e7060->0x218->0x0", "eoff", &vt) || vt < 0) {
        vt = 0;
    }
    return (u64(id) << 32) | (u64(vt) & 0xffffffffu);
}

// One first run's fight-state hashes into the fight clock (timer, fighters' motion, scene).
// What frame `frame`'s run left (guest state only): the record ArmAgreement is fed with once the frame is confirmed.
FrameRecord MakeRecord(const State& s, Netcore::Frame frame, const std::vector<u64>& h) {
    FrameRecord r;
    r.frame = u64(frame);
    if (s.timer_item < 0 || size_t(s.timer_item) >= h.size()) {
        return r;
    }
    u64 motion = 0;
    bool any = false;
    for (size_t i = 0; i < h.size(); ++i) {
        if (int(i) == s.timer_item || int(i) == s.grng_item || h[i] == 0) {
            continue;
        }
        motion = (motion ^ h[i]) * 0x100000001b3ull;
        any = true;
    }
    VAddr owner = 0;
    M0::FightOwner(&owner); // 0 when not found
    r.timer = h[size_t(s.timer_item)];
    r.motion = any ? (motion | 1) : 0;
    r.scene = SceneKey();
    r.owner = owner;
    return r;
}

// Every run (first runs and re-runs) records what it left; a re-run overwrites the mispredicted run's record.
void RecordFrame(State& s, const FrameRecord& r) {
    if (r.frame != ~u64{0}) {
        s.rec[size_t(r.frame % State::kRecRing)] = r;
    }
}

// Feeds the agreement every newly confirmed frame (in order, only while no correction waits: a frame's record is
// final once its inputs are confirmed and it was not mispredicted). At the boundary, the last run's own record is not
// taken yet, so frames up to last_run - 1.
void FeedAgreement(State& s) {
    if (s.timer_item < 0 || s.last_run == Netcore::kNoFrame) {
        return;
    }
    Net::GameLink::ResimNetInfo n;
    if (!Net::GameLink::ResimNet(&n) || n.correction_pending || n.confirmed == Netcore::kNoFrame) {
        return;
    }
    const Netcore::Frame upto = std::min<Netcore::Frame>(n.confirmed == Netcore::kFrameMax ? s.last_run : n.confirmed,
                                                         s.last_run - 1);
    if (upto < 0) {
        return;
    }
    u64 f = s.agree.next == ArmAgreement::kNone ? u64(upto) : s.agree.next;
    for (; f <= u64(upto); ++f) {
        FrameRecord r = s.rec[size_t(f % State::kRecRing)];
        if (r.frame != f) {
            if (s.rec_missing++ == 0) {
                // this PC feeds an empty record: its agreement may differ from the other PC's (should never happen)
                LOG_ERROR(Lib_Pad, "jstars resim: frame {}: no record of the confirmed frame (ring slot holds {}; last "
                          "run {}, confirmed {}); fed as empty", f, r.frame, s.last_run, n.confirmed);
            }
            r = FrameRecord{};
            r.frame = f;
        }
        s.agree.Feed(r);
        if (s.agree.note_no_clock) {
            s.agree.note_no_clock = false;
            LOG_WARNING(Lib_Pad,
                        "jstars resim: frame {}: the fighters move but no counting fight clock ({}); lockstep (no "
                        "resim) on both PCs until a fight clock counts in this scene",
                        f,
                        r.owner != 0 ? fmt::format("owner {:#x}, timer not counting", r.owner)
                                     : std::string("fight clock owner not found"));
            if (r.owner == 0) {
                M0::LogFightOwnerSearch(f); // searched now, not at frame f
            }
        }
        if (s.agree.arm_at == f + s.agree.lead && !s.agree.armed) {
            LOG_INFO(Lib_Pad, "jstars resim: frame {}: the fight clock runs (owner {:#x}); both PCs arm at frame {}",
                     f, r.owner, s.agree.arm_at);
        }
    }
}

void ClockUpdate(State& s, const std::vector<u64>& h) {
    if (s.timer_item < 0 || size_t(s.timer_item) >= h.size()) {
        return;
    }
    const FrameRecord r = MakeRecord(s, s.last_run, h);
    RecordFrame(s, r);
    if (s.last_resim) {
        return; // re-runs only correct the record; the local clock follows first runs
    }
    const bool was_proven = s.clock.timer_proven;
    const u64 scenes = s.clock.scene_changes;
    s.clock.Update(r.timer, r.motion, r.scene, r.owner);
    Rewind::SetFightClockHint(s.clock.timer_proven);
    if (s.clock.scene_changes != scenes) {
        LOG_INFO(Lib_Pad, "jstars resim: boundary {}: scene {:#x} (change {}); fight clock {}", s.boundaries,
                 s.clock.scene_key, s.clock.scene_changes, s.clock.timer_proven ? "proven" : "not proven");
    } else if (s.clock.timer_proven != was_proven) {
        LOG_INFO(Lib_Pad, "jstars resim: boundary {}: the fight clock counts (proven)", s.boundaries);
    }
}

bool StickHeld(const Netcore::Input8& in) {
    return std::abs(int(in.lx) - 128) >= 64 || std::abs(int(in.ly) - 128) >= 64;
}

void RecordOwn(State& s, Netcore::Frame frame, const Netcore::InputFrame& inputs) {
    OwnRec& r = s.own[size_t(frame % kOwnRing)];
    r.frame = frame;
    r.inputs = inputs;
    r.valid = 0;
    Rewind::BeginReads();
    for (int i = 0; i < kFighters; ++i) {
        float x = 0, z = 0;
        if (Rewind::FighterXZ(i, &x, &z) && std::isfinite(x) && std::isfinite(z)) {
            r.pos[size_t(i * 2)] = x;
            r.pos[size_t(i * 2 + 1)] = z;
            r.valid = u16(r.valid | (1u << i));
        }
    }
}

std::string OwnText(const State& s, int p);

void ScoreOwnFrame(State& s, Netcore::Frame f) {
    const OwnRec& a = s.own[size_t(f % kOwnRing)];
    const OwnRec& b = s.own[size_t((f + 1) % kOwnRing)];
    if (a.frame != f || b.frame != f + 1) {
        return;
    }
    // Credited only when the other player gives no input at all (no stick, no button): its own
    // attacks and dashes then cannot show up as movement under this player's stick. "No stick" is
    // the baseline with no input from either player.
    const bool h0 = StickHeld(a.inputs[0]), h1 = StickHeld(a.inputs[1]);
    const bool idle0 = !h0 && a.inputs[0].buttons == 0, idle1 = !h1 && a.inputs[1].buttons == 0;
    int p = -1;
    if (h0 && idle1) {
        p = 0;
    } else if (h1 && idle0) {
        p = 1;
    } else if (idle0 && idle1) {
        p = 2;
    }
    if (p < 0) {
        return;
    }
    ++s.solo_frames[size_t(p)];
    for (int i = 0; i < kFighters; ++i) {
        if ((a.valid & b.valid & (1u << i)) == 0) {
            continue;
        }
        s.moved[size_t(p)][size_t(i)] += std::hypot(b.pos[size_t(i * 2)] - a.pos[size_t(i * 2)],
                                                    b.pos[size_t(i * 2 + 1)] - a.pos[size_t(i * 2 + 1)]);
    }
}

// Frames up to `finalized` ran for the last time with confirmed inputs: the movement over frame f is
// pos(start of f+1) - pos(start of f), credited to the one player holding the stick alone. Every
// 1800 final frames the totals are logged with the frame number, so both PCs' lines compare 1:1.
void ScoreOwn(State& s, Netcore::Frame finalized) {
    for (Netcore::Frame f = std::max<Netcore::Frame>(s.own_done + 1, finalized - kOwnRing + 2); f <= finalized;
         ++f) {
        s.own_done = f;
        ScoreOwnFrame(s, f);
        if (f % 1800 == 0 && s.solo_frames[0] + s.solo_frames[1] + s.solo_frames[2] != 0) {
            LOG_INFO(Lib_Pad,
                     "jstars resim: ownership at final frame {}: player 1 alone {} frames moved {}; player 2 "
                     "alone {} frames moved {}; no stick {} frames moved {}",
                     f, s.solo_frames[0], OwnText(s, 0), s.solo_frames[1], OwnText(s, 1), s.solo_frames[2],
                     OwnText(s, 2));
        }
    }
}

std::string OwnText(const State& s, int p) {
    std::string out;
    for (int i = 0; i < kFighters; ++i) {
        if (s.moved[size_t(p)][size_t(i)] >= 0.5) {
            out += fmt::format("{}fighter {} {:.1f}", out.empty() ? "" : ", ", i, s.moved[size_t(p)][size_t(i)]);
        }
    }
    return out.empty() ? std::string("nothing") : out;
}

void LogStats(State& s, bool force) {
    const auto& st = s.driver->Stats();
    if (!force && st.frames - s.last_stats_frame < 900) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    const u64 first_runs = st.frames - st.resim_frames;
    double fps = 0;
    if (s.fps_f0 != 0) {
        const double sec = std::chrono::duration<double>(now - s.fps_t0).count();
        fps = sec > 0 ? double(first_runs - s.fps_f0) / sec : 0;
    }
    s.fps_t0 = now;
    s.fps_f0 = first_runs;
    s.last_stats_frame = st.frames;
    Net::GameLink::ResimNetInfo n;
    Net::GameLink::ResimNet(&n);
    LOG_INFO(Lib_Pad,
             "jstars resim: [{}] {} frames run ({} re-run), {} rewinds (max depth {}), {} saves, {} checksums ({} "
             "with fight state), {} waits; {:.1f} new frames/s; session: confirmed {}, final {}, checkpoints agreed "
             "{} (newest {}), {} wrong of {} predicted inputs ({} masked), delay {}, ping {:.0f} ms, prediction cap {}",
             PhaseName(s.phase), st.frames, st.resim_frames, st.rewinds, st.max_rewind_depth, st.saves,
             st.checksums, s.hashed_live, st.waits, fps, n.confirmed, n.finalized, n.checkpoints_agreed, n.agreed,
             n.mispredicted, n.predicted, n.masked, n.delay, n.rtt_ms, n.limit);
    if (st.skipped_saves != 0 || st.unsettled_refused != 0 || st.site_fallback_tries != 0) {
        LOG_WARNING(Lib_Pad,
                    "jstars resim: {} saves refused (a game thread busy at the frame boundary) and skipped; {} saves "
                    "refused because a game thread had not settled (first saves included); {} rewinds loaded an older checkpoint and "
                    "re-ran {} frames to reach their frame; {} rewinds went to an older checkpoint because a game "
                    "thread waited elsewhere ({} tried)",
                    st.skipped_saves, st.unsettled_refused, st.replays, st.replayed_frames, st.site_fallbacks,
                    st.site_fallback_tries);
    }
    // Stale pointer chains (fight 2 load): equal on both copies when the guest bytes are equal.
    LOG_INFO(Lib_Pad,
             "jstars resim: guest reads: {} outside the guest address space, {} host-view copies faulted; {} "
             "configurations",
             M0::OutsideReads(), M0::CopyFaults(), s.configs);
    if (s.configs != 0) {
        LOG_INFO(Lib_Pad,
                 "jstars resim: rewind parts: {} saves with settled threads, {} not settled; {} stack copies ({} "
                 "KiB), {} stacks restored; GPU-mapped pages "
                 "restored {} (GPU-thread pages kept {}; {} GPU writes put back, {} GPU-thread pages without a noted write), peak {} pages since a saved frame, {} GPU idle timeouts; "
                 "{} configurations, {} drains; {} resumed reads fed the saved frame's player; drift checks {} "
                 "({} found memory changed by a thread that is not parked)",
                 s.settled_saves, s.unsettled_saves, s.stack_copies, s.stack_bytes >> 10, s.stacks_restored,
                 s.gpu_restored, s.gpu_skipped_other, s.gpu_writes_back, s.gpu_unnoted,
                 s.gpu_peak, s.gpu_idle_timeouts, s.configs, s.drains, s.reader_fixups, s.snap.Stats().drift_checks,
                 s.snap.Stats().drift_hits);
        const auto* dt = s.dirty ? &s.dirty->Stats() : nullptr;
        LOG_INFO(Lib_Pad,
                 "jstars resim: costs (ms, avg/max): save {:.2f}/{:.2f} ({} saves, {} full; park+settle "
                 "{:.2f}/{:.2f}, compare+copy {:.2f}/{:.2f}); load {:.2f}/{:.2f} ({} loads; park {:.2f}/{:.2f}, "
                 "restore {:.2f}/{:.2f}); re-run frame {:.2f}/{:.2f} ({} frames), delay policy uses {:.2f}; settle "
                 "fast {} / full {}; dirty hint {}: {:.0f} pages per hinted op, {} faults, {} re-arms ({} after "
                 "mapping changes), {} verified, {} MISSED chunks, {} backing writes, {} faults retried during "
                 "arm/disarm",
                 s.c_save.Avg(), s.c_save.max, s.c_save.n, s.full_saves, s.c_save_park.Avg(), s.c_save_park.max,
                 s.c_save_engine.Avg(), s.c_save_engine.max, s.c_load.Avg(), s.c_load.max, s.c_load.n,
                 s.c_load_park.Avg(), s.c_load_park.max, s.c_load_engine.Avg(), s.c_load_engine.max,
                 s.c_rerun.Avg(), s.c_rerun.max, s.c_rerun.n, s.cost_sent, s.snap.Workers().FastSettles(),
                 s.snap.Workers().FullSettles(),
                 !s.snap.DirtyTracker()                    ? "off"
                 : s.dirty && s.dirty->HintOff()           ? "OFF after a verified miss"
                                                            : "on",
                 s.hinted_ops ? double(s.hinted_pages) / double(s.hinted_ops) : 0.0,
                 s.dirty ? s.dirty->Faults() : 0, dt ? dt->arms : 0, dt ? dt->gen_changes : 0,
                 dt ? dt->verified_ops : 0, dt ? dt->missed_chunks : 0, dt ? dt->marked_backing : 0,
                 dt ? dt->late_faults : 0);
        if (dt != nullptr && dt->missed_chunks != 0) {
            LOG_ERROR(Lib_Pad,
                      "jstars resim: the dirty-page hint missed {} changed chunks (the verified saves caught them) "
                      "and was turned off for the rest of the match; rerun with JSTARS_NETPLAY_RESIM_DIRTY=0 and "
                      "report this log",
                      dt->missed_chunks);
        }
        s.c_save = s.c_save_park = s.c_save_engine = s.c_load = s.c_load_park = s.c_load_engine = s.c_rerun = {};
        s.full_saves = s.hinted_pages = s.hinted_ops = 0;
        LOG_INFO(Lib_Pad,
                 "jstars resim: ownership (final frames with one stick held): player 1 alone {} frames moved "
                 "{}; player 2 alone {} frames moved {}; no stick {} frames moved {}",
                 s.solo_frames[0], OwnText(s, 0), s.solo_frames[1], OwnText(s, 1), s.solo_frames[2],
                 OwnText(s, 2));
    }
}

void LogPositions(Netcore::Frame frame, const Netcore::InputFrame& in) {
    std::string pos;
    Rewind::BeginReads();
    for (int i = 0; i < kFighters; ++i) {
        float x = 0, z = 0;
        if (Rewind::FighterXZ(i, &x, &z)) {
            pos += fmt::format(" f{}=({:.1f},{:.1f})", i, x, z);
        }
    }
    if (!pos.empty()) {
        LOG_INFO(Lib_Pad, "jstars resim: frame {} pads p1 {:#x} ({},{}) p2 {:#x} ({},{}); fighters{}", frame,
                 in[0].buttons, in[0].lx, in[0].ly, in[1].buttons, in[1].lx, in[1].ly, pos);
    }
}

// After a local drain or a failed re-join within one agreement: wait 30, 60, 120, ... frames (cap kRejoinCap) before
// the next re-join; one log line per step. Local only (re-joins are per PC; nothing confirmed changes).
// Armed, but the anchor save keeps being refused this many boundaries: drain (and back off) instead of waiting on.
constexpr u64 kAnchorWait = 60;

void RejoinBackoff(State& s, u64 frame, const char* why) {
    if (s.rejoin_arms != s.agree.arms) {
        s.rejoin_arms = s.agree.arms;
        s.rejoin_step = 0;
    }
    const u64 wait = std::min<u64>(u64(s.agree.every) << std::min<u64>(s.rejoin_step, 16), State::kRejoinCap);
    ++s.rejoin_step;
    s.rejoin_not_before = frame + wait;
    LOG_INFO(Lib_Pad, "jstars resim: frame {}: {}; this PC re-joins the agreement in {} frames (step {})", frame, why,
             wait, s.rejoin_step);
}

// ---- the boundary -------------------------------------------------------------------------------

void PhaseStep(State& s, Snapshot::BoundaryFrame* f) {
    const int window = Net::GameLink::ResimWindow();
    FeedAgreement(s);
    if (s.phase != Phase::Lockstep && s.last_run != Netcore::kNoFrame && s.agree.ArmNow(u64(s.last_run) + 1)) {
        // the drain outlasted the lead (fight_clock.h): this PC skips the agreed arm and stays out of resim
        LOG_WARNING(Lib_Pad, "jstars resim: frame {}: agreed arm frame missed ({}); this PC re-joins at a later try "
                    "frame while the agreement is still on", s.last_run + 1, PhaseName(s.phase));
    }
    switch (s.phase) {
    case Phase::Lockstep: {
        // Armed only at the frame the agreement (confirmed frames only, netcore frame numbers; fight_clock.h) chose:
        // the same frame on both PCs, or not at all. Not boundaries: re-runs count as boundaries too.
        if (!s.list_ok || s.timer_item < 0 || s.last_run == Netcore::kNoFrame) {
            return;
        }
        const u64 next = u64(s.last_run) + 1; // lockstep: the frame this boundary runs
        const bool agreed = s.agree.ArmNow(next);
        if (s.rejoin_arms != s.agree.arms) {
            // a new agreement: the back-off starts again
            s.rejoin_arms = s.agree.arms;
            s.rejoin_step = 0;
            s.rejoin_not_before = 0;
        }
        // Re-join an agreement that is still on (this PC drained on its own, missed or failed the arm frame) at a
        // try frame (netcore frame), after this PC's back-off: no more asymmetric than the local drain that caused it.
        const bool rejoin = !agreed && s.agree.RejoinNow(next) && next >= s.rejoin_not_before;
        if (!agreed && !rejoin) {
            return;
        }
        Rewind::SetFightClockHint(true); // the agreement proved the clock on confirmed frames
        if (Configure(s, f->ctx.rsp)) {
            s.agree_offs_mark = s.agree.offs;
            // Prediction stays off until the new session's anchor save (Driver::BeginSession): nothing can rewind
            // before it, and a refused first save falls back to it.
            s.driver->BeginSession();
            s.await_anchor = true;
            s.armed_at = s.boundaries;
            s.armed_agreed = agreed;
            s.phase = Phase::Resim;
            LOG_INFO(Lib_Pad, "jstars resim: armed at frame {} ({}; boundary {}); prediction on after the first save",
                     next, agreed ? "agreed" : "re-joined the agreement", s.boundaries);
        } else {
            Rewind::SetFightClockHint(s.clock.timer_proven);
            RejoinBackoff(s, next, agreed ? "the agreed arm frame's configuration did not take"
                                          : "the re-join's configuration did not take");
        }
        return;
    }
    case Phase::Resim: {
        // Mappings and the scene: every boundary (counter compares), so a load drains at once and no rewind is
        // tried across it (review B1(c)). The region list and the clock: every retry_frames.
        // Refused saves (a game thread busy at the boundary) leave the frames since the last good save without a
        // checkpoint of their own: past the drain limit, lockstep until every frame is confirmed (Driver header).
        const bool saves_behind = s.driver && s.driver->WantsLockstep();
        std::string why;
        std::string note;
        if (s.await_anchor && s.driver && s.driver->HasAnchor()) {
            s.await_anchor = false;
            s.pred_applied = PredictionCap(s, window);
            Net::GameLink::SetPredictionLimit(s.pred_applied);
            LOG_INFO(Lib_Pad, "jstars resim: prediction depth {} of window {} (saves {:.1f} ms avg over {}; capped at {} "
                     "while a save costs more than a frame)", s.pred_applied, window, s.save_ewma, s.save_samples,
                     kSlowSaveCap);
            LOG_INFO(Lib_Pad, "jstars resim: prediction on (window {}) from frame {} ({}; first save at frame {}; "
                     "boundary {})", window, s.last_run + 1, s.armed_agreed ? "agreed" : "re-joined the agreement",
                     s.driver->AnchorFrame(), s.boundaries);
            // The plain line for log readers: what runs from here (the resim match was lockstep until now).
            LOG_INFO(Lib_Pad, "jstars netplay: fight: resim on from frame {} (lockstep until here)", s.last_run + 1);
            Net::GameLink::TraceNote("phase", fmt::format("prediction on (window {})", window));
        } else if (!s.await_anchor && s.pred_applied > 0 && PredictionCap(s, window) != s.pred_applied) {
            s.pred_applied = PredictionCap(s, window);
            Net::GameLink::SetPredictionLimit(s.pred_applied);
            LOG_INFO(Lib_Pad, "jstars resim: prediction depth now {} of window {} (saves {:.1f} ms avg over {})",
                     s.pred_applied, window, s.save_ewma, s.save_samples);
        }
        if (s.agree.offs != s.agree_offs_mark) {
            why = fmt::format("agreed off at frame {} (confirmed fight clock)", s.agree.off_frame);
        } else if (saves_behind) {
            why = fmt::format("{} saves refused (a game thread busy at the frame boundary)",
                              s.driver->Stats().skipped_saves);
        } else if (s.await_anchor && s.boundaries - s.armed_at >= kAnchorWait) {
            why = fmt::format("no first save in {} frames ({} refused: a game thread busy at the frame boundary)",
                              kAnchorWait, s.driver->Stats().anchor_refused);
        } else if (s.opt.park && Park::UnparkedStarts() != s.unparked_mark) {
            why = "a game thread started that could not be registered for parking";
        } else if (s.opt.park && MappingsChanged(s.ev_config, Park::Events())) {
            why = "guest mappings changed (" + Park::EventDiff(s.ev_config, Park::Events(), false) + ")";
        } else if (Net::NativeGlue::LocalGeneration() != s.local_mark) {
            why = "per-PC ranges changed (native online battle entered or left)";
        } else if (s.clock.SceneChangedSince(s.scene_mark)) {
            why = fmt::format("scene changed ({:#x})", s.clock.scene_key);
        } else if (s.boundaries % s.opt.retry_frames != 0) {
            return;
        } else if (!Rewind::RequirementsMet(s.list_text, &note)) {
            why = "fight state gone (" + note + ")";
        } else if (s.timer_item < 0 && s.opt.clock_stop != 0 && FightClockStopped(s, s.opt.clock_stop)) {
            // with the timer item the clock stop is the agreement's (confirmed frames only, agree.stop): no local
            // first-run clock decides it, so an owner flicker on one PC cannot drain it alone (review N1)
            why = ClockText(s);
        }
        if (!why.empty()) {
            Net::GameLink::SetPredictionLimit(0);
            s.pred_applied = -1;
            s.phase = Phase::Draining;
            ++s.drains;
            LOG_INFO(Lib_Pad, "jstars resim: boundary {}: {}; prediction off, finishing the predicted frames",
                     s.boundaries, why);
            LOG_INFO(Lib_Pad, "jstars netplay: resim off after frame {} (lockstep from here): {}", s.last_run, why);
            Net::GameLink::TraceNote("phase", "prediction off: " + why);
        }
        return;
    }
    case Phase::Draining: {
        Net::GameLink::ResimNetInfo n;
        // Leave only when nothing can still rewind: every frame confirmed, no misprediction waiting
        // for its resim (the keepalive poll can find one between boundaries), and no queued request.
        if (Net::GameLink::ResimNet(&n) && n.confirmed != Netcore::kFrameMax && n.confirmed + 1 >= n.current &&
            !n.correction_pending && s.driver && s.driver->Idle()) {
            if (s.gpu) {
                s.gpu->Disarm();
            }
            if (s.dirty) {
                s.dirty->Disarm(); // no saves in lockstep: stop the write faults
            }
            s.side.clear();
            s.driver->ResetSaveFailures();
            s.phase = Phase::Lockstep;
            s.await_anchor = false;
            if (s.agree.armed && s.last_run != Netcore::kNoFrame) {
                // drained on its own while the agreement is still on: re-join after the back-off
                RejoinBackoff(s, u64(s.last_run) + 1, "drained on this PC while the agreement is on");
            }
            M0::ResetOutsideLog(); // the next load's stale reads get logged too
            LOG_INFO(Lib_Pad, "jstars resim: boundary {}: every frame confirmed; lockstep", s.boundaries);
            Net::GameLink::TraceNote("phase", "every frame confirmed; lockstep");
            LogStats(s, true);
        }
        return;
    }
    default:
        return;
    }
}

// The save / load the driver just ran (if any): their cost parts.
void RecordCosts(State& s) {
    if (s.dirty && s.dirty->HintOff() && !s.hint_off_logged) {
        s.hint_off_logged = true;
        LOG_ERROR(Lib_Pad,
                  "jstars resim: boundary {}: a verified save/load found {} changed chunks the dirty-page hint did "
                  "not name; the hint is OFF for the rest of the match (every save/load compares everything). "
                  "Rerun with JSTARS_NETPLAY_RESIM_DIRTY=0 and report this log",
                  s.boundaries, s.dirty->Stats().missed_chunks);
    }
    const auto& c = s.snap.Stats();
    if (c.drift_hits != s.drift_logged) {
        if (s.drift_logged < 8) {
            const auto un = Park::Unregistered();
            LOG_ERROR(Lib_Pad,
                      "jstars resim: boundary {}: memory changed during a {} copy while the game threads were parked "
                      "({} of {} checks, {} chunks; first at {:#x} +{}): a thread that is not parked writes the fight "
                      "state. Not parked: {}",
                      s.boundaries, c.drift_first_load ? "load" : "save", c.drift_hits, c.drift_checks, c.drift_chunks,
                      c.drift_first_addr, c.drift_first_len, un.empty() ? std::string("none") : fmt::format("{}", fmt::join(un, ", ")));
        }
        s.drift_logged = c.drift_hits;
    }
    if (c.saves != s.seen_saves) {
        s.seen_saves = c.saves;
        const auto& t = s.snap.LastSaveTiming();
        s.c_save.Add(t.total_ms);
        if (t.total_ms < 100.0) { // the arm's first save (100+ ms) is a one-off, not the per-frame cost
            s.save_ewma = s.save_samples == 0 ? t.total_ms : s.save_ewma + 0.1 * (t.total_ms - s.save_ewma);
            ++s.save_samples;
        }
        s.c_save_park.Add(t.park_ms);
        s.c_save_engine.Add(t.prep_ms + t.engine_ms);
        if (t.full) {
            ++s.full_saves;
        } else {
            ++s.hinted_ops;
            s.hinted_pages += t.hint_pages;
        }
    }
    if (c.loads != s.seen_loads) {
        s.seen_loads = c.loads;
        const auto& t = s.snap.LastLoadTiming();
        s.c_load.Add(t.total_ms);
        s.c_load_park.Add(t.park_ms);
        s.c_load_engine.Add(t.prep_ms + t.engine_ms);
        if (!t.full) {
            ++s.hinted_ops;
            s.hinted_pages += t.hint_pages;
        }
    }
}

// A frame is about to run. The time since the previous Run, when that one was a re-run and nothing
// waited for the network in between, is one re-run frame's cost on this PC (the guest frame with
// GPU work, flips and vblank waits skipped, plus the boundary and its save if any). Its average
// replaces the delay policy's estimate.
void TimeRun(State& s, bool resim, bool waited) {
    const auto now = std::chrono::steady_clock::now();
    if (s.last_run_timed && !waited && s.phase == Phase::Resim) {
        const double ms = std::chrono::duration<double, std::milli>(now - s.last_run_t).count();
        if (ms > 0 && ms < 100) {
            s.c_rerun.Add(ms);
            s.rerun_ewma = s.rerun_samples == 0 ? ms : s.rerun_ewma + 0.05 * (ms - s.rerun_ewma);
            ++s.rerun_samples;
            if (s.rerun_samples >= 20 && std::abs(s.rerun_ewma - s.cost_sent) > 0.5) {
                s.cost_sent = std::clamp(s.rerun_ewma, 0.5, 33.0);
                Net::GameLink::SetResimCost(s.cost_sent, 0);
            }
        }
    }
    s.last_run_t = now;
    s.last_run_timed = resim;
}

// ---- run-ahead (offline) -------------------------------------------------------------------------

constexpr size_t kPadStride = sizeof(Libraries::Pad::OrbisPadData);
constexpr size_t kPadInput = offsetof(Libraries::Pad::OrbisPadData, connected); // buttons .. touch data

u64 ThreadKey() {
    return static_cast<u64>(std::hash<std::thread::id>{}(std::this_thread::get_id()));
}

// The fight clock item ("timer") on a real frame: first runs since it last changed.
void RaWatchClock(State& s) {
    if (s.timer_item < 0) {
        return;
    }
    ClockUpdate(s, Rewind::FightHashes());
}

// The frame clock and the audio budget for a frame about to run (every boundary, run-ahead or not).
void RaFrameClock(State& s, Netcore::Frame frame, bool mute) {
    Net::DetTime::OnBoundary(static_cast<u64>(frame) + 1); // no-op unless the frame clock is on
    if (s.ra.paced_audio && Net::AudioGate::On()) {
        // Speculative frames consume their sound muted; a step with an earlier frame (after a load) puts the
        // budget back to that frame's boundary (audio_gate.h).
        Net::AudioGate::Global().Step(static_cast<int64_t>(frame), mute, 1);
    }
}

void RaLogStats(State& s, bool force) {
    auto& ra = s.ra;
    if (!force && ra.shown_since_log < u64(ra.opt.log_every)) {
        return;
    }
    ra.shown_since_log = 0;
    const auto* dt = s.dirty ? &s.dirty->Stats() : nullptr;
    LOG_INFO(Lib_Pad,
             "jstars run-ahead: depth {}, {}: {} frames run ({} shown), {} engages, {} stops, {} loads, {} commits "
             "(host effects {}, kernel objects/mappings {}, stop {}), {} refusals; displayed frame ms avg/max "
             "{:.2f}/{:.2f} ({} over {:.0f} ms, {} judged); real frame {:.2f}/{:.2f}, speculative frame {:.2f}/{:.2f}, "
             "save {:.2f}/{:.2f} ({} full), load {:.2f}/{:.2f}; held trophies run {} dropped {}, pad effects "
             "dropped {}; {} pad reads fed the held input; host effects in chains: {} sequential reads, {} writes, {} "
             "relative seeks; dirty hint {} MISSED chunks",
             ra.opt.depth, ra.engaged ? "engaged" : (ra.session_off ? "off for the session" : "waiting"), ra.frames,
             ra.shown, ra.engages, ra.stops, ra.loads, ra.commits, ra.commit_effects, ra.commit_kernel,
             ra.commit_stop, ra.refusals, ra.c_frame.Avg(), ra.c_frame.max, ra.guard.Over(), ra.opt.budget_ms,
             ra.guard.Judged(), ra.c_real.Avg(), ra.c_real.max, ra.c_spec.Avg(), ra.c_spec.max, s.c_save.Avg(),
             s.c_save.max, s.full_saves, s.c_load.Avg(), s.c_load.max, ra.held_ran, ra.held_dropped,
             ra.fx_discarded, ra.latched_reads, RunAhead::HostEffectCount(RunAhead::HostEffect::SeqFileRead),
             RunAhead::HostEffectCount(RunAhead::HostEffect::FileWrite),
             RunAhead::HostEffectCount(RunAhead::HostEffect::RelativeSeek), dt ? dt->missed_chunks : 0);
    ra.c_frame = ra.c_real = ra.c_spec = {};
    s.c_save = s.c_save_park = s.c_save_engine = s.c_load = s.c_load_park = s.c_load_engine = {};
    s.full_saves = s.hinted_pages = s.hinted_ops = 0;
}

void RaClearFlags() {
    RunAhead::CloseChain();
    SetPresentHeld(false);
    RunAhead::SetSpeculative(false);
}

// Back to normal play; `next` is the frame the next boundary runs.
void RaDisengage(State& s, Netcore::Frame next, const std::string& why) {
    auto& ra = s.ra;
    RaClearFlags();
    ra.engaged = false;
    ra.next = next;
    ra.next_try = s.boundaries + 60;
    ra.have_run = ra.have_real = false;
    if (s.gpu) {
        s.gpu->Disarm();
    }
    if (s.dirty) {
        s.dirty->Disarm(); // no saves until the next engage: stop the write faults
    }
    s.side.clear();
    s.driver.reset();
    ra.sched.reset();
    LOG_INFO(Lib_Pad, "jstars run-ahead: off at boundary {} ({}); normal play from frame {}", s.boundaries, why, next);
    RaLogStats(s, true);
}

// What must hold before the first save: guest audio on the frame clock and CRI's guest threads parked at saves
// and loads (they run guest code against memory a load rewinds). "" = fine.
std::string RaEngageBlocker(State& s) {
    auto& ra = s.ra;
    // Parking first, whatever the audio gate says: CRI's server and audio threads are held at their waits while a
    // save or load copies memory (quiescence gate), so they never run guest code against a half-copied state.
    if (!s.opt.park) {
        return "parking is off (JSTARS_NETPLAY_RESIM_PARK=0): other guest threads would run during saves and loads";
    }
    std::vector<std::string> names;
    auto& q = s.snap.Workers();
    for (u32 i = 0; i < q.WorkerCount(); ++i) {
        if (q.State(static_cast<int>(i)) != Snapshot::Quiescence::SlotState::Free) {
            names.push_back(q.Name(static_cast<int>(i)));
        }
    }
    const std::string missing = RunAhead::MissingParked(names);
    if (!missing.empty()) {
        return "guest thread(s) not registered for parking: " + missing + " (" + std::to_string(names.size()) +
               " registered)";
    }
    const RunAhead::AudioCheck ac = RunAhead::CheckAudio(ra.opt, ra.paced_audio && Net::AudioGate::On());
    if (ac == RunAhead::AudioCheck::GateOff) {
        return RunAhead::AudioCheckText(ac);
    }
    return {};
}

bool RaEngage(State& s, Snapshot::BoundaryFrame* f, Netcore::Frame frame) {
    auto& ra = s.ra;
    if (const std::string why = RaEngageBlocker(s); !why.empty()) {
        if (!ra.warned) {
            ra.warned = true;
            LOG_WARNING(Lib_Pad, "jstars run-ahead: not engaging at boundary {}: {}", s.boundaries, why);
        }
        return false;
    }
    if (!Configure(s, f->ctx.rsp)) {
        return false;
    }
    ra.sched = std::make_unique<RunAhead::Scheduler>(ra.opt.depth);
    ra.sched->Start(frame);
    s.driver = std::make_unique<Driver>(s.snap, *ra.sched);
    ra.guard.Restart();
    ra.engaged = true;
    ra.have_run = ra.have_real = false;
    ++ra.engages;
    LOG_INFO(Lib_Pad, "jstars run-ahead: engaged at boundary {} (frame {}), {} frame(s) ahead", s.boundaries, frame,
             ra.opt.depth);
    return true;
}

// Host state or guest kernel state a load could not put back changed during the chain: keep the chain.
bool RaChainHazard(State& s) {
    auto& ra = s.ra;
    const u32 mask = RunAhead::CloseChain();
    u32 bad = mask & ~(1u << u32(RunAhead::HostEffect::SeqFileRead));
    if (!ra.opt.rewind_file_reads) {
        bad = mask;
    }
    if (bad != 0) {
        ++ra.commit_effects;
        return true;
    }
    if (s.opt.park) {
        const Park::EventCounts now = Park::Events();
        using K = Park::KEvent;
        for (K k : {K::ObjectCreate, K::ObjectDestroy, K::Map, K::Unmap, K::Protect, K::ThreadCreate}) {
            if (now.n[size_t(k)] != ra.ev_chain.n[size_t(k)]) {
                ++ra.commit_kernel;
                return true;
            }
        }
    }
    return false;
}

void RaTime(State& s, bool real_frame) {
    auto& ra = s.ra;
    const auto now = std::chrono::steady_clock::now();
    if (ra.have_run) {
        const double ms = std::chrono::duration<double, std::milli>(now - ra.run_t).count();
        (ra.run_real ? ra.c_real : ra.c_spec).Add(ms);
    }
    ra.run_t = now;
    ra.have_run = true;
    ra.run_real = real_frame;
    if (!real_frame) {
        return;
    }
    if (ra.have_real) {
        const double ms = std::chrono::duration<double, std::milli>(now - ra.real_t).count();
        ra.c_frame.Add(ms);
        if (ra.guard.Add(ms)) {
            LOG_WARNING(Lib_Pad, "jstars run-ahead: over the frame budget ({}); off for this session",
                        ra.guard.Why());
        }
    }
    ra.real_t = now;
    ra.have_real = true;
}

// Every pad read of every thread while run-ahead is registered (after the real read).
void RunAheadRead(State& s, Snapshot::BoundaryFrame* f) {
    auto& ra = s.ra;
    const s32 handle = static_cast<s32>(f->args[0]);
    auto* data = reinterpret_cast<u8*>(Snapshot::BoundaryPadData(f));
    const int count = Snapshot::BoundaryPadSamples(f);
    if (!ra.rule.OnRead(ThreadKey(), handle)) {
        // A read inside the running frame (another pad, another thread): speculative frames see the held input.
        if (RunAhead::Speculative()) {
            if (ra.latch.Apply(handle, data, count, kPadStride)) {
                ++ra.latched_reads;
            }
        } else {
            ra.latch.Record(handle, data, count, kPadStride, kPadInput);
        }
        return;
    }
    ++s.boundaries;
    const Net::AudioGate::BoundaryScope audio_boundary; // waiting here is not a stuck main thread
    if (!ra.engaged) {
        const Netcore::Frame frame = ra.next;
        bool engage = false;
        if (!ra.session_off && s.list_ok && s.boundaries >= ra.next_try) {
            ra.next_try = s.boundaries + u64(ra.opt.retry_frames);
            // Only while the fight clock runs (the battle objects outlive the fight in 2P).
            engage = s.timer_item < 0 || s.clock.Running(4);
        }
        if (!engage || !RaEngage(s, f, frame)) {
            ra.next = frame + 1;
            ++ra.frames;
            RaFrameClock(s, frame, false);
            ra.latch.Record(handle, data, count, kPadStride, kPadInput);
            if (s.list_ok) {
                RaWatchClock(s);
            }
            return;
        }
    }

    // ---- engaged: the driver runs the scheduler's requests at this boundary
    auto& sched = *ra.sched;
    s.snap.Prewake();
    if (s.snap.Fp().CheckCurrent() != Status::Ok) {
        s.driver->Fail(Driver::RefusalText(Status::FpControlMismatch));
    }
    s.snap.SettleNextSave(s.opt.park && s.opt.settle);
    if (!sched.Stopping()) {
        std::string why;
        bool commit = true;
        if (ra.guard.Tripped()) {
            why = "over the frame budget: " + ra.guard.Why();
            ra.session_off = true;
            ra.off_reason = why;
        } else if (s.opt.park && MappingsChanged(s.ev_config, Park::Events())) {
            why = "guest mappings changed (" + Park::EventDiff(s.ev_config, Park::Events(), false) + ")";
        } else if (ra.opt.clock_still != 0 && FightClockStopped(s, ra.opt.clock_still)) {
            why = ClockText(s);
            commit = false; // the fight is over: catch up so every frame's sound plays
        } else if (s.boundaries % u64(ra.opt.retry_frames) == 0) {
            std::string note;
            if (!Rewind::RequirementsMet(s.list_text, &note)) {
                why = "fight state gone (" + note + ")";
            }
        }
        if (!why.empty()) {
            sched.RequestStop(commit ? RunAhead::Scheduler::StopKind::Commit
                                     : RunAhead::Scheduler::StopKind::CatchUp);
            LOG_INFO(Lib_Pad, "jstars run-ahead: boundary {}: {}; leaving run-ahead ({})", s.boundaries, why,
                     commit ? "keep the frames ahead" : "catch up");
        }
    }
    if (sched.AtChainEnd() && RaChainHazard(s)) {
        sched.CommitChain(); // a stop with a catch-up becomes a commit too: loading back is not safe
    }
    const Driver::Result r = s.driver->Boundary(f, Netcore::Input8{});
    RecordCosts(s);
    if (r.kind != Driver::Kind::Run) {
        // A refused save or load (or an internal error): the guest goes on from where it is, as normal play.
        const std::string why = r.kind == Driver::Kind::Ended ? s.driver->EndText() : "the schedule waited";
        ++ra.refusals;
        ra.session_off = true;
        ra.off_reason = why;
        LOG_WARNING(Lib_Pad, "jstars run-ahead: {}; off for this session", why);
        if (const int off = s.snap.LastOffender(); off >= 0 && s.opt.park) {
            LOG_WARNING(Lib_Pad, "jstars run-ahead: the thread that refused: {}", Park::Describe(off));
        }
        Netcore::Frame g = s.driver->GuestFrame();
        if (g == Netcore::kNoFrame) {
            g = ra.next;
        }
        RaClearFlags();
        ra.held_ran += RunAhead::RunHeld(); // the frames ahead are kept: what they held happens now
        Net::HostEffects::Global().Flush();
        RaDisengage(s, g + 1, why);
        RaFrameClock(s, g, false);
        return;
    }
    const RunAhead::FramePhase phase = sched.LastPhase();
    const RunAhead::PhaseFlags fl = RunAhead::Flags(phase);
    // The driver set InResim() from the request (no sound / rumble when !effects); the picture is decided here.
    SetPresentHeld(!fl.present);
    RunAhead::SetSpeculative(fl.speculative);
    ++ra.frames;
    if (phase == RunAhead::FramePhase::Shown || phase == RunAhead::FramePhase::Live) {
        ++ra.shown;
        ++ra.shown_since_log;
    }
    if (sched.LastLoaded()) {
        ++ra.loads;
        ra.held_dropped += RunAhead::DropHeld();             // the real frame asks again
        ra.fx_discarded += Net::HostEffects::Global().Discard(); // rumble / light bar of the frames ahead
    }
    if (sched.LastCommitted()) {
        ++ra.commits;
        if (sched.Stopping()) {
            ++ra.commit_stop;
        }
        ra.held_ran += RunAhead::RunHeld();
        Net::HostEffects::Global().Flush();
    }
    if (sched.LastSaved()) {
        ra.ev_chain = Park::Events();
        RunAhead::OpenChain();
    }
    RaFrameClock(s, r.frame, !fl.effects);
    auto* buf = reinterpret_cast<u8*>(Snapshot::BoundaryPadData(f));
    const int n = Snapshot::BoundaryPadSamples(f);
    if (fl.speculative) {
        if (ra.latch.Apply(handle, buf, n, kPadStride)) {
            ++ra.latched_reads;
        }
    } else {
        ra.latch.Record(handle, buf, n, kPadStride, kPadInput);
        RaWatchClock(s);
    }
    RaTime(s, !fl.speculative);
    if (sched.Done()) {
        RaDisengage(s, r.frame + 1, ra.session_off ? ra.off_reason : "run-ahead stopped");
        return;
    }
    RaLogStats(s, false);
}

// The stall watch's state line: run-ahead, the parking gate and slots, the protection arbiter.
std::string StallState(void* ctx) {
    auto& s = *static_cast<State*>(ctx);
    auto& q = s.snap.Workers();
    const auto* arb = Snapshot::ActiveGuestArbiter();
    std::string out = fmt::format("run-ahead {}; dirty-page hint {}; parking gate {}; protection arbiter lock {}",
                                  s.ra.on ? (s.ra.engaged ? "engaged" : "on, not engaged") : "off",
                                  s.dirty ? (s.dirty->Armed() ? "armed" : "not armed") : "off",
                                  q.GateEnabled() ? (q.Closed() ? "CLOSED" : "open") : "off",
                                  arb == nullptr ? "none" : (arb->LockedNow() ? "HELD" : "free"));
    // Present gate (a held present / vblank wait is a hypothesis for the multi-second intro freezes) and the pacing rate.
    const auto pg = PresentGate::GetTotals();
    out += fmt::format("; present gate {} (in re-run {}; gated flips {}, vblank waits {}, GPU idle waits {} / {} "
                       "timed out); vblank pacing rate {:+.3f} %",
                       PresentHeld() ? "HOLDING" : "open", InResim() ? "yes" : "no", pg.flips, pg.vblank_waits,
                       pg.idle_waits, pg.idle_timeouts, (Net::Pace::Global().Rate() - 1.0) * 100.0);
    static constexpr const char* kState[] = {"free", "running", "parked", "leaving", "held"};
    for (u32 i = 0; i < q.WorkerCount(); ++i) {
        const auto st = q.State(static_cast<int>(i));
        if (st == Snapshot::Quiescence::SlotState::Free) {
            continue;
        }
        const u32 k = static_cast<u32>(st);
        out += fmt::format("; {} {} (park site {:#x})", q.Name(static_cast<int>(i)), k < 5 ? kState[k] : "?",
                           q.Site(static_cast<int>(i)).call_site);
    }
    return out;
}

// Runs after the real pad read, on every read of every thread.
void Hook(Snapshot::BoundaryFrame* f, void* user) {
    auto& s = *static_cast<State*>(user);
    StallWatch::Beat(++s.pad_reads);
    const bool perf = Net::PerfSteps::On();
    const s64 perf_t0 = perf ? Net::PerfSteps::NowNs() : 0;
    // What HOST_CALL does for every HLE function: the guest caller for logs and patches.
    const VAddr previous = Core::g_guest_caller_address;
    Core::g_guest_caller_address = f->ctx.rip;
    f->result = Snapshot::CallBoundaryPassthrough(f); // this entry's import (Read or ReadState)
    Core::g_guest_caller_address = previous;
    const s64 perf_t1 = perf ? Net::PerfSteps::NowNs() : 0;
    if (s.ra.on) {
        RunAheadRead(s, f);
        return;
    }

    int player = -1;
    if (!Net::GameLink::TakeBoundary(&player) || s.phase == Phase::Off) {
        return; // not a frame boundary: GameLink already applied this frame's inputs
    }
    // JSTARS_NETPLAY_PERF_STEPS: the main thread's time outside boundaries, the pad read, the whole boundary.
    struct PerfBoundary {
        bool on;
        s64 t1;
        ~PerfBoundary() {
            if (on) {
                const s64 now = Net::PerfSteps::NowNs();
                Net::PerfSteps::Add(Net::PerfSteps::kBoundary, now - t1);
                Net::PerfSteps::BoundaryExit(now);
            }
        }
    } perf_boundary{perf, perf_t1};
    if (perf) {
        Net::PerfSteps::BoundaryEnter(perf_t0);
        Net::PerfSteps::Add(Net::PerfSteps::kPadRead, perf_t1 - perf_t0);
    }
    auto& source = Net::GameLink::ResimSource();
    if (s.phase == Phase::Start) {
        s.driver = std::make_unique<Driver>(s.snap, source);
        // The cross-PC check: the fight-state items (equal on both PCs; all zero before the fight).
        s.driver->SetStateHash([&s](std::vector<uint64_t>& out) {
            {
                const Net::PerfSteps::Scope ps(Net::PerfSteps::kFightHash);
                out = Rewind::FightHashes();
            }
            if (s.last_run != Netcore::kNoFrame && u64(s.last_run) >= s.itemlog_from &&
                u64(s.last_run) <= s.itemlog_to) {
                std::string hs;
                for (const u64 h : out) {
                    hs += fmt::format(" {:016x}", h);
                }
                LOG_INFO(Lib_Pad, "jstars resim: itemlog run {}{}:{}", s.last_run, s.last_resim ? " re-run" : "",
                         hs);
            }
            if (s.last_run != Netcore::kNoFrame) {
                Net::GameLink::RecordFightItems(s.last_run, out); // desync item ring (tester profile only)
            }
            for (const u64 h : out) {
                if (h != 0) {
                    ++s.hashed_live;
                    break;
                }
            }
            {
                const Net::PerfSteps::Scope ps(Net::PerfSteps::kClock);
                ClockUpdate(s, out); // every run records its frame; first runs also feed the local clock
            }
            return true;
        });
        // Saves whose parked threads did not settle get no checkpoint (2 in a row at most): a rewind to one could
        // find a job thread waiting elsewhere and stop the match (SAVE_REFUSAL_RUN_D.md, mitigation C).
        s.driver->SetUnsettledSkip(s.opt.refuse_unsettled ? 2 : 0);
        Net::GameLink::SetPredictionLimit(0);
        s.list_ok = LoadList(s);
        s.reader_frame.fill(Netcore::kNoFrame);
        s.timer_item = Rewind::FightItemIndex("timer");
        s.grng_item = Rewind::FightItemIndex("grng");
        if (s.timer_item < 0) {
            s.opt.clock_stop = 0;
        }
        s.agree.stop = s.opt.clock_stop; // part of the compared match settings: equal on both PCs
        if (const char* v = std::getenv("JSTARS_NETPLAY_RESIM_ITEMLOG"); v != nullptr && *v != '\0') {
            const std::string t(v);
            const size_t dash = t.find('-');
            s.itemlog_from = std::strtoull(t.c_str(), nullptr, 10);
            s.itemlog_to =
                dash == std::string::npos ? s.itemlog_from : std::strtoull(t.c_str() + dash + 1, nullptr, 10);
            LOG_INFO(Lib_Pad, "jstars resim: item hashes logged for run frames {}-{}", s.itemlog_from,
                     s.itemlog_to);
        }
        s.phase = Phase::Lockstep;
        s.fps_t0 = std::chrono::steady_clock::now();
        LOG_INFO(Lib_Pad, "jstars resim: lockstep until the fight state resolves (window {}, present gate {})",
                 Net::GameLink::ResimWindow(), s.opt.gate ? "on" : "OFF");
    }
    ++s.boundaries;
    {
        const Net::PerfSteps::Scope ps(Net::PerfSteps::kPhase);
        PhaseStep(s, f);
    }
    if (s.phase == Phase::Resim || s.phase == Phase::Draining) {
        const Net::PerfSteps::Scope ps(Net::PerfSteps::kPrep);
        s.snap.Prewake();
        if (s.snap.Fp().CheckCurrent() != Status::Ok) {
            s.driver->Fail(Driver::RefusalText(Status::FpControlMismatch));
        }
        // A frame a rewind may return to: the parked threads should sit at their idle waits, as
        // the synctest does, so the restore check finds them at the same call sites.
        s.snap.SettleNextSave(s.opt.park && s.opt.settle);
    }
    const auto wait_start = std::chrono::steady_clock::now();
    bool waited = false;
    const auto pause_script = [&] {
        // Time spent here is not a hitch (session event log); waiting for the other PC is a held frame.
        Net::GameLink::NoteHeld(
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - wait_start)
                .count(),
            waited);
        if (waited) {
            const double w =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - wait_start).count() - 1.0 / 30.0;
            if (w > 0) {
                JStars::PadScript::PauseClock(w);
            }
        }
    };
    // Waiting here (network, save / load) is not a stuck main thread: no audio free run (audio_gate.h).
    const Net::AudioGate::BoundaryScope audio_boundary;
    for (;;) {
        Driver::Result r;
        {
            const Net::PerfSteps::Scope ps(Net::PerfSteps::kDriver);
            r = s.driver->Boundary(f, Net::GameLink::LocalInput());
        }
        RecordCosts(s);
        switch (r.kind) {
        case Driver::Kind::Run: {
            TimeRun(s, r.resim, waited);
            {
                const Net::PerfSteps::Scope ps(Net::PerfSteps::kOnRun);
                Net::GameLink::OnResimRun(r.frame, r.resim, s.phase != Phase::Lockstep);
            }
            const bool rewound = r.resim && s.last_run != Netcore::kNoFrame && r.frame <= s.last_run;
            const Netcore::Frame was_at = s.last_run;
            s.last_run = r.frame;
            s.last_resim = r.resim;
            {
                const Net::PerfSteps::Scope ps(Net::PerfSteps::kFrameInputs);
                Net::GameLink::SetFrameInputs(r.inputs);
            }
            // This call's buffer and sample count, also when the thunk resumes an earlier
            // frame's pad read (the guest reads the same buffer at the same stack position).
            auto* data = reinterpret_cast<Libraries::Pad::OrbisPadData*>(Snapshot::BoundaryPadData(f));
            const int count = Snapshot::BoundaryPadSamples(f);
            // Whose pad this frame's read is: remembered from the frame's first run. After a rewind the
            // thunk resumes the saved frame's read, which can be the other handle than the read that
            // found the late input (2P: handle 1 and handle 2 are alternate frames, so an odd depth).
            int reader = player;
            {
                const size_t k = size_t(u64(r.frame) % kOwnRing);
                if (s.reader_frame[k] == r.frame) {
                    reader = s.reader[k];
                    if (reader != player) {
                        ++s.reader_fixups;
                    }
                } else {
                    s.reader_frame[k] = r.frame;
                    s.reader[k] = s8(player);
                }
            }
            if (rewound) {
                LOG_INFO(Lib_Pad,
                         "jstars resim: rewind to frame {} (last run {}, depth {}); resumed read is player {}'s, "
                         "the read that found the correction was player {}'s",
                         r.frame, was_at, was_at - r.frame + 1, reader + 1, player + 1);
            }
            {
                const Net::PerfSteps::Scope ps(Net::PerfSteps::kTrace);
                Net::GameLink::TraceRun(r.frame, r.inputs, r.resim, reader, rewound, was_at);
            }
            if (reader == 0 || reader == 1) {
                const Net::PerfSteps::Scope ps(Net::PerfSteps::kApplyRead);
                Net::GameLink::ApplyRead(r.inputs, reader, data, count);
            }
            // Frame-paced audio for this frame (re-runs: consumed, not heard) and the held pad effects.
            {
                const Net::PerfSteps::Scope ps(Net::PerfSteps::kAudio);
                Net::GameLink::OnResimAudio(r.frame, r.resim, s.phase != Phase::Lockstep, reader);
            }
            const Net::PerfSteps::Scope ps_own(Net::PerfSteps::kOwn);
            if (s.phase != Phase::Lockstep || s.hashed_live != 0) {
                RecordOwn(s, r.frame, r.inputs);
            }
            if (!r.resim) {
                Net::GameLink::ResimNetInfo n;
                if (Net::GameLink::ResimNet(&n) && n.finalized != Netcore::kNoFrame) {
                    ScoreOwn(s, n.finalized);
                }
                if (r.frame % 300 == 0 && s.hashed_live != 0) {
                    LogPositions(r.frame, r.inputs);
                }
                LogStats(s, false);
                if (perf) {
                    const std::string t = Net::PerfSteps::FrameDone(
                        u64(r.frame), s.phase == Phase::Lockstep ? "lockstep" : PhaseName(s.phase));
                    if (!t.empty()) {
                        LOG_INFO(Lib_Pad, "jstars perf steps: {}", t);
                    }
                }
            }
            pause_script();
            return;
        }
        case Driver::Kind::Ended:
            LOG_WARNING(Lib_Pad, "jstars resim: match ended: {}", s.driver->EndText());
            if (const int off = s.snap.LastOffender(); off >= 0 && s.opt.park) {
                const auto now = s.snap.Workers().Site(off);
                LOG_WARNING(Lib_Pad, "jstars resim: last thread that refused: {} (now call site {:#x}, stack {:#x})",
                            Park::Describe(off), now.call_site, now.rsp);
            }
            LogStats(s, true);
            if (s.dirty) {
                s.dirty->Disarm();
            }
            s.phase = Phase::Off;
            pause_script();
            return;
        case Driver::Kind::Wait:
        case Driver::Kind::Handshaking: {
            waited = true;
            const auto now = std::chrono::steady_clock::now();
            if (now - s.last_wait_log > std::chrono::seconds(5)) {
                s.last_wait_log = now;
                LOG_INFO(Lib_Pad, "jstars resim: {}",
                         r.kind == Driver::Kind::Handshaking ? "waiting for the other player"
                                                             : "waiting for the other player's input");
            }
            {
                const Net::PerfSteps::Scope ps(Net::PerfSteps::kWait);
                Net::GameLink::WaitForRemote(); // wakes when the other PC's packet arrives
            }
            break;
        }
        }
    }
}

// Run-ahead's switches and whether it may run in this session (read once).
const RaState& RaDecision() {
    static const RaState* d = [] {
        auto* r = new RaState();
        r->opt = RunAhead::ParseOptions(std::getenv("JSTARS_RUNAHEAD"), std::getenv("JSTARS_RUNAHEAD_DETTIME"),
                                        std::getenv("JSTARS_RUNAHEAD_AUDIO"), std::getenv("JSTARS_RUNAHEAD_FILEREADS"),
                                        std::getenv("JSTARS_RUNAHEAD_BUDGET_MS"),
                                        std::getenv("JSTARS_RUNAHEAD_REDZONE"));
        if (r->opt.depth <= 0) {
            r->gate = RunAhead::Gate::NotSet; // the default (and Base): nothing else is read or logged
            return r;
        }
        const char* np = std::getenv("JSTARS_NETPLAY");
        const char* st = std::getenv("JSTARS_SYNCTEST");
        const bool netplay = np != nullptr && *np != '\0' && !(np[0] == '0' && np[1] == '\0');
        const bool synctest = st != nullptr && *st != '\0';
        r->gate = RunAhead::Decide(r->opt, Mode::Allows(Mode::Feature::RunAhead), netplay, synctest, true);
        LOG_INFO(Lib_Pad, "jstars run-ahead: JSTARS_RUNAHEAD={}: {}", r->opt.depth, RunAhead::GateText(r->gate));
        return r;
    }();
    return *d;
}

// Offline run-ahead: the pad read goes through the same boundary thunk and parking as resim netplay.
void RegisterRunAhead(Core::Loader::SymbolsResolver* sym, const PadReadFns& fns, State& s) {
    auto& ra = s.ra;
    const RaState& d = RaDecision();
    ra.opt = d.opt;
    ra.gate = d.gate;
    ra.on = true;
    ra.guard = RunAhead::BudgetGuard(ra.opt);
    s.list_ok = LoadList(s);
    s.timer_item = Rewind::FightItemIndex("timer");
    s.grng_item = Rewind::FightItemIndex("grng");
    if (s.timer_item < 0) {
        ra.opt.clock_still = 0;
    }
    if (ra.opt.det_time) {
        // The main thread reads time from the frame count (as under netplay), so a frame and its later real run see
        // the same times; the clock goes back with every load (parked hook).
        Net::DetTime::Configure(true, Net::DetTime::kDefaultPeriodUs, Net::DetTime::kDefaultBaseUs);
    }
    // Guest audio on the frame clock (audio_gate.h) whatever JSTARS_NETPLAY_DET_AUDIO says: speculative frames are
    // muted, a load puts the budget back.
    ra.paced_audio = RunAhead::ConfigureAudio(ra.opt);
    const int n = JStars::Resim::RegisterPadImports(sym, fns, &Hook, &s);
    LOG_INFO(Lib_Pad,
             "jstars run-ahead: pad read goes through the boundary thunk ({} imports); {} frame(s) ahead once the "
             "fight clock runs; fight-state list {}; frame clock {}; audio {}; sequential file reads in a chain {}; "
             "budget {:.0f} ms per displayed frame; parking {}, GPU-mapped memory {}, dirty-page hint {}; guest "
             "red-zone patching {}",
             n, ra.opt.depth, s.list_ok ? "loaded" : "NOT loaded (run-ahead never engages)",
             ra.opt.det_time ? "on" : "OFF (JSTARS_RUNAHEAD_DETTIME=0)",
             RunAhead::AudioCheckText(RunAhead::CheckAudio(ra.opt, ra.paced_audio && Net::AudioGate::On())),
             ra.opt.rewind_file_reads ? "rewound" : "keep the chain", ra.opt.budget_ms, s.opt.park ? "on" : "OFF",
             s.opt.gpu ? "rewound" : "NOT rewound", s.opt.dirty ? "on" : "off",
             Core::WindowsGuestRedZoneProtection::IsStaticPatchingEnabled()
                 ? "on"
                 : (RunAhead::WantRedZone(ra.opt, s.opt.dirty)
                        ? "OFF (not turned on before the eboot loaded)"
                        : "off (JSTARS_RUNAHEAD_REDZONE=1 turns it on; with page-protection faults a guest leaf "
                          "function's locals below rsp can be overwritten)"));
}

} // namespace

bool Enabled() {
    return (!JStars::Resim::Enabled() && Net::GameLink::Enabled() && Net::GameLink::ResimWindow() > 0) ||
           RunAheadEnabled();
}

bool RunAheadEnabled() {
    return RaDecision().gate == RunAhead::Gate::On;
}

bool DirtyHintRequested() {
    static const bool on = EnvOn("JSTARS_NETPLAY_RESIM_DIRTY");
    return on;
}

bool DirtyHintWantsRedZonePatching() {
    // JSTARS_RUNAHEAD_REDZONE=0 with run-ahead on: never (Configure then keeps the hint off).
    return DirtyHintRequested() && !(RunAheadEnabled() && RaDecision().opt.red_zone == 0);
}

bool RunAheadWantsRedZonePatching() {
    return RunAheadEnabled() && RunAhead::WantRedZone(RaDecision().opt, EnvOn("JSTARS_NETPLAY_RESIM_DIRTY"));
}

void RegisterPadRead(Core::Loader::SymbolsResolver* sym, const PadReadFns& fns) {
    auto& s = Get();
    s.opt = ParseOptions();
    SetPresentGateEnabled(s.opt.gate);
    s.snap.SetParkedHook(&ParkedHook, &s);
    StallWatch::Start(&StallState, &s);
    if (s.opt.park) {
        // Before any guest thread starts: every one registers itself for parking.
        s.snap.Workers().EnableGate(true);
        // Review of b3cc0ae, S3: no gate reopen at the restore check (it would let every thread
        // run in the timeline being dropped); the wake ledger alone decides for a held thread.
        s.snap.Workers().SetRestoreHeldRetry(false);
        // ... and B1: no save while a wake-up is in flight, and wait objects go back with memory.
        s.snap.SetWakesInFlight(&Park::WakesInFlight);
        s.snap.SetLoadedHook(&OnLoaded, &s);
        Park::Bind(&s.snap.Workers());
    }
    if (RunAheadEnabled()) {
        RegisterRunAhead(sym, fns, s);
        return;
    }
    const int n = JStars::Resim::RegisterPadImports(sym, fns, &Hook, &s);
    Net::GameLink::AttachResim();
    // Delay policy inputs until the first re-run frames are measured.
    s.cost_sent = s.opt.sim_ms;
    Net::GameLink::SetResimCost(s.opt.sim_ms, s.opt.budget_ms);
    LOG_INFO(Lib_Pad,
             "jstars resim: pad read goes through the boundary thunk ({} imports, window {}); parking {}, GPU-mapped "
             "memory {}, present gate {}",
             n, Net::GameLink::ResimWindow(), s.opt.park ? "on" : "OFF", s.opt.gpu ? "rewound" : "NOT rewound",
             s.opt.gate ? "on" : "OFF");
}

void RegisterPadRead(Core::Loader::SymbolsResolver* sym, void* pad_read_fn) {
    Link::RegisterPadRead(sym, PadReadFns{pad_read_fn, nullptr, nullptr});
}

} // namespace JStars::Resim::Link
