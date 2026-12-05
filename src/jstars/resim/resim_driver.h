// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// resim_driver.h -- runs the netplay session's requests (netcore) against the game-state snapshot engine, one frame
// boundary at a time. Pure logic (standard library + netcore + snapshot + the host loop): the same code runs inside the
// pad-read boundary hook of the emulator and in host tests with a fake game.
//
// The guest is always "at the pad read of some frame g" when the driver runs (the boundary). Requests mean:
//   Save(slot, F)   F == g: snapshot Save(F) with the boundary CPU context (no-op if F is already the newest save).
//   Checksum(F)     the state after F, i.e. at the boundary of F+1: runs at the next boundary. The hash comes from the
//                   snapshot engine (Save(F+1) keeps the region hashes incrementally, so a checksum is a save); the value
//                   is a hash of all region hashes (address independent), passed to SetChecksum with the region hashes
//                   (more than kMaxRegions regions are folded into the last one).
//   Load(slot, G)   snapshot Load(G) + RequestResume(frame, ctx): the thunk returns into G's pad read; g = G and the
//                   next requests run in the same call.
//   Advance(F, in)  F == g: this frame's pad reads return `in`; InResim() is true while F is a re-run. Returns to the
//                   guest; the remaining requests run at the following boundaries.
// When the queue is empty the driver asks its RequestSource for the next frame's requests (passing this PC's pad).
//
// Any refusal (a snapshot Status other than Ok, an out-of-order request, a missing saved frame) ends the match: the
// source is told why in plain words (Abort) and the driver returns Ended from then on.
//
// Except a refused save (a game thread still busy at the boundary: WorkerNotParked / WorkerRaced; nothing was
// copied, the game runs on unchanged): that frame gets no checkpoint and the match goes on. The netcore slot then
// stands for the newest frame that did save; a Load of the skipped frame loads that one and re-runs the frames up to
// the requested one with the inputs they last ran with (all of them before the first wrong prediction, so final on
// both PCs: the game ends up in the same state either way). WantsLockstep() asks the caller to turn prediction off
// while the frames since the last good save exceed the drain limit; only when saves keep failing for
// SetSaveFailLimit() first-run frames (2 s) does the match end. A save whose threads did not settle (one may sit at a
// passing wait, mid-job) is skipped the same way (WorkerNotSettled), a few in a row at most (SetUnsettledSkip), so no
// checkpoint records a thread at a wait it will have left when a rewind comes back.
//
// A Load refused because a thread waits elsewhere than when the frame was saved (WorkerSiteMismatch, memory untouched)
// tries an older checkpoint still in the ring whose recorded sites match the current ones, then re-runs up to the
// requested frame as above; only when none matches does the match end.
//
// Every (re)configuration of the snapshot session starts with BeginSession(): the previous session's checkpoints are
// forgotten (they are not in the new ring) and the driver takes an anchor save of the frame the guest is at, at the
// next boundary (repeated at later boundaries while it is refused). The caller keeps prediction off until
// HasAnchor(): every frame up to the anchor ran with confirmed inputs, so nothing can rewind past it, and a refused
// first netcore save then falls back to the anchor instead of ending the match (FrameNotSaved).
#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "jstars/netcore/types.h"
#include "jstars/snapshot/boundary.h"
#include "jstars/snapshot/snapshot.h"

namespace JStars::Net {
class HostLoop;
}

