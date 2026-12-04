// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// run_ahead.h -- run-ahead for offline play (JSTARS_RUNAHEAD=N, Enhanced only): hides the game's own reaction lag by
// showing a frame computed N frames ahead with the current input. Design: research/RUNAHEAD_DESIGN.md.
//
// Per displayed frame (N = 1), at the pad read that starts real frame r:
//     Load(r)          back to the real timeline (memory, GPU-mapped pages, parked stacks, frame clock, audio budget)
//     run r            real frame: side effects happen (sound, rumble, trophies), the picture is NOT presented
//     Save(r + 1)      at the next pad read
//     run r + 1        speculative frame with the same input: presented, side effects held / muted
//     ... next pad read: Load(r + 1), run r + 1 for real with the new input, and so on.
// So the screen is always N frames ahead of the real timeline, and every frame number is presented exactly once (on
// its first run, which also does its GPU work). This file is the pure part (standard library + netcore + the resim
// driver): options, the frame schedule (a RequestSource for Resim::Driver, which already runs saves, loads and
// resumes), the input latch, the boundary rule, the budget guard and the held side effects. The emulator glue is the
// run-ahead section of resim_link.cpp. Host tests: resim/tests/run_ahead_test.cpp.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <span>
#include <string>
#include <vector>

#include "jstars/netcore/types.h"
#include "jstars/resim/resim_driver.h"
#include "jstars/resim/run_ahead_effects.h"

namespace JStars::Resim::RunAhead {

inline constexpr int kMaxDepth = 3; // the game reacts 1 frame after the read; more only shows animation further on

// ------------------------------------------------------------------------------------------------------------ options

struct Options {
    int depth = 0;               // JSTARS_RUNAHEAD=<frames> (0 = off, the default; clamped to kMaxDepth)
    bool det_time = true;        // JSTARS_RUNAHEAD_DETTIME=0: the main thread keeps the real clock (more popping)
    bool free_audio = false;     // JSTARS_RUNAHEAD_AUDIO=free: guest audio stays on the real-time timer instead of the
                                 // frame clock (diagnostic only: every load rewinds it, so sound repeats and slows)
    bool rewind_file_reads = false; // JSTARS_RUNAHEAD_FILEREADS=rewind: load back across sequential file reads
    double budget_ms = 41.0;     // JSTARS_RUNAHEAD_BUDGET_MS: a displayed frame that takes longer is over budget
    int budget_window = 120;     // ... over budget in `budget_over` of the last `budget_window` displayed frames,
    int budget_over = 30;        //     or `budget_streak` in a row: run-ahead off for the session
    int budget_streak = 8;
    int budget_warmup = 30;      // displayed frames after each engage that are not judged (shader compiles)
    int retry_frames = 30;       // how often the fight state is tried before the fight
    uint64_t clock_still = 60;   // fight clock unchanged this many real frames: the fight is over (0 = never)
    int log_every = 900;         // displayed frames between cost lines
    int red_zone = -1;           // JSTARS_RUNAHEAD_REDZONE: 1 on, 0 off, unset = on with the dirty-page hint (WantRedZone)
};

/// Pure parse (nullptr = unset).
Options ParseOptions(const char* runahead, const char* det_time, const char* audio, const char* file_reads,
                     const char* budget_ms, const char* red_zone = nullptr);

/// Why run-ahead turns on the emulator's Windows guest red-zone patching (decided before the eboot loads).
/// The snapshot's dirty-page hint and the GPU-mapped copy-on-write journal write-protect guest pages; the first write
/// to one faults on whatever guest thread made it. Windows builds the exception frame right below that thread's rsp
/// and ignores the System V red zone (128 bytes below rsp that leaf functions use without moving rsp), so a fault in
/// such a function overwrites its locals. Run 20261204-111212: CRI Server Manager, eboot .text+0x526336 (HCA
/// decoder's 128-point IMDCT, a leaf that keeps its buffer pointers at -0x8..-0x30(%rsp)), read through a pointer
/// reloaded from -0x20(%rsp) after a fault on the store at +0x52634d: access violation. Stock shadPS4 only faults on
/// GPU-tracked pages; run-ahead saves and loads every frame, so every thread writes protected pages every frame.
const char* RedZoneWhy();
/// Whether run-ahead turns red-zone patching on: JSTARS_RUNAHEAD_REDZONE=1 / =0 decide; unset, only when the dirty-page
/// hint is on (JSTARS_NETPLAY_RESIM_DIRTY=1, off by default since jstars 4bf9132), which protects every CPU page. The
/// GPU-mapped journal still faults on CPU writes to GPU-mapped pages; =1 covers that too.
bool WantRedZone(const Options& o, bool dirty_hint);

/// Why run-ahead is on or stays off for this session (decided once at startup).
enum class Gate : uint8_t { On, NotSet, BaseMode, Netplay, Synctest, NoFightState };
Gate Decide(const Options& o, bool enhanced, bool netplay, bool synctest, bool fight_state);
const char* GateText(Gate g);

// ------------------------------------------------------------------------------------------- guest audio and threads

/// Run-ahead needs guest audio on the frame clock (audio_gate.h) whatever the netplay switch says
/// (JSTARS_NETPLAY_DET_AUDIO is off by default and offline it is never read): speculative frames are muted and a load
/// rewinds the budget. ConfigureAudio turns the process-wide gate on unless JSTARS_RUNAHEAD_AUDIO=free; it returns
/// whether audio is frame-paced.
bool ConfigureAudio(const Options& o);

/// What the link checks before it engages (and at every engage attempt).
enum class AudioCheck : uint8_t {
    Paced,   // gate on: speculative sound muted, loads rewind it
    Free,    // JSTARS_RUNAHEAD_AUDIO=free (diagnostic): sound repeats, engagement allowed
    GateOff, // the gate is off although run-ahead wants it (someone turned it off): do not engage
};
AudioCheck CheckAudio(const Options& o, bool gate_on);
const char* AudioCheckText(AudioCheck a);

/// Guest threads that must be parked (registered with the quiescence) before a save or load: CRI's server and audio
/// output threads run guest code that reads and writes memory a load rewinds. Returns the required names missing from
/// `registered` ("" = all there). A thread name that is not running at all is missing too: engagement waits.
inline constexpr std::array<const char*, 2> kMustPark = {"CRI Server Manager", "CRI Audio Output"};
std::string MissingParked(std::span<const std::string> registered);

// ------------------------------------------------------------------------------------------------------- frame phase

enum class FramePhase : uint8_t {
    Live,        // first run of a frame on the real timeline: presented, side effects (normal play)
    Hidden,      // real frame that was already shown as a speculative frame: side effects, picture held
    Speculative, // ahead of the real timeline and already shown: no picture, side effects held
    Shown,       // ahead of the real timeline, first run of this frame number: presented, side effects held
};
const char* PhaseName(FramePhase p);

struct PhaseFlags {
    bool present;     // the present gate is open (GPU work, flip, vblank wait)
    bool effects;     // sound, rumble, trophies happen (InResim() false)
    bool speculative; // Speculative() true
};
constexpr PhaseFlags Flags(FramePhase p) {
    switch (p) {
    case FramePhase::Live:
        return {true, true, false};
    case FramePhase::Hidden:
        return {false, true, false};
    case FramePhase::Speculative:
        return {false, false, true};
    case FramePhase::Shown:
        return {true, false, true};
    }
    return {true, true, false};
}

/// Sets the process-wide flag Speculative() reports (the link, per frame).
void SetSpeculative(bool on);

// ----------------------------------------------------------------------------------------------------- the schedule

struct SchedulerStats {
    uint64_t frames = 0;       // Advance requests
    uint64_t real_frames = 0;  // Live + Hidden
    uint64_t live_frames = 0;
    uint64_t spec_frames = 0;  // Speculative + Shown
    uint64_t shown_frames = 0;
    uint64_t saves = 0;
    uint64_t loads = 0;
    uint64_t commits = 0;      // chains kept instead of loaded back
    uint64_t stops = 0;
};

/// The request stream of run-ahead for Resim::Driver: one Advance per Next() call, preceded by the Save that starts a
/// speculative chain or the Load that ends it. Frame numbers are the caller's (any monotone count of boundaries).
/// Slot 0 always holds the saved real frame. Never waits.
class Scheduler final : public RequestSource {
public:
    explicit Scheduler(int depth);

