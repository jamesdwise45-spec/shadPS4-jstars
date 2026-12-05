// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "session.h"

#include <algorithm>
#include <cmath>

#include "hash.h"

namespace JStars::Netcore {

namespace {
uint32_t Ts32(int64_t us) { return uint32_t(uint64_t(us)); }
bool SeqNewer(uint8_t a, uint8_t b) { return int8_t(uint8_t(a - b)) > 0; }
constexpr int kRelayLag = 3;
} // namespace

void Session::Rtt::Add(double ms) {
    s[size_t(head)] = float(ms);
    head = (head + 1) % int(s.size());
    n = std::min(n + 1, int(s.size()));
    srtt = (n == 1) ? ms : srtt + (ms - srtt) / 8.0;
}

double Session::Rtt::Pct(int pct, int last) const {
    const int m = std::min(n, last);
    if (m <= 0)
        return 0.0;
    std::array<float, 32> v{};
    for (int i = 0; i < m; ++i)
        v[size_t(i)] = s[size_t((head - 1 - i + int(s.size()) * 2) % int(s.size()))];
    std::sort(v.begin(), v.begin() + m);
    int idx = int(std::ceil(pct / 100.0 * m)) - 1;
    idx = std::clamp(idx, 0, m - 1);
    return v[size_t(idx)];
}

Session::Session(const SessionConfig& cfg, Transport& transport, DelayPolicy* policy) : cfg_(cfg), tr_(transport) {
    cfg_.num_players = std::clamp(cfg_.num_players, 1, kMaxPlayers);
    cfg_.num_peers = std::clamp(cfg_.num_peers, 2, kMaxPeers);
    cfg_.local_peer = std::clamp(cfg_.local_peer, 0, cfg_.num_peers - 1);
    cfg_.num_spectators = std::clamp(cfg_.num_spectators, 0, kMaxSpectators);
    cfg_.max_prediction = std::clamp(cfg_.max_prediction, 0, kMaxPredictionLimit);
    cfg_.min_delay = std::clamp(cfg_.min_delay, 0, kMaxDelayLimit);
    cfg_.max_delay = std::clamp(cfg_.max_delay, cfg_.min_delay, kMaxDelayLimit);
    cfg_.initial_delay = std::clamp(cfg_.initial_delay, cfg_.min_delay, cfg_.max_delay);
    cfg_.lockstep_max_delay = cfg_.lockstep_max_delay > 0
                                  ? std::clamp(cfg_.lockstep_max_delay, cfg_.max_delay, kMaxDelayLimit)
                                  : cfg_.max_delay;
    if (!(cfg_.frame_ms > 0))
        cfg_.frame_ms = kTickMs;
    cfg_.checksum_interval = std::clamp(cfg_.checksum_interval, 1, 1024);
    cfg_.delay_eval_frames = std::max(1, cfg_.delay_eval_frames);
    cfg_.sparse_max_gap = std::max(1, cfg_.sparse_max_gap);
    limit_ = cfg_.max_prediction;
    cfg_.checkpoint_stride = std::clamp(cfg_.checkpoint_stride, 1, kHistRing / 4);
    if (!policy)
        own_policy_ = std::make_unique<DefaultDelayPolicy>();
    policy_ = policy ? policy : own_policy_.get();
    policy_->Reset(cfg_.initial_delay);

    tag_ = uint32_t(Mix64(cfg_.session_id ^ 0x5EED));
    manifest_hash_ = cfg_.manifest.Hash();
    uint64_t ch = Mix64(cfg_.session_id);
    ch = HashCombine(ch, uint64_t(cfg_.num_players));
    ch = HashCombine(ch, uint64_t(cfg_.num_peers));
    for (int i = 0; i < cfg_.num_peers; ++i)
        ch = HashCombine(ch, cfg_.peers[size_t(i)].players_mask);
    ch = HashCombine(ch, uint64_t(cfg_.initial_delay));
    ch = HashCombine(ch, uint64_t(cfg_.min_delay) | (uint64_t(cfg_.max_delay) << 8));
    if (cfg_.lockstep_max_delay != cfg_.max_delay) // both PCs must accept the same delay range (hash unchanged when unused)
        ch = HashCombine(ch, uint64_t(cfg_.lockstep_max_delay) << 16);
    ch = HashCombine(ch, uint64_t(cfg_.max_prediction));
    ch = HashCombine(ch, uint64_t(cfg_.checksum_interval));
    config_hash_ = ch;

    local_mask_ = cfg_.peers[size_t(cfg_.local_peer)].players_mask;
    for (int p = 0; p < kMaxPlayers; ++p) {
        inputs_[size_t(p)].Reset(cfg_.initial_delay - 1);
        last_stamped_[size_t(p)] = cfg_.initial_delay - 1;
        sug_out_from_[size_t(p)] = kNoFrame;
        sug_in_from_[size_t(p)] = kNoFrame;
        resolve_from_[size_t(p)] = 0;
        agreed_leave_[size_t(p)] = kFrameMax;
        votes_[size_t(p)].fill(kFrameMax);
    }
    recs_.resize(kRecRing);
    hist_.resize(kHistRing);
    slots_.assign(size_t(SlotCount()), kNoFrame);
    for (int i = 0; i < cfg_.num_peers; ++i) {
        Remote& r = peers_[size_t(i)];
        r.address = cfg_.peers[size_t(i)].address;
        r.players_mask = cfg_.peers[size_t(i)].players_mask;
        r.ack.fill(cfg_.initial_delay - 1);
    }
    for (int i = 0; i < cfg_.num_spectators; ++i)
        specs_[size_t(i)].address = cfg_.spectator_addresses[size_t(i)];
    delay_ = delay_target_ = cfg_.initial_delay;
    sync_.Configure(cfg_.time_sync_params, cfg_.time_sync);
    in_pkt_ = std::make_unique<Proto::Packet>();
    out_pkt_ = std::make_unique<Proto::Packet>();
}

Session::~Session() = default;

// ---------------------------------------------------------------------------------------------------------------- host API

void Session::AddLocalInput(int player, const Input8& in) {
    if (player >= 0 && player < cfg_.num_players && IsLocalPlayer(player))
        staged_[size_t(player)] = in;
}

void Session::Poll(int64_t now_us) {
    now_ = now_us;
    if (start_us_ < 0)
        start_us_ = now_us;
    if (state_ == State::Ended) {
        int from = 0;
        for (int i = 0; i < 256 && tr_.Receive(from, rx_.data(), rx_.size()) >= 0; ++i) {
        }
        return;
    }
    Receive();
    if (state_ == State::Handshaking) {
        HandshakeStep();
        return;
    }
    if (state_ != State::Running)
        return;
    Timeouts();
    if (state_ != State::Running)
        return;
    if (Coordinator() == cfg_.local_peer)
        ProcessLeaves();
    ResolvePredictions();
    Finalize();
    DesyncStep();
    SendAll(false);
}

Session::Status Session::AdvanceFrame(int64_t now_us, std::vector<Request>& out) {
    Poll(now_us);
    if (state_ == State::Ended)
        return Status::Ended;
    if (state_ == State::Handshaking)
        return Status::Handshaking;
    SynchronizeState(out);
    if (state_ != State::Running)
        return Status::Ended;
    const Frame rc = RemoteConfirmed();
    if (rc != kFrameMax && cur_ - rc > limit_) {
        ++stats_.wait_calls;
        return Status::Waiting;
    }
    ApplyDelayChange();
    StampLocalInputs();
    EmitFrame(out, false);
    last_adv_us_ = now_us;
    const bool eval_tick = cur_ % cfg_.delay_eval_frames == 0;
    if (eval_tick)
        my_depth_avg_ = eval_resims_ ? double(eval_resim_) / double(eval_resims_) : 0.0;
    if (Coordinator() == cfg_.local_peer) {
        // fast_arm_drop: prediction just turned on here; decide the drop now (every frame until it can be scheduled)
        if (eval_tick || arm_drop_due_)
            EvaluateDelay();
    } else {
        arm_drop_due_ = false; // only the coordinator decides; the others just keep the presses of the drop
    }
    if (eval_tick)
        eval_resims_ = eval_resim_ = 0;
    for (auto& r : peers_)
        r.resends_this_frame = 0; // a new frame's packet goes out now: the resend budget starts again
    SendAll(true);
    return Status::Advanced;
}

void Session::SynchronizeState(std::vector<Request>& out) {
    if (state_ != State::Running)
        return;
    ResolvePredictions();
    if (first_incorrect_ >= cur_) {
        first_incorrect_ = kFrameMax;
        return;
    }
    const Frame target = first_incorrect_;
    Frame best = kNoFrame;
    int bslot = -1;
    for (int s = 0; s < SlotCount(); ++s)
        if (slots_[size_t(s)] != kNoFrame && slots_[size_t(s)] <= target && slots_[size_t(s)] > best) {
            best = slots_[size_t(s)];
            bslot = s;
        }
    if (bslot < 0) {
        End(EndReason::Internal); // a correction with no saved state to return to: a bug, never silently ignored
        return;
    }
    Request r;
    r.kind = RequestKind::Load;
    r.frame = best;
    r.slot = bslot;
    r.num_players = uint8_t(cfg_.num_players);
    out.push_back(r);
    ++stats_.loads;
    for (auto& s : slots_)
        if (s > best)
            s = kNoFrame;
    const int depth = cur_ - best;
    ++stats_.resims;
    ++eval_resims_;
    eval_resim_ += uint64_t(depth);
    stats_.max_resim_depth = std::max(stats_.max_resim_depth, depth);
    const Frame end = cur_;
    first_incorrect_ = kFrameMax;
    cur_ = best;
    while (cur_ < end)
        EmitFrame(out, true);
}

void Session::SetPredictionLimit(int frames) {
    const int before = limit_;
    limit_ = std::clamp(frames, 0, cfg_.max_prediction);
    if (limit_ == 0) {
        arm_drop_due_ = false;
        keep_arm_until_ = -1;
    } else if (before == 0 && cfg_.fast_arm_drop) {
        // the resim arm (each PC calls this when its own anchor save lands, so the PCs may arm a few frames apart):
        // the coordinator schedules the drop to the armed need now; a lowering that applies within the next 600
        // frames keeps its dropped presses (that drop). A PC that has not armed yet when the drop applies keeps them
        // too (ApplyDelayChange: still in lockstep).
        arm_drop_due_ = true;
        keep_arm_until_ = cur_ + 600;
    }
}

void Session::SetChecksum(Frame frame, uint64_t value, std::span<const uint64_t> regions) {
    if (frame < 0)
        return;
    FrameRec& rec = Rec(frame);
    if (rec.frame != frame)
        return;
    rec.cs = value;
    rec.cs_valid = true;
    rec.nreg = uint8_t(std::min<size_t>(regions.size(), kMaxRegions));
    for (int i = 0; i < rec.nreg; ++i)
        rec.reg[size_t(i)] = regions[size_t(i)];
}

void Session::Leave(int64_t now_us) {
    now_ = now_us;
    if (state_ == State::Ended)
        return;
    if (state_ == State::Running) {
        leaving_ = true;
        bye_frame_ = cur_;
        for (int k = 0; k < 3; ++k)
            for (int i = 0; i < cfg_.num_peers; ++i)
                if (i != cfg_.local_peer && !peers_[size_t(i)].gone)
                    SendGame(i);
    }
    End(EndReason::LocalLeave);
}

bool Session::PopEvent(Event& e) {
    if (events_.empty())
        return false;
    e = events_.front();
    events_.pop_front();
    return true;
}

double Session::ClockRateAdjust() const { return state_ == State::Running ? sync_.ClockRateAdjust() : 0.0; }

Frame Session::ConfirmedFrame() const {
    Frame m = kFrameMax;
    for (int p = 0; p < cfg_.num_players; ++p)
        m = std::min(m, inputs_[size_t(p)].Frontier());
    return m;
}

bool Session::ConfirmedInput(Frame f, int player, Input8& out) const {
    if (player < 0 || player >= cfg_.num_players)
        return false;
    return inputs_[size_t(player)].Get(f, out);
}

double Session::RttMs(int peer) const {
    if (peer < 0 || peer >= cfg_.num_peers || peer == cfg_.local_peer)
        return 0;
    return peers_[size_t(peer)].rtt.srtt;
}

double Session::RttJitterMs(int peer) const {
    if (peer < 0 || peer >= cfg_.num_peers || peer == cfg_.local_peer)
        return 0;
    const Rtt& r = peers_[size_t(peer)].rtt;
    return r.Pct(90, 32) - r.Pct(10, 32);
}

uint64_t Session::ChainAt(Frame f) const {
    const HistEntry* h = Hist(f);
    return h ? h->chain : 0;
}

void Session::FinalizedChecksums(Frame from, std::vector<std::pair<Frame, uint64_t>>& out) const {
    if (last_check_ < 0)
        return;
    const int I = cfg_.checksum_interval;
    const int last_k = last_check_ / I;
    int k = std::max(0, last_k - kHistRing + 1);
    if (from > 0)
        k = std::max(k, (from + I - 1) / I);
    for (; k <= last_k; ++k) {
        const HistEntry& e = hist_[size_t(k % kHistRing)];
        if (e.frame == k * I)
            out.emplace_back(e.frame, e.cs);
    }
}

// ---------------------------------------------------------------------------------------------------------------- internals

int Session::Coordinator() const {
    for (int i = 0; i < cfg_.num_peers; ++i)
        if (i == cfg_.local_peer || !peers_[size_t(i)].gone)
            return i;
    return cfg_.local_peer;
}

Frame Session::RemoteConfirmed() const {
    Frame m = kFrameMax;
    for (int p = 0; p < cfg_.num_players; ++p)
        if (!IsLocalPlayer(p))
            m = std::min(m, inputs_[size_t(p)].Frontier());
    return m;
}

double Session::LocalPos(int64_t now) const {
    if (state_ != State::Running)
        return 0.0;
    const double period = double(kTickUs) / (1.0 + sync_.ClockRateAdjust());
    const double frac = std::clamp(double(now - last_adv_us_) / period, 0.0, 1.0);
    return double(cur_) + frac;
}

const Session::HistEntry* Session::Hist(Frame f) const {
    const int I = cfg_.checksum_interval;
    if (f < 0 || f % I != 0)
        return nullptr;
    const HistEntry& e = hist_[size_t((f / I) % kHistRing)];
    return e.frame == f ? &e : nullptr;
}

double Session::WorstRttP90() const {
    double w = 0;
    for (int i = 0; i < cfg_.num_peers; ++i) {
        if (i == cfg_.local_peer || peers_[size_t(i)].gone)
            continue;
        const Remote& r = peers_[size_t(i)];
        w = std::max(w, r.rtt.Pct(90));
        w = std::max(w, double(r.rep_rtt_p90));
    }
    return w;
}

void Session::EmitFrame(std::vector<Request>& out, bool resim) {
    const Frame f = cur_;
    FrameRec& rec = Rec(f);
    rec.frame = f;
    rec.predicted = 0;
    rec.cs_valid = false;
    rec.nreg = 0;
    for (int p = 0; p < cfg_.num_players; ++p) {
        Input8 in;
        if (inputs_[size_t(p)].Get(f, in)) {
            rec.in[size_t(p)] = in;
        } else {
            const Frame sf = sug_in_from_[size_t(p)];
            if (cfg_.suggestions && sf != kNoFrame && sf > inputs_[size_t(p)].Contiguous() && f >= sf) {
                rec.in[size_t(p)] = sug_in_[size_t(p)]; // the other PC's pad already shows this
                ++stats_.suggested_predictions;
            } else {
                rec.in[size_t(p)] = inputs_[size_t(p)].Pred().Predict(f, cfg_.prediction);
            }
            rec.predicted = uint8_t(rec.predicted | (1u << p));
        }
    }
    bool save;
    if (cfg_.save_mode == SaveMode::EveryFrame) {
        save = true;
    } else {
        // Sparse: a correction always returns to a frame after the confirmed frame C. Keep one saved state no older than
        // C: save the current frame only when it is predicted AND the newest save is already at or behind C (so it may
        // soon be the only one left that is not newer than every possible correction target). Frames simulated with
        // confirmed inputs only are never saved: nothing can return to them.
        // A gap cap (sparse_max_gap) bounds how far a correction can have to go back.
        Frame newest = kNoFrame;
        for (const Frame s : slots_)
            newest = std::max(newest, s);
        save = rec.predicted != 0 && first_incorrect_ > f &&
               (newest <= ConfirmedFrame() || f - newest >= cfg_.sparse_max_gap);
    }
    // Slot choice: reuse the slot holding f; else an empty one; else evict the oldest slot that is not the fallback
    // (the newest save at or before the confirmed frame + 1, which every possible correction can return to).
    int slot = -1;
    {
        const Frame c1 = ConfirmedFrame() == kFrameMax ? kFrameMax : ConfirmedFrame() + 1;
        int fallback = -1, empty = -1, oldest = -1;
        for (int i = 0; i < SlotCount(); ++i) {
            const Frame s = slots_[size_t(i)];
            if (s == f)
                slot = i;
            if (s == kNoFrame) {
                if (empty < 0)
                    empty = i;
                continue;
            }
            if (s <= c1 && (fallback < 0 || s > slots_[size_t(fallback)]))
                fallback = i;
        }
        for (int i = 0; i < SlotCount(); ++i)
            if (slots_[size_t(i)] != kNoFrame && i != fallback &&
                (oldest < 0 || slots_[size_t(i)] < slots_[size_t(oldest)]))
                oldest = i;
        if (slot < 0)
            slot = empty >= 0 ? empty : oldest;
        if (slot < 0)
            slot = 0;
    }
    if (save && slots_[size_t(slot)] != f) {
        Request r;
        r.kind = RequestKind::Save;
        r.frame = f;
        r.slot = slot;
        r.num_players = uint8_t(cfg_.num_players);
        out.push_back(r);
        slots_[size_t(slot)] = f;
        ++stats_.saves;
    }
    Request a;
    a.kind = RequestKind::Advance;
    a.frame = f;
    a.resim = resim;
    a.num_players = uint8_t(cfg_.num_players);
    a.inputs = rec.in;
    out.push_back(a);
    if (f % cfg_.checksum_interval == 0) {
        Request c;
        c.kind = RequestKind::Checksum;
        c.frame = f;
        c.num_players = uint8_t(cfg_.num_players);
        out.push_back(c);
        ++stats_.checksums;
    }
    cur_ = f + 1;
    if (resim)
        ++stats_.resim_frames;
    else
        ++stats_.frames;
}

void Session::StampLocalInputs() {
    for (int p = 0; p < cfg_.num_players; ++p) {
        if (!IsLocalPlayer(p))
            continue;
        const Frame target = cur_ + delay_;
        Frame& last = last_stamped_[size_t(p)];
        if (target <= last) {
            ++stats_.dropped_local_inputs;
            if (cfg_.keep_dropped_presses || cur_ <= keep_drop_until_) {
                // Presses not held in the newest stamped frame would be lost: carry them.
                Input8 prev{};
                inputs_[size_t(p)].Get(last, prev);
                const uint16_t fresh = uint16_t(staged_[size_t(p)].buttons & ~prev.buttons);
                if (fresh != 0) {
                    carry_buttons_[size_t(p)] = uint16_t(carry_buttons_[size_t(p)] | fresh);
                    ++stats_.carried_presses;
                }
            }
            continue;
        }
        for (Frame g = last + 1; g <= target; ++g) {
            Input8 in = staged_[size_t(p)];
            if (g == last + 1 && carry_buttons_[size_t(p)] != 0) {
                in.buttons = uint16_t(in.buttons | carry_buttons_[size_t(p)]);
                carry_buttons_[size_t(p)] = 0;
            }
            inputs_[size_t(p)].Confirm(g, in);
        }
        last = target;
    }
}

void Session::ApplyDelayChange() {
    if (delay_pending_ && cur_ >= delay_pending_frame_) {
        delay_pending_ = false;
        if (delay_pending_value_ != delay_) {
            if (delay_pending_value_ < delay_ && (cur_ <= keep_arm_until_ || (cfg_.fast_arm_drop && limit_ == 0))) {
                // the arm drop (on this PC armed shortly before, or not armed yet): the next (old - new) frames are
                // already stamped; carry presses made in them
                keep_drop_until_ = cur_ + (delay_ - delay_pending_value_) - 1;
                keep_arm_until_ = -1;
            }
            delay_ = delay_pending_value_;
            ++stats_.delay_changes;
            Event e;
            e.kind = EventKind::DelayChanged;
            e.frame = cur_;
            e.value = delay_;
            Push(e);
        }
    }
}

void Session::EvaluateDelay() {
    if (!cfg_.adaptive_delay || cur_ < 60 || delay_pending_)
        return;
    const bool lower_now = arm_drop_due_;
    arm_drop_due_ = false;
    DelayInputs in;
    double p50 = 0, depth = my_depth_avg_;
    bool any_remote_resim = false;
    for (int i = 0; i < cfg_.num_peers; ++i) {
        if (i == cfg_.local_peer || peers_[size_t(i)].gone)
            continue;
        const Remote& r = peers_[size_t(i)];
        if (r.rtt.n > 0)
            in.have_rtt = true;
        p50 = std::max(p50, r.rtt.Pct(50));
        depth = std::max(depth, r.rep_depth_x16 / 16.0);
        any_remote_resim |= r.rep_depth_x16 > 0;
    }
    in.rtt_p50_ms = p50;
    in.rtt_p90_ms = WorstRttP90();
    in.resim_depth_avg = depth;
    in.resims = int(eval_resims_) + (any_remote_resim ? 1 : 0);
    in.sim_ms = cfg_.sim_ms;
    in.budget_ms = cfg_.resim_budget_ms;
    in.current = delay_target_;
    in.lo = cfg_.min_delay;
    // In lockstep the delay is the only cover for the trip: allow the lockstep cap. Armed, max_delay again.
    in.hi = limit_ == 0 ? cfg_.lockstep_max_delay : cfg_.max_delay;
    in.frame_ms = cfg_.frame_ms;
    in.lower_now = lower_now;
    // The prediction this PC actually allows now: 0 while held in lockstep (resim not armed yet, a drain). The policy
    // counts that many frames as covered by prediction, so in lockstep the delay must cover the whole trip, or every
    // frame waits a round trip (about 7 fps at 60 ms). Only the coordinator decides; the change is carried to every
    // PC and applied at the agreed frame, so this local value never splits the PCs.
    in.max_prediction = std::min(cfg_.max_prediction, limit_);
    in.now_us = now_;
    in.frame = cur_;
    const int want = std::clamp(policy_->Decide(in), cfg_.min_delay, in.hi);
    if (want == delay_target_)
        return;
    delay_seq_ = uint8_t(delay_seq_ + 1);
    if (delay_seq_ == 0)
        delay_seq_ = 1;
    const int lead = std::max(10, int(std::ceil(in.rtt_p90_ms / cfg_.frame_ms)) + 6);
    delay_pending_ = true;
    delay_pending_frame_ = cur_ + lead;
    delay_pending_value_ = want;
    delay_target_ = want;
}

void Session::ResolvePredictions() {
    for (int p = 0; p < cfg_.num_players; ++p) {
        const Frame fr = std::min(inputs_[size_t(p)].Frontier(), cur_ - 1);
        Frame& from = resolve_from_[size_t(p)];
        for (Frame f = std::max(from, cur_ - kRecRing + 1); f <= fr; ++f) {
            FrameRec& rec = Rec(f);
            const uint8_t bit = uint8_t(1u << p);
            if (rec.frame != f || !(rec.predicted & bit))
                continue;
            Input8 actual;
            if (!inputs_[size_t(p)].Get(f, actual))
                continue;
            rec.predicted = uint8_t(rec.predicted & ~bit);
            ++stats_.predicted_inputs;
            // The aux byte (voice-line agreement, read only from confirmed frames) never needs a re-run, nor does a
            // difference in pad fields the game does not read (pad_mask.h).
            const Input8& predicted = rec.in[size_t(p)];
            if (!SameForGame(actual, predicted, cfg_.pad_mask)) {
                ++stats_.mispredicted_inputs;
                first_incorrect_ = std::min(first_incorrect_, f);
            } else if (!SameForGame(actual, predicted, PadMask::Exact)) {
                ++stats_.masked_predictions;
            }
        }
        if (fr + 1 > from)
            from = fr + 1;
    }
}

void Session::Finalize() {
    const Frame limit = std::min({ConfirmedFrame(), cur_ - 1, first_incorrect_ - 1});
    const int I = cfg_.checksum_interval;
    while (last_final_ < limit) {
        const Frame f = last_final_ + 1;
        const FrameRec& rec = Rec(f);
        if (rec.frame != f || rec.predicted != 0)
            break;
        if (f % I == 0) {
            if (!rec.cs_valid)
                break;
            chain_ = ChainHash(chain_, f, rec.cs);
            HistEntry& h = hist_[size_t((f / I) % kHistRing)];
            h.frame = f;
            h.cs = rec.cs;
            h.chain = chain_;
            h.nreg = rec.nreg;
            h.reg = rec.reg;
            last_check_ = f;
        }
        last_final_ = f;
    }
}

void Session::DesyncStep() {
    const int I = cfg_.checksum_interval;
    for (int i = 0; i < cfg_.num_peers; ++i) {
        if (i == cfg_.local_peer)
            continue;
        Remote& r = peers_[size_t(i)];
        if (r.gone || r.reported)
            continue;
        if (!r.desync) {
            Frame first_bad = kFrameMax;
            for (const auto& c : r.rchecks) {
                if (c.frame == kNoFrame || c.frame <= r.agreed || c.frame > last_check_)
                    continue;
                const HistEntry* h = Hist(c.frame);
                if (!h)
                    continue;
                if (h->chain != c.chain)
                    first_bad = std::min(first_bad, c.frame);
            }
            for (const auto& c : r.rchecks) {
                if (c.frame == kNoFrame || c.frame <= r.agreed || c.frame >= first_bad || c.frame > last_check_)
                    continue;
                const HistEntry* h = Hist(c.frame);
                if (h && h->chain == c.chain && c.frame > r.agreed) {
                    r.agreed = c.frame;
                    ++stats_.checkpoints_agreed;
                    stats_.agreed_frame = std::max(stats_.agreed_frame, c.frame);
                }
            }
            if (first_bad != kFrameMax) {
                r.desync = true;
                r.exact = true;
                r.lo_k = r.agreed < 0 ? -1 : r.agreed / I;
                r.hi_k = first_bad / I;
                r.have_hi_answer = false;
                r.query = kNoFrame;
            }
        }
        if (!r.desync || r.query != kNoFrame)
            continue;
        const int oldest_k = last_check_ / I - kHistRing + 2;
        if (r.lo_k < oldest_k - 1) {
            r.lo_k = oldest_k - 1;
            r.exact = false;
        }
        if (r.hi_k - r.lo_k > 1) {
            r.query = ((r.lo_k + r.hi_k) / 2) * I;
            ++stats_.desync_queries;
        } else if (r.have_hi_answer && r.hi_answer.frame == r.hi_k * I) {
            const Frame f = r.hi_k * I;
            const HistEntry* h = Hist(f);
            Event e;
            e.kind = EventKind::Desync;
            e.peer = i;
            e.frame = f;
            e.exact = r.exact && !r.hi_answer.missing;
            e.local_value = h ? h->cs : 0;
            e.remote_value = r.hi_answer.checksum;
            if (h) {
                e.region_count = std::min<int>(h->nreg, r.hi_answer.num_regions);
                for (int k = 0; k < e.region_count; ++k) {
                    e.local_regions[size_t(k)] = h->reg[size_t(k)];
                    e.remote_regions[size_t(k)] = r.hi_answer.regions[size_t(k)];
                    if (e.region < 0 && h->reg[size_t(k)] != r.hi_answer.regions[size_t(k)])
                        e.region = k;
                }
            }
            Push(e);
            r.reported = true;
        } else {
            r.query = r.hi_k * I;
            ++stats_.desync_queries;
        }
    }
}

void Session::ProcessLeaves() {
    for (int p = 0; p < cfg_.num_players; ++p) {
        if (agreed_leave_[size_t(p)] != kFrameMax || IsLocalPlayer(p))
            continue;
        if (votes_[size_t(p)][size_t(cfg_.local_peer)] == kFrameMax)
            continue; // this PC has not given up on the owner yet
        int owner = -1;
        for (int i = 0; i < cfg_.num_peers; ++i)
            if ((peers_[size_t(i)].players_mask >> p) & 1)
                owner = i;
        bool all = true;
        Frame mx = kNoFrame;
        for (int i = 0; i < cfg_.num_peers; ++i) {
            if (i == owner)
                continue;
            const bool alive = (i == cfg_.local_peer) || !peers_[size_t(i)].gone;
            const Frame v = votes_[size_t(p)][size_t(i)];
            if (alive && v == kFrameMax) {
                all = false;
                break;
            }
            if (v != kFrameMax)
                mx = std::max(mx, v);
        }
        if (all)
            ApplyLeave(p, mx + 1);
    }
}

void Session::ApplyLeave(int player, Frame f) {
    if (player < 0 || player >= cfg_.num_players || agreed_leave_[size_t(player)] != kFrameMax)
        return;
    if (IsLocalPlayer(player)) {
        End(EndReason::AllPeersLeft); // the others gave up on this PC
        return;
    }
    agreed_leave_[size_t(player)] = f;
    if (inputs_[size_t(player)].Contiguous() >= f) {
        ++stats_.leave_conflicts;
        if (f < cur_)
            first_incorrect_ = std::min(first_incorrect_, f);
    }
    inputs_[size_t(player)].SetLeftFrom(f);
    Event e;
    e.kind = EventKind::PlayerLeft;
    e.player = player;
    e.frame = f;
    Push(e);
}

void Session::MarkGone(int peer) {
    Remote& r = peers_[size_t(peer)];
    if (r.gone)
        return;
    r.gone = true;
    sync_.Remove(peer);
    if (!r.interrupted) {
        r.interrupted = true;
        Event e;
        e.kind = EventKind::PeerInterrupted;
        e.peer = peer;
        Push(e);
    }
    for (int p = 0; p < cfg_.num_players; ++p)
        if ((r.players_mask >> p) & 1)
            votes_[size_t(p)][size_t(cfg_.local_peer)] = inputs_[size_t(p)].Contiguous();
    int alive = 0;
    for (int i = 0; i < cfg_.num_peers; ++i)
        if (i != cfg_.local_peer && !peers_[size_t(i)].gone)
            ++alive;
    if (alive == 0)
        End(EndReason::AllPeersLeft);
}

void Session::End(EndReason why) {
    if (state_ == State::Ended)
        return;
    state_ = State::Ended;
    Event e;
    e.kind = EventKind::SessionEnded;
    e.reason = why;
    Push(e);
}

void Session::Timeouts() {
    for (int i = 0; i < cfg_.num_peers; ++i) {
        if (i == cfg_.local_peer)
            continue;
        Remote& r = peers_[size_t(i)];
        if (r.gone)
            continue;
        const int64_t idle = now_ - r.last_recv;
        if (!r.interrupted && idle > int64_t(cfg_.interrupt_ms) * 1000) {
            r.interrupted = true;
            Event e;
            e.kind = EventKind::PeerInterrupted;
            e.peer = i;
            Push(e);
        }
        if (idle > int64_t(cfg_.disconnect_ms) * 1000)
            MarkGone(i);
    }
}

void Session::HandshakeStep() {
    bool all = true;
    for (int i = 0; i < cfg_.num_peers; ++i)
        if (i != cfg_.local_peer && !(peers_[size_t(i)].hello && peers_[size_t(i)].has_mine))
            all = false;
    if (all) {
        state_ = State::Running;
        last_adv_us_ = now_;
        for (int i = 0; i < cfg_.num_peers; ++i)
            peers_[size_t(i)].last_recv = now_;
        Event e;
        e.kind = EventKind::Synchronized;
        Push(e);
        SendAll(true);
        return;
    }
    if (now_ - last_hello_us_ >= 100'000) {
        last_hello_us_ = now_;
        for (int i = 0; i < cfg_.num_peers; ++i)
            if (i != cfg_.local_peer)
                SendHello(i);
    }
    if (now_ - start_us_ > int64_t(cfg_.handshake_timeout_ms) * 1000)
        End(EndReason::HandshakeTimeout);
}

// ---------------------------------------------------------------------------------------------------------------- receive

void Session::Receive() {
    int from = -1;
    for (int i = 0; i < 512; ++i) {
        const int n = tr_.Receive(from, rx_.data(), rx_.size());
        if (n < 0)
            break;
        arrival_ = now_;
        if (cfg_.arrival_time) {
            const int64_t at = tr_.LastArrivalUs();
            if (at >= 0 && at <= now_ && now_ - at < 1'000'000)
                arrival_ = at;
        }
        HandlePacket(from, rx_.data(), size_t(n));
        if (state_ == State::Ended)
            break;
    }
}

void Session::HandlePacket(int from, const uint8_t* data, size_t n) {
    ++stats_.packets_received;
    stats_.bytes_received += n;
    Proto::Packet& pk = *in_pkt_;
    const Proto::ParseError err = Proto::Decode(std::span<const uint8_t>(data, n), pk);
    int peer = -1, spec = -1;
    for (int i = 0; i < cfg_.num_peers; ++i)
        if (i != cfg_.local_peer && peers_[size_t(i)].address == from)
            peer = i;
    for (int i = 0; i < cfg_.num_spectators; ++i)
        if (specs_[size_t(i)].address == from)
            spec = i;
    if (err == Proto::ParseError::BadVersion && pk.header.type == Proto::Type::Hello && peer >= 0 &&
        state_ == State::Handshaking) {
        SendReject(from, uint8_t(cfg_.local_peer), Proto::RejectReason::Version);
        End(EndReason::VersionMismatch);
        return;
    }
    if (err != Proto::ParseError::Ok || pk.header.session_tag != tag_) {
        ++stats_.bad_packets;
        return;
    }
    if (peer >= 0) {
        if (pk.header.sender != peer) {
            ++stats_.bad_packets;
            return;
        }
        switch (pk.header.type) {
        case Proto::Type::Hello: HandleHello(peer, pk.hello); break;
        case Proto::Type::Reject:
            if (state_ == State::Handshaking) {
                switch (pk.reject.reason) {
                case Proto::RejectReason::Version: End(EndReason::VersionMismatch); break;
                case Proto::RejectReason::Manifest: End(EndReason::ManifestMismatch); break;
                case Proto::RejectReason::Determinism: End(EndReason::DeterminismMismatch); break;
                default: End(EndReason::ConfigMismatch); break;
                }
            }
            break;
        case Proto::Type::Game: HandleGame(peer, pk.game); break;
        default: ++stats_.bad_packets; break;
        }
    } else if (spec >= 0 && pk.header.type == Proto::Type::SpecAck) {
        HandleSpecAck(spec, pk.spec_ack);
    } else {
        ++stats_.bad_packets;
    }
}

void Session::HandleHello(int peer, const Proto::Hello& h) {
    Remote& r = peers_[size_t(peer)];
    const int addr = r.address;
    if (h.manifest != manifest_hash_) {
        SendReject(addr, uint8_t(cfg_.local_peer), Proto::RejectReason::Manifest);
        if (state_ == State::Handshaking)
            End(EndReason::ManifestMismatch);
        return;
    }
    if (h.float_digest != cfg_.manifest.float_digest || h.mxcsr != cfg_.manifest.mxcsr) {
        SendReject(addr, uint8_t(cfg_.local_peer), Proto::RejectReason::Determinism);
        if (state_ == State::Handshaking)
            End(EndReason::DeterminismMismatch);
        return;
    }
    if (h.config_hash != config_hash_) {
        SendReject(addr, uint8_t(cfg_.local_peer), Proto::RejectReason::Config);
        if (state_ == State::Handshaking)
            End(EndReason::ConfigMismatch);
        return;
    }
    const bool first = !r.hello;
    r.hello = true;
    if (h.have_yours)
        r.has_mine = true;
    r.last_recv = now_;
    if (first || !h.have_yours)
        SendHello(peer); // let them know at once that we have theirs
}

void Session::HandleGame(int peer, const Proto::Game& g) {
    Remote& r = peers_[size_t(peer)];
    if (state_ == State::Handshaking) {
        if (r.hello)
            r.has_mine = true; // they run, so they hold our Hello
        return;
    }
    if (state_ != State::Running || r.gone)
        return;
    r.last_recv = now_;
    if (r.interrupted) {
        r.interrupted = false;
        Event e;
        e.kind = EventKind::PeerResumed;
        e.peer = peer;
        Push(e);
    }
    if (g.flags & Proto::kFlagEcho) {
        const uint32_t d = Ts32(arrival_) - g.echo_ts - uint32_t(g.echo_hold) * 64u;
        const int32_t rt = int32_t(d);
        if (rt >= 0 && rt < 10'000'000)
            r.rtt.Add(rt / 1000.0);
    }
    r.have_echo = true;
    r.echo_ts = g.ts;
    r.echo_recv = arrival_; // the hold we report includes the time the packet waited here
    for (int p = 0; p < g.num_acks && p < cfg_.num_players; ++p)
        r.ack[size_t(p)] = std::max(r.ack[size_t(p)], g.acks[size_t(p)]);
    for (int b = 0; b < g.num_blocks; ++b) {
        const Proto::InputBlock& blk = g.blocks[size_t(b)];
        if (blk.player >= cfg_.num_players || IsLocalPlayer(blk.player))
            continue;
        InputQueue& q = inputs_[blk.player];
        for (int k = 0; k < blk.count; ++k)
            q.Confirm(blk.start + k, blk.inputs[size_t(k)]);
    }
    if (r.rtt.n > 0) {
        const double one_way = r.rtt.srtt * 0.5 * 1000.0 / double(kTickUs);
        const double remote_pos = double(g.frame) + g.phase / 256.0;
        // Our position when the packet arrived (it may have waited in the receive queue meanwhile).
        const double waited = double(now_ - arrival_) * (1.0 + sync_.ClockRateAdjust()) / double(kTickUs);
        const double local_adv = LocalPos(now_) - waited - (remote_pos + one_way);
        const double remote_adv = (g.flags & Proto::kFlagAdv) ? g.adv / 64.0 : std::nan("");
        sync_.Sample(peer, local_adv, remote_adv);
    }
    for (int i = 0; i < g.num_checks; ++i) {
        r.rchecks[size_t(r.rcheck_head)] = g.checks[size_t(i)];
        r.rcheck_head = (r.rcheck_head + 1) % int(r.rchecks.size());
    }
    for (int i = 0; i < g.num_queries; ++i) {
        const Frame q = g.queries[size_t(i)];
        bool dup = false;
        for (int k = 0; k < r.answer_n; ++k)
            dup |= r.answer_q[size_t(k)] == q;
        if (!dup && r.answer_n < int(r.answer_q.size()))
            r.answer_q[size_t(r.answer_n++)] = q;
    }
    const int I = cfg_.checksum_interval;
    for (int i = 0; i < g.num_answers; ++i) {
        const Proto::Answer& a = g.answers[size_t(i)];
        if (!r.desync || r.reported || a.frame != r.query)
            continue;
        r.query = kNoFrame;
        const int k = a.frame / I;
        if (k == r.hi_k) {
            r.hi_answer = a;
            r.have_hi_answer = true;
            continue;
        }
        const HistEntry* h = Hist(a.frame);
        if (a.missing || !h) {
            r.lo_k = k;
            r.exact = false;
            continue;
        }
        if (h->chain == a.chain) {
            r.lo_k = k;
        } else {
            r.hi_k = k;
            r.hi_answer = a;
            r.have_hi_answer = true;
        }
    }
    if (g.has_delay && peer == Coordinator() && SeqNewer(g.delay.seq, delay_seq_)) {
        delay_seq_ = g.delay.seq;
        delay_pending_ = true;
        delay_pending_frame_ = g.delay.frame;
        delay_pending_value_ = std::clamp(int(g.delay.delay), cfg_.min_delay, cfg_.lockstep_max_delay);
        delay_target_ = delay_pending_value_;
        if (cur_ > g.delay.frame)
            ++stats_.late_delay_changes;
    }
    if (g.has_stats) {
        r.rep_rtt_p90 = g.stat_rtt_p90_ms;
        r.rep_depth_x16 = g.stat_depth_x16;
    }
    for (int i = 0; i < g.num_votes; ++i) {
        const Proto::Vote& v = g.votes[size_t(i)];
        if (v.player < cfg_.num_players && !((r.players_mask >> v.player) & 1))
            votes_[v.player][size_t(peer)] = v.last;
    }
    for (int i = 0; i < g.num_leaves; ++i)
        ApplyLeave(g.leaves[size_t(i)].player, g.leaves[size_t(i)].frame);
    if (cfg_.suggestions) {
        for (int i = 0; i < g.num_suggests; ++i) {
            const Proto::Suggest& sg = g.suggests[size_t(i)];
            if (sg.player >= cfg_.num_players || !((r.players_mask >> sg.player) & 1))
                continue; // only the owner suggests its players' inputs
            if (sg.from >= sug_in_from_[sg.player]) {
                sug_in_from_[sg.player] = sg.from;
                sug_in_[sg.player] = sg.in;
            }
        }
    }
    if (g.bye)
        MarkGone(peer);
}

void Session::HandleSpecAck(int spec, const Proto::SpecAck& a) {
    Spectator& s = specs_[size_t(spec)];
    if (a.manifest != manifest_hash_) {
        SendReject(s.address, uint8_t(cfg_.local_peer), Proto::RejectReason::Manifest);
        s.ok = false;
        return;
    }
    s.ok = true;
    s.ack = std::max(s.ack, a.ack);
    s.last_recv = now_;
}

// ---------------------------------------------------------------------------------------------------------------- send

void Session::SendRaw(int address, size_t n) {
    if (n == 0)
        return;
    tr_.Send(address, std::span<const uint8_t>(buf_.data(), n));
    ++stats_.packets_sent;
    stats_.bytes_sent += n;
}

void Session::SendHello(int peer) {
    Proto::Header h;
    h.type = Proto::Type::Hello;
    h.session_tag = tag_;
    h.sender = uint8_t(cfg_.local_peer);
    Proto::Hello m;
    m.manifest = manifest_hash_;
    m.float_digest = cfg_.manifest.float_digest;
    m.mxcsr = cfg_.manifest.mxcsr;
    m.config_hash = config_hash_;
    m.nonce = cfg_.nonce;
    m.have_yours = peers_[size_t(peer)].hello ? 1 : 0;
    m.ts = Ts32(now_);
    SendRaw(peers_[size_t(peer)].address, Proto::EncodeHello(h, m, buf_.data(), buf_.size()));
}

void Session::SendReject(int address, uint8_t sender, Proto::RejectReason why) {
    Proto::Header h;
    h.type = Proto::Type::Reject;
    h.session_tag = tag_;
    h.sender = sender;
    Proto::Reject m;
    m.reason = why;
    m.manifest = manifest_hash_;
    m.float_digest = cfg_.manifest.float_digest;
    m.mxcsr = cfg_.manifest.mxcsr;
    SendRaw(address, Proto::EncodeReject(h, m, buf_.data(), buf_.size()));
}

void Session::SendAll(bool force) {
    if (state_ != State::Running)
        return;
    for (int i = 0; i < cfg_.num_peers; ++i) {
        if (i == cfg_.local_peer || peers_[size_t(i)].gone)
            continue;
        if (force || now_ - peers_[size_t(i)].last_send >= cfg_.send_interval_us) {
            SendGame(i);
        } else if (ResendIsDue(i)) {
            ++stats_.resends;
            ++peers_[size_t(i)].resends_this_frame;
            SendGame(i);
        }
    }
    SendSpectators(force);
}

// This PC's inputs the peer has not acknowledged yet (the next Game packet carries all of them).
bool Session::HasUnacked(int peer) const {
    const Remote& r = peers_[size_t(peer)];
    for (int p = 0; p < cfg_.num_players; ++p)
        if (IsLocalPlayer(p) && inputs_[size_t(p)].Contiguous() > r.ack[size_t(p)])
            return true;
    return false;
}

bool Session::ResendIsDue(int peer) const {
    const Remote& r = peers_[size_t(peer)];
    return cfg_.resend_unacked_us > 0 && r.resends_this_frame < cfg_.resend_max_per_frame &&
           now_ - r.last_send >= cfg_.resend_unacked_us && HasUnacked(peer);
}

void Session::SuggestLocalInput(int player, const Input8& in, int64_t now_us) {
    if (!cfg_.suggestions || state_ != State::Running || player < 0 || player >= cfg_.num_players ||
        !IsLocalPlayer(player))
        return;
    const size_t p = size_t(player);
    Input8 stamped{};
    inputs_[p].Get(last_stamped_[p], stamped);
    // The aux byte is not a pad state (and never decides a re-run): carry the stamped one, compare without it.
    Input8 sug = in;
    sug.aux = stamped.aux;
    const bool pending = sug_out_from_[p] != kNoFrame && sug_out_from_[p] > last_stamped_[p];
    if (pending ? sug == sug_out_[p] : sug == stamped)
        return; // nothing new
    sug_out_[p] = sug;
    sug_out_from_[p] = last_stamped_[p] + 1;
    if (now_us > now_)
        now_ = now_us;
    ++stats_.suggestions_sent;
    for (int i = 0; i < cfg_.num_peers; ++i)
        if (i != cfg_.local_peer && !peers_[size_t(i)].gone)
            SendGame(i);
}

void Session::ResendDue(int64_t now_us) {
    if (state_ != State::Running || cfg_.resend_unacked_us <= 0)
        return;
    if (now_us > now_)
        now_ = now_us;
    for (int i = 0; i < cfg_.num_peers; ++i) {
        if (i == cfg_.local_peer || peers_[size_t(i)].gone)
            continue;
        if (ResendIsDue(i)) {
            ++stats_.resends;
            ++peers_[size_t(i)].resends_this_frame;
            SendGame(i);
        }
    }
}

void Session::SendGame(int peer) {
    Remote& r = peers_[size_t(peer)];
    Proto::Game& g = out_pkt_->game;
    g.Clear();
    g.ts = Ts32(now_);
    if (r.have_echo) {
        g.flags |= Proto::kFlagEcho;
        g.echo_ts = r.echo_ts;
        g.echo_hold = uint16_t(std::clamp<int64_t>((now_ - r.echo_recv) / 64, 0, 65535));
    }
    g.frame = cur_;
    g.phase = uint8_t(std::clamp((LocalPos(now_) - cur_) * 256.0, 0.0, 255.0));
    if (sync_.HasLocal(peer)) {
        g.flags |= Proto::kFlagAdv;
        g.adv = int16_t(std::clamp(std::lround(sync_.LocalAdvantage(peer) * 64.0), -32767L, 32767L));
    }
    g.num_acks = uint8_t(cfg_.num_players);
    for (int p = 0; p < cfg_.num_players; ++p)
        g.acks[size_t(p)] = inputs_[size_t(p)].Contiguous();
    for (int p = 0; p < cfg_.num_players && g.num_blocks < Proto::kMaxBlocks; ++p) {
        if ((r.players_mask >> p) & 1)
            continue; // never echo a PC's own inputs back to it
        const InputQueue& q = inputs_[size_t(p)];
        const Frame have = q.Contiguous();
        Frame from = std::max({r.ack[size_t(p)] + 1, have - InputQueue::kRetain + 2, Frame(0)});
        if (from > have)
            continue;
        if (!IsLocalPlayer(p)) {
            // Relay a third PC's inputs only when the receiver lags behind us on them (its direct link is lossy or
            // slow) or when the owner went quiet: that keeps 2v2 mesh traffic small and still heals a bad link.
            int owner = -1;
            for (int i = 0; i < cfg_.num_peers; ++i)
                if ((peers_[size_t(i)].players_mask >> p) & 1)
                    owner = i;
            const bool owner_quiet = owner < 0 || peers_[size_t(owner)].interrupted || peers_[size_t(owner)].gone;
            if (!owner_quiet && have - from < kRelayLag)
                continue;
        }
        Proto::InputBlock& b = g.blocks[g.num_blocks];
        b.player = uint8_t(p);
        b.start = from;
        int cnt = std::min(Proto::kMaxBlockFrames, have - from + 1);
        int k = 0;
        for (; k < cnt; ++k)
            if (!q.Get(from + k, b.inputs[size_t(k)]))
                break;
        if (k == 0)
            continue;
        b.count = uint8_t(k);
        ++g.num_blocks;
    }
    if (last_check_ >= 0) {
        const int I = cfg_.checksum_interval;
        const int k = (last_check_ / I) / cfg_.checkpoint_stride * cfg_.checkpoint_stride;
        if (const HistEntry* h = Hist(k * I)) {
            g.checks[0] = {h->frame, h->chain};
            g.num_checks = 1;
        }
    }
    if (r.query != kNoFrame && !r.reported)
        g.queries[g.num_queries++] = r.query;
    for (int k = 0; k < r.answer_n; ++k) {
        Proto::Answer& a = g.answers[g.num_answers++];
        a = Proto::Answer{};
        a.frame = r.answer_q[size_t(k)];
        const HistEntry* h = Hist(a.frame);
        if (!h) {
            a.missing = 1;
        } else {
            a.checksum = h->cs;
            a.chain = h->chain;
            a.num_regions = h->nreg;
            a.regions = h->reg;
        }
    }
    r.answer_n = 0;
    if (Coordinator() == cfg_.local_peer && delay_seq_ != 0) {
        g.has_delay = true;
        g.delay.seq = delay_seq_;
        g.delay.frame = delay_pending_frame_;
        g.delay.delay = uint8_t(delay_target_);
    }
    g.has_stats = true;
    g.stat_rtt_p90_ms = uint16_t(std::clamp(WorstRttP90(), 0.0, 65535.0));
    g.stat_depth_x16 = uint8_t(std::clamp(my_depth_avg_ * 16.0, 0.0, 255.0));
    for (int p = 0; p < cfg_.num_players; ++p) {
        if (votes_[size_t(p)][size_t(cfg_.local_peer)] != kFrameMax && agreed_leave_[size_t(p)] == kFrameMax)
            g.votes[g.num_votes++] = {uint8_t(p), votes_[size_t(p)][size_t(cfg_.local_peer)]};
        if (agreed_leave_[size_t(p)] != kFrameMax)
            g.leaves[g.num_leaves++] = {uint8_t(p), agreed_leave_[size_t(p)]};
    }
    if (leaving_) {
        g.bye = true;
        g.bye_frame = bye_frame_;
    }
    Proto::Header h;
    h.type = Proto::Type::Game;
    h.session_tag = tag_;
    h.sender = uint8_t(cfg_.local_peer);
    if (cfg_.suggestions) {
        for (int p = 0; p < cfg_.num_players; ++p) {
            Frame& from = sug_out_from_[size_t(p)];
            if (from == kNoFrame || !IsLocalPlayer(p))
                continue;
            if (last_stamped_[size_t(p)] >= from) {
                from = kNoFrame; // stamped since: the real input travels in the block
                continue;
            }
            g.suggests[g.num_suggests++] = {uint8_t(p), from, sug_out_[size_t(p)]};
        }
    }
    const size_t reserve = size_t(g.num_suggests) * Proto::kSuggestBytes;
    size_t n = Proto::EncodeGame(h, g, buf_.data(), buf_.size() - reserve);
    if (g.num_suggests)
        n = Proto::AppendSuggests(g, buf_.data(), n, buf_.size());
    SendRaw(r.address, n);
    r.last_send = now_;
}

void Session::SendSpectators(bool force) {
    for (int i = 0; i < cfg_.num_spectators; ++i) {
        Spectator& s = specs_[size_t(i)];
        if (!s.ok)
            continue;
        const Frame have = std::min(ConfirmedFrame(), Frame(cur_ + kMaxDelayLimit + 1));
        Frame from = std::max({s.ack + 1, have - InputQueue::kRetain + 2, Frame(0)});
        const bool periodic = now_ - s.last_send >= 200'000;
        if (from > have && !periodic)
            continue;
        if (!force && !periodic && now_ - s.last_send < cfg_.send_interval_us)
            continue;
        Proto::SpecFeed& f = out_pkt_->feed;
        f.start = std::max(from, Frame(0));
        f.num_players = uint8_t(cfg_.num_players);
        int cnt = from > have ? 0 : std::min(Proto::kMaxBlockFrames, have - from + 1);
        int k = 0;
        for (; k < cnt; ++k) {
            bool ok = true;
            for (int p = 0; p < cfg_.num_players; ++p)
                ok &= inputs_[size_t(p)].Get(from + k, f.inputs[size_t(k)][size_t(p)]);
            if (!ok)
                break;
        }
        f.count = uint8_t(k);
        f.has_check = last_check_ >= 0;
        f.check = {last_check_, chain_};
        f.ended = false;
        Proto::Header h;
        h.type = Proto::Type::SpecFeed;
        h.session_tag = tag_;
        h.sender = uint8_t(cfg_.local_peer);
        SendRaw(s.address, Proto::EncodeSpecFeed(h, f, buf_.data(), buf_.size()));
        s.last_send = now_;
    }
}

} // namespace JStars::Netcore
