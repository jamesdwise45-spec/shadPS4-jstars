// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// pair.h -- two HostLoops (host + joiner) driving the netcore toy game, for host tests. Each side keeps its own record:
// the inputs it ran every frame with, the state checksum after every frame, and the pad input it handed in.
// Pads carry an ownership marker (host 0x8000, joiner 0x4000) so a swapped or mirrored player is caught, not only a
// checksum difference.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "jstars/net/host_loop.h"
#include "jstars/netcore/rng.h"
#include "jstars/netcore/sim_network.h"
#include "jstars/netcore/tests/toy_game.h"

namespace Pair {

using namespace JStars;
using Netcore::Frame;
using Netcore::Input8;
using Netcore::InputFrame;

inline constexpr uint16_t kMarker[2] = {0x8000, 0x4000};

inline Net::HandshakeInfo BaseInfo(Net::Role role, uint64_t nonce, int delay = 2) {
    Net::HandshakeInfo i;
    i.role = role;
    i.core_protocol = Netcore::kProtocolVersion;
    i.build_id = 0x7B1'0000'0001ULL;
    i.build_label = "tb1-test";
    i.game_version = 102;
    for (int k = 0; k < 32; ++k)
        i.eboot_sha256[size_t(k)] = uint8_t(k * 7 + 1);
    i.config_digest = 0xC0F1'6000'0000'0001ULL;
    i.determinism_digest = 0xD16E'5700'0000'0001ULL;
    i.mxcsr = 0x1F80;
    i.input_delay = uint8_t(delay);
    i.session_nonce = nonce;
    return i;
}

// One PC: its game, its pad, its record.
struct Side {
    int index = 0; // 0 = host, 1 = joiner
    ToyGame::Game game{777};
    ToyGame::InputGen pad;
    Input8 cur{};
    bool have_cur = false;
    std::vector<InputFrame> ran;     // inputs frame f ran with
    std::vector<uint64_t> cs;        // state checksum right after frame f
    std::vector<Input8> given;       // pad state handed in on the Tick that returned Run for frame f
    Frame flip_frame = -1;           // report a wrong checksum for this frame (forced desync)
    int64_t now = 0;
    Frame reached = 0;
    uint64_t waits = 0, runs = 0;
    std::unique_ptr<Net::HostLoop> loop;
    // Optional: what this PC does to its pad before handing it in (no_pause_test: the online-fight OPTIONS mask).
    std::function<Input8(const Side&, Input8)> filter;

    explicit Side(int i, uint64_t seed) : index(i), pad(seed) {}

    Net::HostLoopHooks Hooks() {
        Net::HostLoopHooks h;
        h.now_us = [this] { return now; };
        h.checksum = [this](Frame f, Net::ChecksumResult& out) {
            if (f < 0 || game.Frame() != uint32_t(f + 1))
                return false; // the state is not "after f": must never happen
            uint64_t reg[3];
            out.region_count = game.Regions(reg);
            for (int k = 0; k < out.region_count; ++k)
                out.regions[size_t(k)] = reg[k];
            out.value = game.Checksum();
            if (f == flip_frame) {
                out.value ^= 1; // one side's state "differs"
                out.regions[0] ^= 1;
            }
            return true;
        };
        return h;
    }

    Input8 Pad() {
        if (!have_cur) {
            cur = pad.Next();
            cur.buttons = uint16_t((cur.buttons & 0x3FFF) | kMarker[index]);
            if (filter)
                cur = filter(*this, cur);
            have_cur = true;
        }
        return cur;
    }

