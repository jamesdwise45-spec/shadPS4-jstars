// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// host_loop.h -- the delay-based netplay adapter the pad-read boundary calls once per gameplay frame (1v1: host = player 0,
// joiner = player 1). Pure logic: the clock, the transport and the game-state checksum are injected, so it runs the same
// in host tests and in the emulator.
//
//   Phase 1, handshake (handshake.h): versions, build, game files, settings, CPU math digest, delay, session nonce.
//   Phase 2, a netcore Session with prediction window 0: a frame runs only once both players' inputs for it are known.
//
// Per gameplay frame (on the thread that reads the pads):
//     r = loop.Tick(local_pad)        // local_pad: this PC's pad, as an 8-byte Netcore::Input8
//     Run   -> feed r.inputs[0] to pad 1 and r.inputs[1] to pad 2, let the game run exactly one frame
//     Wait  -> the other player's input for this frame has not arrived: hold the frame, call Tick again (same pad state)
//              shortly (it keeps the network moving)
//     Handshaking -> not started yet (show "connecting")
//     Ended -> End() says why (plain text); stop the match
// Between frames, in menus and after the end keep calling Poll() (answers the other PC, resends the end notice).
// Pace frames with RateMultiplier(): the vblank period becomes normal / multiplier (time sync slew, within +-1 %).
//
// Checksums: after frame f has run, the next Tick asks the checksum hook for the state "after frame f" and the two PCs
// compare them. A mismatch ends the match on both PCs with the first differing frame.
//
// Resim mode (config.max_prediction > 0): frames run ahead of the other PC's input by up to max_prediction frames and
// are re-run when a prediction was wrong. Use TickRequests() instead of Tick(): it hands out the session's raw requests
// (Save / Load / Advance with the resim flag / Checksum), which the resim driver (jstars/resim/resim_driver.h) runs at
// the frame boundaries; checksums come back through SetChecksum(), and an executor that cannot run a request calls
// Fail(). Tick() keeps the delay-based contract and must not be used in this mode.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "handshake.h"
#include "jstars/netcore/session.h"
#include "jstars/netcore/transport.h"
#include "jstars/netcore/types.h"

