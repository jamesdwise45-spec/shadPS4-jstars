// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// pace_test.cpp -- time sync applied the way the emulator applies it: each PC's frames are paced by a simulated
// present thread (60 Hz vblanks on that PC's own, slightly wrong clock; one game frame per 2 vblanks), and the vblank
// period is stretched or shortened by Pace::Pacer from HostLoop::RateMultiplier(). Two HostLoops over the simulated
// network, toy game, delay-based and resim (window 8).
//   * Pacer unit checks (rate clamp, per-vblank adjust adds up, off / clear give exactly 0).
//   * Slew bounds: +1 % when behind, -0.5 % when ahead; the 4.5 % two-speed option; the hold advisor.
//   * Different clock rates (+0.4 % / -0.3 %): offset, stalls and the host/joiner prediction balance, pacing off/on.
//   * A 2-frame initial lead: time to converge with the default slew, the fast slew, and the hold.
//   * Arrival stamps: round-trip estimate when packets are only read at frame boundaries.
// Every run also checks that both PCs ran the same inputs and reached the same state.

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <vector>

#include "jstars/net/host_loop.h"
#include "jstars/net/pace.h"
#include "jstars/netcore/sim_network.h"
#include "jstars/netcore/tests/check.h"
#include "jstars/netcore/tests/toy_game.h"
#include "pair.h"

using namespace JStars;
using Netcore::Frame;
using Netcore::Input8;