    // One tick. Returns the kind.
    Net::TickKind Step() {
        const Input8 in = Pad();
        const Net::TickResult r = loop->Tick(in);
        if (r.kind == Net::TickKind::Run) {
            if (r.frame != Frame(ran.size()))
                failures.push_back("side " + std::to_string(index) + ": frame " + std::to_string(r.frame) +
                                   " handed out, expected " + std::to_string(ran.size()));
            game.Advance(r.inputs, 2);
            ran.push_back(r.inputs);
            cs.push_back(game.Checksum());
            given.push_back(in);
            have_cur = false; // next frame: a new pad state
            reached = r.frame + 1;
            ++runs;
        } else if (r.kind == Net::TickKind::Wait) {
            ++waits;
        }
        return r.kind;
    }
    std::vector<std::string> failures;
};

struct Outcome {
    Frame compared = 0;
    bool same_inputs = true, same_checksums = true, ownership = true;
    std::string why;
};

// Compare both records over the frames both ran; check ownership markers (frames >= 8: before that the start delay
// runs neutral inputs).
inline Outcome Compare(const Side& a, const Side& b) {
    Outcome o;
    const size_t n = std::min(a.ran.size(), b.ran.size());
    o.compared = Frame(n);
    for (size_t f = 0; f < n; ++f) {
        if (!(a.ran[f] == b.ran[f]) && o.same_inputs) {
            o.same_inputs = false;
            o.why += "inputs differ at frame " + std::to_string(f) + "; ";
        }
        if (a.cs[f] != b.cs[f] && o.same_checksums) {
            o.same_checksums = false;
            o.why += "checksums differ at frame " + std::to_string(f) + "; ";
        }
        if (f >= 8 && o.ownership) {
            for (int p = 0; p < 2; ++p) {
                const uint16_t bt = a.ran[f][size_t(p)].buttons;
                if (!(bt & kMarker[p]) || (bt & kMarker[1 - p])) {
                    o.ownership = false;
                    o.why += "player " + std::to_string(p + 1) + " at frame " + std::to_string(f) +
                             " is not driven by its own PC's pad; ";
                    break;
                }
            }
        }
    }
    return o;
}

// Exact ownership at a fixed delay: the pad state side s handed in on frame f's tick is what player s runs with at f+d.
inline bool ExactDelayOwnership(const Side& s, const Side& other, int delay, std::string& why) {
    const size_t n = std::min(s.given.size(), std::min(s.ran.size(), other.ran.size()));
    for (size_t f = 0; f + size_t(delay) < n; ++f) {
        const Input8& g = s.given[f];
        if (!(s.ran[f + size_t(delay)][size_t(s.index)] == g) ||
            !(other.ran[f + size_t(delay)][size_t(s.index)] == g)) {
            why = "side " + std::to_string(s.index) + " pad of frame " + std::to_string(f) + " not applied at frame " +
                  std::to_string(f + size_t(delay));
            return false;
        }
    }
    return n > size_t(delay);
}

// ---- both PCs in one thread over netcore's simulated network, virtual clock ----
struct SimRun {
    Netcore::LinkParams link{};
    uint64_t seed = 1;
    Frame frames = 10000;
    int delay = 2;                   // fixed-delay runs (adaptive = false) pin min = max = this
    bool adaptive = true;
    double skew1 = 0.004;            // joiner's clock runs 0.4 % fast
    int64_t start1_us = 137'000;     // joiner starts later
    Frame flip_frame = -1;           // side flip_side reports a wrong checksum at this frame
    int flip_side = 1;
    Frame quit_frame = -1;           // side 0 quits at this frame
    Frame cut_frame = -1;            // the link is cut (both ways) when side 0 reaches this frame
    Net::HandshakeInfo info0, info1; // filled by Default()
    int64_t limit_us = 0;            // 0: frames x tick x 3 + 60 s
    int handshake_timeout_ms = 15000;
    bool only_side1 = false;         // the host never starts (timeout test)
    std::function<Input8(const Side&, Input8)> filter[2]; // optional per-PC pad filter (Side::filter)
};

struct SimResult {
    std::unique_ptr<Side> s0, s1;
    int64_t end_us = 0;
    bool finished = false; // both reached `frames`
    double max_rate_dev = 0;
};

inline SimRun DefaultSim(uint64_t nonce = 0x1234'5678'9ABC'DEF0ULL) {
    SimRun r;
    r.info0 = BaseInfo(Net::Role::Host, nonce);
    r.info1 = BaseInfo(Net::Role::Join, nonce);
    return r;
}

inline SimResult RunSim(SimRun cfg) {
    SimResult res;
    Netcore::SimNetwork net(cfg.seed);
    const int e0 = net.AddEndpoint(), e1 = net.AddEndpoint();
    net.SetAllLinks(cfg.link);
    res.s0 = std::make_unique<Side>(0, cfg.seed * 31 + 1);
    res.s1 = std::make_unique<Side>(1, cfg.seed * 31 + 2);
    Side* sides[2] = {res.s0.get(), res.s1.get()};
    // the start delay comes from each side's handshake info (DefaultSim sets 2 on both; a test may make them differ)
    for (int i = 0; i < 2; ++i) {
        Net::HostLoopConfig hc;
        hc.info = i == 0 ? cfg.info0 : cfg.info1;
        hc.peer_address = i == 0 ? e1 : e0;
        hc.process_nonce = 0xABCD0000ULL + uint64_t(i);
        hc.adaptive_delay = cfg.adaptive;
        if (!cfg.adaptive)
            hc.min_delay = hc.max_delay = cfg.delay;
        hc.handshake_timeout_ms = cfg.handshake_timeout_ms;
        sides[i]->loop = std::make_unique<Net::HostLoop>(hc, net.Endpoint(i == 0 ? e0 : e1), sides[i]->Hooks());
    }
    res.s0->filter = cfg.filter[0];
    res.s1->filter = cfg.filter[1];
    res.s1->flip_frame = cfg.flip_side == 1 ? cfg.flip_frame : -1;
    res.s0->flip_frame = cfg.flip_side == 0 ? cfg.flip_frame : -1;

    const int64_t limit = cfg.limit_us ? cfg.limit_us : int64_t(cfg.frames) * Netcore::kTickUs * 3 + 60'000'000;
    const int64_t step = 250;
    int64_t next[2] = {0, 0};
    const double skew[2] = {0.0, cfg.skew1};
    const int64_t start[2] = {0, cfg.start1_us};
    bool cut = false;
    for (int64_t t = 0; t <= limit; t += step) {
        net.SetNow(t);
        for (int i = 0; i < 2; ++i) {
            if (i == 0 && cfg.only_side1)
                continue;
            Side& s = *sides[i];
            if (t < start[i])
                continue;
            s.now = start[i] + int64_t(double(t - start[i]) * (1.0 + skew[i]));
            if (s.loop->Ended()) {
                if ((t / step) % 20 == 0)
                    s.loop->Poll();
                continue;
            }
            if (s.reached >= cfg.frames) {
                if ((t / step) % 20 == 0)
                    s.loop->Poll(); // finished: keep answering so the other PC can finish too
                continue;
            }
            if (s.now < next[i])
                continue;
            if (i == 0 && cfg.quit_frame >= 0 && s.reached >= cfg.quit_frame) {
                s.loop->Quit();
                continue;
            }
            const Net::TickKind k = s.Step();
            if (k == Net::TickKind::Run) {
                const double rate = s.loop->RateMultiplier();
                res.max_rate_dev = std::max(res.max_rate_dev, std::fabs(rate - 1.0));
                const int64_t period = int64_t(double(Netcore::kTickUs) / rate);
                next[i] = std::max(next[i] + period, s.now - period);
            } else if (k == Net::TickKind::Handshaking) {
                next[i] = s.now + 1000;
            }
            // Wait: try again next step
        }
        if (cfg.cut_frame >= 0 && !cut && res.s0->reached >= cfg.cut_frame) {
            Netcore::LinkParams lp = cfg.link;
            lp.cut = true;
            net.SetAllLinks(lp);
            cut = true;
        }
        const bool done0 = res.s0->reached >= cfg.frames || res.s0->loop->Ended() || cfg.only_side1;
        const bool done1 = res.s1->reached >= cfg.frames || res.s1->loop->Ended();
        if (done0 && done1) {
            res.end_us = t;
            res.finished = res.s0->reached >= cfg.frames && res.s1->reached >= cfg.frames;
            // drain: let late end notices arrive (2 s)
            for (int64_t u = t; u < t + 2'000'000; u += 5000) {
                net.SetNow(u);
                for (int i = 0; i < 2; ++i) {
                    sides[i]->now += 5000;
                    sides[i]->loop->Poll();
                }
            }
            return res;
        }
        res.end_us = t;
    }
    return res;
}

} // namespace Pair
