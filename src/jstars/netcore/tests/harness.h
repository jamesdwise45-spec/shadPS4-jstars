// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// harness.h -- runs N session peers (plus an optional spectator) in one process over SimNetwork with a virtual clock,
// each with its own toy game, its own clock skew and its own pad generator, and checks the result:
//   * every peer's confirmed inputs are identical (and each player's stream is the one its owner's pad produced),
//   * every peer's finalized checksum log is identical for every frame AND equals an offline replay of the confirmed inputs,
//   * every peer's final state equals the offline replay's final state,
//   * the run finished (no stall that never recovers), no internal error, no leave conflict.
#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

#include "jstars/netcore/netcore.h"
#include "toy_game.h"

namespace Harness {

using namespace JStars::Netcore;

struct RunConfig {
    int peers = 2;
    int players = 2;
    Frame frames = 3000;
    uint64_t seed = 1;
    LinkParams link_fwd{}; // lower peer index -> higher
    LinkParams link_back{};
    std::array<double, kMaxPeers> skew{};     // local clock runs (1 + skew) x real time
    std::array<int64_t, kMaxPeers> start_us{}; // when each process starts
    SessionConfig base{};                       // delay / window / save mode / prediction / time sync knobs
    int kill_peer = -1;                         // this peer stops (crash) or leaves at kill_frame
    Frame kill_frame = 0;
    bool kill_voluntary = false;
    int bias_peer = -1;                         // this peer's game drifts at bias_frame (desync expected)
    Frame bias_frame = 0;
    bool spectator = false;
    int spectator_delay = 30;
    bool measure_overhead = false;
    int64_t limit_us = 0;                       // 0 = frames x tick x 4 + 60 s
    int64_t sync_warmup_us = 8'000'000;
    bool verbose = false;
};

struct PeerResult {
    SessionStats stats;
    double stall_ms = 0;
    int stalls = 0;
    Frame reached = 0;
    double overhead_us_per_frame = 0;
};

struct RunResult {
    bool ok = true;
    std::string why;
    std::vector<PeerResult> peers;
    double max_sync_diff = 0;      // max frame-position error between running peers after warm-up (see below)
    double mean_sync_diff = 0;
    double max_raw_diff = 0;       // raw wall-clock position difference (2 PCs: includes the link asymmetry term)
    // With 2 PCs the error is measured against the equal-lateness point (pos0 - pos1 = (d01 - d10) / 2 / tick): one-way
    // asymmetry is unobservable without a shared clock, and that point is where each PC sees the other's inputs equally
    // late. With symmetric links the point is 0, i.e. the plain difference.
    int checksums_compared = 0;    // frames whose checksum matched across all live peers and the offline replay
    std::vector<Event> desyncs;
    std::vector<Event> leaves;
    Frame spectator_reached = 0;
    int spectator_compared = 0;
    double seconds = 0;
    LinkStats net{};               // all links: datagrams sent / lost / delivered
    void Fail(const std::string& w) {
        if (ok)
            why = w;
        ok = false;
    }
    // Aggregates over peers
    double SavesPerFrame() const {
        double s = 0, f = 0;
        for (const auto& p : peers) {
            s += double(p.stats.saves);
            f += double(p.stats.frames);
        }
        return f ? s / f : 0;
    }
    double ResimPerFrame() const {
        double s = 0, f = 0;
        for (const auto& p : peers) {
            s += double(p.stats.resim_frames);
            f += double(p.stats.frames);
        }
        return f ? s / f : 0;
    }
    double AvgDepth() const {
        double r = 0, d = 0;
        for (const auto& p : peers) {
            r += double(p.stats.resims);
            d += double(p.stats.resim_frames);
        }
        return r ? d / r : 0;
    }
    double Mispredict() const {
        double m = 0, n = 0;
        for (const auto& p : peers) {
            m += double(p.stats.mispredicted_inputs);
            n += double(p.stats.predicted_inputs);
        }
        return n ? m / n : 0;
    }
    // Share of play time spent waiting for inputs (all PCs), in percent.
    double StallPct() const {
        double w = 0, f = 0;
        for (const auto& p : peers) {
            w += p.stall_ms;
            f += double(p.stats.frames) * kTickMs;
        }
        return f ? 100.0 * w / f : 0;
    }
    // Waits longer than one tick, per 1000 frames (all PCs).
    double HitchesPerK() const {
        double w = 0, f = 0;
        for (const auto& p : peers) {
            w += p.stalls;
            f += double(p.stats.frames);
        }
        return f ? 1000.0 * w / f : 0;
    }
    uint64_t MaxDepth() const {
        int m = 0;
        for (const auto& p : peers)
            m = std::max(m, p.stats.max_resim_depth);
        return uint64_t(m);
    }
    double Overhead() const {
        double m = 0;
        for (const auto& p : peers)
            m = std::max(m, p.overhead_us_per_frame);
        return m;
    }
};

inline uint8_t MaskFor(int peers, int players, int peer) {
    if (peers == players)
        return uint8_t(1u << peer);
    // 2 PCs x 2 pads
    return peer == 0 ? uint8_t(0b0011) : uint8_t(0b1100);
}

struct Peer {
    std::unique_ptr<Session> s;
    ToyGame::Game game;
    std::vector<ToyGame::InputGen> gens;
    std::vector<int> local_players;
    std::unique_ptr<ReplayWriter> writer;
    std::map<Frame, uint64_t> log; // finalized checksums
    Frame log_from = 0;
    int64_t next_tick = 0, last_adv = 0;
    double period = double(kTickUs);
    bool dead = false, ended = false;
    std::vector<Input8> pending;
    bool have_pending = false;
    // ownership record: (stamped frame, player, input)
    std::vector<std::tuple<Frame, int, Input8>> stamped;
    double busy_us = 0;
    int64_t wait_since = -1; // local time of the first Waiting since the last advance
    int64_t stall_us = 0;    // total time spent waiting beyond the scheduled tick
    int stalls = 0;          // waits longer than one tick (a visible hitch)
};

inline RunResult Run(const RunConfig& rc) {
    using Clock = std::chrono::steady_clock;
    const auto t_begin = Clock::now();
    RunResult res;
    SimNetwork net(rc.seed * 7919 + 17);
    std::vector<int> eps;
    for (int i = 0; i < rc.peers; ++i)
        eps.push_back(net.AddEndpoint());
    const int spec_ep = rc.spectator ? net.AddEndpoint() : -1;
    for (int i = 0; i < rc.peers + (rc.spectator ? 1 : 0); ++i)
        for (int j = 0; j < rc.peers + (rc.spectator ? 1 : 0); ++j)
            if (i != j)
                net.SetLink(i, j, i < j ? rc.link_fwd : rc.link_back);

    std::vector<Peer> P(size_t(rc.peers));
    for (int i = 0; i < rc.peers; ++i) {
        SessionConfig c = rc.base;
        c.num_players = rc.players;
        c.num_peers = rc.peers;
        c.local_peer = i;
        c.session_id = 0xC0FFEE ^ rc.seed;
        c.nonce = rc.seed * 31 + uint64_t(i);
        c.manifest.game_version = 102;
        c.manifest.build_id = 7;
        for (int k = 0; k < rc.peers; ++k) {
            c.peers[size_t(k)].address = eps[size_t(k)];
            c.peers[size_t(k)].players_mask = MaskFor(rc.peers, rc.players, k);
        }
        if (i == 0 && rc.spectator) {
            c.num_spectators = 1;
            c.spectator_addresses[0] = spec_ep;
        }
        Peer& p = P[size_t(i)];
        p.s = std::make_unique<Session>(c, net.Endpoint(eps[size_t(i)]));
        for (int pl = 0; pl < rc.players; ++pl)
            if ((c.peers[size_t(i)].players_mask >> pl) & 1) {
                p.local_players.push_back(pl);
                p.gens.emplace_back(rc.seed * 1000003ULL + uint64_t(pl) * 7777ULL);
            }
        p.pending.resize(p.local_players.size());
        ReplayHeader h;
        h.manifest = c.manifest;
        h.num_players = rc.players;
        h.checksum_interval = c.checksum_interval;
        p.writer = std::make_unique<ReplayWriter>(h);
        if (i == rc.bias_peer)
            p.game.InjectBias(rc.bias_frame);
        p.next_tick = rc.start_us[size_t(i)];
    }
    std::unique_ptr<SpectatorSession> spec;
    ToyGame::Game spec_game;
    std::map<Frame, uint64_t> spec_log;
    int64_t spec_next = 0;
    if (rc.spectator) {
        SpectatorConfig sc;
        sc.host_address = eps[0];
        sc.num_players = rc.players;
        sc.session_id = 0xC0FFEE ^ rc.seed;
        sc.manifest.game_version = 102;
        sc.manifest.build_id = 7;
        sc.delay_frames = rc.spectator_delay;
        sc.checksum_interval = rc.base.checksum_interval;
        spec = std::make_unique<SpectatorSession>(sc, net.Endpoint(spec_ep));
    }

    const int64_t limit = rc.limit_us ? rc.limit_us : int64_t(rc.frames) * kTickUs * 4 + 60'000'000;
    std::vector<Request> reqs;
    reqs.reserve(256);
    int64_t t = 0;
    double sync_sum = 0;
    int sync_n = 0;
    int64_t next_sample = rc.sync_warmup_us;
    auto local_of = [&](int i, int64_t tg) {
        const int64_t st = rc.start_us[size_t(i)];
        return st + int64_t(double(tg - st) * (1.0 + rc.skew[size_t(i)]));
    };
    auto global_of = [&](int i, int64_t tl) {
        const int64_t st = rc.start_us[size_t(i)];
        return st + int64_t(std::ceil(double(tl - st) / (1.0 + rc.skew[size_t(i)])));
    };
    bool done = false;
    while (!done && t <= limit) {
        net.SetNow(t);
        for (int i = 0; i < rc.peers; ++i) {
            Peer& p = P[size_t(i)];
            if (p.dead || t < rc.start_us[size_t(i)])
                continue;
            Session& s = *p.s;
            const int64_t local = local_of(i, t);
            reqs.clear();
            auto on_cs = [&](Frame f, uint64_t v, const uint64_t* reg, int n) {
                const auto b = Clock::now();
                s.SetChecksum(f, v, std::span<const uint64_t>(reg, size_t(n)));
                p.busy_us += std::chrono::duration<double, std::micro>(Clock::now() - b).count();
            };
            if (i == rc.kill_peer && s.CurrentFrame() >= rc.kill_frame && !p.ended) {
                if (rc.kill_voluntary)
                    s.Leave(local);
                p.dead = true;
                continue;
            }
            if (!s.Ended() && s.CurrentFrame() < rc.frames && local >= p.next_tick) {
                if (!p.have_pending) {
                    for (size_t k = 0; k < p.local_players.size(); ++k)
                        p.pending[k] = p.gens[k].Next();
                    p.have_pending = true;
                }
                for (size_t k = 0; k < p.local_players.size(); ++k)
                    s.AddLocalInput(p.local_players[k], p.pending[k]);
                const Frame before = s.CurrentFrame();
                const auto b = Clock::now();
                const auto st = s.AdvanceFrame(local, reqs);
                p.busy_us += std::chrono::duration<double, std::micro>(Clock::now() - b).count();
                ToyGame::Execute(p.game, reqs, on_cs);
                if (st == Session::Status::Waiting && p.wait_since < 0)
                    p.wait_since = local;
                if (st == Session::Status::Advanced && p.wait_since >= 0) {
                    const int64_t w = local - p.wait_since;
                    p.stall_us += w;
                    if (w > kTickUs)
                        ++p.stalls;
                    p.wait_since = -1;
                }
                if (st == Session::Status::Advanced) {
                    for (size_t k = 0; k < p.local_players.size(); ++k)
                        p.stamped.emplace_back(before + s.InputDelay(), p.local_players[k], p.pending[k]);
                    p.have_pending = false;
                    p.last_adv = local;
                    p.period = double(kTickUs) / (1.0 + s.ClockRateAdjust());
                    p.next_tick += int64_t(p.period);
                    if (p.next_tick < local - int64_t(p.period))
                        p.next_tick = local; // fell behind (waited): resume from now, no burst
                }
            } else {
                const auto b = Clock::now();
                s.Poll(local);
                if (s.CurrentFrame() >= rc.frames)
                    s.SynchronizeState(reqs);
                p.busy_us += std::chrono::duration<double, std::micro>(Clock::now() - b).count();
                ToyGame::Execute(p.game, reqs, on_cs);
            }
            p.writer->Capture(s);
            std::vector<std::pair<Frame, uint64_t>> got;
            s.FinalizedChecksums(p.log_from, got);
            for (auto& g : got)
                p.log[g.first] = g.second;
            if (!got.empty())
                p.log_from = got.back().first + 1;
            Event e;
            while (s.PopEvent(e)) {
                if (rc.verbose)
                    std::printf("  [t=%.2fs peer %d] %s frame=%d player=%d peer=%d value=%d reason=%s\n", t / 1e6, i,
                                ToString(e.kind), e.frame, e.player, e.peer, e.value, ToString(e.reason));
                if (e.kind == EventKind::Desync)
                    res.desyncs.push_back(e);
                if (e.kind == EventKind::PlayerLeft)
                    res.leaves.push_back(e);
                if (e.kind == EventKind::SessionEnded) {
                    p.ended = true;
                    if (e.reason == EndReason::Internal)
                        res.Fail("peer " + std::to_string(i) + " internal error");
                }
            }
        }
        if (spec) {
            reqs.clear();
            auto on_cs = [&](Frame f, uint64_t v, const uint64_t*, int) {
                spec->SetChecksum(f, v);
                spec_log[f] = v;
            };
            if (t >= spec_next) {
                spec->AdvanceFrame(t, reqs);
                spec_next += kTickUs;
            } else {
                spec->Poll(t);
            }
            ToyGame::Execute(spec_game, reqs, on_cs);
            Event e;
            while (spec->PopEvent(e))
                if (e.kind == EventKind::Desync)
                    res.Fail("spectator saw a desync at frame " + std::to_string(e.frame));
        }
        // time sync sampling: positions of running peers at the same real instant
        if (t >= next_sample) {
            next_sample += 100'000;
            std::vector<double> pos;
            bool all_running = true;
            for (int i = 0; i < rc.peers; ++i) {
                Peer& p = P[size_t(i)];
                if (p.dead || p.ended)
                    continue;
                if (!p.s->Running() || p.s->CurrentFrame() >= rc.frames - 2)
                    all_running = false;
                const double frac =
                    std::clamp(double(local_of(i, t) - p.last_adv) / p.period, 0.0, 1.0);
                pos.push_back(double(p.s->CurrentFrame()) + frac);
            }
            if (all_running && pos.size() >= 2) {
                const auto [mn, mx] = std::minmax_element(pos.begin(), pos.end());
                double d = *mx - *mn;
                res.max_raw_diff = std::max(res.max_raw_diff, d);
                if (rc.peers == 2 && pos.size() == 2) {
                    const double bias = (rc.link_fwd.delay_ms + rc.link_fwd.jitter_ms * 0.5 - rc.link_back.delay_ms -
                                         rc.link_back.jitter_ms * 0.5) / 2.0 / kTickMs;
                    d = std::fabs((pos[0] - pos[1]) - bias);
                }
                res.max_sync_diff = std::max(res.max_sync_diff, d);
                sync_sum += d;
                ++sync_n;
            }
        }
        // done?
        done = true;
        for (int i = 0; i < rc.peers; ++i) {
            Peer& p = P[size_t(i)];
            if (p.dead || p.ended)
                continue;
            if (p.s->CurrentFrame() < rc.frames || p.s->FinalizedFrame() < rc.frames - 1 ||
                p.writer->Frames() < rc.frames)
                done = false;
        }
        if (spec && spec->CurrentFrame() < rc.frames && !spec->Rejected())
            done = false;
        // next event
        int64_t nt = t + 4000;
        nt = std::min(nt, net.NextDelivery());
        for (int i = 0; i < rc.peers; ++i) {
            const Peer& p = P[size_t(i)];
            if (!p.dead && !p.ended)
                nt = std::min(nt, std::max(global_of(i, p.next_tick), rc.start_us[size_t(i)]));
        }
        if (spec)
            nt = std::min(nt, spec_next);
        t = std::max(nt, t + 50);
    }
    res.mean_sync_diff = sync_n ? sync_sum / sync_n : 0;
    res.net = net.Total();
    res.seconds = std::chrono::duration<double>(Clock::now() - t_begin).count();

    for (int i = 0; i < rc.peers; ++i) {
        PeerResult pr;
        pr.stats = P[size_t(i)].s->Stats();
        pr.reached = P[size_t(i)].s->CurrentFrame();
        pr.overhead_us_per_frame = pr.stats.frames ? P[size_t(i)].busy_us / double(pr.stats.frames) : 0;
        pr.stall_ms = double(P[size_t(i)].stall_us) / 1000.0;
        pr.stalls = P[size_t(i)].stalls;
        res.peers.push_back(pr);
        if (pr.stats.leave_conflicts)
            res.Fail("leave conflict on peer " + std::to_string(i));
    }
    if (!done) {
        std::string w = "did not finish in time:";
        for (int i = 0; i < rc.peers; ++i)
            w += " p" + std::to_string(i) + "=" + std::to_string(P[size_t(i)].s->CurrentFrame()) + "/" +
                 std::to_string(P[size_t(i)].s->FinalizedFrame());
        res.Fail(w);
        return res;
    }

    // Reference: offline replay of the confirmed inputs of the first live peer.
    int ref = -1;
    for (int i = 0; i < rc.peers; ++i)
        if (!P[size_t(i)].dead && !P[size_t(i)].ended) {
            ref = i;
            break;
        }
    if (ref < 0) {
        res.Fail("no live peer at the end");
        return res;
    }
    const auto& inputs = P[size_t(ref)].writer->Inputs();
    ToyGame::Game offline;
    std::vector<uint64_t> off_log(size_t(rc.frames));
    for (Frame f = 0; f < rc.frames; ++f) {
        offline.Advance(inputs[size_t(f)], rc.players);
        off_log[size_t(f)] = offline.Checksum();
    }
    for (int i = 0; i < rc.peers; ++i) {
        Peer& p = P[size_t(i)];
        if (p.dead || p.ended)
            continue;
        const auto& in = p.writer->Inputs();
        for (Frame f = 0; f < rc.frames; ++f)
            if (in[size_t(f)] != inputs[size_t(f)]) {
                res.Fail("confirmed inputs differ: peer " + std::to_string(i) + " frame " + std::to_string(f));
                return res;
            }
        if (p.game.Frame() != uint32_t(rc.frames)) {
            res.Fail("peer " + std::to_string(i) + " final state is at frame " + std::to_string(p.game.Frame()));
            return res;
        }
        if (p.game.Checksum() != offline.Checksum() && rc.bias_peer < 0) {
            res.Fail("peer " + std::to_string(i) + " final state differs from the offline replay");
            return res;
        }
        if (rc.bias_peer < 0) {
            for (Frame f = 0; f < rc.frames; f += rc.base.checksum_interval) {
                auto it = p.log.find(f);
                if (it == p.log.end()) {
                    res.Fail("peer " + std::to_string(i) + " has no finalized checksum for frame " + std::to_string(f));
                    return res;
                }
                if (it->second != off_log[size_t(f)]) {
                    res.Fail("peer " + std::to_string(i) + " checksum differs from offline at frame " +
                             std::to_string(f));
                    return res;
                }
            }
        }
        // ownership: what this PC's pads produced is what everybody confirmed for those players
        uint64_t miss = 0;
        for (const auto& [f, pl, inp] : p.stamped)
            if (f < rc.frames && !(inputs[size_t(f)][size_t(pl)] == inp))
                ++miss;
        if (miss > p.s->Stats().dropped_local_inputs) {
            res.Fail("peer " + std::to_string(i) + " own pad input not found at its frame (" + std::to_string(miss) +
                     " misses)");
            return res;
        }
    }
    if (rc.bias_peer < 0)
        res.checksums_compared = int((rc.frames + rc.base.checksum_interval - 1) / rc.base.checksum_interval);
    if (spec) {
        res.spectator_reached = spec->CurrentFrame();
        for (const auto& [f, v] : spec_log) {
            if (f >= rc.frames)
                continue;
            ++res.spectator_compared;
            if (v != off_log[size_t(f)]) {
                res.Fail("spectator checksum differs at frame " + std::to_string(f));
                break;
            }
        }
    }
    return res;
}

inline LinkParams Link(double rtt_ms, double jitter_ms, double loss, uint64_t extra = 0) {
    LinkParams l;
    l.delay_ms = rtt_ms / 2;
    l.jitter_ms = jitter_ms;
    l.loss = loss;
    (void)extra;
    return l;
}

} // namespace Harness