namespace JStars::Net {

class AddressAdopter;
class StateSync;

struct ChecksumResult {
    uint64_t value = 0;
    int region_count = 0; // <= Netcore::kMaxRegions
    std::array<uint64_t, Netcore::kMaxRegions> regions{};
};

struct HostLoopConfig {
    HandshakeInfo info;             // this PC's handshake data (role, nonce, delay, digests ...)
    int peer_address = 1;           // transport address of the other PC: 1 on the host (learned), 0 on the joiner
    uint64_t process_nonce = 0;     // random per process
    uint64_t region_list_hash = 0;  // hash of the fight-state region list (M0)
    int min_delay = 1, max_delay = 4;
    int lockstep_max_delay = 0;       // Netcore::SessionConfig::lockstep_max_delay (0 = max_delay); both PCs must agree
    double frame_ms = 0;              // Netcore::SessionConfig::frame_ms (0 = the 33.3 ms tick); per PC
    bool adaptive_delay = true;
    bool time_sync = true;
    int handshake_timeout_ms = 15000; // <= 0: wait forever (host waiting for a joiner)
    int interrupt_ms = 500;
    int disconnect_ms = 3000;
    int max_prediction = 0;           // 0 = delay-based (Tick); 1..24 = resim mode (TickRequests); both PCs must agree
    Netcore::PadMask pad_mask = Netcore::PadMask::Exact; // which prediction differences need a re-run (this PC only)
    int resend_unacked_us = 0;        // Netcore::SessionConfig::resend_unacked_us (0 = off); per PC, not negotiated
    // Latency options, all per PC (not negotiated); the defaults here are the netcore defaults (off), GameLink turns
    // them on under netplay:
    double time_sync_far_max = 0;     // two-speed slew (TimeSyncParams::far_max): up to this while >= 1 frame off
    double time_sync_far_max_fast = 0; // its speed-up cap (TimeSyncParams::far_max_fast; 0 = far_max)
    double time_sync_max_fast = 0;    // TimeSyncParams::max_fast / max_slow (0 = netcore default 1 %)
    double time_sync_max_slow = 0;
    bool suggestions = false;         // SessionConfig::suggestions (SuggestLocal)
    bool arrival_time = false;        // SessionConfig::arrival_time (transport arrival stamps)
    double hold_ahead_frames = 0;     // fallback hold (Netcore::HoldParams::ahead_frames); 0 = off
    bool keep_dropped_presses = false; // SessionConfig::keep_dropped_presses
    int sparse_max_gap = 0;           // SessionConfig::sparse_max_gap (0 = netcore default 4; 1 = save every predicted
                                      // frame, so a rewind starts at the first wrong frame)
};

// Numbers for a tester panel / stats line (HostLoop::GetNetStats).
struct NetStats {
    bool running = false;
    int window = 0, delay = 0;
    double ping_ms = 0, jitter_ms = 0;
    double frames_ahead = 0;          // time sync: frames this PC runs ahead (+) or behind (-) the other PC
    double rate = 1.0;                // applied clock-rate multiplier
    double rewinds_per_min = 0;       // over the last minute (or since the start)
    double avg_depth = 0;             // re-run frames per rewind, whole match
    int max_depth = 0;
    uint64_t rewinds = 0;
    uint64_t stalls = 0;              // boundaries that waited for the other PC's input
    uint64_t holds = 0;               // boundaries held by the time-sync fallback
    double kbps_out = 0, kbps_in = 0; // over the same window as rewinds_per_min
    uint64_t resends = 0;             // mid-frame resends
    uint64_t dropped_inputs = 0, carried_presses = 0;
};

struct HostLoopHooks {
    std::function<int64_t()> now_us;                                    // required: monotonic microseconds
    std::function<bool(Netcore::Frame, ChecksumResult&)> checksum;      // optional; state right after `frame` ran
    AddressAdopter* adopter = nullptr;                                  // the UdpTransport on the host; null otherwise
    // Optional start-state sync (state_sync.h), delay-based mode only. Its 'J','S' packets are routed to it; before a
    // frame is handed out as Run its AtBoundary(frame) gate runs, and while it answers Hold, Tick returns Wait and
    // hands out that same frame once the gate opens (the session does not move on meanwhile).
    StateSync* sync = nullptr;
    // Optional: any other netplay-layer datagram from the other PC (the load sync's 'J','L' reports). Returns true if
    // it took the packet; anything it leaves goes to the session as before.
    std::function<bool(const uint8_t*, size_t, int64_t)> extra_packet;
};

enum class TickKind : uint8_t { Handshaking, Run, Wait, Ended };

struct TickResult {
    TickKind kind = TickKind::Handshaking;
    Netcore::Frame frame = Netcore::kNoFrame; // Run: the frame to simulate now
    Netcore::InputFrame inputs{};             // Run: inputs[0] = player 1 (host), inputs[1] = player 2 (joiner)
    double rate = 1.0;                        // suggested vblank-rate multiplier
    int delay = 0;
};

enum class EndKind : uint8_t {
    None,
    Refused,        // handshake refused (see refusal)
    Timeout,        // nobody answered
    Desync,         // the two games differ from `frame` on
    PeerLeft,
    ConnectionLost,
    LocalQuit,
    Internal,
};

struct EndInfo {
    EndKind kind = EndKind::None;
    Refusal refusal = Refusal::None;
    Netcore::Frame frame = Netcore::kNoFrame; // Desync: first differing frame
    bool by_peer = false;                     // the other PC detected it and told us
    int region = -1;                          // Desync: first differing region (if known)
    uint64_t local_value = 0, remote_value = 0; // Desync: the whole frame's checksums
    uint64_t local_part = 0, remote_part = 0;   // Desync: the first differing region's own values (region >= 0)
    std::string message;                      // plain language, ready to show
};

struct HostLoopStatus {
    bool running = false;
    bool interrupted = false;
    int delay = 0;
    double ping_ms = 0;
    Netcore::Frame frame = 0;
    Netcore::Frame confirmed = Netcore::kNoFrame;
    double rate = 1.0;
};

class HostLoop {
public:
    HostLoop(const HostLoopConfig& cfg, Netcore::Transport& transport, HostLoopHooks hooks);
    ~HostLoop();
    HostLoop(const HostLoop&) = delete;
    HostLoop& operator=(const HostLoop&) = delete;

    TickResult Tick(const Netcore::Input8& local);
    // Resim mode: Run = `out` holds requests to execute in order (a correction may come without a new frame); Wait =
    // nothing to run yet; Handshaking / Ended as for Tick().
    TickKind TickRequests(const Netcore::Input8& local, std::vector<Netcore::Request>& out);
    // Resim mode: the answer to a Checksum request (state right after `frame`).
    void SetChecksum(Netcore::Frame frame, const ChecksumResult& c);
    // The local executor could not run a request: ends the match here (Internal, `message` shown) and tells the other PC.
    void Fail(std::string message);
    void Poll();
    // Resim mode: local prediction cap (Netcore::Session::SetPredictionLimit); kept until the session exists.
    void SetPredictionLimit(int frames);
    // Resim mode: measured cost of one re-run frame and the per-tick budget (Netcore::Session::SetResimCost);
    // kept until the session exists.
    void SetResimCost(double sim_ms, double budget_ms);
    void Quit(); // the local player leaves: tells the other PC, ends here