    /// Engaged at a boundary where the guest is at `first`, a frame that never ran. The next Next() runs it Live.
    void Start(Netcore::Frame first);

    enum class StopKind : uint8_t {
        CatchUp, // back to the saved real frame, re-run the shown frames hidden (side effects once), then Live
        Commit,  // keep the speculative state as real (held effects run, muted sound stays lost), then Live
    };
    /// Leave run-ahead: the current chain ends at the next boundary. Done() once the guest is back on the live timeline.
    void RequestStop(StopKind how);
    /// True when the next Next() call ends a speculative chain (it emits the Load unless CommitChain() is called first).
    bool AtChainEnd() const;
    /// Keep the chain that ends at the next Next() call instead of loading back (host state changed in it). Run-ahead
    /// goes on with a fresh chain afterwards.
    void CommitChain();

    Kind Next(const Netcore::Input8& local, std::vector<Netcore::Request>& out) override;
    void SetChecksum(Netcore::Frame, uint64_t, std::span<const uint64_t>) override {}
    void Abort(const std::string& reason) override;
    std::string EndText() const override { return end_text_; }

    bool Started() const { return started_; }
    bool Done() const { return done_; }
    bool Stopping() const { return stop_ != Stop::None; }
    /// What the Next() call just made: the phase of its Advance, whether a Save / Load / commit came first.
    FramePhase LastPhase() const { return last_phase_; }
    Netcore::Frame LastFrame() const { return last_frame_; }
    bool LastSaved() const { return last_saved_; }
    bool LastLoaded() const { return last_loaded_; }
    bool LastCommitted() const { return last_committed_; }
    /// Highest frame number that ran (any phase).
    Netcore::Frame NewestRun() const { return fmax_; }
    /// The saved real frame (start of the next real frame after the chain), kNoFrame outside a chain.
    Netcore::Frame Base() const { return in_chain_ ? base_ : Netcore::kNoFrame; }
    int Depth() const { return depth_; }
    const SchedulerStats& Stats() const { return stats_; }

private:
    enum class Stop : uint8_t { None, CatchUp, Commit };
    void Emit(std::vector<Netcore::Request>& out, Netcore::Frame f, FramePhase p);
    void Real(std::vector<Netcore::Request>& out, Netcore::Frame f);

