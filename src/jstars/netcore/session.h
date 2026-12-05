// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// session.h -- the netplay session: 2..4 player PCs in a full mesh (each PC may own several players), plus spectators.
// One core for every mode: max_prediction = 0 is plain delay-based netplay (frames wait for every input), > 0 predicts and
// re-simulates.
//
// Host loop, once per fight tick at the input point (the pad-read boundary):
//     session.AddLocalInput(player, input)            for each local player
//     status = session.AdvanceFrame(now_us, requests) // may also contain a correction (Load + re-run Advances)
//     execute `requests` in order (Save / Load / Advance / Checksum -> SetChecksum)
//     if status == Waiting: hold the tick and call again shortly (Poll() keeps the network moving meanwhile)
// The host's frame clock runs at (1 + ClockRateAdjust()) x normal speed (time sync slew, about +-1 %).
//
// The core never calls the host back; everything it needs done comes out as requests, everything it reports as events.
#pragma once

#include <array>
#include <deque>
#include <memory>
#include <span>
#include <vector>

#include "delay_policy.h"
#include "input_queue.h"
#include "pad_mask.h"
#include "protocol.h"
#include "time_sync.h"
#include "transport.h"
#include "types.h"

namespace JStars::Netcore {

enum class SaveMode : uint8_t {
    Sparse,     // save only the state a correction can return to: the newest confirmed state right before a predicted frame
    EveryFrame, // naive: every simulated frame, re-runs included (for comparison)
};

struct PeerConfig {
    int address = -1;          // transport address
    uint8_t players_mask = 0;  // players this PC owns (bit p = player p)
};

struct SessionConfig {
    int num_players = 2;
    int num_peers = 2;
    int local_peer = 0;
    std::array<PeerConfig, kMaxPeers> peers{};
    int num_spectators = 0;    // spectators this PC feeds (normally only peer 0 has any)
    std::array<int, kMaxSpectators> spectator_addresses{};
    uint64_t session_id = 0;   // from the lobby; packets of other sessions are dropped
    uint64_t nonce = 0;        // random per process
    Manifest manifest{};

    int initial_delay = 1;     // frames; every PC must use the same start value (checked in the handshake)
    int min_delay = 0, max_delay = 8;
    int max_prediction = 8;    // 0 = delay-based only
    int checksum_interval = 1; // checksum every Nth frame
    int checkpoint_stride = 16; // exchange the chain value of every 16th checksum frame (binary search finds the exact one)
    SaveMode save_mode = SaveMode::Sparse;
    int sparse_max_gap = 4;    // sparse saving also saves when the newest save is this many frames old
    PredictionMode prediction = PredictionMode::Adaptive;
    // Which differences between a predicted and the confirmed input need a re-run (pad_mask.h). Exact compares every
    // byte but aux. Only this PC's re-run decision changes; inputs sent, stored and fed to the game stay complete.
    PadMask pad_mask = PadMask::Exact;
    bool time_sync = true;
    TimeSyncParams time_sync_params{};
    bool adaptive_delay = true;
    int delay_eval_frames = 30;
    // Wall time of one session frame (ms), for the delay policy's trip cover and the change lead. The game reads the pad
    // (one session frame) every ~16.7 ms, not every 33.3 ms fight tick. Time sync measures in this unit too (the frame
    // fraction, the one-way trip in frames), so its offset, gains and deadband are in session frames.
    double frame_ms = kTickMs;
    // Delay cap while this PC is held in lockstep (prediction limit 0: resim not armed yet, a drain). There the delay must
    // cover the whole trip, so it may go above max_delay up to this. 0 = max_delay. Armed, max_delay caps it again.
    int lockstep_max_delay = 0;
    // When prediction turns on (limit from 0 to above 0: the resim arm), the coordinator lowers the delay to the armed
    // need at once instead of one step per calm reading, and every PC keeps the presses of the frames that drop skips
    // (as keep_dropped_presses, for that drop only), so a tap made at the switch is not eaten. A lowering applied while
    // this PC is still in lockstep (it arms after the drop) keeps them too.
    bool fast_arm_drop = true;
    double sim_ms = 1.8;       // cost of one re-run frame on this PC (host estimate)
    double resim_budget_ms = 16.0;

