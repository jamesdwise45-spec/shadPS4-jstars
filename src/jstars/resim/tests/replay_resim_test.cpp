// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// replay_resim_test.cpp -- the session replay through the resim driver with a fake game. Two PCs play a resim match
// (window 8) over a lossy, laggy simulated link; each records its session the way the in-game glue does
// (session_trace.h: every run handed to the game, rewinds with their cause, the confirmed inputs and the finalized
// checksums). Then each side's replay.jrp is played offline into a fresh fake game through the same Driver with the
// replay as its request source (Replay::Feed::NextRequests, as GameLink does under JSTARS_REPLAY):
//   * both files replay with 0 checksum mismatches and end in the recording PC's final game state;
//   * the host's and the joiner's files hold the same confirmed inputs;
//   * one recorded input changed -> the first mismatch is the first recorded checksum at or after that frame;
//   * a .part cut off mid-match (crash) still replays up to its last whole block with 0 mismatches.

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include "jstars/net/session_trace.h"
#include "jstars/net/tests/pair.h"
#include "jstars/netcore/hash.h"
#include "jstars/netcore/tests/check.h"
#include "jstars/resim/resim_driver.h"

using namespace JStars;
using Netcore::Frame;
using Netcore::Input8;
using Netcore::InputFrame;

namespace {

constexpr int kWindow = 8;
constexpr int kCheckEvery = 20;

struct alignas(64) World {
    uint32_t frame;
    uint32_t rng;
    int32_t x[2], y[2];
    int32_t hp[2];
    uint64_t trail[2];
    uint8_t pad_[16];
};
constexpr size_t kBulk = 32 * 1024;

int Dx(const Input8& in) {
    return ((in.buttons & 1) ? 3 : 0) - ((in.buttons & 2) ? 2 : 0) + (int(in.lx) - 128) / 32;
}
int Dy(const Input8& in) {
    return ((in.buttons & 4) ? 5 : 0) + (int(in.ly) - 128) / 32;
}

struct Game {
    World* w = nullptr;
    uint8_t* bulk = nullptr;
    std::unique_ptr<uint8_t[]> mem;
    Game() {
        mem.reset(new uint8_t[sizeof(World) + kBulk + 128]());
        uint8_t* p = mem.get();
        p += (64 - (reinterpret_cast<uintptr_t>(p) & 63)) & 63;
        w = reinterpret_cast<World*>(p);
        bulk = p + sizeof(World) + 64;
        w->rng = 0x12345678u;
        w->hp[0] = w->hp[1] = 1000;
    }
    void Step(const InputFrame& in) {
        for (int p = 0; p < 2; ++p) {
            w->x[p] += Dx(in[size_t(p)]);
            w->y[p] += Dy(in[size_t(p)]);
            uint8_t b[8];
            in[size_t(p)].ToBytes(b);
            w->trail[p] = Netcore::HashCombine(w->trail[p], Netcore::HashBytes(b, 8));
        }
        w->rng ^= w->rng << 13;
        w->rng ^= w->rng >> 17;
        w->rng ^= w->rng << 5;
        if (std::abs(w->x[0] - w->x[1]) + std::abs(w->y[0] - w->y[1]) < 400) {
            w->hp[w->rng & 1] -= 1;
        }
        for (int k = 0; k < 6; ++k) {
            bulk[(w->rng >> (k * 3)) % kBulk] ^= uint8_t(w->frame + uint32_t(k));
        }
        ++w->frame;
    }
    uint64_t Hash() const {
        return Netcore::HashCombine(Netcore::HashBytes(w, sizeof(World)), Netcore::HashBytes(bulk, kBulk));
    }
};

// A Session-backed source that also hands every checksum to the trace (as GameLink's LinkSource does).
struct TracingSource final : Resim::RequestSource {
    Resim::RequestSource* inner = nullptr;
    Net::Trace::Session* trace = nullptr;
    Kind Next(const Input8& local, std::vector<Netcore::Request>& out) override { return inner->Next(local, out); }
    void SetChecksum(Frame f, uint64_t v, std::span<const uint64_t> regions) override {
        trace->Parts(f, v, regions);
        inner->SetChecksum(f, v, regions);
    }
    void Abort(const std::string& r) override { inner->Abort(r); }
    std::string EndText() const override { return inner->EndText(); }
};

// The replay as the driver's request source (GameLink::ReplaySource does the same in game).
struct ReplaySource final : Resim::RequestSource {
    Net::Replay::Feed* feed = nullptr;
    std::string end = "replay finished";
    Kind Next(const Input8&, std::vector<Netcore::Request>& out) override {
        return feed->NextRequests(out) ? Kind::Requests : Kind::Ended;
    }
    void SetChecksum(Frame f, uint64_t v, std::span<const uint64_t> regions) override { feed->Compare(f, v, regions); }
    void Abort(const std::string& r) override { end = r; }
    std::string EndText() const override { return end; }
};

struct Snap {
    Snapshot::RegionSet regions;
    Snapshot::Session snap;
    explicit Snap(Game& g) {
        regions.Add("world", g.w, sizeof(World));
        regions.Add("bulk", g.bulk, kBulk);
        CHECK(regions.Finalize() == Snapshot::Status::Ok, "region list");
        Snapshot::SessionConfig sc;
        sc.engine.threads = 1;
        sc.engine.chunk_size = 256;
        sc.engine.max_frames = kWindow + 12;
        CHECK(snap.Configure(regions, sc) == Snapshot::Status::Ok, "snapshot configure");
    }
};

Resim::Driver::Result DriverBoundary(Resim::Driver& drv, const Game& game, const Input8& in) {
    Snapshot::BoundaryFrame bf{};
    bf.ctx.rbx = game.w->frame;
    bf.ctx.rsp = 0x7FF0'0000ull;
    bf.ctx.rip = 0x80'0000'1234ull;
    const Snapshot::FpControl fp = Snapshot::ReadFpControl();
    bf.ctx.mxcsr = fp.mxcsr;
    bf.ctx.fcw = fp.fcw;
    return drv.Boundary(&bf, in);
}

struct Side {
    int index = 0;
    Game game;
    Snap snap{game};
    ToyGame::InputGen pad;
    int64_t now = 0;
    std::unique_ptr<Net::HostLoop> loop;
    std::unique_ptr<Resim::HostLoopSource> hsrc;
    TracingSource src;
    std::unique_ptr<Resim::Driver> drv;
    Net::Trace::Session trace;
    Input8 cur{};
    bool have_cur = false;
    Frame reached = 0, last_run = Netcore::kNoFrame, recorded = Netcore::kNoFrame;
    Frame last_cs = Netcore::kNoFrame;
    std::vector<uint64_t> hash; // game hash after the last run of f
    uint64_t rewinds = 0;

