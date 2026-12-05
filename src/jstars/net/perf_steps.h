// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// perf_steps.h -- per-boundary cost of each netplay step (diagnostic, off by default).
//
// JSTARS_NETPLAY_PERF_STEPS=1: every netplay step at a frame boundary (the main thread's pad read) is timed and one
// table per 900 first-run frames goes to the log ("jstars perf steps: ..."): for each step the time per frame
// (microseconds, the step's total over the block divided by the frames), the calls and the longest call. Times are
// inclusive (a step's time contains the steps it calls). "outside" is the main thread's time between boundaries (the
// game's own frame: guest code, flips, vblank waits); "boundary" is the whole netplay part of a frame, waits included.
//
// Off: every scope is one predictable branch on a cached bool. Only the boundary thread records (no locks).
#pragma once

#include <array>
#include <chrono>
#include <cstdlib>
#include <string>

#include <fmt/format.h>

#include "common/types.h"

namespace JStars::Net::PerfSteps {

enum Step : int {
    kBoundary,     // resim Hook after the real pad read: the whole netplay boundary, waits included
    kOutside,      // main thread between boundaries (the game's frame)
    kPadRead,      // the real pad read with GameLink::OnPadRead (pause gate, native glue boundary, trace)
    kPauseGate,    // no-pause gate sample (guest reads)
    kNativeBound,  // NativeGlue::OnBoundary (scene, slots, takeover, ownership line)
    kPhase,        // resim PhaseStep (agreement feed, arm checks)
    kPrep,         // resim Prewake / FP check / settle request (armed only)
    kDriver,       // Driver::Boundary (requests: save, advance, checksum, load; the session tick)
    kNext,         // LinkSource::Next (session tick + pacing + status + records)
    kTick,         // HostLoop::TickRequests + ApplyPace under the loop lock (packet I/O, session)
    kStatus,       // LinkStatus + RecordFrames
    kChecksum,     // checksum request: the state-hash callback, folding, SetChecksum
    kFightHash,    // Rewind::FightHashes (fight-state item reads and hashes)
    kCamItem,      // the battle camera item inside FightHashes (find + mask)
    kClock,        // ClockUpdate (fight clock record, owner, scene key)
    kSave,         // Driver::DoSave (snapshot save)
    kLoad,         // load request (snapshot load + re-run setup)
    kOnRun,        // GameLink::OnResimRun (det time, latency log, load gate, after-boundary)
    kDetTime,      // DetTime::OnBoundary
    kLatency,      // LogLatency
    kLoadGate,     // load-sync barrier (LoadGate)
    kAfter,        // AfterBoundary (media gate, divergence finder)
    kFrameInputs,  // GameLink::SetFrameInputs (native frame, voice agreement, confirmed aux lookup)
    kVoice,        // Voice::OnFrame / OnFrameUnknown
    kApplyRead,    // ApplyRead (NativeGlue::PadRead + Apply)
    kAudio,        // OnResimAudio (host effects flush, audio step)
    kTrace,        // TraceRun (session replay / event log)
    kOwn,          // RecordOwn / ScoreOwn / LogPositions / LogStats
    kWait,         // WaitForRemote (sleep or event wait for the other PC)
    kVQuery,       // VirtualQuery calls of the netplay guest readers (readable_cache.h and the uncached paths)
    kModuleBase,   // module base lookups by name (linker scan)
    kCount
};

inline constexpr std::array<const char*, kCount> kNames = {
    "boundary", "outside", "pad_read", "pause_gate", "native_bound", "phase", "prep", "driver", "next", "tick",
    "status", "checksum", "fight_hash", "cam_item", "clock", "save", "load", "on_run", "det_time", "latency",
    "load_gate", "after", "frame_inputs", "voice", "apply_read", "audio", "trace", "own", "wait", "vquery", "module_base"};

inline bool On() {
    static const bool on = [] {
        const char* v = std::getenv("JSTARS_NETPLAY_PERF_STEPS");
        return v != nullptr && *v != '\0' && *v != '0';
    }();
    return on;
}

inline s64 NowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

struct Acc {
    s64 total_ns = 0;
    s64 max_ns = 0;
    u64 calls = 0;
};

struct Table {
    std::array<Acc, kCount> acc{};
    u64 frames = 0;
    u64 first_frame = 0;
    s64 block_t0 = 0;
    s64 boundary_exit = 0; // main thread left the last boundary (for "outside")
};

inline Table& Global() {
    static Table t;
    return t;
}

inline void Add(Step s, s64 ns) {
    Acc& a = Global().acc[size_t(s)];
    a.total_ns += ns;
    a.calls += 1;
    if (ns > a.max_ns) {
        a.max_ns = ns;
    }
}

class Scope {
public:
    explicit Scope(Step s) : step_(s), t0_(On() ? NowNs() : 0) {}
    ~Scope() {
        if (t0_ != 0) {
            Add(step_, NowNs() - t0_);
        }
    }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

private:
    Step step_;
    s64 t0_;
};

/// Boundary entry on the main thread: closes the "outside" span since the last boundary exit.
inline void BoundaryEnter(s64 now) {
    Table& t = Global();
    if (t.boundary_exit != 0) {
        Add(kOutside, now - t.boundary_exit);
    }
}

inline void BoundaryExit(s64 now) {
    Global().boundary_exit = now;
}

/// One first-run frame done. Returns the table text once per `block` frames (empty otherwise) and starts a new block.
inline std::string FrameDone(u64 frame, const char* phase, u64 block = 900) {
    Table& t = Global();
    const s64 now = NowNs();
    if (t.frames == 0) {
        t.first_frame = frame;
        if (t.block_t0 == 0) {
            t.block_t0 = now;
        }
    }
    if (++t.frames < block) {
        return {};
    }
    const double wall_ms = double(now - t.block_t0) / 1e6;
    const double fps = wall_ms > 0 ? double(t.frames) * 1000.0 / wall_ms : 0.0;
    std::string out = fmt::format("[{}] frames {}-{}: {:.0f} ms, {:.1f} new frames/s, {:.0f} us per frame;", phase,
                                  t.first_frame, frame, wall_ms, fps, wall_ms * 1000.0 / double(t.frames));
    for (int i = 0; i < kCount; ++i) {
        const Acc& a = t.acc[size_t(i)];
        if (a.calls == 0) {
            continue;
        }
        out += fmt::format(" {} {:.0f}/f ({} calls, max {:.1f} ms);", kNames[size_t(i)],
                           double(a.total_ns) / 1e3 / double(t.frames), a.calls, double(a.max_ns) / 1e6);
    }
    const s64 keep_exit = t.boundary_exit;
    t = Table{};
    t.boundary_exit = keep_exit;
    t.block_t0 = now;
    return out;
}

} // namespace JStars::Net::PerfSteps
