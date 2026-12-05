// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// session_test.cpp -- the session under hostile simulated networks, checked against offline replays.
//   correctness matrix (2 and 4 players, RTT 0-300 ms, loss 0-25 %, hostile link features), efficiency (sparse saving,
//   prediction), time sync (asymmetric RTT + a 0.5 % fast clock), adaptive delay agreement, delay-only mode (window 0),
//   desync detection with region report, 2v2 leave, handshake refusal, spectator.
// --long runs the 10,000-frame x many-seed matrix.

#include <cstdio>
#include <functional>
#include <string>

#include "check.h"
#include "harness.h"

using namespace JStars::Netcore;
using Harness::RunConfig;
using Harness::RunResult;

static void Print(const char* name, const RunResult& r) {
    std::printf("  %-44s %s  saves/f=%.3f resim/f=%.3f depth=%.2f maxdepth=%llu mispred=%.3f "
                "stall=%.2f%% hitch/1k=%.2f sync_max=%.2f sync_mean=%.2f %.1fs%s%s\n",
                name, r.ok ? "ok  " : "FAIL", r.SavesPerFrame(), r.ResimPerFrame(), r.AvgDepth(),
                (unsigned long long)r.MaxDepth(), r.Mispredict(), r.StallPct(), r.HitchesPerK(), r.max_sync_diff,
                r.mean_sync_diff, r.seconds, r.ok ? "" : "  -- ", r.ok ? "" : r.why.c_str());
}

static LinkParams Hostile(double rtt, double loss, uint64_t variant) {
    LinkParams l;
    l.delay_ms = rtt / 2;
    l.jitter_ms = rtt * 0.1 + 2;
    l.loss = loss;
    switch (variant % 4) {
    case 1: // duplication + reordering
        l.dup = 0.05;
        l.reorder = 0.1;
        l.reorder_ms = 40;
        break;
    case 2: // burst loss
        l.burst_enter = 0.01;
        l.burst_exit = 0.3;
        l.burst_loss = 1.0;
        break;
    case 3: // bandwidth cap (DSL-ish uplink) + some dup
        l.bandwidth_kbps = 64;
        l.queue_bytes = 8 * 1024;
        l.dup = 0.02;
        break;
    default: break;
    }
    return l;
}

struct Agg {
    int runs = 0, fails = 0;
    double worst_sync = 0, worst_sync_mean = 0;
    long long frames = 0;
    long long compared = 0;
};