namespace {

void PacerUnit() {
    std::printf("-- pacer\n");
    Net::Pace::Pacer p;
    const int64_t period = 16'666'667;
    CHECK(p.VblankAdjustNs(period) == 0, "rate 1.0: no adjust");
    p.SetRate(1.01);
    int64_t sum = 0;
    for (int i = 0; i < 6000; ++i)
        sum += p.VblankAdjustNs(period);
    const double want = 6000.0 * (double(period) / 1.01 - double(period));
    CHECK(std::fabs(double(sum) - want) < 2.0, "6000 vblanks at 1.01 add up to period/rate (%lld vs %.1f ns)",
          (long long)sum, want);
    CHECK(sum < 0, "faster rate shortens vblanks");
    p.SetRate(0.995);
    CHECK(p.VblankAdjustNs(period) > 0, "slower rate lengthens vblanks");
    p.SetRate(1.5);
    CHECK(std::fabs(p.Rate() - (1.0 + Net::Pace::Pacer::kMaxAdjust)) < 1e-9, "rate clamped (%.4f)", p.Rate());
    p.SetRate(std::nan(""));
    CHECK(p.Rate() == 1.0, "NaN counts as 1.0");
    p.SetRate(0.99);
    p.Clear();
    CHECK(p.VblankAdjustNs(period) == 0, "Clear: exactly 0 again");
    p.SetEnabled(false);
    p.SetRate(0.99);
    CHECK(p.VblankAdjustNs(period) == 0 && p.Rate() == 1.0, "off: SetRate ignored");
}

void SlewUnit() {
    std::printf("-- slew bounds and hold advisor\n");
    Netcore::TimeSync ts;
    Netcore::TimeSyncParams tp;
    tp.max_fast = 0.01;
    tp.max_slow = 0.005;
    ts.Configure(tp, true);
    ts.Sample(1, 4.0, -4.0); // 4 frames ahead
    CHECK(std::fabs(ts.ClockRateAdjust() + 0.005) < 1e-12, "ahead: at most 0.5 %% slower (%.4f)", ts.ClockRateAdjust());
    ts.Remove(1);
    ts.Sample(1, -4.0, 4.0);
    CHECK(std::fabs(ts.ClockRateAdjust() - 0.01) < 1e-12, "behind: at most 1 %% faster (%.4f)", ts.ClockRateAdjust());
    tp.far_max = 0.045;
    ts.Configure(tp, true);
    CHECK(std::fabs(ts.ClockRateAdjust() - 0.045) < 1e-12, "fast slew: up to 4.5 %% while >= 1 frame apart (%.4f)",
          ts.ClockRateAdjust());
    ts.Remove(1);
    ts.Sample(1, 0.4, -0.4);
    CHECK(std::fabs(ts.ClockRateAdjust() + 0.005) < 1e-12, "fast slew: gentle bounds below 1 frame (%.4f)",
          ts.ClockRateAdjust());

    Netcore::HoldAdvisor h;
    CHECK(!h.Step(10, true), "off by default");
    Netcore::HoldParams hp;
    hp.ahead_frames = 3;
    h.Configure(hp);
    int first = -1, holds = 0;
    for (int f = 0; f < 600; ++f)
        if (h.Step(3.5, f % 20 < 15)) {
            if (first < 0)
                first = f;
            ++holds;
        }
    CHECK(first >= 59 && first < 130, "first hold after 60 frames ahead (frame %d)", first);
    CHECK(holds <= 10, "at most one hold per 60 frames (%d in 600)", holds);
    Netcore::HoldAdvisor busy;
    busy.Configure(hp);
    int busy_first = -1;
    for (int f = 0; f < 300 && busy_first < 0; ++f)
        if (busy.Step(3.5, false))
            busy_first = f;
    CHECK(busy_first >= 119, "busy input: holds only after force_frames (frame %d)", busy_first);
    Netcore::HoldAdvisor near;
    near.Configure(hp);
    bool any = false;
    for (int f = 0; f < 600; ++f)
        any |= near.Step(2.5, true);
    CHECK(!any, "never holds below the threshold");
}

// ---------------------------------------------------------------------------------------------------- paced pair

// SimNetwork endpoint seen from a PC whose clock runs (1 + skew) x real time: arrival stamps in that PC's clock.
class SkewedEp final : public Netcore::Transport {
public:
    SkewedEp(Netcore::Transport& in, double skew, int64_t start) : in_(in), skew_(skew), start_(start) {}
    void Send(int to, std::span<const uint8_t> d) override { in_.Send(to, d); }
    int Receive(int& from, uint8_t* buf, size_t cap) override { return in_.Receive(from, buf, cap); }
    int64_t LastArrivalUs() const override {
        const int64_t g = in_.LastArrivalUs();
        return g < 0 ? -1 : start_ + int64_t(double(g - start_) * (1.0 + skew_));
    }

private:
    Netcore::Transport& in_;
    double skew_;
    int64_t start_;
};

struct PaceRun {
    bool pace = true;
    bool fast_slew = false;
    double hold = 0;
    bool arrival = false;
    bool poll_between = true;     // false: packets are only read at frame boundaries (no receive thread)
    int window = 0;               // 0 = delay-based
    int delay = 2;
    double skew0 = 0.0, skew1 = 0.0;
    int64_t start1_us = 0;        // > 0: the joiner starts later (the host leads)
    double rtt_ms = 80;
    double loss = 0;
    Frame frames = 5400;          // 3 minutes
    uint64_t seed = 7;
};

struct PaceResult {
    bool same = true;
    Frame reached0 = 0, reached1 = 0;
    double mean_abs_offset_late = 0; // true offset (frames), second half
    double max_abs_offset_late = 0;
    double converge_s = -1;          // first time |true offset| < 0.25 after which it stays < 0.5
    uint64_t missed_slots = 0;       // frames that ran later than their vblank pair (stalls / hitches)
    uint64_t predicted0 = 0, predicted1 = 0, resim0 = 0, resim1 = 0;
    uint64_t holds = 0, holds0 = 0;
    double est0 = 0, est1 = 0; // session estimates at the end (frames ahead)
    double ping_ms = 0;
    double rate_dev_max = 0;
    std::string why;
};

struct PacedSide {
    int index = 0;
    double skew = 0;
    int64_t start = 0;
    ToyGame::Game game{4242};
    ToyGame::InputGen pad;
    Input8 cur{};
    bool have_cur = false;
    std::unique_ptr<SkewedEp> ep;
    std::unique_ptr<Net::HostLoop> loop;
    Net::Pace::Pacer pacer;
    int64_t now = 0;               // local clock
    double next_vblank = 0;        // local us
    uint64_t vblank = 0;
    uint64_t next_frame_vblank = 0;
    bool waiting = false;
    Frame reached = 0;
    double last_run_local = 0;
    std::vector<Netcore::InputFrame> ran;
    std::vector<uint64_t> cs;
    std::vector<Netcore::Request> reqs;
    explicit PacedSide(int i, uint64_t seed) : index(i), pad(seed) {}
};

PaceResult RunPaced(const PaceRun& cfg) {
    PaceResult res;
    Netcore::SimNetwork net(cfg.seed);
    const int e0 = net.AddEndpoint(), e1 = net.AddEndpoint();
    Netcore::LinkParams lp;
    lp.delay_ms = cfg.rtt_ms / 2;
    lp.jitter_ms = 2;
    lp.loss = cfg.loss;
    net.SetAllLinks(lp);
    auto pinfo = Pair::DefaultSim();
    PacedSide s0(0, cfg.seed * 31 + 1), s1(1, cfg.seed * 31 + 2);
    PacedSide* sides[2] = {&s0, &s1};
    s0.skew = cfg.skew0;
    s1.skew = cfg.skew1;
    s1.start = cfg.start1_us;
    for (int i = 0; i < 2; ++i) {
        PacedSide& s = *sides[i];
        s.ep = std::make_unique<SkewedEp>(net.Endpoint(i == 0 ? e0 : e1), s.skew, s.start);
        Net::HostLoopConfig hc;
        hc.info = i == 0 ? pinfo.info0 : pinfo.info1;
        hc.info.input_delay = uint8_t(cfg.delay);
        hc.peer_address = i == 0 ? e1 : e0;
        hc.process_nonce = 0x5000 + uint64_t(i);
        hc.adaptive_delay = false;
        hc.min_delay = hc.max_delay = cfg.delay;
        hc.max_prediction = cfg.window;
        hc.time_sync_max_fast = 0.01;
        hc.time_sync_max_slow = 0.005;
        hc.time_sync_far_max = cfg.fast_slew ? 0.045 : 0.0;
        hc.hold_ahead_frames = cfg.hold;
        hc.arrival_time = cfg.arrival;
        hc.sparse_max_gap = 1;
        Net::HostLoopHooks hk;
        hk.now_us = [&s] { return s.now; };
        hk.checksum = [&s](Frame f, Net::ChecksumResult& out) {
            if (f < 0 || s.game.Frame() != uint32_t(f + 1))
                return false;
            out.value = s.game.Checksum();
            return true;
        };
        s.loop = std::make_unique<Net::HostLoop>(hc, *s.ep, std::move(hk));
        s.pacer.SetEnabled(cfg.pace);
        s.next_vblank = double(s.start);
    }
    const int64_t period_ns = 16'666'667;
    const int64_t limit = int64_t(cfg.frames) * 33'334 * 3 + 30'000'000;
    const int64_t step = 250;
    double sum_off = 0;
    int n_off = 0;
    int64_t below_since = -1;
    for (int64_t t = 0; t <= limit; t += step) {
        net.SetNow(t);
        for (PacedSide* sp : sides) {
            PacedSide& s = *sp;
            if (t < s.start)
                continue;
            s.now = s.start + int64_t(double(t - s.start) * (1.0 + s.skew));
            if (s.reached >= cfg.frames) {
                if ((t / step) % 20 == 0)
                    s.loop->Poll();
                continue;
            }
            // present thread: vblanks on the local clock, period stretched by the pacer
            while (double(s.now) >= s.next_vblank) {
                ++s.vblank;
                s.next_vblank += double(period_ns + s.pacer.VblankAdjustNs(period_ns)) / 1000.0;
            }
            const bool boundary_due = s.vblank >= s.next_frame_vblank;
            if (!boundary_due) {
                if (cfg.poll_between && (t / step) % 16 == 0)
                    s.loop->Poll(); // a receive thread / keep-alive between frames
                continue;
            }
            if (s.waiting && (t / step) % 4 != 0)
                continue; // the wait wakes about every ms
            if (!s.have_cur) {
                s.cur = s.pad.Next();
                s.cur.buttons = uint16_t((s.cur.buttons & 0x3FFF) | Pair::kMarker[s.index]);
                s.have_cur = true;
            }
            bool ran = false;
            if (cfg.window == 0) {
                const Net::TickResult r = s.loop->Tick(s.cur);
                if (r.kind == Net::TickKind::Run) {
                    s.game.Advance(r.inputs, 2);
                    s.ran.push_back(r.inputs);
                    s.cs.push_back(s.game.Checksum());
                    ran = true;
                }
            } else {
                const Net::TickKind k = s.loop->TickRequests(s.cur, s.reqs);
                if (k == Net::TickKind::Run) {
                    Frame newest = -1;
                    for (const auto& q : s.reqs)
                        if (q.kind == Netcore::RequestKind::Advance && !q.resim)
                            newest = q.frame;
                    ToyGame::Execute(s.game, s.reqs, [&s](Frame f, uint64_t v, const uint64_t*, int) {
                        Net::ChecksumResult c;
                        c.value = v;
                        s.loop->SetChecksum(f, c);
                    });
                    ran = newest >= 0;
                }
            }
            s.pacer.SetRate(s.loop->Ended() ? 1.0 : s.loop->RateMultiplier());
            res.rate_dev_max = std::max(res.rate_dev_max, std::fabs(s.pacer.Rate() - 1.0));
            if (ran) {
                if (s.vblank > s.next_frame_vblank)
                    ++res.missed_slots; // ran after its vblank: the flip slot was missed (a visible hitch)
                s.next_frame_vblank = s.vblank + 2;
                s.have_cur = false;
                s.waiting = false;
                ++s.reached;
                s.last_run_local = double(s.now);
            } else {
                s.waiting = true;
            }
        }
        // true offset: frame positions at this instant (frame + fraction of the current frame's 2 vblanks)
        if ((t % 100'000) == 0 && t >= cfg.start1_us && s0.reached > 30 && s1.reached > 30 &&
            s0.reached < cfg.frames && s1.reached < cfg.frames) {
            auto pos = [](const PacedSide& s) {
                const double frac = std::clamp((double(s.now) - s.last_run_local) / 33'333.0, 0.0, 1.0);
                return double(s.reached) + frac;
            };
            const double off = pos(s0) - pos(s1);
            if (std::fabs(off) < 0.25) {
                if (below_since < 0)
                    below_since = t;
            } else if (std::fabs(off) >= 0.5) {
                below_since = -1;
            }
            if (s0.reached > cfg.frames / 2) {
                sum_off += std::fabs(off);
                ++n_off;
                res.max_abs_offset_late = std::max(res.max_abs_offset_late, std::fabs(off));
            }
        }
        if (s0.reached >= cfg.frames && s1.reached >= cfg.frames)
            break;
    }
    res.reached0 = s0.reached;
    res.reached1 = s1.reached;
    res.mean_abs_offset_late = n_off ? sum_off / n_off : 0;
    res.converge_s = below_since >= 0 ? double(below_since - cfg.start1_us) / 1e6 : -1;
    if (const auto* ses = s0.loop->GetSession()) {
        res.predicted0 = ses->Stats().predicted_inputs;
        res.resim0 = ses->Stats().resim_frames;
    }
    if (const auto* ses = s1.loop->GetSession()) {
        res.predicted1 = ses->Stats().predicted_inputs;
        res.resim1 = ses->Stats().resim_frames;
    }
    res.holds = s0.loop->GetNetStats().holds + s1.loop->GetNetStats().holds;
    res.holds0 = s0.loop->GetNetStats().holds;
    res.est0 = s0.loop->FrameOffset();
    res.est1 = s1.loop->FrameOffset();
    res.ping_ms = s0.loop->GetNetStats().ping_ms;
    if (cfg.window == 0) {
        const size_t n = std::min(s0.ran.size(), s1.ran.size());
        for (size_t f = 0; f < n && res.same; ++f)
            if (!(s0.ran[f] == s1.ran[f]) || s0.cs[f] != s1.cs[f]) {
                res.same = false;
                res.why = "frame " + std::to_string(f) + " differs";
            }
    } else {
        // Predicted frames at the end may not be corrected yet: compare the checksum chain at the newest frame both
        // PCs have finalized (it covers every frame before it).
        const auto* a = s0.loop->GetSession();
        const auto* b = s1.loop->GetSession();
        const Frame f = (a && b) ? std::min(a->FinalizedFrame(), b->FinalizedFrame()) : -1;
        if (f < cfg.frames / 2 || a->ChainAt(f) == 0 || a->ChainAt(f) != b->ChainAt(f)) {
            res.same = false;
            res.why = "checksum chain differs or too short at frame " + std::to_string(f);
        }
    }
    if (s0.loop->Ended() || s1.loop->Ended()) {
        res.same = false;
        res.why += " ended: " + s0.loop->End().message + " / " + s1.loop->End().message;
    }
    return res;
}

void Print(const char* name, const PaceResult& r) {
    std::printf("  %-46s offset mean %.3f max %.2f, converged %.1f s, missed slots %llu, predicted %llu/%llu, re-run "
                "%llu/%llu, holds %llu, max slew %.2f %%%s%s\n",
                name, r.mean_abs_offset_late, r.max_abs_offset_late, r.converge_s, (unsigned long long)r.missed_slots,
                (unsigned long long)r.predicted0, (unsigned long long)r.predicted1, (unsigned long long)r.resim0,
                (unsigned long long)r.resim1, (unsigned long long)r.holds, r.rate_dev_max * 100.0,
                r.same ? "" : "  -- ", r.same ? "" : r.why.c_str());
}

void ClockRates() {
    std::printf("-- clock rates differ (host +0.4 %%, joiner -0.3 %%), 80 ms RTT, 3 minutes\n");
    for (int window : {0, 8}) {
        PaceRun c;
        c.window = window;
        c.delay = window ? 1 : 3;
        c.skew0 = 0.004;
        c.skew1 = -0.003;
        PaceRun off = c;
        off.pace = false;
        const PaceResult a = RunPaced(off), b = RunPaced(c);
        Print(window ? "resim, pacing off (before)" : "delay-based, pacing off (before)", a);
        Print(window ? "resim, pacing on" : "delay-based, pacing on", b);
        CHECK(a.same && b.same, "window %d: both PCs ran the same game", window);
        CHECK(a.reached0 >= c.frames && b.reached0 >= c.frames, "window %d: runs finished", window);
        CHECK(b.mean_abs_offset_late < 0.35, "window %d: paced PCs stay within a third of a frame (%.3f)", window,
              b.mean_abs_offset_late);
        CHECK(b.rate_dev_max <= 0.0100001, "window %d: slew within +1 %% / -0.5 %% (%.4f)", window, b.rate_dev_max);
        if (window == 0) {
            CHECK(b.missed_slots * 2 < a.missed_slots + 2, "delay-based: pacing at least halves the late frames (%llu vs "
                  "%llu)", (unsigned long long)b.missed_slots, (unsigned long long)a.missed_slots);
            RESULT("pace_lockstep_missed_slots_off_on", "%llu %llu", (unsigned long long)a.missed_slots,
                   (unsigned long long)b.missed_slots);
            RESULT("pace_lockstep_mean_offset_off_on", "%.3f %.3f", a.mean_abs_offset_late, b.mean_abs_offset_late);
        } else {
            const auto ratio = [](const PaceResult& r) {
                const double lo = double(std::min(r.predicted0, r.predicted1));
                return lo > 0 ? double(std::max(r.predicted0, r.predicted1)) / lo : 99.0;
            };
            CHECK(ratio(b) < ratio(a) && ratio(b) < 1.25,
                  "resim: predictions balanced between the PCs (ratio %.2f, off %.2f)", ratio(b), ratio(a));
            RESULT("pace_resim_prediction_ratio_off_on", "%.2f %.2f", ratio(a), ratio(b));
            RESULT("pace_resim_mean_offset_off_on", "%.3f %.3f", a.mean_abs_offset_late, b.mean_abs_offset_late);
            RESULT("pace_resim_rerun_frames_off_on", "%llu %llu", (unsigned long long)(a.resim0 + a.resim1),
                   (unsigned long long)(b.resim0 + b.resim1));
        }
    }
}

void InitialLead() {
    std::printf("-- 2-frame initial lead (joiner starts 67 ms late), resim window 8, 80 ms RTT\n");
    PaceRun c;
    c.window = 8;
    c.delay = 1;
    c.start1_us = 66'667;
    c.frames = 2700;
    PaceRun off = c;
    off.pace = false;
    PaceRun fast = c;
    fast.fast_slew = true;
    PaceRun hold = c;
    hold.pace = false; // the fallback alone (the slew closes this lead before a hold is due)
    hold.hold = 1.0;   // a lower threshold than the game's 3 so this lead triggers it
    const PaceResult a = RunPaced(off), b = RunPaced(c), f = RunPaced(fast), h = RunPaced(hold);
    Print("pacing off", a);
    Print("default slew (+1 % / -0.5 %)", b);
    Print("fast slew (4.5 %)", f);
    Print("pacing off, hold at 1 frame (fallback alone)", h);
    CHECK(a.same && b.same && f.same && h.same, "all runs ran the same game on both PCs");
    CHECK(a.mean_abs_offset_late > 1.0, "without pacing the lead stays (%.2f frames)", a.mean_abs_offset_late);
    CHECK(b.converge_s > 0 && b.converge_s < 20, "default slew converges (%.1f s)", b.converge_s);
    CHECK(f.converge_s > 0 && f.converge_s < b.converge_s, "fast slew converges sooner (%.1f s vs %.1f s)",
          f.converge_s, b.converge_s);
    CHECK(f.converge_s < 4, "fast slew closes 2 frames in a few seconds (%.1f s)", f.converge_s);
    CHECK(h.holds >= 1 && h.holds <= 3 && h.mean_abs_offset_late < 0.75,
          "the hold fires once or twice and removes the lead (%llu holds, offset %.3f)", (unsigned long long)h.holds,
          h.mean_abs_offset_late);
    CHECK(b.mean_abs_offset_late < 0.35 && f.mean_abs_offset_late < 0.35, "both stay converged (%.3f, %.3f)",
          b.mean_abs_offset_late, f.mean_abs_offset_late);
    RESULT("pace_lead2_converge_s_default_fast", "%.1f %.1f", b.converge_s, f.converge_s);
    RESULT("pace_lead2_hold_only_holds_offset", "%llu %.3f", (unsigned long long)h.holds, h.mean_abs_offset_late);
    RESULT("pace_lead2_mean_offset_off_default_fast", "%.3f %.3f %.3f", a.mean_abs_offset_late,
           b.mean_abs_offset_late, f.mean_abs_offset_late);
}

void ArrivalStamps() {
    std::printf("-- arrival stamps: packets read only at frame boundaries, 80 ms RTT (true)\n");
    PaceRun c;
    c.window = 8;
    c.delay = 1;
    c.frames = 1800;
    c.poll_between = false;
    PaceRun st = c;
    st.arrival = true;
    const PaceResult a = RunPaced(c), b = RunPaced(st);
    std::printf("  ping estimate: read time %.1f ms, arrival stamps %.1f ms (link 80 + 0..2 ms jitter each way)\n",
                a.ping_ms, b.ping_ms);
    CHECK(a.same && b.same, "both runs ran the same game");
    CHECK(std::fabs(b.ping_ms - 82.0) < std::fabs(a.ping_ms - 82.0), "arrival stamps estimate the RTT better");
    CHECK(std::fabs(b.ping_ms - 82.0) < 5.0, "arrival-stamped RTT within 5 ms (%.1f)", b.ping_ms);
    CHECK(b.mean_abs_offset_late < 0.35, "still converged (%.3f)", b.mean_abs_offset_late);
    RESULT("pace_ping_ms_read_vs_arrival", "%.1f %.1f", a.ping_ms, b.ping_ms);
}

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    PacerUnit();
    SlewUnit();
    ClockRates();
    InitialLead();
    ArrivalStamps();
    return Check::Finish("pace_test");
}
