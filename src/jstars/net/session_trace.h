// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// session_trace.h -- what one session leaves for analysis: the replay (replay_file.h) and the event log
// (event_log.h), fed by the netplay glue (game_link.cpp, resim_link.cpp) and by the offline recorder (pad.cpp).
// Standard library only (host-tested in tests/session_trace_test.cpp); the glue hands in plain numbers.
//
// Switches (read by the glue):
//   JSTARS_REPLAY_RECORD=1        record (netplay sessions; offline play too when no JSTARS_NETPLAY is set).
//                                 The tester profile sets it (netplay_profile.h); plain netplay and offline: off.
//                                 =0 turns it off under the tester profile too.
//   JSTARS_REPLAY_DIR=<dir>       the session folder (default <user>/jstars/sessions/<session_id>-<side>)
//   JSTARS_REPLAY_CHECK_EVERY=N   frames between recorded checksums (default 60; 1 = every frame)
//   JSTARS_REPLAY_FLUSH_FRAMES=N  frames per block (default 60)
//   JSTARS_EVENTS_MAX_KB=N        event log rotation size (default 2048; two files at most)
//
// Frame numbers are session frames (netplay: the session's frame; offline: frame clock - 1), one per frame boundary
// (every main-thread pad read; 2 per game frame in a 2P match).
#pragma once

#include <array>
#include <cstdint>
#include <mutex>
#include <span>
#include <string>

#include "jstars/net/event_log.h"
#include "jstars/net/replay_file.h"
#include "jstars/netcore/types.h"

namespace JStars::Net::Trace {

struct Config {
    std::string dir;
    Replay::Header header;
    Replay::WriterOptions writer{};
    Events::Options events{};
    bool replay = true;          // write replay.jrp
    bool log = true;             // write events.jsonl
    int check_every = 60;        // checksums kept: frames with frame % check_every == 0
    double hitch_ms = 100.0;
};

/// Once a second (net line); totals since the session started, the trace takes the differences.
struct NetSample {
    double rtt_ms = 0;
    int delay = 0;
    double rate = 1.0;               // time-sync rate multiplier (slew)
    uint64_t sent = 0, received = 0; // datagrams
    uint64_t bytes_sent = 0, bytes_received = 0;
    uint64_t held_frames = 0;        // boundaries that had to wait for the other PC
    uint64_t held_us = 0;
    uint64_t resims = 0, resim_frames = 0, mispredicted = 0, predicted = 0;
    uint64_t resends = 0;            // start-state sync seed resends (delay-based); netcore repeats inputs in every packet
    int32_t confirmed = -1, current = 0;
    bool interrupted = false;
    int prediction_limit = 0;
};

struct VoiceSample {
    uint64_t ends_seen = 0, ends_released = 0, timeouts = 0, cancelled = 0;
};

struct AudioSample {
    uint64_t free_episodes = 0, timeouts = 0, rewinds = 0;
    int64_t free_last_gap_us = 0;
};

class Session {
public:
    /// Opens the files (folder created). False when neither can be opened; *err says why.
    bool Open(const Config& c, int64_t now_us, std::string* err = nullptr);
    bool On() const;
    const std::string& Dir() const { return cfg_.dir; }
    int LocalPlayer() const { return cfg_.header.local_player; }

    /// Every run of frame `f` as handed to the game (first runs and re-runs). `local` = this PC's pad as read at that
    /// boundary (first runs only), `reader` = the pad read at the boundary, `predicting` = the first run was in the
    /// resim phase (no load gate; the replay skips the gate on the same frames).
    void Ran(Netcore::Frame f, const Netcore::InputFrame& in, bool rerun, const Replay::LocalRaw* local, int reader,
             bool predicting = false);
    /// A frame whose inputs are final (in order). Writes the replay frame with the local extras and the miss mark.
    void Confirmed(Netcore::Frame f, const Netcore::InputFrame& in);
    /// Every checksum the game computed for `f` (first runs and re-runs, before it is final): its part hashes are
    /// attached to the final checksum of f when the values agree (the session keeps only the value).
    void Parts(Netcore::Frame f, uint64_t value, std::span<const uint64_t> parts);
    /// A checksum of the state right after `f` (kept when f % check_every == 0). Empty `parts`: those given to
    /// Parts() for the same frame and value, if any.
    void Checksum(Netcore::Frame f, Replay::CheckKind kind, uint64_t value, std::span<const uint64_t> parts);
    /// A rewind: the game was at `from` (newest frame run) and runs `to` again. Call before the Ran() of the re-run;
    /// the cause (which player's input, which fields, which frame) is taken from the re-run's inputs.
    void Rewind(int64_t now_us, Netcore::Frame from, Netcore::Frame to, const Netcore::InputFrame& corrected);
    /// Start-state sync payload (delay-based).
    void Seed(Netcore::Frame f, uint8_t item, std::span<const uint8_t> bytes, bool sent);