    int interrupt_ms = 500;    // "connection interrupted" notice
    int disconnect_ms = 3000;  // a silent PC is voted out after this
    int handshake_timeout_ms = 15000;
    int send_interval_us = 50000; // keepalive/ack cadence while not advancing (every advance sends at once)
    // Mid-frame resend: while a peer has not acknowledged all of this PC's inputs, send again (every packet carries all
    // unacknowledged inputs) once this many microseconds passed since the last packet to it. A lost packet then costs
    // about this long instead of a whole tick. 0 = off (only the per-advance send and the keepalive).
    int resend_unacked_us = 0;
    int resend_max_per_frame = 2; // at most this many mid-frame resends between two advances (bounds the traffic)
    // A delay lowering skips this PC's inputs for the overlapped frames. On: buttons pressed in a skipped input are
    // added to the next stamped frame, so a tap moves one frame later instead of being eaten (sticks: newest wins).
    bool keep_dropped_presses = false;
    // Input suggestions: SuggestLocalInput sends the newest pad state at once (before it is stamped into a frame); the
    // other PC predicts with it. Predictions only, so no correctness risk. Off: suggestions are neither sent nor used.
    bool suggestions = false;
    // Use Transport::LastArrivalUs for the round-trip and time-sync samples (falls back to now when unknown).
    bool arrival_time = false;
};

struct SessionStats {
    uint64_t frames = 0;              // new frames advanced
    uint64_t resim_frames = 0;
    uint64_t resims = 0;
    uint64_t saves = 0;
    uint64_t loads = 0;
    uint64_t checksums = 0;
    uint64_t predicted_inputs = 0;    // remote inputs that were predicted and later confirmed
    uint64_t mispredicted_inputs = 0;
    uint64_t masked_predictions = 0;  // predicted inputs that differed only where the game does not look (no re-run)
    uint64_t wait_calls = 0;          // AdvanceFrame returned Waiting
    int max_resim_depth = 0;
    uint64_t packets_sent = 0, packets_received = 0, bytes_sent = 0, bytes_received = 0;
    uint64_t bad_packets = 0;
    uint64_t resends = 0;             // mid-frame resends of unacknowledged inputs (resend_unacked_us)
    uint64_t delay_changes = 0, late_delay_changes = 0;
    uint64_t dropped_local_inputs = 0; // overlap after a delay lowering
    uint64_t carried_presses = 0;      // dropped inputs whose new button presses went into the next frame
    uint64_t suggestions_sent = 0;     // provisional inputs sent at once (SuggestLocalInput)
    uint64_t suggested_predictions = 0;// predicted remote inputs taken from a suggestion
    uint64_t leave_conflicts = 0;      // must stay 0
    uint64_t desync_queries = 0;
    uint64_t checkpoints_agreed = 0;  // remote checkpoint chain values that matched ours (each covers every frame before it)
    Frame agreed_frame = kNoFrame;    // newest checkpoint frame both PCs agree on
    double AvgResimDepth() const { return resims ? double(resim_frames) / double(resims) : 0.0; }
    double MispredictRate() const {
        return predicted_inputs ? double(mispredicted_inputs) / double(predicted_inputs) : 0.0;
    }
};

class Session {
public:
    enum class Status : uint8_t { Advanced, Waiting, Handshaking, Ended };

    Session(const SessionConfig& cfg, Transport& transport, DelayPolicy* policy = nullptr);
    ~Session();
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    // Input of a local player for the next frame this PC advances. Missing calls repeat the last input.
    void AddLocalInput(int player, const Input8& in);
    Status AdvanceFrame(int64_t now_us, std::vector<Request>& out);
    // Network and housekeeping only (call between ticks and while waiting).
    void Poll(int64_t now_us);
    // The newest pad state of a local player between ticks (not stamped yet): if it differs from the last stamped
    // input and the last suggestion, it goes out to every peer at once (cfg.suggestions). The real input still arrives
    // stamped as usual; this only improves the other PC's prediction.
    void SuggestLocalInput(int player, const Input8& in, int64_t now_us);
    // Send-only housekeeping between ticks (no receive, no state change besides the send time): resends this PC's
    // unacknowledged inputs to every peer whose last packet is resend_unacked_us old. Cheap; call it every few ms.
    void ResendDue(int64_t now_us);
    // Emit a pending correction (Load + re-runs) without advancing (end of match, or while waiting).
    void SynchronizeState(std::vector<Request>& out);
    // Host's answer to a Checksum request. regions: optional per-region hashes (<= kMaxRegions).
    void SetChecksum(Frame frame, uint64_t value, std::span<const uint64_t> regions = {});
    // Local cap on prediction (0..max_prediction, default max_prediction). 0 = this PC runs a frame only once every
    // input for it is known (no saves, no corrections); the other PC is not affected. Raise it once the game can be
    // saved and rewound.
    void SetPredictionLimit(int frames);
    int PredictionLimit() const { return limit_; }
    // Cost of one re-run frame on this PC and the re-run time affordable per tick (ms), for the delay policy;
    // measured in the game while it runs (values <= 0 keep the current one).
    void SetResimCost(double sim_ms, double budget_ms) {
        if (sim_ms > 0)
            cfg_.sim_ms = sim_ms;
        if (budget_ms > 0)
            cfg_.resim_budget_ms = budget_ms;
    }
    double ResimSimMs() const { return cfg_.sim_ms; }
    // Leave voluntarily: tells the other PCs, then the session ends.
    void Leave(int64_t now_us);