    int depth_;
    bool started_ = false;
    bool done_ = false;
    bool in_chain_ = false;     // the guest runs / ran speculative frames since the save of base_
    bool after_real_ = false;   // the guest is right after a real frame (a save point)
    int k_ = 0;                 // speculative frames run in this chain
    bool commit_next_ = false;
    Stop stop_ = Stop::None;
    Netcore::Frame g_ = Netcore::kNoFrame;    // the frame the guest is at (start of)
    Netcore::Frame fmax_ = Netcore::kNoFrame; // newest frame that ran
    Netcore::Frame base_ = Netcore::kNoFrame; // saved real frame
    FramePhase last_phase_ = FramePhase::Live;
    Netcore::Frame last_frame_ = Netcore::kNoFrame;
    bool last_saved_ = false, last_loaded_ = false, last_committed_ = false;
    std::string end_text_;
    SchedulerStats stats_;
};

// --------------------------------------------------------------------------------------------- boundary and inputs

/// Which pad read starts a frame offline: the first thread that reads the pad is the main thread, the first handle it
/// reads is the lead handle, and every main-thread read of the lead handle is a boundary (one per game iteration; in a
/// local 2P match the second pad's read is a read inside the frame). Same rule as the netplay boundary ("every
/// main-thread read"), without counting the second pad as its own frame.
class BoundaryRule {
public:
    bool OnRead(uint64_t thread, int32_t handle);
    int32_t LeadHandle() const { return lead_; }

private:
    uint64_t main_ = 0;
    bool have_main_ = false;
    int32_t lead_ = 0;
};

/// The input of the newest real frame, per pad handle. Speculative frames read it again ("the current input held"),
/// so a frame and its later real run see the same pad unless the player changed it. Only the input part of a sample
/// is kept (`input_bytes`, everything before the connection flag and timestamp); the live timestamp stays.
class InputLatch {
public:
    static constexpr int kHandles = 8;
    /// Records the newest of `count` samples (`stride` bytes apart) as `handle`'s input.
    void Record(int32_t handle, const uint8_t* samples, int count, size_t stride, size_t input_bytes);
    /// Writes the recorded input into each of `count` samples. False when nothing is recorded for `handle`.
    bool Apply(int32_t handle, uint8_t* samples, int count, size_t stride) const;
    bool Has(int32_t handle) const;
    void Clear();

private:
    struct Slot {
        int32_t handle = 0;
        bool used = false;
        std::vector<uint8_t> bytes;
    };
    Slot* Find(int32_t handle, bool make);
    const Slot* Find(int32_t handle) const;
    std::array<Slot, kHandles> slots_{};
};

// ------------------------------------------------------------------------------------------------------ the budget

/// Judges each displayed frame's wall time (from one real-frame start to the next, so load + real frame + save +
/// speculative frames + the vblank wait). Over budget too often: run-ahead goes off for the session.
class BudgetGuard {
public:
    explicit BudgetGuard(const Options& o = {});
    /// After an engage: the next `budget_warmup` frames are not judged.
    void Restart();
    /// Returns true when this frame tripped the guard (once; Tripped() stays true).
    bool Add(double frame_ms);
    bool Tripped() const { return tripped_; }
    const std::string& Why() const { return why_; }
    uint64_t Judged() const { return judged_; }
    uint64_t Over() const { return over_total_; }

private:
    double budget_ms_;
    int window_, over_max_, streak_max_, warmup_;
    std::deque<bool> recent_;
    int over_in_window_ = 0;
    int streak_ = 0;
    int skip_ = 0;
    uint64_t judged_ = 0, over_total_ = 0;
    bool tripped_ = false;
    std::string why_;
};

// ------------------------------------------------------------------------------------------- chain host effects

/// Opens the chain window (NoteHostEffect counts from now on) and forgets the previous counts.
void OpenChain();
/// Closes the window; returns the host effects seen while it was open (bit i = HostEffect i).
uint32_t CloseChain();
bool ChainOpen();
/// Counts per HostEffect over the session.
uint64_t HostEffectCount(HostEffect e);
const char* HostEffectName(HostEffect e);

/// Held side effects (HoldEffect): run them (commit) or drop them (load). Return how many.
size_t RunHeld();
size_t DropHeld();
size_t HeldCount();

} // namespace JStars::Resim::RunAhead