namespace JStars::Resim {

/// True while the guest runs a re-simulated frame (video-out flips, GPU submits and sound starts must be skipped).
/// Any thread may read it.
bool InResim();
/// True while the running frame must not reach the screen (PresentGate::Active: GPU submits walked for their
/// completion signals only, flips completed at once, vblank waits return at once). The driver sets it together with
/// InResim() (a re-run is neither heard nor shown); run-ahead (run_ahead.h) sets it on its own after each Run: its real
/// frames are heard but not shown, its newest speculative frame is shown but not heard.
bool PresentHeld();
void SetPresentHeld(bool on);
/// Whether re-run frames take the present gate (InResim() reports them; default true). False: re-run frames submit
/// GPU work and flips like first runs (a diagnostic switch, JSTARS_NETPLAY_RESIM_GATE=0).
void SetPresentGateEnabled(bool on);

/// Where the requests come from (the netplay session). Called on the boundary thread only.
class RequestSource {
public:
    enum class Kind : uint8_t {
        Handshaking, // not started yet: hold the frame, call again shortly
        Requests,    // `out` holds requests to run (may be only a correction, without a new frame)
        Wait,        // nothing to run yet (the other PC's input is too far behind): hold the frame, call again
        Ended,       // the match is over (EndText says why)
    };
    virtual ~RequestSource() = default;
    virtual Kind Next(const Netcore::Input8& local, std::vector<Netcore::Request>& out) = 0;
    virtual void SetChecksum(Netcore::Frame frame, uint64_t value, std::span<const uint64_t> regions) = 0;
    /// The driver could not run a request: end the match here and on the other PC.
    virtual void Abort(const std::string& reason) = 0;
    /// Plain-language reason after Ended.
    virtual std::string EndText() const = 0;
};

/// RequestSource over a Net::HostLoop whose config has max_prediction > 0. `lock` (optional) is held around every call
/// into the loop (the emulator's keep-alive thread polls the same loop).
class HostLoopSource final : public RequestSource {
public:
    explicit HostLoopSource(Net::HostLoop& loop, std::mutex* lock = nullptr) : loop_(loop), lock_(lock) {}
    Kind Next(const Netcore::Input8& local, std::vector<Netcore::Request>& out) override;
    void SetChecksum(Netcore::Frame frame, uint64_t value, std::span<const uint64_t> regions) override;
    void Abort(const std::string& reason) override;
    std::string EndText() const override;

private:
    Net::HostLoop& loop_;
    std::mutex* lock_;
};

struct DriverStats {
    uint64_t boundaries = 0;     // Boundary() calls that ran at least one request
    uint64_t frames = 0;         // Advance requests (first runs + re-runs)
    uint64_t resim_frames = 0;   // re-runs
    uint64_t rewinds = 0;        // Load + resume
    uint64_t saves = 0;          // snapshot saves (netcore Save requests + checksum saves)
    uint64_t netcore_saves = 0;  // Save requests
    uint64_t skipped_saves = 0;  // Save requests whose snapshot save was refused (no checkpoint for that frame)
    uint64_t replays = 0;        // Loads of a skipped frame served from an older checkpoint
    uint64_t replayed_frames = 0; // frames re-run for them before the requested frame (not netcore re-runs)
    uint64_t checksums = 0;
    uint64_t waits = 0;          // Boundary() returned Wait or Handshaking
    uint64_t anchors = 0;        // anchor saves taken (BeginSession)
    uint64_t anchor_refused = 0; // anchor saves refused (tried again at the next boundary)
    uint64_t unsettled_refused = 0; // of skipped_saves + anchor_refused: a thread not settled (WorkerNotSettled)
    uint64_t site_fallbacks = 0; // rewinds served from an older checkpoint after the target's thread sites differed
    uint64_t site_fallback_tries = 0; // older checkpoints tried for them (Load attempts after the first refusal)
    int max_rewind_depth = 0;    // frames between the guest frame and the Load target
};

class Driver {
public:
    enum class Kind : uint8_t { Run, Wait, Handshaking, Ended };

    struct Result {
        Kind kind = Kind::Wait;
        Netcore::Frame frame = Netcore::kNoFrame; // Run: the frame the guest runs now
        Netcore::InputFrame inputs{};             // Run: what every pad read of this frame returns (index = player)
        bool resim = false;                       // Run: a re-run (InResim() is true until the next boundary)
        bool rewound = false;                     // Run: this call resumed the guest at an earlier frame
    };

    /// `snapshot` must be configured (the fight-state regions, ring depth >= max_prediction + sparse gap + a few).
    Driver(Snapshot::Session& snapshot, RequestSource& source);

