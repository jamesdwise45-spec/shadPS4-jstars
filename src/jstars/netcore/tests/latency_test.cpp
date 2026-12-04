// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// latency_test.cpp -- input redundancy and the mid-frame resend (SessionConfig::resend_unacked_us).
//   redundancy: every Game packet a PC sends carries all of its inputs the other PC does not hold yet (no gap, newest
//     included), within the packet cap, under loss and a 1 s link cut.
//   loss recovery: frames delayed per lost packet with and without the mid-frame resend, in delay-based play (time
//     spent waiting) and in resim play (re-run frames), at 2-5 % loss. Before = resend off (the old behaviour).
//   Every run is still checked against the offline replay by the harness (inputs, checksums, ownership).

#include <algorithm>
#include <cstdio>
#include <functional>
#include <memory>
#include <vector>

#include "check.h"
#include "harness.h"

using namespace JStars::Netcore;
using Harness::RunConfig;
using Harness::RunResult;

namespace {

// ---------------------------------------------------------------------------------------------------------- redundancy

// Wraps a SimNetwork endpoint and inspects every Game packet the owning session sends.
class Tap final : public Transport {
public:
    explicit Tap(Transport& inner) : inner_(inner) {}
    void Send(int to, std::span<const uint8_t> data) override {
        largest = std::max(largest, data.size());
        if (inspect)
            inspect(data);
        inner_.Send(to, data);
    }
    int Receive(int& from, uint8_t* buf, size_t cap) override { return inner_.Receive(from, buf, cap); }
    std::function<void(std::span<const uint8_t>)> inspect;
    size_t largest = 0;

private:
    Transport& inner_;
};

// Newest frame of `player` that `s` holds without a gap from `from` on (kNoFrame if it lacks `from`).
Frame Contiguous(const Session& s, int player, Frame from) {
    Input8 in;
    Frame f = std::max(from, Frame(0));
    if (!s.ConfirmedInput(f, player, in))
        return f - 1;
    while (s.ConfirmedInput(f + 1, player, in))
        ++f;
    return f;
}

void RedundancyTest() {
    std::printf("-- redundancy: every packet carries all unacknowledged inputs (2 PCs, 80 ms RTT, 10 %% loss, 1 s cut)\n");
    SimNetwork net(4242);
    const int e0 = net.AddEndpoint(), e1 = net.AddEndpoint();
    LinkParams lp = Harness::Link(80, 4, 0.10);
    net.SetAllLinks(lp);
    std::unique_ptr<Tap> taps[2] = {std::make_unique<Tap>(net.Endpoint(e0)),
                                    std::make_unique<Tap>(net.Endpoint(e1))};
    std::unique_ptr<Session> ses[2];
    for (int i = 0; i < 2; ++i) {
        SessionConfig c;
        c.num_players = 2;
        c.num_peers = 2;
        c.local_peer = i;
        c.peers[0] = {e0, 0b01};
        c.peers[1] = {e1, 0b10};
        c.session_id = 77;
        c.nonce = 100 + uint64_t(i);
        c.max_prediction = 8;
        c.initial_delay = 1;
        c.resend_unacked_us = 8000;
        ses[i] = std::make_unique<Session>(c, static_cast<Transport&>(*taps[i]));
    }
    uint64_t packets = 0, with_unacked = 0, complete = 0, gaps = 0, missing_newest = 0, cut_by_budget = 0;
    int most_carried = 0;
    auto pkt = std::make_unique<Proto::Packet>();
    for (int i = 0; i < 2; ++i) {
        taps[i]->inspect = [&, i](std::span<const uint8_t> data) {
            if (Proto::Decode(data, *pkt) != Proto::ParseError::Ok || pkt->header.type != Proto::Type::Game)
                return;
            ++packets;
            const Session& me = *ses[i];
            const Session& other = *ses[1 - i];
            const int player = i; // PC i owns player i
            const Frame newest = Contiguous(me, player, 0);
            const Frame theirs = Contiguous(other, player, 0);
            if (newest <= theirs)
                return; // nothing unacknowledged
            ++with_unacked;
            const Proto::Game& g = pkt->game;
            const Proto::InputBlock* blk = nullptr;
            for (int b = 0; b < g.num_blocks; ++b)
                if (g.blocks[size_t(b)].player == player)
                    blk = &g.blocks[size_t(b)];
            if (blk == nullptr || blk->start > theirs + 1) {
                ++gaps; // the receiver lacks a frame this packet does not carry
                return;
            }
            const Frame end = blk->start + blk->count - 1;
            most_carried = std::max(most_carried, int(end - theirs));
            if (end >= newest)
                ++complete;
            else if (blk->count >= 16)
                ++cut_by_budget; // a long backlog (the cut): the oldest part first, the next packet the rest
            else
                ++missing_newest;
        };
    }
    std::vector<Request> reqs;
    ToyGame::Game games[2];
    ToyGame::InputGen gens[2] = {ToyGame::InputGen(11), ToyGame::InputGen(12)};
    int64_t next[2] = {0, 0};
    const Frame frames = 3000;
    for (int64_t t = 0; t < int64_t(frames) * kTickUs * 3; t += 1000) {
        net.SetNow(t);
        if (t == 40'000'000)
            net.Link(e0, e1).cut = net.Link(e1, e0).cut = true;
        if (t == 41'000'000)
            net.Link(e0, e1).cut = net.Link(e1, e0).cut = false;
        bool done = true;
        for (int i = 0; i < 2; ++i) {
            Session& s = *ses[i];
            reqs.clear();
            if (s.CurrentFrame() < frames && t >= next[i]) {
                s.AddLocalInput(i, gens[i].Next());
                if (s.AdvanceFrame(t, reqs) == Session::Status::Advanced)
                    next[i] += kTickUs;
            } else {
                s.Poll(t);
            }
            ToyGame::Execute(games[i], reqs, [&](Frame f, uint64_t v, const uint64_t* r, int n) {
                s.SetChecksum(f, v, std::span<const uint64_t>(r, size_t(n)));
            });
            done &= s.CurrentFrame() >= frames;
        }
        if (done)
            break;
    }
    std::printf("  %llu Game packets, %llu with unacknowledged inputs: %llu carried all of them, %llu cut by the block "
                "budget (backlog after the cut), %llu missed the newest, %llu had a gap; most frames carried %d; "
                "largest datagram %zu B; %llu mid-frame resends\n",
                (unsigned long long)packets, (unsigned long long)with_unacked, (unsigned long long)complete,
                (unsigned long long)cut_by_budget, (unsigned long long)missing_newest, (unsigned long long)gaps,
                most_carried, std::max(taps[0]->largest, taps[1]->largest),
                (unsigned long long)(ses[0]->Stats().resends + ses[1]->Stats().resends));
    CHECK(ses[0]->CurrentFrame() >= frames && ses[1]->CurrentFrame() >= frames, "both PCs finished (%d, %d)",
          ses[0]->CurrentFrame(), ses[1]->CurrentFrame());
    CHECK(with_unacked > 1000, "enough packets inspected (%llu)", (unsigned long long)with_unacked);
    CHECK(gaps == 0, "no packet skips an input the other PC lacks (%llu)", (unsigned long long)gaps);
    CHECK(missing_newest == 0, "every short backlog is carried whole, newest included (%llu)",
          (unsigned long long)missing_newest);
    CHECK(std::max(taps[0]->largest, taps[1]->largest) <= Proto::kMaxPacket, "datagrams within the cap (%zu)",
          std::max(taps[0]->largest, taps[1]->largest));
    CHECK(ses[0]->Stats().resends + ses[1]->Stats().resends > 0, "mid-frame resends happened");
    RESULT("redundancy_packets_carrying_all_unacked_pct", "%.2f",
           with_unacked ? 100.0 * double(complete) / double(with_unacked) : 0.0);
    RESULT("redundancy_most_frames_in_one_packet", "%d", most_carried);
}

// ------------------------------------------------------------------------------------------------------- loss recovery

struct Cost {
    double wait_frames = 0;   // time spent waiting for inputs, in frames (all PCs)
    double resim_frames = 0;  // re-run frames (all PCs)
    double frames = 0;        // frames advanced (all PCs)
    uint64_t lost = 0, sent = 0, resends = 0;
    int hitches = 0;
    bool ok = true;
    double Total() const { return wait_frames + resim_frames; }
};

Cost Measure(const RunConfig& rc) {
    const RunResult r = Harness::Run(rc);
    Cost c;
    c.ok = r.ok;
    if (!r.ok)
        std::printf("  run failed: %s\n", r.why.c_str());
    for (const auto& p : r.peers) {
        c.wait_frames += p.stall_ms / kTickMs;
        c.resim_frames += double(p.stats.resim_frames);
        c.frames += double(p.stats.frames);
        c.resends += p.stats.resends;
        c.hitches += p.stalls;
    }
    c.lost = r.net.lost;
    c.sent = r.net.sent;
    return c;
}

struct LossCase {
    const char* name;
    double rtt_ms, jitter_ms, loss;
    int window, delay;
    bool strict; // the loss cost is large enough to require the improvement
};

void LossRecovery() {
    const LossCase cases[] = {
        // delay-based (window 0): the delay covers the RTT with ~8 ms to spare, so a lost packet waits for the next one
        {"delay-based 80 ms RTT, delay 2, 5 % loss", 80, 2, 0.05, 0, 2, true},
        // resim as in the in-game test runs: 120 ms RTT, window 8, delay 1, 2 % loss
        {"resim 120 ms RTT, window 8, delay 1, 2 % loss", 120, 4, 0.02, 8, 1, false},
        {"resim 60 ms RTT, window 8, delay 1, 5 % loss", 60, 4, 0.05, 8, 1, true},
    };
    const Frame frames = Check::g_long ? 12000 : 4000;
    for (const LossCase& lc : cases) {
        std::printf("-- loss recovery: %s, %d frames\n", lc.name, int(frames));
        RunConfig rc;
        rc.peers = 2;
        rc.players = 2;
        rc.frames = frames;
        rc.seed = 5150;
        rc.base.max_prediction = lc.window;
        rc.base.sparse_max_gap = 1; // as in the game: every predicted frame saved, so a rewind starts at the wrong frame
        rc.base.adaptive_delay = false;
        rc.base.initial_delay = rc.base.min_delay = rc.base.max_delay = lc.delay;
        rc.link_fwd = rc.link_back = Harness::Link(lc.rtt_ms, lc.jitter_ms, 0.0);
        rc.start_us = {0, 0};
        RunConfig lossy = rc;
        lossy.link_fwd.loss = lossy.link_back.loss = lc.loss;
        RunConfig lossy_resend = lossy;
        lossy_resend.base.resend_unacked_us = 8000;
        RunConfig clean_resend = rc;
        clean_resend.base.resend_unacked_us = 8000;

        const Cost base = Measure(rc);
        const Cost before = Measure(lossy);
        const Cost after = Measure(lossy_resend);
        const Cost base_after = Measure(clean_resend);
        CHECK(base.ok && before.ok && after.ok && base_after.ok, "%s: every run matches the offline replay", lc.name);
        // Lost per-frame packets: a frame's own packet (one per advance per PC) lost at the link's rate.
        const double lost_frame_packets = lc.loss * base.frames;
        const double per_loss_before = (before.Total() - base.Total()) / lost_frame_packets;
        const double per_loss_after = (after.Total() - base_after.Total()) / lost_frame_packets;
        std::printf("  no loss:        wait %.1f frames, re-run %.0f frames, hitches %d\n", base.wait_frames,
                    base.resim_frames, base.hitches);
        std::printf("  loss, before:   wait %.1f frames, re-run %.0f frames, hitches %d, %llu lost of %llu sent\n",
                    before.wait_frames, before.resim_frames, before.hitches, (unsigned long long)before.lost,
                    (unsigned long long)before.sent);
        std::printf("  loss, resend:   wait %.1f frames, re-run %.0f frames, hitches %d, %llu lost of %llu sent, "
                    "%llu resends\n",
                    after.wait_frames, after.resim_frames, after.hitches, (unsigned long long)after.lost,
                    (unsigned long long)after.sent, (unsigned long long)after.resends);
        std::printf("  frames delayed per lost packet: before %.3f, after %.3f (%.0f lost frame packets expected)\n",
                    per_loss_before, per_loss_after, lost_frame_packets);
        if (lc.strict) {
            CHECK(after.Total() < before.Total(), "%s: the resend lowers the cost of loss (%.1f vs %.1f frames)",
                  lc.name, after.Total(), before.Total());
            CHECK(per_loss_after <= 0.5 * per_loss_before + 0.02,
                  "%s: at most half the frames delayed per lost packet (%.3f vs %.3f)", lc.name, per_loss_after,
                  per_loss_before);
        } else {
            // Loss costs little here (the remote input is predicted anyway and rarely changes on a lost frame): the
            // two runs differ by their loss draws more than by the resend. Only: no worse beyond that noise.
            CHECK(after.Total() <= before.Total() * 1.01 + 10, "%s: the resend costs nothing (%.1f vs %.1f frames)",
                  lc.name, after.Total(), before.Total());
        }
        CHECK(double(after.sent) <= 3.1 * double(before.sent), "%s: resend traffic bounded (%llu vs %llu datagrams)",
              lc.name, (unsigned long long)after.sent, (unsigned long long)before.sent);
        const char* key = lc.window == 0 ? "lockstep80_5pct" : (lc.rtt_ms > 100 ? "resim120_2pct" : "resim60_5pct");
        char k[96];
        std::snprintf(k, sizeof k, "loss_%s_frames_per_lost_packet_before_after", key);
        RESULT(k, "%.3f %.3f", per_loss_before, per_loss_after);
        std::snprintf(k, sizeof k, "loss_%s_datagrams_before_after", key);
        RESULT(k, "%llu %llu", (unsigned long long)before.sent, (unsigned long long)after.sent);
    }
}

// The resend is quiet when nothing is unacknowledged and when it is off.
void ResendQuietTest() {
    std::printf("-- resend: off by default, quiet on a clean link\n");
    RunConfig rc;
    rc.peers = 2;
    rc.players = 2;
    rc.frames = 1500;
    rc.seed = 3;
    rc.link_fwd = rc.link_back = Harness::Link(20, 0, 0.0);
    const RunResult off = Harness::Run(rc);
    CHECK(off.ok, "default run ok: %s", off.why.c_str());
    CHECK(off.peers[0].stats.resends == 0 && off.peers[1].stats.resends == 0, "no resends when off");
    rc.base.resend_unacked_us = 8000;
    const RunResult on = Harness::Run(rc);
    CHECK(on.ok, "resend run ok: %s", on.why.c_str());
    // At most resend_max_per_frame (2) per frame and peer.
    const double per_frame = double(on.peers[0].stats.resends + on.peers[1].stats.resends) /
                             double(on.peers[0].stats.frames + on.peers[1].stats.frames);
    std::printf("  resends per frame at 20 ms RTT: %.3f; datagrams off %llu, on %llu\n", per_frame,
                (unsigned long long)off.net.sent, (unsigned long long)on.net.sent);
    CHECK(per_frame <= 2.0, "resends per frame bounded (%.3f)", per_frame);
}

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    RedundancyTest();
    ResendQuietTest();
    LossRecovery();
    return Check::Finish("latency_test");
}