    bool PopEvent(Event& e);
    double ClockRateAdjust() const;

    bool Running() const { return state_ == State::Running; }
    bool Ended() const { return state_ == State::Ended; }
    Frame CurrentFrame() const { return cur_; }
    // Last frame for which every player's input is known.
    Frame ConfirmedFrame() const;
    // Last frame whose checksum is final (confirmed and checksummed).
    Frame FinalizedFrame() const { return last_final_; }
    // A misprediction was found and its resim has not been requested yet (next AdvanceFrame).
    bool CorrectionPending() const { return first_incorrect_ != kFrameMax; }
    bool ConfirmedInput(Frame f, int player, Input8& out) const;
    int InputDelay() const { return delay_; }
    int NumPlayers() const { return cfg_.num_players; }
    bool IsLocalPlayer(int p) const { return (local_mask_ >> p) & 1; }
    const SessionStats& Stats() const { return stats_; }
    double RttMs(int peer) const;
    // Spread of the last 32 round trips to `peer` (90th minus 10th percentile, ms): the link's jitter.
    double RttJitterMs(int peer) const;
    double FrameOffset(int peer) const { return sync_.Offset(peer); }
    uint64_t ChainAt(Frame f) const;
    // Finalized checkpoint checksums with frame >= from (oldest first), from the retained history.
    void FinalizedChecksums(Frame from, std::vector<std::pair<Frame, uint64_t>>& out) const;

private:
    enum class State : uint8_t { Handshaking, Running, Ended };
    static constexpr int kRecRing = 64;
    static constexpr int kHistRing = 2048;

    struct FrameRec {
        Frame frame = kNoFrame;
        InputFrame in{};
        uint8_t predicted = 0;
        bool cs_valid = false;
        uint8_t nreg = 0;
        uint64_t cs = 0;
        std::array<uint64_t, kMaxRegions> reg{};
    };
    struct HistEntry {
        Frame frame = kNoFrame;
        uint8_t nreg = 0;
        uint64_t cs = 0, chain = 0;
        std::array<uint64_t, kMaxRegions> reg{};
    };
    struct Rtt {
        std::array<float, 32> s{};
        int n = 0, head = 0;
        double srtt = 0;
        void Add(double ms);
        double Pct(int pct, int last = 16) const;
    };
    struct Remote {
        int address = -1;
        uint8_t players_mask = 0;
        bool hello = false, has_mine = false;
        bool interrupted = false, gone = false;
        int64_t last_recv = 0, last_send = INT64_MIN / 2;
        int resends_this_frame = 0;
        bool have_echo = false;
        uint32_t echo_ts = 0;
        int64_t echo_recv = 0;
        Rtt rtt;
        std::array<Frame, kMaxPlayers> ack{};
        uint16_t rep_rtt_p90 = 0;
        uint8_t rep_depth_x16 = 0;
        // checksum exchange / desync search
        std::array<Proto::CheckPoint, 16> rchecks{};
        int rcheck_head = 0;
        Frame agreed = kNoFrame;
        bool desync = false, reported = false, exact = true;
        int lo_k = -1, hi_k = -1;
        Frame query = kNoFrame;
        bool have_hi_answer = false;
        Proto::Answer hi_answer{};
        std::array<Frame, Proto::kMaxQueries> answer_q{};
        int answer_n = 0;
        uint8_t delay_seq_seen = 0;
    };
    struct Spectator {
        int address = -1;
        bool ok = false;
        Frame ack = kNoFrame;
        int64_t last_send = INT64_MIN / 2;
        int64_t last_recv = 0;
    };