    /// A plain event line (and, when `replay_kind` >= 0, the same text as a replay event record).
    void Event(int64_t now_us, Netcore::Frame f, const char* ev, const Events::Json& j, bool flush = false,
               int replay_kind = -1, const std::string& replay_text = std::string());
    /// At each boundary: hitch detection (main-thread ms between boundaries minus `held_us` waited inside them).
    void Boundary(int64_t now_us, Netcore::Frame f, int64_t held_us);
    /// Once a second at most: the net line.
    void Net(int64_t now_us, Netcore::Frame f, const NetSample& s);
    void Voice(int64_t now_us, Netcore::Frame f, const VoiceSample& v, uint8_t aux0, uint8_t aux1);
    void Audio(int64_t now_us, Netcore::Frame f, const AudioSample& a);

    /// The end: the replay's end record, rename, the last event lines. Once.
    struct EndInfo {
        Netcore::Frame frame = Netcore::kNoFrame;
        uint8_t code = 0;
        std::string reason, message;
        // desync details (code = desync)
        int part = -1;
        std::string part_names;
        uint64_t local_value = 0, remote_value = 0;
        bool by_peer = false;
    };
    void End(int64_t now_us, const EndInfo& e);
    bool Ended() const;

    // For tests and the end-of-match log line.
    uint64_t ReplayBytes() const { return writer_.BytesWritten(); }
    uint64_t FramesWritten() const { return writer_.FramesWritten(); }
    uint64_t Misses() const { return misses_; }
    uint64_t Rewinds() const { return rewinds_; }
    std::string ReplayPath() const;
    std::string EventsPath() const { return log_.Path(); }

private:
    struct Slot {
        Netcore::Frame frame = Netcore::kNoFrame;
        Netcore::InputFrame first{}, last{};
        bool has_local = false;
        Replay::LocalRaw local{};
        int8_t reader = -1;
        bool predicting = false;
    };
    struct PartSlot {
        Netcore::Frame frame = Netcore::kNoFrame;
        uint64_t value = 0;
        uint8_t n = 0;
        std::array<uint64_t, Netcore::kMaxRegions> parts{};
    };
    std::array<PartSlot, 512> parts_{};
    static constexpr int kRing = 512; // deeper than any prediction window + confirmation lag
    void FinishRewind();
    Replay::RewindRec pending_{};
    bool pending_active_ = false;
    int64_t pending_us_ = 0;
    Netcore::Input8 pending_old_{}, pending_new_{};
    int64_t Ms(int64_t now_us) const { return (now_us - t0_us_) / 1000; }
    Slot& At(Netcore::Frame f) { return ring_[size_t(f) % kRing]; }

    mutable std::mutex m_;
    Config cfg_{};
    Replay::Writer writer_;
    Events::Log log_;
    bool open_ = false, ended_ = false;
    int64_t t0_us_ = 0, last_net_us_ = 0;
    std::array<Slot, kRing> ring_{};
    Netcore::Frame last_confirmed_ = Netcore::kNoFrame;
    uint64_t misses_ = 0, rewinds_ = 0, hitch_lines_ = 0, rewind_lines_ = 0, rewinds_unlogged_ = 0;
    Events::LinkMeter link_;
    Events::HitchMeter hitch_{100.0};
    NetSample prev_{};
    bool have_prev_ = false;
    VoiceSample voice_{};
    AudioSample audio_{};
};

} // namespace JStars::Net::Trace