    Side(int i, uint64_t seed) : index(i), pad(seed) {}

    Resim::Driver::Result Boundary() {
        if (!have_cur) {
            cur = pad.Next();
            cur.buttons = uint16_t((cur.buttons & 0x3FFF) | Pair::kMarker[index]);
            cur.flags = Netcore::kInputFlagConnected;
            have_cur = true;
        }
        const Resim::Driver::Result r = DriverBoundary(*drv, game, cur);
        if (r.kind != Resim::Driver::Kind::Run) {
            return r;
        }
        if (r.rewound) {
            ++rewinds;
            trace.Rewind(now, last_run, r.frame, r.inputs);
        }
        Net::Replay::LocalRaw raw;
        raw.buttons = cur.buttons;
        raw.lx = cur.lx;
        raw.ly = cur.ly;
        raw.flags = 1;
        trace.Ran(r.frame, r.inputs, r.resim, r.resim ? nullptr : &raw, int(r.frame & 1));
        last_run = r.frame;
        game.Step(r.inputs);
        if (hash.size() <= size_t(r.frame)) {
            hash.resize(size_t(r.frame) + 1);
        }
        hash[size_t(r.frame)] = game.Hash();
        if (!r.resim) {
            have_cur = false;
            reached = r.frame + 1;
        }
        // RecordFrames: confirmed inputs and finalized checksums.
        const Netcore::Session* ses = loop->GetSession();
        if (ses != nullptr) {
            for (Frame f = recorded + 1; f <= ses->ConfirmedFrame(); ++f) {
                InputFrame in{};
                if (!ses->ConfirmedInput(f, 0, in[0]) || !ses->ConfirmedInput(f, 1, in[1])) {
                    break;
                }
                trace.Confirmed(f, in);
                recorded = f;
            }
            std::vector<std::pair<Frame, uint64_t>> cs;
            ses->FinalizedChecksums(last_cs + 1, cs);
            for (const auto& [f, v] : cs) {
                trace.Checksum(f, Net::Replay::CheckKind::Session, v, {});
                last_cs = f;
            }
        }
        return r;
    }
};

struct Pairing {
    std::unique_ptr<Side> s[2];
    std::string crash_copy; // the joiner's .part as it was on disk when its game died
};

Pairing Play(const std::string& work, Frame frames, uint64_t seed, bool crash_join_at_half) {
    Pairing o;
    Netcore::SimNetwork net(seed);
    const int e0 = net.AddEndpoint(), e1 = net.AddEndpoint();
    Netcore::LinkParams link{};
    link.delay_ms = 60;
    link.jitter_ms = 15;
    link.loss = 0.08;
    net.SetAllLinks(link);
    const uint64_t nonce = 0x5E51'7700ULL + seed;
    for (int i = 0; i < 2; ++i) {
        o.s[i] = std::make_unique<Side>(i, seed * 31 + uint64_t(i) + 1);
        Side& s = *o.s[i];
        Net::HostLoopConfig hc;
        hc.info = Pair::BaseInfo(i == 0 ? Net::Role::Host : Net::Role::Join, nonce, 1);
        hc.peer_address = i == 0 ? e1 : e0;
        hc.process_nonce = 0xABCD0000ULL + uint64_t(i);
        hc.adaptive_delay = false;
        hc.min_delay = hc.max_delay = 1;
        hc.max_prediction = kWindow;
        Net::HostLoopHooks h;
        h.now_us = [&s] { return s.now; };
        s.loop = std::make_unique<Net::HostLoop>(hc, net.Endpoint(i == 0 ? e0 : e1), h);
        s.hsrc = std::make_unique<Resim::HostLoopSource>(*s.loop);
        s.src.inner = s.hsrc.get();
        s.src.trace = &s.trace;
        s.drv = std::make_unique<Resim::Driver>(s.snap.snap, s.src);
        Net::Trace::Config tc;
        tc.dir = Net::Replay::SessionDir("", work, nonce, i == 0 ? "host" : "join");
        tc.header.side = i == 0 ? "host" : "join";
        tc.header.session_id = nonce;
        tc.header.local_player = uint8_t(i);
        tc.header.window = kWindow;
        tc.check_every = kCheckEvery;
        tc.writer.flush_frames = 60;
        std::string err;
        CHECK(s.trace.Open(tc, 0, &err), "trace open: %s", err.c_str());
    }
    const int64_t limit = int64_t(frames) * Netcore::kTickUs * 3 + 60'000'000;
    const int64_t step = 250;
    int64_t next[2] = {0, 0};
    bool crashed = false;
    for (int64_t t = 0; t <= limit; t += step) {
        net.SetNow(t);
        for (int i = 0; i < 2; ++i) {
            Side& s = *o.s[i];
            s.now = t;
            if (s.drv->Ended() || s.reached >= frames) {
                if ((t / step) % 20 == 0) {
                    s.loop->Poll();
                }
                continue;
            }
            if (s.now < next[i]) {
                continue;
            }
            for (int guard = 0; guard < 4 * kWindow + 8; ++guard) {
                const Resim::Driver::Result r = s.Boundary();
                if (r.kind == Resim::Driver::Kind::Run && r.resim) {
                    continue;
                }
                if (r.kind == Resim::Driver::Kind::Run) {
                    next[i] = std::max(next[i] + Netcore::kTickUs, s.now - Netcore::kTickUs);
                } else if (r.kind == Resim::Driver::Kind::Handshaking) {
                    next[i] = s.now + 1000;
                }
                break;
            }
        }
        if (crash_join_at_half && !crashed && o.s[1]->reached >= frames / 2) {
            crashed = true; // the joiner's game dies here: what is on disk now is all a crash leaves
            o.crash_copy = work + "/crashed.jrp.part";
            std::error_code ec;
            const std::string src = o.s[1]->trace.ReplayPath();
            std::filesystem::copy_file(std::filesystem::path(std::u8string(src.begin(), src.end())),
                                       std::filesystem::path(std::u8string(o.crash_copy.begin(), o.crash_copy.end())),
                                       std::filesystem::copy_options::overwrite_existing, ec);
            CHECK(!ec, "copy of the .part at the crash");
        }
        if ((o.s[0]->reached >= frames || o.s[0]->drv->Ended()) && (o.s[1]->reached >= frames || o.s[1]->drv->Ended())) {
            break;
        }
    }
    for (int i = 0; i < 2; ++i) {
        if (i == 1 && crash_join_at_half) {
            continue;
        }
        Net::Trace::Session::EndInfo e;
        e.frame = o.s[i]->recorded;
        e.reason = "local quit";
        o.s[i]->trace.End(o.s[i]->now, e);
    }
    return o;
}

struct ReplayOutcome {
    Frame played = 0;
    int compared = 0, expected = 0, mismatches = 0;
    Frame first = Netcore::kNoFrame;
    uint64_t hash_at_end = 0;
    Net::Replay::Feed::Stop stop = Net::Replay::Feed::Stop::No;
};

ReplayOutcome PlayReplay(const Net::Replay::Parsed& p) {
    ReplayOutcome r;
    Game game;
    Snap snap(game);
    Net::Replay::Feed feed(p, Net::Replay::CheckKind::Session);
    ReplaySource src;
    src.feed = &feed;
    Resim::Driver drv(snap.snap, src);
    for (int guard = 0; guard < 1'000'000; ++guard) {
        const Resim::Driver::Result res = DriverBoundary(drv, game, Input8{});
        if (res.kind == Resim::Driver::Kind::Ended) {
            break;
        }
        if (res.kind != Resim::Driver::Kind::Run) {
            continue;
        }
        CHECK(!res.resim && !res.rewound, "a replay never re-runs");
        game.Step(res.inputs);
    }
    r.played = feed.Played();
    r.compared = feed.Compared();
    r.expected = feed.Expected();
    r.mismatches = feed.Mismatches();
    r.first = feed.FirstMismatch();
    r.hash_at_end = game.Hash();
    r.stop = feed.Stopped();
    return r;
}

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    const std::string work = argc > 1 && argv[argc - 1][0] != '-' ? argv[argc - 1] : ".";
    const Frame kFrames = Check::g_long ? 6000 : 1800;