    /// At a boundary (main thread, in the thunk hook, after the real pad read). `frame->ctx` is the guest's state at
    /// this pad read. Run: return to the guest with result.inputs written into this call's pad buffer (on a rewind
    /// frame->resume is set: the thunk returns into the saved frame's pad read with this call's buffer, count and
    /// return value). Wait / Handshaking: hold the guest and call again with the same frame. Ended: EndText() says why.
    Result Boundary(Snapshot::BoundaryFrame* frame, const Netcore::Input8& local);

    /// Optional cross-PC checksum: when set, a Checksum request hashes what this returns (one value per item,
    /// e.g. the fight-state items) instead of saving and hashing every region; no snapshot is taken for it.
    /// Return false when the state cannot be hashed (the value is then 0).
    void SetStateHash(std::function<bool(std::vector<uint64_t>&)> fn) { state_hash_ = std::move(fn); }

    /// Refused saves end the match once they have kept failing for this many first-run frames (default 120: 2 s).
    void SetSaveFailLimit(uint64_t frames) { save_fail_limit_ = frames; }
    /// WantsLockstep() once a refused save left more than this many frames since the last good save (default: the
    /// largest prediction window).
    void SetDrainAfter(Netcore::Frame frames) { drain_after_ = frames; }
    /// Saves whose threads did not settle (Session::RefuseUnsettledNextSave) are skipped like a refused save, at most
    /// this many in a row (default 0 = never; the resim link uses 2): the next one is kept even if not settled, and none is refused that
    /// way while the last good checkpoint is more than half the drain limit old. So these refusals alone never ask for
    /// lockstep and never reach the save-failure limit.
    void SetUnsettledSkip(uint32_t saves) { unsettled_skip_ = saves; }
    /// Saves are being refused and a rewind would have to re-run more than the drain limit: turn prediction off
    /// (lockstep) until saves work again. Same rule on both PCs; each decides from its own saves.
    bool WantsLockstep() const {
        return fail_since_ != UINT64_MAX && last_good_ != Netcore::kNoFrame && guest_ - last_good_ > drain_after_;
    }
    bool SavesFailing() const { return fail_since_ != UINT64_MAX; }
    /// Back in lockstep with every frame confirmed (no rewind can need a checkpoint): forget the refused saves.
    void ResetSaveFailures() { fail_since_ = UINT64_MAX; }
    /// A new snapshot session (Session::Configure emptied the ring): forget the old session's checkpoints and take an
    /// anchor save at the next boundary. Call only with prediction off and every frame confirmed (header).
    void BeginSession();
    /// The current session has a checkpoint to fall back to: prediction may go on.
    bool HasAnchor() const { return last_good_ != Netcore::kNoFrame && !anchor_wanted_; }
    /// The frame of the anchor save (kNoFrame before it).
    Netcore::Frame AnchorFrame() const { return anchor_frame_; }

    /// Ends the match from outside (e.g. the hook found the FP control word changed). Idempotent.
    void Fail(const std::string& reason);

    bool Ended() const { return ended_; }
    const std::string& EndText() const { return end_text_; }
    const DriverStats& Stats() const { return stats_; }
    /// The frame the guest is at now (start-of-frame state), kNoFrame before the first request.
    Netcore::Frame GuestFrame() const { return guest_; }
    /// The inputs of the frame the guest runs now.
    const Netcore::InputFrame& CurrentInputs() const { return current_; }
    bool CurrentResim() const { return current_resim_; }
    /// No rewind is under way: nothing queued but this frame's own checksum or save (a queued Load or
    /// re-run Advance means a correction is still being replayed).
    bool Idle() const {
        for (const auto& q : queue_) {
            if (q.kind == Netcore::RequestKind::Load || (q.kind == Netcore::RequestKind::Advance && q.resim)) {
                return false;
            }
        }
        return true;
    }

