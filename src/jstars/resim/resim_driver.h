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
    uint64_t checksums = 0;
    uint64_t waits = 0;          // Boundary() returned Wait or Handshaking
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
    bool DoSave(Snapshot::BoundaryFrame* f, Netcore::Frame frame, uint64_t* checksum,
                std::array<uint64_t, Netcore::kMaxRegions>* regions, int* nreg);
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
    std::deque<std::pair<Netcore::Frame, uint64_t>> saved_rsp_;              // boundary rsp of every saved frame
    uint32_t region_count_ = 0;
    DriverStats stats_;
    std::function<bool(std::vector<uint64_t>&)> state_hash_;
    std::vector<uint64_t> hash_scratch_;
};

} // namespace JStars::Resim