    // ---- a full match, both sides recorded
    {
        const Pairing m = Play(work + "/full", kFrames, 3, false);
        const Side& a = *m.s[0];
        const Side& b = *m.s[1];
        CHECK(a.reached >= kFrames && b.reached >= kFrames && !a.drv->Ended() && !b.drv->Ended(), "match finished");
        CHECK(a.rewinds > 10 && b.rewinds > 10, "rewinds happened (host %llu, join %llu)",
              static_cast<unsigned long long>(a.rewinds), static_cast<unsigned long long>(b.rewinds));
        Net::Replay::Parsed ph, pj;
        std::string err;
        CHECK(Net::Replay::ReadFile(a.trace.ReplayPath(), ph, &err), "host replay: %s", err.c_str());
        CHECK(Net::Replay::ReadFile(b.trace.ReplayPath(), pj, &err), "join replay: %s", err.c_str());
        CHECK(ph.end && pj.end && ph.blocks_bad == 0 && pj.blocks_bad == 0, "both files complete");
        CHECK(ph.frames.size() + 2 * kWindow >= size_t(kFrames) && !ph.checksums.empty() && !ph.rewinds.empty(),
              "host: %zu frames, %zu checksums, %zu rewinds", ph.frames.size(), ph.checksums.size(), ph.rewinds.size());
        bool same = true;
        const size_t n = std::min(ph.frames.size(), pj.frames.size());
        for (size_t i = 0; i < n && same; ++i) {
            same = ph.frames[i].in[0] == pj.frames[i].in[0] && ph.frames[i].in[1] == pj.frames[i].in[1];
        }
        CHECK(same && n > 0, "host and joiner recorded the same confirmed inputs");
        size_t with_parts = 0;
        for (const auto& c : ph.checksums) {
            with_parts += c.parts.empty() ? 0 : 1;
        }
        CHECK(with_parts * 2 > ph.checksums.size(), "checksum parts attached (%zu of %zu)", with_parts,
              ph.checksums.size());
        uint64_t misses = 0, causes = 0;
        for (const auto& f : ph.frames) {
            misses += f.miss ? 1 : 0;
        }
        for (const auto& r : ph.rewinds) {
            causes += r.cause == uint8_t(Net::Replay::RewindCause::Misprediction) && r.player == 1 ? 1 : 0;
        }
        CHECK(misses > 0 && causes * 10 >= ph.rewinds.size() * 9, "host: %llu miss marks, %llu of %zu rewinds caused by player 2",
              static_cast<unsigned long long>(misses), static_cast<unsigned long long>(causes), ph.rewinds.size());
        RESULT("replay_resim_rewinds_recorded", "%zu", ph.rewinds.size());
        RESULT("replay_resim_bytes", "%llu", static_cast<unsigned long long>(a.trace.ReplayBytes()));

        for (const Net::Replay::Parsed* p : {&ph, &pj}) {
            const Side& s = p == &ph ? a : b;
            const ReplayOutcome r = PlayReplay(*p);
            const Frame last = p->frames.back().frame;
            CHECK(r.played == last + 1 && r.stop == Net::Replay::Feed::Stop::End, "%s: replayed %d of %d frames",
                  p->header.side.c_str(), r.played, last + 1);
            CHECK(r.mismatches == 0 && r.compared == r.expected && r.compared > 20,
                  "%s: %d mismatches, %d of %d checksums compared (first %d)", p->header.side.c_str(), r.mismatches,
                  r.compared, r.expected, r.first);
            CHECK(r.hash_at_end == s.hash[size_t(last)], "%s: replay ends in the recording PC's state at frame %d",
                  p->header.side.c_str(), last);
            RESULT(p == &ph ? "replay_resim_host_compared" : "replay_resim_join_compared", "%d", r.compared);
        }

        // one input changed: the first mismatch is the first recorded checksum at or after that frame
        Net::Replay::Parsed bad = ph;
        const Frame at = 701;
        bad.frames[size_t(at)].in[1].buttons ^= 1;
        const ReplayOutcome r = PlayReplay(bad);
        const Frame want = ((at + kCheckEvery - 1) / kCheckEvery) * kCheckEvery;
        CHECK(r.mismatches > 0 && r.first == want, "changed input at %d: first mismatch %d (want %d)", at, r.first,
              want);
    }

    // ---- the joiner's game dies mid-match: its .part replays up to the last whole block
    {
        const Pairing m = Play(work + "/crash", kFrames, 9, true);
        const std::string part = m.crash_copy;
        CHECK(m.s[1]->trace.ReplayPath().size() > 5 &&
                  m.s[1]->trace.ReplayPath().substr(m.s[1]->trace.ReplayPath().size() - 5) == ".part",
              "a session that never ended keeps its .part");
        Net::Replay::Parsed pj;
        std::string err;
        CHECK(Net::Replay::ReadFile(part, pj, &err), "crash .part readable: %s", err.c_str());
        CHECK(!pj.end && !pj.frames.empty() && pj.blocks_bad == 0, "no end record, %zu frames", pj.frames.size());
        const ReplayOutcome r = PlayReplay(pj);
        CHECK(r.mismatches == 0 && r.compared > 5 && r.played == pj.frames.back().frame + 1,
              "crash .part replays: %d frames, %d compared, %d mismatches", r.played, r.compared, r.mismatches);
    }
    return Check::Finish("replay_resim_test");
}
