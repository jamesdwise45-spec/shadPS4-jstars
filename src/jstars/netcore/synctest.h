// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// synctest.h -- single-instance determinism check. Every frame is saved, simulated and checksummed (first pass); every
// `check_every` frames the session loads the state `depth` frames back (fixed, or random 1..check_distance) and re-runs
// those frames, re-saving them on the way, and compares every re-run checksum with the first pass. Optional reference
// mode compares every checksum (first pass and re-runs) with an uninterrupted run's checksum log as well.
// Input source: the host passes every player's input for each frame (pad scripts, a replay, or a generator).
#pragma once

#include <deque>
#include <span>
#include <vector>

#include "rng.h"
#include "types.h"

namespace JStars::Netcore {

struct SyncTestConfig {
    int num_players = 2;
    int check_distance = 7; // maximum re-run depth
    int check_every = 1;    // re-run every K frames
    bool random_depth = true;
    uint64_t seed = 1;
    // Reference mode: checksum log of an uninterrupted run, indexed by frame (empty = off).
    std::span<const uint64_t> reference{};
};

struct SyncTestStats {
    uint64_t frames = 0, resim_frames = 0, saves = 0, loads = 0, compares = 0, reference_compares = 0, mismatches = 0;
};

class SyncTestSession {
public:
    explicit SyncTestSession(const SyncTestConfig& cfg);
    void AddInput(int player, const Input8& in);
    void AdvanceFrame(std::vector<Request>& out);
    // Must be called once per Checksum request, in request order.
    void SetChecksum(Frame f, uint64_t value, std::span<const uint64_t> regions = {});
    bool PopEvent(Event& e);
    Frame CurrentFrame() const { return cur_; }
    Frame FirstMismatch() const { return first_mismatch_; }
    const SyncTestStats& Stats() const { return stats_; }
    int SlotCount() const { return cfg_.check_distance + 2; }

private:
    struct Rec {
        Frame frame = kNoFrame;
        InputFrame in{};
        bool have = false;
        uint64_t cs = 0;
        uint8_t nreg = 0;
        std::array<uint64_t, kMaxRegions> reg{};
    };
    struct Pending {
        Frame frame;
        bool resim;
    };
    void Emit(std::vector<Request>& out, Frame f, bool resim, bool save);
    void Report(Frame f, uint64_t want, uint64_t got, int region, const Rec* first, std::span<const uint64_t> regions,
                bool reference);

    SyncTestConfig cfg_;
    Rng rng_;
    Frame cur_ = 0;
    InputFrame staged_{};
    std::vector<Rec> recs_;
    std::deque<Pending> pending_;
    std::deque<Event> events_;
    Frame first_mismatch_ = kNoFrame;
    SyncTestStats stats_;
};

} // namespace JStars::Netcore