    /// Plain words for a snapshot refusal ("a game thread was still running ...").
    static std::string RefusalText(Snapshot::Status s);
    /// Folds `n` region hashes into at most Netcore::kMaxRegions (the last slot absorbs the rest). Returns the count.
    static int FoldRegions(const uint64_t* in, uint32_t n, std::array<uint64_t, Netcore::kMaxRegions>& out);

private:
    bool Arrive(Snapshot::BoundaryFrame* f);        // runs the queued requests up to the next Advance
    bool RunOne(Snapshot::BoundaryFrame* f, const Netcore::Request& q, bool* advanced);
    // strict: refuse the save if its threads did not settle (Session::RefuseUnsettledNextSave).
    Snapshot::Status DoSave(Snapshot::BoundaryFrame* f, Netcore::Frame frame, uint64_t* checksum,
                            std::array<uint64_t, Netcore::kMaxRegions>* regions, int* nreg, bool strict = false);
    static bool SoftSaveRefusal(Snapshot::Status s) {
        return s == Snapshot::Status::WorkerNotParked || s == Snapshot::Status::WorkerRaced ||
               s == Snapshot::Status::WorkerNotSettled;
    }
    // Whether the next Save request / anchor save may be refused for threads not settled (SetUnsettledSkip).
    bool StrictSave() const;
    bool StrictAnchor() const { return unsettled_run_ < unsettled_skip_; }
    // Load of `from` refused with the thread sites of another frame: the newest older checkpoint (down to the oldest
    // kept) whose sites match now, loaded instead; *between gets the frames to re-run up to `target`.
    Snapshot::Status SiteFallback(Snapshot::BoundaryFrame* f, Netcore::Frame target, Netcore::Frame* from,
                                  std::vector<std::pair<Netcore::Frame, Netcore::InputFrame>>* between,
                                  const Snapshot::BoundaryContext** ctx);
    bool Between(Netcore::Frame from, Netcore::Frame target,
                 std::vector<std::pair<Netcore::Frame, Netcore::InputFrame>>* out) const;
    void Discard();
    Result Stop(const std::string& reason);
    Result Advanced();
    uint64_t SavedRsp(Netcore::Frame frame) const;

    Snapshot::Session& snap_;
    RequestSource& src_;
    std::deque<Netcore::Request> queue_;
    std::vector<Netcore::Request> scratch_;
    bool arrived_ = true;          // false: the guest ran a frame since the last Advance (next call is a new boundary)
    bool rewound_ = false;
    bool ended_ = false;
    std::string end_text_;
    Netcore::Frame guest_ = Netcore::kNoFrame;
    Netcore::InputFrame current_{};
    bool current_resim_ = false;
    std::array<Netcore::Frame, Netcore::kMaxPredictionLimit + 3> slots_{}; // netcore slot -> saved frame
    std::array<Netcore::Frame, Netcore::kMaxPredictionLimit + 3> ckpt_{};  // netcore slot -> frame to load for it
    Netcore::Frame last_good_ = Netcore::kNoFrame;     // newest frame with a checkpoint
    uint64_t fail_since_ = UINT64_MAX;                 // first-run frame count at the first refused save in a row
    uint64_t first_runs_ = 0;
    uint64_t save_fail_limit_ = 120;
    Netcore::Frame drain_after_ = Netcore::kMaxPredictionLimit;
    uint32_t unsettled_skip_ = 0;
    uint32_t unsettled_run_ = 0;                       // saves refused in a row for threads not settled
    std::deque<std::pair<Netcore::Frame, Netcore::InputFrame>> ran_; // inputs each frame last ran with
    std::deque<std::pair<Netcore::Frame, uint64_t>> saved_rsp_;              // boundary rsp of every saved frame
    uint32_t region_count_ = 0;
    bool anchor_wanted_ = false;                       // BeginSession: the anchor save is still to take
    Netcore::Frame anchor_tried_ = Netcore::kNoFrame;  // the boundary it was last tried at (once per boundary)
    Netcore::Frame anchor_frame_ = Netcore::kNoFrame;
    DriverStats stats_;
    std::function<bool(std::vector<uint64_t>&)> state_hash_;
    std::vector<uint64_t> hash_scratch_;
};

} // namespace JStars::Resim
