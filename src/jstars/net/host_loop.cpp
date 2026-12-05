// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "host_loop.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "jstars/netcore/hash.h"
#include "state_sync.h"
#include "udp_transport.h"

namespace JStars::Net {

using namespace JStars::Netcore;

namespace {
constexpr int64_t kEndResendUs = 2'000'000;     // keep telling the other PC why the match ended
constexpr int64_t kEndUpgradeUs = 5'000'000;    // a late "desync" notice may still replace "the other player left"
constexpr int64_t kRefusalEchoUs = 3'000'000;   // after a refusal keep sending our Hello so they see the same reason
constexpr int64_t kWrongReplyGapUs = 500'000;

std::string DesyncText(Frame f) {
    return "The two games went out of sync at frame " + std::to_string(f) + ". The match was stopped on both PCs.";
}
} // namespace

const char* EndKindName(EndKind k) {
    switch (k) {
    case EndKind::None: return "none";
    case EndKind::Refused: return "refused";
    case EndKind::Timeout: return "timeout";
    case EndKind::Desync: return "desync";
    case EndKind::PeerLeft: return "peer left";
    case EndKind::ConnectionLost: return "connection lost";
    case EndKind::LocalQuit: return "local quit";
    case EndKind::Internal: return "internal";
    }
    return "?";
}

// The transport the session sees: netplay-layer packets ('J','H') are taken out and handled here; packets from anyone but
// the other PC are dropped.
class HostLoop::Mux final : public Transport {
public:
    explicit Mux(HostLoop& o) : o_(o) {}
    void Send(int to, std::span<const uint8_t> data) override { o_.tr_.Send(to, data); }
    int64_t LastArrivalUs() const override { return o_.tr_.LastArrivalUs(); }
    int Receive(int& from, uint8_t* buf, size_t cap) override {
        for (int guard = 0; guard < 1024; ++guard) {
            const int n = o_.tr_.Receive(from, buf, cap);
            if (n < 0)
                return -1;
            if (IsNetPacket(buf, size_t(n))) {
                o_.HandleNet(from, buf, size_t(n), o_.now_);
                continue;
            }
            if (IsSyncPacket(buf, size_t(n))) {
                if (o_.hooks_.sync && from == o_.cfg_.peer_address)
                    o_.hooks_.sync->OnPacket(buf, size_t(n), o_.now_);
                continue;
            }
            if (from != o_.cfg_.peer_address)
                continue;
            if (o_.hooks_.extra_packet && o_.hooks_.extra_packet(buf, size_t(n), o_.now_))
                continue;
            return n;
        }
        return -1;
    }

private:
    HostLoop& o_;
};

HostLoop::HostLoop(const HostLoopConfig& cfg, Transport& transport, HostLoopHooks hooks)
    : cfg_(cfg), tr_(transport), hooks_(std::move(hooks)), hs_(cfg.info, cfg.handshake_timeout_ms) {
    mux_ = std::make_unique<Mux>(*this);
    cfg_.min_delay = std::clamp(cfg_.min_delay, 0, kMaxDelayLimit);
    cfg_.max_delay = std::clamp(cfg_.max_delay, cfg_.min_delay, kMaxDelayLimit);
    cfg_.max_prediction = std::clamp(cfg_.max_prediction, 0, kMaxPredictionLimit);
    // The joiner knows the host's address from the code; the host learns the joiner's from a valid Hello (unless the
    // transport has fixed addresses, as in tests).
    peer_bound_ = cfg_.info.role == Role::Join || hooks_.adopter == nullptr;
}

HostLoop::~HostLoop() = default;

// ------------------------------------------------------------------------------------------------------------ packets

void HostLoop::SendHello() {
    const size_t n = hs_.BuildHello(tx_.data(), tx_.size());
    if (n)
        tr_.Send(cfg_.peer_address, std::span<const uint8_t>(tx_.data(), n));
}

void HostLoop::SendEnd(EndCode code, Frame frame) {
    const size_t n = EncodeEnd(cfg_.info.session_nonce, code, frame, tx_.data(), tx_.size());
    if (n)
        tr_.Send(cfg_.peer_address, std::span<const uint8_t>(tx_.data(), n));
}

bool HostLoop::HandleNet(int from, const uint8_t* p, size_t n, int64_t now) {
    const std::span<const uint8_t> data(p, n);
    NetHeader h;
    if (!DecodeNetHeader(data, h))
        return true;
    const uint64_t mine = cfg_.info.session_nonce;
    if (from != cfg_.peer_address) {
        // Unknown sender: only the host learns its joiner, and only from a Hello carrying this session's nonce.
        if (h.type != NetPacket::Hello || cfg_.info.role != Role::Host || peer_bound_ || !hooks_.adopter)
            return true;
        if (h.nonce != mine) {
            if (now - wrong_reply_us_ >= kWrongReplyGapUs) { // short reply, rate limited
                wrong_reply_us_ = now;
                const size_t k = EncodeWrongSession(h.nonce, tx_.data(), tx_.size());
                if (k)
                    tr_.Send(from, std::span<const uint8_t>(tx_.data(), k));
            }
            return true;
        }
        if (!hooks_.adopter->Adopt(from, cfg_.peer_address))
            return true;
        peer_bound_ = true;
    }
    switch (h.type) {
    case NetPacket::Hello: {
        if (h.version != kNetVersion) {
            if (phase_ == Phase::Handshake)
                hs_.OnVersionMismatch(h.version);
            return true;
        }
        HandshakeInfo info;
        bool have_yours = false;
        if (!DecodeHello(data, info, have_yours))
            return true;
        hs_.OnHello(info, have_yours, now);
        if (phase_ != Phase::Handshake && hs_.GetState() == Handshake::State::Agreed)
            SendHello(); // we already moved on; they are still waiting for our "have yours" (they stop at agreement)
        return true;
    }
    case NetPacket::WrongSession:
        if (h.nonce == mine && phase_ == Phase::Handshake)
            hs_.OnWrongSession();
        return true;
    case NetPacket::End: {
        EndCode code;
        Frame f;
        if (h.nonce == mine && h.version == kNetVersion && DecodeEnd(data, code, f)) {
            peer_end_pending_ = true; // handled after the session call returns (no re-entry into the session)
            peer_end_code_ = code;
            peer_end_frame_ = f;
        }
        return true;
    }
    }
    return true;
}

void HostLoop::Pump(int64_t now) {
    int from = -1;
    for (int i = 0; i < 512; ++i) {
        const int n = tr_.Receive(from, rx_.data(), rx_.size());
        if (n < 0)
            break;
        if (IsNetPacket(rx_.data(), size_t(n)))
            HandleNet(from, rx_.data(), size_t(n), now);
        // anything else: a session packet that arrived before/after our session -- dropped
    }
}

// ---------------------------------------------------------------------------------------------------------- phases

void HostLoop::HandshakeStep(int64_t now) {
    hs_.Poll(now);
    switch (hs_.GetState()) {
    case Handshake::State::Pending:
        if (peer_bound_ && hs_.WantSend(now))
            SendHello();
        break;
    case Handshake::State::Agreed:
        SendHello(); // they may still be waiting for our "have yours"
        StartSession(now);
        break;
    case Handshake::State::Refused:
        if (peer_bound_)
            SendHello(); // let them compute the same reason
        refused_us_ = now;
        end_.refusal = hs_.GetVerdict().reason;
        EndMatch(EndKind::Refused, kNoFrame, false, hs_.GetVerdict().message, now);
        end_.refusal = hs_.GetVerdict().reason;
        break;
    case Handshake::State::TimedOut:
        EndMatch(EndKind::Timeout, kNoFrame, false, hs_.GetVerdict().message, now);
        end_.refusal = Refusal::Timeout;
        break;
    }
}

void HostLoop::StartSession(int64_t now) {
    SessionConfig sc;
    sc.num_players = 2;
    sc.num_peers = 2;
    sc.local_peer = cfg_.info.role == Role::Host ? 0 : 1;
    const int remote = 1 - sc.local_peer;
    sc.peers[size_t(sc.local_peer)].address = -100; // never matched: the session only looks up remote addresses
    sc.peers[size_t(remote)].address = cfg_.peer_address;
    sc.peers[0].players_mask = 0b01;
    sc.peers[1].players_mask = 0b10;
    sc.session_id = cfg_.info.session_nonce;
    sc.nonce = cfg_.process_nonce;
    Manifest& m = sc.manifest;
    m.game_version = cfg_.info.game_version;
    m.build_id = cfg_.info.build_id;
    // The eboot hash joins the manifest only when both PCs know theirs (the handshake skipped the check otherwise, and
    // both PCs see both hashes here, so they fold the same way).
    const bool eboot_both =
        EbootKnown(cfg_.info.eboot_sha256) && hs_.HaveRemote() && EbootKnown(hs_.Remote().eboot_sha256);
    const std::array<uint8_t, 32>& eboot = eboot_both ? cfg_.info.eboot_sha256 : kEbootUnknown;
    m.region_list_hash = HashCombine(cfg_.region_list_hash, HashBytes(eboot.data(), eboot.size()));
    m.settings_hash = cfg_.info.config_digest;
    m.float_digest = cfg_.info.determinism_digest;
    m.mxcsr = cfg_.info.mxcsr;
    sc.initial_delay = std::clamp(int(cfg_.info.input_delay), cfg_.min_delay, cfg_.max_delay);
    sc.min_delay = cfg_.min_delay;
    sc.max_delay = cfg_.max_delay;
    sc.lockstep_max_delay = cfg_.lockstep_max_delay;
    if (cfg_.frame_ms > 0)
        sc.frame_ms = cfg_.frame_ms;
    sc.max_prediction = cfg_.max_prediction; // 0 = delay-based: never run a frame without both inputs
    sc.pad_mask = cfg_.pad_mask;
    sc.checksum_interval = 1;
    sc.adaptive_delay = cfg_.adaptive_delay;
    sc.time_sync = cfg_.time_sync;
    sc.resend_unacked_us = cfg_.resend_unacked_us;
    sc.time_sync_params.far_max = cfg_.time_sync_far_max;
    sc.time_sync_params.far_max_fast = cfg_.time_sync_far_max_fast;
    if (cfg_.time_sync_max_fast > 0)
        sc.time_sync_params.max_fast = cfg_.time_sync_max_fast;
    if (cfg_.time_sync_max_slow > 0)
        sc.time_sync_params.max_slow = cfg_.time_sync_max_slow;
    sc.suggestions = cfg_.suggestions;
    sc.arrival_time = cfg_.arrival_time;
    sc.keep_dropped_presses = cfg_.keep_dropped_presses;
    if (cfg_.sparse_max_gap > 0)
        sc.sparse_max_gap = cfg_.sparse_max_gap;
    {
        HoldParams hp;
        hp.ahead_frames = cfg_.hold_ahead_frames;
        hold_.Configure(hp);
    }
    sc.interrupt_ms = cfg_.interrupt_ms;
    sc.disconnect_ms = cfg_.disconnect_ms;
    sc.handshake_timeout_ms = 15000;
    session_ = std::make_unique<Session>(sc, *mux_);
    if (limit_ >= 0)
        session_->SetPredictionLimit(limit_);
    session_->SetResimCost(sim_ms_, budget_ms_);
    phase_ = Phase::Session;
    session_->Poll(now);
    DrainEvents(now);
}

void HostLoop::EndMatch(EndKind kind, Frame frame, bool by_peer, std::string msg, int64_t now) {
    if (end_.kind != EndKind::None)
        return;
    end_.kind = kind;
    end_.frame = frame;
    end_.by_peer = by_peer;
    end_.message = std::move(msg);
    end_us_ = now;
    phase_ = Phase::Ended;
    if (session_ && !session_->Ended())
        session_->Leave(now);
}

void HostLoop::DrainEvents(int64_t now) {
    if (!session_)
        return;
    Event e;
    bool interrupted_now = false;
    while (session_->PopEvent(e)) {
        switch (e.kind) {
        case EventKind::PeerInterrupted:
            interrupted_now = !interrupted_;
            interrupted_ = true;
            ever_interrupted_ = true;
            break;
        case EventKind::PeerResumed: interrupted_ = false; break;
        case EventKind::Desync:
            if (!Ended()) {
                EndMatch(EndKind::Desync, e.frame, false, DesyncText(e.frame), now);
                end_.region = e.region;
                end_.local_value = e.local_value;
                end_.remote_value = e.remote_value;
                if (e.region >= 0 && e.region < e.region_count) {
                    end_.local_part = e.local_regions[size_t(e.region)];
                    end_.remote_part = e.remote_regions[size_t(e.region)];
                }
                send_end_ = true;
                end_code_ = EndCode::Desync;
                for (int k = 0; k < 3; ++k)
                    SendEnd(EndCode::Desync, e.frame);
                last_end_send_us_ = now;
            }
            break;
        case EventKind::PlayerLeft:
            if (!Ended())
                EndMatch(interrupted_now || !interrupted_ ? EndKind::PeerLeft : EndKind::ConnectionLost, e.frame, true,
                         interrupted_now || !interrupted_ ? "The other player left the match."
                                                          : "The connection to the other player was lost.",
                         now);
            break;
        case EventKind::SessionEnded:
            if (Ended())
                break;
            switch (e.reason) {
            case EndReason::LocalLeave: EndMatch(EndKind::LocalQuit, kNoFrame, false, "You left the match.", now); break;
            case EndReason::AllPeersLeft:
                if (interrupted_now || !interrupted_)
                    EndMatch(EndKind::PeerLeft, kNoFrame, true, "The other player left the match.", now);
                else
                    EndMatch(EndKind::ConnectionLost, kNoFrame, true, "The connection to the other player was lost.", now);
                break;
            case EndReason::HandshakeTimeout:
                EndMatch(EndKind::Timeout, kNoFrame, false, RefusalText(Refusal::Timeout), now);
                end_.refusal = Refusal::Timeout;
                break;
            case EndReason::VersionMismatch:
            case EndReason::ManifestMismatch:
                EndMatch(EndKind::Refused, kNoFrame, false, RefusalText(Refusal::Build, cfg_.info, hs_.Remote()), now);
                end_.refusal = Refusal::Build;
                break;
            case EndReason::ConfigMismatch:
                EndMatch(EndKind::Refused, kNoFrame, false, RefusalText(Refusal::Config, cfg_.info, hs_.Remote()), now);
                end_.refusal = Refusal::Config;
                break;
            case EndReason::DeterminismMismatch:
                EndMatch(EndKind::Refused, kNoFrame, false, RefusalText(Refusal::CpuMath, cfg_.info, hs_.Remote()), now);
                end_.refusal = Refusal::CpuMath;
                break;
            default:
                EndMatch(EndKind::Internal, kNoFrame, false,
                         "Netplay stopped because of an internal error. The match was stopped on both PCs.", now);
                break;
            }
            break;
        default: break;
        }
    }
}

void HostLoop::ProcessPeerEnd(int64_t now) {
    if (!peer_end_pending_)
        return;
    peer_end_pending_ = false;
    const EndKind kind = peer_end_code_ == EndCode::Desync ? EndKind::Desync
                         : peer_end_code_ == EndCode::Quit ? EndKind::PeerLeft
                                                           : EndKind::Internal;
    std::string msg = kind == EndKind::Desync ? DesyncText(peer_end_frame_)
                      : kind == EndKind::PeerLeft
                          ? std::string("The other player left the match.")
                          : std::string("Netplay stopped because of an internal error. The match was stopped on both PCs.");
    if (!Ended()) {
        EndMatch(kind, kind == EndKind::Desync ? peer_end_frame_ : kNoFrame, true, std::move(msg), now);
        return;
    }
    // Their "desync" notice can arrive after their goodbye: replace the vaguer reason.
    if (kind != EndKind::PeerLeft && (end_.kind == EndKind::PeerLeft || end_.kind == EndKind::ConnectionLost) &&
        now - end_us_ < kEndUpgradeUs) {
        end_.kind = kind;
        end_.frame = kind == EndKind::Desync ? peer_end_frame_ : kNoFrame;
        end_.by_peer = true;
        end_.message = std::move(msg);
    }
}

void HostLoop::Resend(int64_t now) {
    if (send_end_ && now - end_us_ < kEndResendUs && now - last_end_send_us_ >= 100'000) {
        last_end_send_us_ = now;
        SendEnd(end_code_, end_.frame);
    }
    if (end_.kind == EndKind::Refused && peer_bound_ && now - refused_us_ < kRefusalEchoUs && hs_.WantSend(now))
        SendHello();
}

// ------------------------------------------------------------------------------------------------------------ public

TickResult HostLoop::Tick(const Input8& local) {
    const int64_t now = hooks_.now_us();
    now_ = now;
    if (start_us_ < 0) {
        start_us_ = now;
        hs_.Start(now);
    }
    TickResult r;
    if (phase_ == Phase::Handshake) {
        Pump(now);
        HandshakeStep(now);
        ProcessPeerEnd(now);
        if (phase_ == Phase::Handshake) {
            r.kind = TickKind::Handshaking;
            return r;
        }
    }
    if (phase_ == Phase::Ended) {
        Pump(now);
        ProcessPeerEnd(now);
        Resend(now);
        r.kind = TickKind::Ended;
        return r;
    }

    // A frame held by the state-sync gate: keep the network moving, hand it out once the gate opens. The game has not
    // run it, so no checksum is due and no new local input is added.
    if (held_) {
        session_->Poll(now);
        hooks_.sync->Poll(now);
        DrainEvents(now);
        ProcessPeerEnd(now);
        if (Ended()) {
            held_ = false;
            r.kind = TickKind::Ended;
            return r;
        }
        if (hooks_.sync->AtBoundary(held_result_.frame, now) == Gate::Proceed) {
            held_ = false;
            r = held_result_;
            r.kind = TickKind::Run;
        } else {
            r.kind = TickKind::Wait;
        }
        r.rate = RateMultiplier();
        r.delay = session_->InputDelay();
        return r;
    }

    if (HoldNow(now)) {
        r.kind = Ended() ? TickKind::Ended : TickKind::Wait;
        r.rate = RateMultiplier();
        r.delay = session_->InputDelay();
        return r;
    }

    // The game ran the frame we handed out last time: its state now is "after frame pending_cs_".
    if (pending_cs_ != kNoFrame) {
        ChecksumResult c;
        if (!hooks_.checksum || !hooks_.checksum(pending_cs_, c))
            c = ChecksumResult{};
        const int nreg = std::clamp(c.region_count, 0, kMaxRegions);
        session_->SetChecksum(pending_cs_, c.value, std::span<const uint64_t>(c.regions.data(), size_t(nreg)));
        pending_cs_ = kNoFrame;
    }

    session_->AddLocalInput(LocalPlayer(), local);
    reqs_.clear();
    const Session::Status st = session_->AdvanceFrame(now, reqs_);
    int advances = 0;
    bool bad = false;
    for (const Request& q : reqs_) {
        switch (q.kind) {
        case RequestKind::Advance:
            ++advances;
            r.frame = q.frame;
            r.inputs = q.inputs;
            bad |= q.resim;
            break;
        case RequestKind::Checksum: pending_cs_ = q.frame; break;
        case RequestKind::Save: break; // window 0 has nothing to return to; never expected
        case RequestKind::Load: bad = true; break;
        }
    }
    DrainEvents(now);
    ProcessPeerEnd(now);
    if (!Ended() && (bad || advances > 1)) {
        EndMatch(EndKind::Internal, kNoFrame, false,
                 "Netplay stopped because of an internal error. The match was stopped on both PCs.", now);
        send_end_ = true;
        end_code_ = EndCode::Internal;
        SendEnd(EndCode::Internal, kNoFrame);
        last_end_send_us_ = now;
    }
    if (Ended()) {
        r.kind = TickKind::Ended;
        return r;
    }
    r.rate = RateMultiplier();
    r.delay = session_->InputDelay();
    switch (st) {
    case Session::Status::Advanced:
        if (advances == 1) {
            r.kind = TickKind::Run;
            NoteAdvance(local);
        } else {
            r.kind = TickKind::Wait;
        }
        break;
    case Session::Status::Waiting: r.kind = TickKind::Wait; break;
    case Session::Status::Handshaking: r.kind = TickKind::Handshaking; break;
    case Session::Status::Ended:
        EndMatch(EndKind::ConnectionLost, kNoFrame, true, "The connection to the other player was lost.", now);
        r.kind = TickKind::Ended;
        break;
    }
    if (hooks_.sync) {
        hooks_.sync->Poll(now);
        // State sync at the boundary before this frame (seed write on the joiner, sync check on both).
        if (r.kind == TickKind::Run && hooks_.sync->AtBoundary(r.frame, now) == Gate::Hold) {
            held_ = true;
            held_result_ = r;
            r.kind = TickKind::Wait;
        }
    }
    return r;
}

TickKind HostLoop::TickRequests(const Input8& local, std::vector<Request>& out) {
    out.clear();
    const int64_t now = hooks_.now_us();
    now_ = now;
    if (start_us_ < 0) {
        start_us_ = now;
        hs_.Start(now);
    }
    if (phase_ == Phase::Handshake) {
        Pump(now);
        HandshakeStep(now);
        ProcessPeerEnd(now);
        if (phase_ == Phase::Handshake)
            return TickKind::Handshaking;
    }
    if (phase_ == Phase::Ended) {
        Pump(now);
        ProcessPeerEnd(now);
        Resend(now);
        return TickKind::Ended;
    }
    if (HoldNow(now))
        return Ended() ? TickKind::Ended : TickKind::Wait;
    session_->AddLocalInput(LocalPlayer(), local);
    const Session::Status st = session_->AdvanceFrame(now, out);
    if (st == Session::Status::Advanced)
        NoteAdvance(local);
    DrainEvents(now);
    ProcessPeerEnd(now);
    if (!Ended() && st == Session::Status::Ended)
        EndMatch(EndKind::ConnectionLost, kNoFrame, true, "The connection to the other player was lost.", now);
    if (Ended()) {
        out.clear(); // never run requests of a match that is over
        return TickKind::Ended;
    }
    if (st == Session::Status::Handshaking)
        return TickKind::Handshaking;
    // Waiting may still carry a correction (Load + re-runs of frames already run): run it.
    return out.empty() ? TickKind::Wait : TickKind::Run;
}

void HostLoop::SetChecksum(Frame frame, const ChecksumResult& c) {
    if (phase_ != Phase::Session || !session_)
        return;
    const int nreg = std::clamp(c.region_count, 0, kMaxRegions);
    session_->SetChecksum(frame, c.value, std::span<const uint64_t>(c.regions.data(), size_t(nreg)));
}

void HostLoop::Fail(std::string message) {
    const int64_t now = hooks_.now_us();
    now_ = now;
    if (Ended())
        return;
    EndMatch(EndKind::Internal, kNoFrame, false, std::move(message), now);
    send_end_ = true;
    end_code_ = EndCode::Internal;
    for (int k = 0; k < 3; ++k)
        SendEnd(EndCode::Internal, kNoFrame);
    last_end_send_us_ = now;
}

void HostLoop::Poll() {
    const int64_t now = hooks_.now_us();
    now_ = now;
    if (start_us_ < 0) {
        start_us_ = now;
        hs_.Start(now);
    }
    switch (phase_) {
    case Phase::Handshake:
        Pump(now);
        HandshakeStep(now);
        ProcessPeerEnd(now);
        break;
    case Phase::Session:
        session_->Poll(now);
        if (hooks_.sync)
            hooks_.sync->Poll(now);
        DrainEvents(now);
        ProcessPeerEnd(now);
        break;
    case Phase::Ended:
        Pump(now);
        ProcessPeerEnd(now);
        Resend(now);
        break;
    }
}

void HostLoop::SetResimCost(double sim_ms, double budget_ms) {
    if (sim_ms > 0)
        sim_ms_ = sim_ms;
    if (budget_ms > 0)
        budget_ms_ = budget_ms;
    if (session_)
        session_->SetResimCost(sim_ms, budget_ms);
}

void HostLoop::SetPredictionLimit(int frames) {
    limit_ = frames;
    if (session_)
        session_->SetPredictionLimit(frames);
}

void HostLoop::Quit() {
    const int64_t now = hooks_.now_us();
    now_ = now;
    if (Ended())
        return;
    for (int k = 0; k < 3; ++k)
        SendEnd(EndCode::Quit, kNoFrame);
    send_end_ = true;
    end_code_ = EndCode::Quit;
    last_end_send_us_ = now;
    EndMatch(EndKind::LocalQuit, kNoFrame, false, "You left the match.", now);
}

bool HostLoop::HoldNow(int64_t now) {
    if (!hold_.Enabled())
        return false;
    if (hold_next_) {
        hold_next_ = false;
        // this boundary waits one session frame (a tick, or a pad read in resim mode)
        hold_until_us_ = now + (cfg_.frame_ms > 0 ? int64_t(cfg_.frame_ms * 1000.0) : kTickUs);
    }
    if (now >= hold_until_us_)
        return false;
    session_->Poll(now); // keep the network moving while the boundary is held
    DrainEvents(now);
    ProcessPeerEnd(now);
    return true;
}

void HostLoop::NoteAdvance(const Input8& local) {
    const bool same = local == last_local_;
    last_local_ = local;
    if (hold_.Step(session_->FrameOffset(1 - LocalPlayer()), same))
        hold_next_ = true; // the next boundary waits one tick
}

NetStats HostLoop::GetNetStats() {
    NetStats n;
    n.window = cfg_.max_prediction;
    if (phase_ != Phase::Session || !session_)
        return n;
    const Session& s = *session_;
    const SessionStats& st = s.Stats();
    const int remote = 1 - LocalPlayer();
    n.running = s.Running();
    n.delay = s.InputDelay();
    n.ping_ms = s.RttMs(remote);
    n.jitter_ms = s.RttJitterMs(remote);
    n.frames_ahead = s.FrameOffset(remote);
    n.rate = RateMultiplier();
    n.rewinds = st.resims;
    n.avg_depth = st.AvgResimDepth();
    n.max_depth = st.max_resim_depth;
    n.stalls = st.wait_calls;
    n.holds = hold_.Holds();
    n.resends = st.resends;
    n.dropped_inputs = st.dropped_local_inputs;
    n.carried_presses = st.carried_presses;
    const int64_t now = hooks_.now_us();
    const StatSample cur{now, st.resims, st.bytes_sent, st.bytes_received};
    if (stat_samples_.empty() || now - stat_samples_.back().t >= 1'000'000)
        stat_samples_.push_back(cur);
    while (stat_samples_.size() > 2 && now - stat_samples_[1].t >= 60'000'000)
        stat_samples_.erase(stat_samples_.begin());
    const StatSample& old = stat_samples_.front();
    const double sec = double(now - old.t) / 1e6;
    if (sec >= 0.5) {
        n.rewinds_per_min = double(cur.rewinds - old.rewinds) * 60.0 / sec;
        n.kbps_out = double(cur.bytes_out - old.bytes_out) * 8.0 / 1000.0 / sec;
        n.kbps_in = double(cur.bytes_in - old.bytes_in) * 8.0 / 1000.0 / sec;
    }
    return n;
}

std::string HostLoop::NetStatsLine() {
    const NetStats n = GetNetStats();
    if (!n.running)
        return {};
    char b[256];
    std::snprintf(b, sizeof b,
                  "ahead %+.1f f | %.1f rewinds/min | depth %.1f avg %d max | %llu stalls | %.1f/%.1f kbps | ping %d ms "
                  "jitter %d ms",
                  n.frames_ahead, n.rewinds_per_min, n.avg_depth, n.max_depth, (unsigned long long)n.stalls,
                  n.kbps_out, n.kbps_in, int(std::lround(n.ping_ms)), int(std::lround(n.jitter_ms)));
    return b;
}

void HostLoop::SuggestLocal(const Input8& pad) {
    if (phase_ == Phase::Session && session_)
        session_->SuggestLocalInput(LocalPlayer(), pad, hooks_.now_us());
}

void HostLoop::ResendUnacked() {
    if (phase_ == Phase::Session && session_)
        session_->ResendDue(hooks_.now_us());
}

double HostLoop::FrameOffset() const {
    if (phase_ != Phase::Session || !session_)
        return 0.0;
    return session_->FrameOffset(1 - (cfg_.info.role == Role::Host ? 0 : 1));
}

double HostLoop::RateMultiplier() const {
    return (phase_ == Phase::Session && session_) ? 1.0 + session_->ClockRateAdjust() : 1.0;
}

HostLoopStatus HostLoop::Status() const {
    HostLoopStatus s;
    s.running = phase_ == Phase::Session && session_ && session_->Running();
    s.interrupted = interrupted_;
    s.rate = RateMultiplier();
    if (session_) {
        s.delay = session_->InputDelay();
        s.ping_ms = session_->RttMs(1 - (cfg_.info.role == Role::Host ? 0 : 1));
        s.frame = session_->CurrentFrame();
        s.confirmed = session_->ConfirmedFrame();
    }
    return s;
}

std::string HostLoop::StatusLine() const {
    char mode[64];
    if (cfg_.max_prediction > 0 && phase_ == Phase::Session && session_ && session_->PredictionLimit() == 0)
        // resim mode before the fight clock runs (or while drained): every frame waits for both inputs
        std::snprintf(mode, sizeof mode, "Resim window %d, lockstep now", cfg_.max_prediction);
    else if (cfg_.max_prediction > 0)
        std::snprintf(mode, sizeof mode, "Resim window %d", cfg_.max_prediction);
    else
        std::snprintf(mode, sizeof mode, "Delay-based");
    if (phase_ == Phase::Handshake)
        return std::string(mode) + " - connecting";
    if (phase_ == Phase::Ended)
        return std::string(mode) + " - match ended";
    const HostLoopStatus s = Status();
    if (!s.running)
        return std::string(mode) + " - connecting";
    char b[128];
    std::snprintf(b, sizeof b, "%s - delay %d - %d ms - %s", mode, s.delay, int(std::lround(s.ping_ms)),
                  s.interrupted ? "connection interrupted" : "sync OK");
    return b;
}

std::string HostLoop::PlayerLine(std::string_view path_words) const {
    // Player words only (no method names, no delay or sync jargon); StatusLine keeps the long form for the log.
    const std::string who = LocalPlayer() == 0 ? "You are player 1 (host)" : "You are player 2";
    if (phase_ == Phase::Ended)
        return "Match ended";
    const HostLoopStatus s = Status();
    if (phase_ == Phase::Handshake || !s.running)
        return "Waiting for the other player - " + who;
    if (s.interrupted)
        return "Connection interrupted, waiting - " + who;
    std::string line = "Connected";
    if (!path_words.empty())
        line += ", " + std::string(path_words);
    return line + " - " + who;
}

} // namespace JStars::Net