    bool Ended() const { return end_.kind != EndKind::None; }
    const EndInfo& End() const { return end_; }
    double RateMultiplier() const;
    // Send-only, between ticks: resend this PC's unacknowledged inputs when due (resend_unacked_us). No receive, no
    // events; safe to call every few ms from a helper thread (under the same lock as Tick / Poll).
    void ResendUnacked();
    // Between ticks: the local pad's newest state (Netcore::Session::SuggestLocalInput). Same lock as Tick.
    void SuggestLocal(const Netcore::Input8& pad);
    // Time sync: frames this PC runs ahead of the other PC (both sides' estimates combined; 0 until measured).
    double FrameOffset() const;
    // Tester stats (keeps a one-minute window of samples, so not const). StatsLine: the same in one line,
    // "ahead +0.3 f | 4.1 rewinds/min | depth 1.4 avg 4 max | 2 stalls | 6.2/6.0 kbps | ping 61 ms jitter 3 ms".
    NetStats GetNetStats();
    std::string NetStatsLine();
    HostLoopStatus Status() const;
    // Log line: "Delay-based - delay 2 - 34 ms - sync OK" (resim mode: "Resim window 8 - delay 1 - ...", before the
    // arm "Resim window 8, lockstep now - delay 4 - ...").
    std::string StatusLine() const; // log only: developer words
    // On-screen line in plain words: "Connected, same network - You are player 1 (host)", "Waiting for the other
    // player - You are player 2", "Connection interrupted, waiting - ...", "Match ended". path_words: "" or the
    // connection type in plain words (GameLink's PathPlainWords).
    std::string PlayerLine(std::string_view path_words = {}) const;
    int LocalPlayer() const { return cfg_.info.role == Role::Host ? 0 : 1; }
    int MaxPrediction() const { return cfg_.max_prediction; }
    const Netcore::Session* GetSession() const { return session_.get(); }
    const Handshake& GetHandshake() const { return hs_; }

private:
    class Mux;
    friend class Mux;
    enum class Phase : uint8_t { Handshake, Session, Ended };

    void Pump(int64_t now);                        // handshake phase / after end: drain the socket
    bool HandleNet(int from, const uint8_t* p, size_t n, int64_t now); // 'J','H' packets; returns true if consumed
    void HandshakeStep(int64_t now);
    void StartSession(int64_t now);
    void DrainEvents(int64_t now);
    void EndMatch(EndKind kind, Netcore::Frame frame, bool by_peer, std::string msg, int64_t now);
    void SendEnd(EndCode code, Netcore::Frame frame);
    void SendHello();
    void Resend(int64_t now);
    void ProcessPeerEnd(int64_t now);
    bool HoldNow(int64_t now);                          // time-sync fallback: this boundary is held
    void NoteAdvance(const Netcore::Input8& local);     // one new frame ran with this local input

    HostLoopConfig cfg_;
    Netcore::Transport& tr_;
    HostLoopHooks hooks_;
    std::unique_ptr<Mux> mux_;
    Handshake hs_;
    std::unique_ptr<Netcore::Session> session_;
    Phase phase_ = Phase::Handshake;
    bool peer_bound_ = false;
    int64_t start_us_ = -1;
    int64_t refused_us_ = 0;
    int64_t wrong_reply_us_ = INT64_MIN / 2;
    Netcore::Frame pending_cs_ = Netcore::kNoFrame;
    bool held_ = false;      // a Run result waits for the state-sync gate
    TickResult held_result_{};
    bool interrupted_ = false;
    bool ever_interrupted_ = false;
    EndInfo end_;
    int64_t end_us_ = 0;
    bool send_end_ = false;
    EndCode end_code_ = EndCode::Quit;
    int64_t last_end_send_us_ = INT64_MIN / 2;
    bool peer_end_pending_ = false;
    EndCode peer_end_code_ = EndCode::Quit;
    Netcore::Frame peer_end_frame_ = Netcore::kNoFrame;
    int64_t now_ = 0;
    std::vector<Netcore::Request> reqs_;
    int limit_ = -1; // SetPredictionLimit before the session started (-1 = none)
    double sim_ms_ = 0, budget_ms_ = 0; // SetResimCost (0 = session default)
    Netcore::HoldAdvisor hold_;
    int64_t hold_until_us_ = INT64_MIN;
    bool hold_next_ = false;
    Netcore::Input8 last_local_{};
    struct StatSample {
        int64_t t;
        uint64_t rewinds, bytes_out, bytes_in;
    };
    std::vector<StatSample> stat_samples_; // one per >= 1 s, last ~60 s
    std::array<uint8_t, 2048> rx_{};
    std::array<uint8_t, 1200> tx_{}; // the largest: a Hello with its config text (<= 1140 bytes, kVpnSafeDatagram)
};

const char* EndKindName(EndKind k);

} // namespace JStars::Net