static void Matrix(bool long_mode) {
    const double rtts[] = {0, 60, 150, 300};
    const double losses[] = {0.0, 0.05, 0.25};
    const int layouts[][2] = {{2, 2}, {4, 4}, {2, 4}}; // peers, players
    const Frame frames = long_mode ? 10000 : 1500;
    const int seeds = long_mode ? 3 : 1;
    Agg agg;
    for (const auto& lay : layouts) {
        for (double rtt : rtts)
            for (double loss : losses)
                for (int s = 0; s < seeds; ++s) {
                    // standard mode: a reduced matrix to stay inside the time budget
                    if (!long_mode && lay[0] == 4 && !(rtt == 150 || rtt == 300))
                        continue;
                    if (!long_mode && lay[0] == 2 && lay[1] == 4 && rtt != 60)
                        continue;
                    RunConfig rc;
                    rc.peers = lay[0];
                    rc.players = lay[1];
                    rc.frames = frames;
                    rc.seed = uint64_t(1000 * s + int(rtt) * 7 + int(loss * 100) + lay[0] * 100000 + lay[1]);
                    const uint64_t variant = uint64_t(s + int(rtt / 60) + int(loss * 20));
                    rc.link_fwd = Hostile(rtt, loss, variant);
                    rc.link_back = Hostile(rtt, loss, variant + 1);
                    rc.start_us = {0, 13'000, 27'000, 41'000};
                    rc.skew = {0.0, 0.002, -0.001, 0.001};
                    rc.base.disconnect_ms = 8000; // 25 % loss + 300 ms must not be mistaken for a leave
                    const RunResult r = Harness::Run(rc);
                    char name[128];
                    std::snprintf(name, sizeof(name), "%dPC/%dP rtt=%3.0f loss=%2.0f%% var=%llu seed=%d", lay[0], lay[1],
                                  rtt, loss * 100, (unsigned long long)(variant % 4), s);
                    Print(name, r);
                    CHECK(r.ok, "%s: %s", name, r.why.c_str());
                    ++agg.runs;
                    agg.fails += r.ok ? 0 : 1;
                    agg.frames += frames;
                    agg.compared += r.checksums_compared;
                    if (rtt <= 150 && loss <= 0.05) {
                        agg.worst_sync = std::max(agg.worst_sync, r.max_sync_diff);
                        agg.worst_sync_mean = std::max(agg.worst_sync_mean, r.mean_sync_diff);
                    }
                }
    }
    RESULT("matrix_runs", "%d", agg.runs);
    RESULT("matrix_failures", "%d", agg.fails);
    RESULT("matrix_frames_per_run", "%d", int(frames));
    RESULT("matrix_checksum_frames_compared_per_peer", "%lld", agg.compared);
    // transient maxima come from burst outages longer than the prediction window (the PC must wait for real inputs)
    RESULT("matrix_worst_transient_sync_diff_rtt_le150_loss_le5", "%.2f", agg.worst_sync);
    RESULT("matrix_worst_mean_sync_diff_rtt_le150_loss_le5", "%.2f", agg.worst_sync_mean);
}

static void Efficiency() {
    std::printf("-- efficiency at 100 ms RTT, 2 %% loss, 2 players, 4000 frames\n");
    auto base = [](RunConfig& rc) {
        rc.peers = 2;
        rc.players = 2;
        rc.frames = 4000;
        rc.seed = 4242;
        rc.link_fwd = Harness::Link(100, 6, 0.02);
        rc.link_back = Harness::Link(100, 6, 0.02);
        rc.start_us = {0, 10'000};
    };
    RunConfig sparse;
    base(sparse);
    sparse.base.save_mode = SaveMode::Sparse;
    const RunResult rs = Harness::Run(sparse);
    Print("sparse saving, adaptive prediction", rs);
    RunConfig naive = sparse;
    naive.base.save_mode = SaveMode::EveryFrame;
    const RunResult rn = Harness::Run(naive);
    Print("save every frame (naive)", rn);
    RunConfig rep = sparse;
    rep.base.prediction = PredictionMode::RepeatLast;
    const RunResult rr = Harness::Run(rep);
    Print("sparse saving, repeat-last prediction", rr);
    RunConfig d0 = sparse;
    d0.base.initial_delay = 0;
    d0.base.adaptive_delay = false;
    d0.base.min_delay = 0;
    const RunResult rd0 = Harness::Run(d0);
    Print("sparse, fixed delay 0 (stress)", rd0);
    CHECK(rs.ok && rn.ok && rr.ok && rd0.ok, "efficiency runs correct");
    CHECK(rs.SavesPerFrame() < 1.2, "sparse saves/frame %.3f < 1.2", rs.SavesPerFrame());
    CHECK(rd0.SavesPerFrame() < 1.2, "sparse saves/frame at delay 0: %.3f < 1.2", rd0.SavesPerFrame());
    CHECK(rn.SavesPerFrame() >= 1.0, "naive saves at least once per frame");
    CHECK(rs.Mispredict() <= rr.Mispredict() + 1e-9, "adaptive prediction not worse than repeat-last (%.4f vs %.4f)",
          rs.Mispredict(), rr.Mispredict());
    RESULT("sparse_saves_per_frame", "%.3f", rs.SavesPerFrame());
    RESULT("naive_saves_per_frame", "%.3f", rn.SavesPerFrame());
    RESULT("naive_bound_1_plus_depth", "%.3f", 1.0 + rn.AvgDepth());
    RESULT("sparse_delay0_saves_per_frame", "%.3f", rd0.SavesPerFrame());
    RESULT("sparse_delay0_naive_equiv_1_plus_depth", "%.3f", 1.0 + rd0.AvgDepth());
    RESULT("sparse_loads_per_frame", "%.3f", double(rs.peers[0].stats.loads) / double(rs.peers[0].stats.frames));
    RESULT("resim_frames_per_frame", "%.3f", rs.ResimPerFrame());
    RESULT("avg_resim_depth", "%.2f", rs.AvgDepth());
    RESULT("avg_resim_depth_delay0", "%.2f", rd0.AvgDepth());
    RESULT("mispredict_rate_adaptive", "%.4f", rs.Mispredict());
    RESULT("mispredict_rate_repeat_last", "%.4f", rr.Mispredict());
    RESULT("mispredict_rate_adaptive_delay0", "%.4f", rd0.Mispredict());
}

static void TimeSyncTests() {
    std::printf("-- time sync: asymmetric link (15 ms / 135 ms one way), peer 1 clock 0.5 %% fast, 6000 frames\n");
    RunConfig rc;
    rc.peers = 2;
    rc.players = 2;
    rc.frames = 6000;
    rc.seed = 99;
    rc.link_fwd = Harness::Link(30, 3, 0.01);
    rc.link_back = Harness::Link(270, 3, 0.01);
    rc.skew = {0.0, 0.005};
    rc.start_us = {0, 90'000};
    const RunResult r = Harness::Run(rc);
    Print("time sync on", r);
    CHECK(r.ok, "time sync run correct: %s", r.why.c_str());
    CHECK(r.max_sync_diff <= 1.0, "peers within +-1 frame of the equal-lateness point after warm-up (max %.2f)",
          r.max_sync_diff);
    const double d0 = double(r.peers[0].stats.resim_frames) / double(r.peers[0].stats.frames);
    const double d1 = double(r.peers[1].stats.resim_frames) / double(r.peers[1].stats.frames);
    std::printf("  re-run frames per frame: PC 0 %.3f, PC 1 %.3f (balanced = fair)\n", d0, d1);
    RESULT("timesync_raw_wallclock_diff_frames", "%.3f", r.max_raw_diff);
    RESULT("timesync_resim_per_frame_pc0_pc1", "%.3f %.3f", d0, d1);
    RunConfig off = rc;
    off.base.time_sync = false;
    const RunResult ro = Harness::Run(off);
    Print("time sync off (comparison)", ro);
    RESULT("timesync_max_diff_frames", "%.3f", r.max_sync_diff);
    RESULT("timesync_mean_diff_frames", "%.3f", r.mean_sync_diff);
    RESULT("timesync_stall_pct", "%.3f", r.StallPct());
    RESULT("timesync_hitches_per_1000_frames", "%.3f", r.HitchesPerK());
    RESULT("timesync_off_max_diff_frames", "%.3f", ro.max_sync_diff);
    RESULT("timesync_off_stall_pct", "%.3f", ro.StallPct());
    CHECK(r.StallPct() < ro.StallPct(), "slew reduces waiting (%.3f%% vs %.3f%% without)", r.StallPct(), ro.StallPct());
    CHECK(r.HitchesPerK() == 0, "no wait longer than one tick with time sync on (%.3f per 1000 frames)", r.HitchesPerK());

    std::printf("-- time sync: 4 PCs, clocks -0.4/0/+0.5/+0.3 %%, 100 ms RTT\n");
    RunConfig q;
    q.peers = 4;
    q.players = 4;
    q.frames = 5000;
    q.seed = 5;
    q.link_fwd = Harness::Link(100, 5, 0.01);
    q.link_back = Harness::Link(100, 5, 0.01);
    q.skew = {-0.004, 0.0, 0.005, 0.003};
    q.start_us = {0, 50'000, 20'000, 70'000};
    const RunResult rq = Harness::Run(q);
    Print("4 PCs skewed clocks", rq);
    CHECK(rq.ok && rq.max_sync_diff <= 1.0, "4 PCs within +-1 frame (max %.2f)", rq.max_sync_diff);
    RESULT("timesync_4pc_max_diff_frames", "%.3f", rq.max_sync_diff);
}

// Two PCs held in lockstep (prediction 0, as before resim arms), session frames every `frame_us`; at session frame
// `arm` (if >= 0) both PCs turn prediction on at that same frame, as the agreed resim arm does (`arm1` >= 0: PC 1 at that frame).
struct LockstepRun {
    std::vector<std::pair<Frame, int>> ev0, ev1; // DelayChanged (frame, value) per PC
    Frame frames0 = 0, frames1 = 0;
    SessionStats st0{}, st1{};
    int desyncs = 0;
};
static LockstepRun RunLockstep(double rtt_ms, int64_t frame_us, int64_t run_us, Frame arm,
                               const std::function<void(SessionConfig&)>& tweak, Frame arm1 = -1, int taps = -1) {
    SimNetwork net(12);
    const int a = net.AddEndpoint(), b = net.AddEndpoint();
    net.SetAllLinks(Harness::Link(rtt_ms, 4, 0.0));
    SessionConfig c;
    c.num_players = 2;
    c.num_peers = 2;
    c.session_id = 6;
    c.peers[0] = {a, 1};
    c.peers[1] = {b, 2};
    c.initial_delay = 1;
    c.min_delay = 1;
    c.max_delay = 4;
    c.max_prediction = 8;
    tweak(c);
    SessionConfig c0 = c, c1 = c;
    c1.local_peer = 1;
    Session s0(c0, net.Endpoint(a)), s1(c1, net.Endpoint(b));
    s0.SetPredictionLimit(0);
    s1.SetPredictionLimit(0);
    ToyGame::Game g0, g1;
    std::vector<Request> rq;
    LockstepRun r;
    ToyGame::InputGen i0(3), i1(4);
    for (int64_t t = 0; t < run_us; t += 1000) {
        net.SetNow(t);
        auto step = [&](Session& s, ToyGame::Game& g, ToyGame::InputGen& ig, int player,
                        std::vector<std::pair<Frame, int>>& ev) {
            rq.clear();
            if (t % frame_us < 1000) {
                const Frame at = (&s == &s1 && arm1 >= 0) ? arm1 : arm;
                if (at >= 0 && s.CurrentFrame() == at && s.PredictionLimit() == 0)
                    s.SetPredictionLimit(8);
                Input8 in = ig.Next();
                if (taps >= 0) // button 1 tapped every other frame (phase `taps`); run both phases: one taps at the drop
                    in.buttons = uint16_t((in.buttons & ~2u) | (((s.CurrentFrame() + taps) & 1) ? 2u : 0u));
                s.AddLocalInput(player, in);
                s.AdvanceFrame(t, rq);
            } else {
                s.Poll(t);
            }
            ToyGame::Execute(g, rq, [&](Frame f, uint64_t v, const uint64_t*, int) { s.SetChecksum(f, v); });
            Event e;
            while (s.PopEvent(e)) {
                if (e.kind == EventKind::DelayChanged)
                    ev.emplace_back(e.frame, e.value);
                if (e.kind == EventKind::Desync)
                    ++r.desyncs;
            }
        };
        step(s0, g0, i0, 0, r.ev0);
        step(s1, g1, i1, 1, r.ev1);
    }
    r.frames0 = s0.CurrentFrame();
    r.frames1 = s1.CurrentFrame();
    r.st0 = s0.Stats();
    r.st1 = s1.Stats();
    return r;
}

static void DelayTests() {
    std::printf("-- adaptive delay: 2 PCs at 250 ms RTT starting at delay 1, and the policy itself\n");
    RunConfig rc;
    rc.peers = 2;
    rc.players = 2;
    rc.frames = 3000;
    rc.seed = 7;
    rc.link_fwd = Harness::Link(250, 10, 0.02);
    rc.link_back = Harness::Link(250, 10, 0.02);
    rc.base.initial_delay = 1;
    rc.verbose = false;
    const RunResult r = Harness::Run(rc);
    Print("adaptive delay 250 ms", r);
    CHECK(r.ok, "adaptive delay run correct: %s", r.why.c_str());
    CHECK(r.peers[0].stats.delay_changes >= 1 && r.peers[0].stats.delay_changes == r.peers[1].stats.delay_changes,
          "delay changed (%llu) and both PCs applied the same number of changes (%llu)",
          (unsigned long long)r.peers[0].stats.delay_changes, (unsigned long long)r.peers[1].stats.delay_changes);
    CHECK(r.peers[0].stats.late_delay_changes + r.peers[1].stats.late_delay_changes == 0,
          "every delay change arrived before its agreed frame");
    RESULT("delay_changes_250ms", "%llu", (unsigned long long)r.peers[0].stats.delay_changes);
    RESULT("late_delay_changes", "%llu",
           (unsigned long long)(r.peers[0].stats.late_delay_changes + r.peers[1].stats.late_delay_changes));
    RESULT("avg_depth_250ms_adaptive", "%.2f", r.AvgDepth());

    // Same-frame switch: run a session pair by hand and compare DelayChanged event frames.
    {
        SimNetwork net(11);
        const int a = net.AddEndpoint(), b = net.AddEndpoint();
        LinkParams l = Harness::Link(200, 5, 0.03);
        net.SetAllLinks(l);
        SessionConfig c;
        c.num_players = 2;
        c.num_peers = 2;
        c.session_id = 5;
        c.peers[0] = {a, 1};
        c.peers[1] = {b, 2};
        c.initial_delay = 0;
        SessionConfig c0 = c, c1 = c;
        c1.local_peer = 1;
        Session s0(c0, net.Endpoint(a)), s1(c1, net.Endpoint(b));
        ToyGame::Game g0, g1;
        std::vector<Request> rq;
        std::vector<std::pair<Frame, int>> ev0, ev1;
        ToyGame::InputGen i0(1), i1(2);
        for (int64_t t = 0; t < 60'000'000; t += 1000) {
            net.SetNow(t);
            auto step = [&](Session& s, ToyGame::Game& g, ToyGame::InputGen& ig, int player,
                            std::vector<std::pair<Frame, int>>& ev) {
                rq.clear();
                if (t % kTickUs < 1000) {
                    s.AddLocalInput(player, ig.Next());
                    s.AdvanceFrame(t, rq);
                } else {
                    s.Poll(t);
                }
                ToyGame::Execute(g, rq, [&](Frame f, uint64_t v, const uint64_t*, int) { s.SetChecksum(f, v); });
                Event e;
                while (s.PopEvent(e))
                    if (e.kind == EventKind::DelayChanged)
                        ev.emplace_back(e.frame, e.value);
            };
            step(s0, g0, i0, 0, ev0);
            step(s1, g1, i1, 1, ev1);
        }
        CHECK(!ev0.empty() && ev0 == ev1, "both PCs switched delay at the same frames (%zu / %zu changes)", ev0.size(),
              ev1.size());
        if (!ev0.empty())
            RESULT("delay_switch_frame_and_value", "%d %d", ev0[0].first, ev0[0].second);
    }

    // Lockstep (prediction held at 0, as before resim arms): the delay rises to cover the trip, agreed on both PCs.
    // Session frames are the game's pad reads (~16.7 ms): the policy sizes the cover with frame_ms.
    constexpr int64_t kPadUs = 16667;
    const auto game_cfg = [](SessionConfig& c) {
        c.frame_ms = 1000.0 / 60.0;
        c.lockstep_max_delay = 6;
    };
    {
        // 60 ms RTT: one way 30 + margin 8 = 38 ms -> 3 frames of 16.7 ms (the 33.3 ms tick gave 2: a stall each frame)
        const LockstepRun r = RunLockstep(60, kPadUs, 30'000'000, -1, game_cfg);
        CHECK(!r.ev0.empty() && r.ev0 == r.ev1 && r.ev0.back().second == 3,
              "lockstep at 60 ms, 16.7 ms frames: delay 3 on both PCs at the same frame (%zu changes, last %d)",
              r.ev0.size(), r.ev0.empty() ? -1 : r.ev0.back().second);
        CHECK(r.frames0 > 1500 && r.frames1 > 1500 && r.desyncs == 0,
              "lockstep at 60 ms keeps near full speed (frames %d / %d of 1800 in 30 s, desyncs %d)", int(r.frames0),
              int(r.frames1), r.desyncs);
        RESULT("lockstep_60ms_delay_and_frames", "%d %d", r.ev0.empty() ? -1 : r.ev0.back().second, int(r.frames0));
        // the old 33.3 ms sizing on the same link, for the record
        const LockstepRun o = RunLockstep(60, kPadUs, 30'000'000, -1, [](SessionConfig&) {});
        CHECK(o.frames0 < r.frames0, "33.3 ms sizing is slower in lockstep (%d vs %d frames)", int(o.frames0),
              int(r.frames0));
        RESULT("lockstep_60ms_frames_tick_vs_pad_sizing", "%d %d", int(o.frames0), int(r.frames0));
    }
    {
        // 140 ms RTT: needs 5 frames; the armed cap 4 would stall, the lockstep cap 6 allows it
        const LockstepRun r = RunLockstep(140, kPadUs, 30'000'000, -1, game_cfg);
        CHECK(!r.ev0.empty() && r.ev0 == r.ev1 && r.ev0.back().second == 5,
              "lockstep at 140 ms: delay 5 (above the armed cap 4) on both PCs (last %d)",
              r.ev0.empty() ? -1 : r.ev0.back().second);
        // 300 ms RTT: the lockstep cap holds at 6
        const LockstepRun h = RunLockstep(300, kPadUs, 30'000'000, -1, game_cfg);
        CHECK(!h.ev0.empty() && h.ev0 == h.ev1 && h.ev0.back().second == 6,
              "lockstep at 300 ms: delay capped at the lockstep cap 6 (last %d)", h.ev0.empty() ? -1 : h.ev0.back().second);
        // without a lockstep cap the armed cap applies
        const LockstepRun n = RunLockstep(140, kPadUs, 30'000'000, -1, [](SessionConfig& c) { c.frame_ms = 1000.0 / 60.0; });
        CHECK(!n.ev0.empty() && n.ev0.back().second == 4, "no lockstep cap: max_delay 4 holds (last %d)",
              n.ev0.empty() ? -1 : n.ev0.back().second);
        RESULT("lockstep_cap_140ms_300ms_nocap", "%d %d %d", r.ev0.empty() ? -1 : r.ev0.back().second,
               h.ev0.empty() ? -1 : h.ev0.back().second, n.ev0.empty() ? -1 : n.ev0.back().second);
    }
    {
        // The arm: both PCs turn prediction on at frame 900. The coordinator schedules the drop to the armed need at
        // once (one change, not one step per 5 calm readings), both PCs apply it at the same frame, and the presses of
        // the skipped frames are carried (keep_dropped_presses itself stays off).
        constexpr Frame kArm = 900;
        const LockstepRun r = RunLockstep(140, kPadUs, 30'000'000, kArm, game_cfg, -1, 0);
        const LockstepRun r2 = RunLockstep(140, kPadUs, 30'000'000, kArm, game_cfg, -1, 1);
        std::vector<std::pair<Frame, int>> after;
        for (const auto& e : r.ev0)
            if (e.first >= kArm)
                after.push_back(e);
        const int before = [&] {
            int v = 1;
            for (const auto& e : r.ev0)
                if (e.first < kArm)
                    v = e.second;
            return v;
        }();
        CHECK(r.ev0 == r.ev1 && before == 5 && !after.empty() && after[0].second == 3 && after[0].first <= kArm + 30,
              "arm drop: 5 -> 3 in one agreed change within 30 frames of the arm (before %d, first after %d at +%d)", before,
              after.empty() ? -1 : after[0].second, after.empty() ? -1 : int(after[0].first - kArm));
        CHECK(r.st0.carried_presses + r2.st0.carried_presses > 0 && r.st1.carried_presses + r2.st1.carried_presses > 0 &&
                  r.desyncs + r2.desyncs == 0,
              "arm drop keeps the presses of the skipped frames (carried %llu / %llu, dropped %llu / %llu, desyncs %d)",
              (unsigned long long)(r.st0.carried_presses + r2.st0.carried_presses),
              (unsigned long long)(r.st1.carried_presses + r2.st1.carried_presses),
              (unsigned long long)r.st0.dropped_local_inputs, (unsigned long long)r.st1.dropped_local_inputs, r.desyncs + r2.desyncs);
        RESULT("arm_drop_from_to_after_frames", "%d %d %d", before, after.empty() ? -1 : after[0].second,
               after.empty() ? -1 : int(after[0].first - kArm));
        // the non-coordinator arms late (after the drop applied): it still keeps the presses of the drop
        const LockstepRun l = RunLockstep(140, kPadUs, 30'000'000, kArm, game_cfg, kArm + 200, 0);
        const LockstepRun l2 = RunLockstep(140, kPadUs, 30'000'000, kArm, game_cfg, kArm + 200, 1);
        CHECK(l.ev0 == l.ev1 && l2.ev0 == l2.ev1 && l.st1.carried_presses + l2.st1.carried_presses > 0 &&
                  l.desyncs + l2.desyncs == 0,
              "late arm on the other PC: presses of the drop kept there too (carried %llu, desyncs %d)",
              (unsigned long long)(l.st1.carried_presses + l2.st1.carried_presses), l.desyncs + l2.desyncs);
        // fast_arm_drop off: the old slow path (one step per 5 calm readings), no carried presses
        const LockstepRun o = RunLockstep(140, kPadUs, 30'000'000, kArm, [&](SessionConfig& c) {
            game_cfg(c);
            c.fast_arm_drop = false;
        }, -1, 0);
        int first_after = -1;
        for (const auto& e : o.ev0)
            if (e.first >= kArm) {
                first_after = e.second;
                break;
            }
        CHECK(first_after == 4 && o.st0.carried_presses == 0 && o.st1.carried_presses == 0,
              "fast_arm_drop off: one step at a time (first after the arm %d), nothing carried", first_after);
    }

    // Policy unit checks
    DefaultDelayPolicy pol;
    DelayInputs in;
    in.have_rtt = true;
    in.current = 1;
    in.lo = 0;
    in.hi = 8;
    in.max_prediction = 8;
    in.rtt_p90_ms = 20;
    CHECK(DefaultDelayPolicy::Need(in, {}) == 0, "LAN needs delay 0 (got %d)", DefaultDelayPolicy::Need(in, {}));
    in.rtt_p90_ms = 110;
    CHECK(DefaultDelayPolicy::Need(in, {}) == 0, "110 ms p90 covered by 2 resim frames (got %d)",
          DefaultDelayPolicy::Need(in, {}));
    in.rtt_p90_ms = 300;
    CHECK(DefaultDelayPolicy::Need(in, {}) == 3, "300 ms p90 -> delay 3 (got %d)", DefaultDelayPolicy::Need(in, {}));
    {
        DelayInputs ls = in;
        ls.max_prediction = 0; // lockstep: nothing covered by prediction
        ls.rtt_p90_ms = 60;
        CHECK(DefaultDelayPolicy::Need(ls, {}) == 2, "lockstep 60 ms p90 -> delay 2 (got %d)",
              DefaultDelayPolicy::Need(ls, {}));
        ls.rtt_p90_ms = 20;
        CHECK(DefaultDelayPolicy::Need(ls, {}) == 1, "lockstep LAN -> delay 1 (got %d)", DefaultDelayPolicy::Need(ls, {}));
        ls.max_prediction = 8;
        ls.rtt_p90_ms = 60;
        CHECK(DefaultDelayPolicy::Need(ls, {}) == 0, "armed 60 ms -> covered by prediction (got %d)",
              DefaultDelayPolicy::Need(ls, {}));
        // 16.7 ms session frames: the same trip needs twice the frames
        ls.frame_ms = 1000.0 / 60.0;
        ls.max_prediction = 0;
        CHECK(DefaultDelayPolicy::Need(ls, {}) == 3, "lockstep 60 ms p90, 16.7 ms frames -> 3 (got %d)",
              DefaultDelayPolicy::Need(ls, {}));
        ls.max_prediction = 8;
        CHECK(DefaultDelayPolicy::Need(ls, {}) == 1, "armed 60 ms p90, 16.7 ms frames -> 1 (got %d)",
              DefaultDelayPolicy::Need(ls, {}));
        // lower_now (the arm): straight to the need, no calm readings, through a deep-resim hold
        DefaultDelayPolicy lp;
        ls.have_rtt = true;
        ls.current = 3;
        ls.resims = 0;
        CHECK(lp.Decide(ls) == 3, "without lower_now the first calm reading keeps 3");
        ls.lower_now = true;
        ls.now_us = 0;
        CHECK(lp.Decide(ls) == 1, "lower_now drops 3 -> 1 at once (got %d)", lp.Decide(ls));
    }
    in.current = 1;
    CHECK(pol.Decide(in) == 3, "raises at once");
    in.current = 3;
    in.rtt_p90_ms = 20;
    int lowered_after = 0;
    for (int i = 1; i <= 10 && !lowered_after; ++i) {
        in.now_us = i * 1'000'000;
        if (pol.Decide(in) == 2)
            lowered_after = i;
    }
    CHECK(lowered_after == 5, "lowers one step after 5 calm readings (after %d)", lowered_after);
    in.current = 1;
    in.rtt_p90_ms = 60;
    in.resims = 10;
    in.resim_depth_avg = 4.5;
    in.now_us = 50'000'000;
    CHECK(pol.Decide(in) == 2, "deep resims raise by one");
    in.resim_depth_avg = 0;
    in.resims = 0;
    in.current = 2;
    in.now_us = 51'000'000;
    for (int i = 0; i < 8; ++i)
        CHECK(pol.Decide(in) == 2, "held after a deep-resim raise");
}

static void DelayOnly() {
    std::printf("-- delay-only mode (prediction window 0) on the same core\n");
    RunConfig rc;
    rc.peers = 2;
    rc.players = 2;
    rc.frames = 2000;
    rc.seed = 31;
    rc.link_fwd = Harness::Link(100, 8, 0.03);
    rc.link_back = Harness::Link(100, 8, 0.03);
    rc.base.max_prediction = 0;
    rc.base.initial_delay = 3;
    const RunResult r = Harness::Run(rc);
    Print("window 0, 100 ms, 3 % loss", r);
    CHECK(r.ok, "delay-only run correct: %s", r.why.c_str());
    CHECK(r.peers[0].stats.saves == 0 && r.peers[0].stats.loads == 0 && r.peers[0].stats.resim_frames == 0,
          "no saves, loads or re-runs in delay-only mode");
    RESULT("delayonly_saves", "%llu", (unsigned long long)r.peers[0].stats.saves);
    RESULT("delayonly_stall_pct", "%.3f", r.StallPct());
}

static void DesyncTests() {
    std::printf("-- desync detection: peer 1's game drifts at frame 1234\n");
    for (int interval : {1, 8}) {
        RunConfig rc;
        rc.peers = 2;
        rc.players = 2;
        rc.frames = 2000;
        rc.seed = 77;
        rc.link_fwd = Harness::Link(80, 5, 0.05);
        rc.link_back = Harness::Link(80, 5, 0.05);
        rc.bias_peer = 1;
        rc.bias_frame = 1234;
        rc.base.checksum_interval = interval;
        const RunResult r = Harness::Run(rc);
        const Frame want = (1234 + interval - 1) / interval * interval;
        int seen = 0;
        bool frames_ok = true, region_ok = true, values_ok = true;
        for (const auto& e : r.desyncs) {
            ++seen;
            frames_ok &= e.frame == want && e.exact;
            region_ok &= e.region == 0; // bodies
            values_ok &= e.local_value != e.remote_value;
        }
        std::printf("  interval %d: %d reports, first frame %d (want %d), region %d\n", interval, seen,
                    r.desyncs.empty() ? -1 : r.desyncs[0].frame, want, r.desyncs.empty() ? -9 : r.desyncs[0].region);
        CHECK(seen == 2, "both PCs report the desync (interval %d, got %d)", interval, seen);
        CHECK(frames_ok, "reported frame is exactly the first diverging checksum frame (interval %d)", interval);
        CHECK(region_ok, "region 'bodies' named (interval %d)", interval);
        CHECK(values_ok, "both values reported");
        if (interval == 1) {
            RESULT("desync_frame_found", "%d", r.desyncs.empty() ? -1 : r.desyncs[0].frame);
            RESULT("desync_queries", "%llu", (unsigned long long)r.peers[0].stats.desync_queries);
            CHECK(r.peers[0].stats.desync_queries > 1, "binary search used (%llu queries)",
                  (unsigned long long)r.peers[0].stats.desync_queries);
        }
    }
}

static void LeaveTests() {
    std::printf("-- 2v2 leave: 4 PCs, PC 3 crashes at frame 900 / PC 2 leaves at frame 900\n");
    for (bool voluntary : {false, true}) {
        RunConfig rc;
        rc.peers = 4;
        rc.players = 4;
        rc.frames = 2500;
        rc.seed = voluntary ? 41 : 40;
        rc.link_fwd = Harness::Link(90, 6, 0.03);
        rc.link_back = Harness::Link(90, 6, 0.03);
        rc.kill_peer = voluntary ? 2 : 3;
        rc.kill_frame = 900;
        rc.kill_voluntary = voluntary;
        rc.base.disconnect_ms = 1500;
        const RunResult r = Harness::Run(rc);
        Print(voluntary ? "PC 2 leaves (bye)" : "PC 3 crashes (timeout)", r);
        CHECK(r.ok, "leave run correct: %s", r.why.c_str());
        Frame f = -1;
        bool same = true;
        int n = 0;
        for (const auto& e : r.leaves) {
            if (e.player != rc.kill_peer)
                continue;
            if (f < 0)
                f = e.frame;
            same &= e.frame == f;
            ++n;
        }
        CHECK(n == 3 && same, "all 3 remaining PCs agreed on the same neutral-from frame (%d reports, frame %d)", n, f);
        RESULT(voluntary ? "leave_bye_neutral_from" : "leave_crash_neutral_from", "%d", f);
    }
    std::printf("-- 1v1 / 2 PCs: the other PC vanishes -> session ends with a reason\n");
    RunConfig rc;
    rc.peers = 2;
    rc.players = 4;
    rc.frames = 1500;
    rc.seed = 43;
    rc.link_fwd = Harness::Link(40, 2, 0.0);
    rc.link_back = Harness::Link(40, 2, 0.0);
    rc.kill_peer = 1;
    rc.kill_frame = 600;
    rc.base.disconnect_ms = 1500;
    rc.limit_us = 40'000'000;
    const RunResult r = Harness::Run(rc);
    CHECK(!r.ok && r.why.find("no live peer") != std::string::npos, "session ended (not hung): %s", r.why.c_str());
}

static void HandshakeTests() {
    std::printf("-- handshake refusal\n");
    auto run = [](auto mutate) {
        SimNetwork net(1);
        const int a = net.AddEndpoint(), b = net.AddEndpoint();
        SessionConfig c;
        c.num_players = 2;
        c.num_peers = 2;
        c.session_id = 9;
        c.peers[0] = {a, 1};
        c.peers[1] = {b, 2};
        c.manifest.game_version = 102;
        c.manifest.float_digest = 0xF1;
        c.manifest.mxcsr = 0x1F80;
        SessionConfig c0 = c, c1 = c;
        c1.local_peer = 1;
        mutate(c1);
        Session s0(c0, net.Endpoint(a)), s1(c1, net.Endpoint(b));
        std::vector<Request> rq;
        EndReason r0 = EndReason::None, r1 = EndReason::None;
        bool synced = false;
        for (int64_t t = 0; t < 3'000'000; t += 5000) {
            net.SetNow(t);
            s0.Poll(t);
            s1.Poll(t);
            Event e;
            while (s0.PopEvent(e)) {
                if (e.kind == EventKind::SessionEnded)
                    r0 = e.reason;
                synced |= e.kind == EventKind::Synchronized;
            }
            while (s1.PopEvent(e))
                if (e.kind == EventKind::SessionEnded)
                    r1 = e.reason;
        }
        return std::make_tuple(r0, r1, synced);
    };
    {
        auto [r0, r1, synced] = run([](SessionConfig&) {});
        CHECK(synced && r0 == EndReason::None, "matching PCs synchronize");
    }
    {
        auto [r0, r1, synced] = run([](SessionConfig& c) { c.manifest.game_version = 101; });
        CHECK(!synced && r0 == EndReason::ManifestMismatch && r1 == EndReason::ManifestMismatch,
              "game version mismatch refused on both PCs (%s / %s)", ToString(r0), ToString(r1));
    }
    {
        auto [r0, r1, synced] = run([](SessionConfig& c) { c.manifest.float_digest = 0xF2; });
        CHECK(!synced && r0 == EndReason::DeterminismMismatch && r1 == EndReason::DeterminismMismatch,
              "float self-test mismatch refused on both PCs (%s / %s)", ToString(r0), ToString(r1));
        std::printf("  message: \"%s\"\n", ToString(r0));
    }
    {
        auto [r0, r1, synced] = run([](SessionConfig& c) { c.manifest.mxcsr = 0x9FC0; });
        CHECK(!synced && r0 == EndReason::DeterminismMismatch, "MXCSR mismatch refused");
    }
    {
        auto [r0, r1, synced] = run([](SessionConfig& c) { c.initial_delay = 3; });
        CHECK(!synced && r0 == EndReason::ConfigMismatch, "setup mismatch refused");
    }
}

static void SpectatorTest() {
    std::printf("-- spectator fed by PC 0 with a 1 s buffer\n");
    RunConfig rc;
    rc.peers = 2;
    rc.players = 2;
    rc.frames = 2500;
    rc.seed = 55;
    rc.link_fwd = Harness::Link(120, 8, 0.05);
    rc.link_back = Harness::Link(120, 8, 0.05);
    rc.spectator = true;
    rc.spectator_delay = 30;
    const RunResult r = Harness::Run(rc);
    Print("spectator", r);
    CHECK(r.ok, "spectator run correct: %s", r.why.c_str());
    CHECK(r.spectator_reached >= rc.frames && r.spectator_compared >= rc.frames - 1,
          "spectator reproduced every frame's checksum (%d compared)", r.spectator_compared);
    RESULT("spectator_frames_checked", "%d", r.spectator_compared);
}

// A misprediction found by Poll() between frames is only acted on at the next AdvanceFrame:
// CorrectionPending() must say so, also when every frame is already confirmed (the resim link's
// Draining phase leaves only when nothing is pending; review of 3202862, #1).
static void CorrectionTests() {
    std::printf("-- correction pending between frames\n");
    SimNetwork net(23);
    const int a = net.AddEndpoint(), b = net.AddEndpoint();
    net.SetAllLinks(Harness::Link(60, 5, 0.02));
    SessionConfig c;
    c.num_players = 2;
    c.num_peers = 2;
    c.session_id = 9;
    c.peers[0] = {a, 1};
    c.peers[1] = {b, 2};
    c.initial_delay = 0;
    SessionConfig c0 = c, c1 = c;
    c1.local_peer = 1;
    Session s0(c0, net.Endpoint(a)), s1(c1, net.Endpoint(b));
    ToyGame::Game g0, g1;
    ToyGame::InputGen i0(3), i1(4);
    std::vector<Request> rq;
    int pending_seen = 0, pending_all_confirmed = 0, pending_then_load = 0, pending_left = 0;
    bool was_pending = false;
    for (int64_t t = 0; t < 20'000'000; t += 1000) {
        net.SetNow(t);
        auto step = [&](Session& s, ToyGame::Game& g, ToyGame::InputGen& ig, int player, bool watch) {
            rq.clear();
            if (t % kTickUs < 1000) {
                s.AddLocalInput(player, ig.Next());
                s.AdvanceFrame(t, rq);
                if (watch && was_pending) {
                    bool load = false;
                    for (const Request& q : rq)
                        load = load || q.kind == RequestKind::Load;
                    pending_then_load += load ? 1 : 0;
                    pending_left += s.CorrectionPending() ? 1 : 0;
                    was_pending = false;
                }
            } else {
                s.Poll(t);
                if (watch && s.CorrectionPending() && !was_pending) {
                    was_pending = true;
                    ++pending_seen;
                    const Frame conf = s.ConfirmedFrame();
                    if (conf != kFrameMax && conf + 1 >= s.CurrentFrame())
                        ++pending_all_confirmed;
                }
            }
            ToyGame::Execute(g, rq, [&](Frame f, uint64_t v, const uint64_t*, int) { s.SetChecksum(f, v); });
        };
        step(s0, g0, i0, 0, true);
        step(s1, g1, i1, 1, false);
    }
    CHECK(pending_seen > 10, "Poll found mispredictions between frames (%d)", pending_seen);
    CHECK(pending_all_confirmed > 0,
          "some were found with every frame already confirmed (%d): the drain must not end there",
          pending_all_confirmed);
    CHECK(pending_then_load == pending_seen, "every pending correction rewound at the next frame (%d of %d)",
          pending_then_load, pending_seen);
    CHECK(pending_left == 0, "nothing pending after that frame (%d)", pending_left);
    RESULT("corrections_found_between_frames", "%d", pending_seen);
}

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    std::string only = argc > 2 && std::string(argv[1]) == "--only" ? argv[2] : "";
    auto want = [&](const char* n) { return only.empty() || only == n; };
    if (want("handshake"))
        HandshakeTests();
    if (want("efficiency"))
        Efficiency();
    if (want("timesync"))
        TimeSyncTests();
    if (want("delay"))
        DelayTests();
    if (want("delayonly"))
        DelayOnly();
    if (want("desync"))
        DesyncTests();
    if (want("leave"))
        LeaveTests();
    if (want("correction"))
        CorrectionTests();
    if (want("spectator"))
        SpectatorTest();
    if (want("matrix"))
        Matrix(Check::g_long);
    return Check::Finish("session_test");
}