    // flow
    void Receive();
    void HandlePacket(int from, const uint8_t* data, size_t n);
    void HandleHello(int peer, const Proto::Hello& h);
    void HandleGame(int peer, const Proto::Game& g);
    void HandleSpecAck(int spec, const Proto::SpecAck& a);
    void HandshakeStep();
    void Timeouts();
    void ResolvePredictions();
    void Finalize();
    void DesyncStep();
    void ProcessLeaves();
    void SendAll(bool force);
    bool HasUnacked(int peer) const;
    bool ResendIsDue(int peer) const;
    void SendGame(int peer);
    void SendHello(int peer);
    void SendReject(int address, uint8_t sender, Proto::RejectReason why);
    void SendSpectators(bool force);
    void SendRaw(int address, size_t n);
    void EmitFrame(std::vector<Request>& out, bool resim);
    void StampLocalInputs();
    void ApplyDelayChange();
    void EvaluateDelay();
    void MarkGone(int peer);
    void ApplyLeave(int player, Frame f);
    void End(EndReason why);
    void Push(const Event& e) { events_.push_back(e); }

    int Coordinator() const;
    Frame RemoteConfirmed() const;
    double LocalPos(int64_t now) const;
    // Wall time of one session frame in microseconds (time sync's frame unit): the fight tick, or a pad read in resim
    // mode (frame_ms = 16.7).
    double FrameUs() const { return cfg_.frame_ms * 1000.0; }
    const HistEntry* Hist(Frame f) const;
    FrameRec& Rec(Frame f) { return recs_[size_t(f % kRecRing)]; }
    const FrameRec& Rec(Frame f) const { return recs_[size_t(f % kRecRing)]; }
    int SlotCount() const { return cfg_.max_prediction + 3; }
    double WorstRttP90() const;

    SessionConfig cfg_;
    Transport& tr_;
    std::unique_ptr<DelayPolicy> own_policy_;
    DelayPolicy* policy_;
    State state_ = State::Handshaking;
    uint32_t tag_ = 0;
    uint64_t manifest_hash_ = 0, config_hash_ = 0;
    uint8_t local_mask_ = 0;
    int64_t now_ = 0, start_us_ = -1, last_adv_us_ = 0, last_hello_us_ = INT64_MIN / 2;

    Frame cur_ = 0;
    int limit_ = 0; // SetPredictionLimit; max_prediction after construction
    Frame first_incorrect_ = kFrameMax;
    Frame last_final_ = kNoFrame;
    Frame last_check_ = kNoFrame;
    uint64_t chain_ = 0;
    std::array<InputQueue, kMaxPlayers> inputs_;
    std::array<Frame, kMaxPlayers> resolve_from_{};
    std::array<Input8, kMaxPlayers> staged_{};
    std::array<Frame, kMaxPlayers> last_stamped_{};
    std::array<uint16_t, kMaxPlayers> carry_buttons_{}; // keep_dropped_presses
    bool arm_drop_due_ = false;     // fast_arm_drop: prediction turned on, the coordinator lowers at once (next eval)
    Frame keep_arm_until_ = -1;     // fast_arm_drop: a lowering applied up to this frame keeps the dropped presses
    Frame keep_drop_until_ = -1;    // the dropped frames of that lowering: presses carried while cur_ <= this
    // suggestions: ours (from = kNoFrame: none pending) and the other PCs' newest
    std::array<Input8, kMaxPlayers> sug_out_{};
    std::array<Frame, kMaxPlayers> sug_out_from_{};
    std::array<Input8, kMaxPlayers> sug_in_{};
    std::array<Frame, kMaxPlayers> sug_in_from_{};
    int64_t arrival_ = 0; // arrival time of the packet being handled
    std::vector<FrameRec> recs_;
    std::vector<HistEntry> hist_;
    std::vector<Frame> slots_;

    // delay agreement
    int delay_ = 1;
    uint8_t delay_seq_ = 0;          // newest change known (from the coordinator, or made by us)
    bool delay_pending_ = false;
    Frame delay_pending_frame_ = 0;
    int delay_pending_value_ = 0;
    int delay_target_ = 1;           // last decided/scheduled value
    uint64_t eval_resims_ = 0, eval_resim_ = 0;
    double my_depth_avg_ = 0;

    // leaves
    std::array<std::array<Frame, kMaxPeers>, kMaxPlayers> votes_{};   // votes_[player][peer]; kFrameMax = none
    std::array<Frame, kMaxPlayers> agreed_leave_{};                   // kFrameMax = none
    bool leaving_ = false;
    Frame bye_frame_ = 0;

    std::array<Remote, kMaxPeers> peers_{};
    std::array<Spectator, kMaxSpectators> specs_{};
    TimeSync sync_;
    SessionStats stats_;
    std::deque<Event> events_;

    // scratch (no per-packet allocation)
    std::unique_ptr<Proto::Packet> in_pkt_;
    std::unique_ptr<Proto::Packet> out_pkt_;
    std::array<uint8_t, Proto::kMaxPacket> buf_{};
    std::array<uint8_t, 2048> rx_{};
};

} // namespace JStars::Netcore
