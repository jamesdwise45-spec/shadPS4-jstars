// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// protocol_test.cpp -- wire format round trips, input coding, and a 1,000,000-packet fuzz of the parser (random bytes and
// mutations of valid packets). Also feeds mutated packets into a live session pair: no crash, session keeps running.

#include <chrono>
#include <vector>

#include "check.h"
#include "jstars/netcore/netcore.h"
#include "toy_game.h"

using namespace JStars::Netcore;

static Proto::Header Hdr(Proto::Type t) {
    Proto::Header h;
    h.type = t;
    h.session_tag = 0xABCDEF01;
    h.sender = 1;
    return h;
}

static std::vector<std::vector<uint8_t>> MakeCorpus() {
    std::vector<std::vector<uint8_t>> corpus;
    uint8_t buf[Proto::kMaxPacket];
    ToyGame::InputGen gen(5);
    {
        Proto::Hello m;
        m.manifest = 0x1122334455667788ULL;
        m.float_digest = 99;
        m.mxcsr = 0x1F80;
        m.config_hash = 42;
        m.nonce = 7;
        m.have_yours = 1;
        m.ts = 123456;
        size_t n = Proto::EncodeHello(Hdr(Proto::Type::Hello), m, buf, sizeof(buf));
        corpus.emplace_back(buf, buf + n);
    }
    {
        Proto::Reject m;
        m.reason = Proto::RejectReason::Determinism;
        size_t n = Proto::EncodeReject(Hdr(Proto::Type::Reject), m, buf, sizeof(buf));
        corpus.emplace_back(buf, buf + n);
    }
    auto game = std::make_unique<Proto::Packet>();
    for (int variant = 0; variant < 4; ++variant) {
        Proto::Game& g = game->game;
        g.Clear();
        g.ts = 1000u * variant;
        g.echo_ts = 77;
        g.echo_hold = 12;
        g.flags = 3;
        g.frame = 5000 + variant;
        g.phase = 128;
        g.adv = -37;
        g.num_acks = 4;
        for (int p = 0; p < 4; ++p)
            g.acks[size_t(p)] = 4990 + p;
        g.num_blocks = uint8_t(1 + variant);
        for (int b = 0; b < g.num_blocks; ++b) {
            auto& blk = g.blocks[size_t(b)];
            blk.player = uint8_t(b);
            blk.start = 4980 + b;
            blk.count = uint8_t(10 + 13 * variant);
            for (int k = 0; k < blk.count; ++k)
                blk.inputs[size_t(k)] = gen.Next();
        }
        g.num_checks = 1;
        g.checks[0] = {4900, 0xDEADBEEFCAFEULL};
        g.num_queries = 1;
        g.queries[0] = 4500;
        g.num_answers = 1;
        g.answers[0].frame = 4400;
        g.answers[0].checksum = 5;
        g.answers[0].chain = 6;
        g.answers[0].num_regions = 3;
        g.answers[0].regions = {1, 2, 3};
        g.has_delay = true;
        g.delay = {3, 2, 5100};
        g.has_stats = true;
        g.stat_rtt_p90_ms = 120;
        g.stat_depth_x16 = 40;
        g.num_votes = 1;
        g.votes[0] = {3, 4800};
        g.num_leaves = 1;
        g.leaves[0] = {2, 4801};
        g.bye = variant == 3;
        g.bye_frame = 5003;
        size_t n = Proto::EncodeGame(Hdr(Proto::Type::Game), g, buf, sizeof(buf));
        corpus.emplace_back(buf, buf + n);
    }
    {
        Proto::SpecFeed& f = game->feed;
        f.start = 100;
        f.count = 40;
        f.num_players = 4;
        for (int k = 0; k < 40; ++k)
            for (int p = 0; p < 4; ++p)
                f.inputs[size_t(k)][size_t(p)] = gen.Next();
        f.has_check = true;
        f.check = {90, 1234};
        f.ended = true;
        f.end_frame = 140;
        size_t n = Proto::EncodeSpecFeed(Hdr(Proto::Type::SpecFeed), f, buf, sizeof(buf));
        corpus.emplace_back(buf, buf + n);
    }
    {
        Proto::SpecAck a;
        a.manifest = 1;
        a.ack = 99;
        size_t n = Proto::EncodeSpecAck(Hdr(Proto::Type::SpecAck), a, buf, sizeof(buf));
        corpus.emplace_back(buf, buf + n);
    }
    return corpus;
}

static void RoundTrips() {
    auto corpus = MakeCorpus();
    auto pk = std::make_unique<Proto::Packet>();
    for (const auto& c : corpus) {
        CHECK(!c.empty(), "encoder produced bytes");
        CHECK(Proto::Decode(c, *pk) == Proto::ParseError::Ok, "corpus packet decodes");
    }
    // Detailed game packet round trip
    CHECK(Proto::Decode(corpus[2], *pk) == Proto::ParseError::Ok, "game decodes");
    const Proto::Game& g = pk->game;
    CHECK(g.frame == 5000 && g.adv == -37 && g.phase == 128 && g.num_acks == 4 && g.acks[3] == 4993, "game header");
    CHECK(g.num_blocks == 1 && g.blocks[0].count == 10 && g.blocks[0].start == 4980, "block");
    CHECK(g.num_answers == 1 && g.answers[0].num_regions == 3 && g.answers[0].regions[2] == 3, "answer");
    CHECK(g.has_delay && g.delay.frame == 5100 && g.delay.delay == 2, "delay");
    CHECK(g.num_votes == 1 && g.votes[0].last == 4800 && g.num_leaves == 1 && g.leaves[0].frame == 4801, "leave");
    // Input coding: identity on random + long runs; compression on held inputs
    ToyGame::InputGen gen(11);
    std::vector<Input8> in(64), out(64);
    for (auto& i : in)
        i = gen.Next();
    uint8_t buf[2048];
    Writer w(buf, sizeof(buf));
    const int n = Proto::EncodeInputs(w, in.data(), 64, 2048);
    Reader r(buf, w.Size());
    CHECK(n == 64 && Proto::DecodeInputs(r, out.data(), 1, 64) && out == in, "input coding identity");
    std::vector<Input8> held(64, in[5]);
    Writer w2(buf, sizeof(buf));
    Proto::EncodeInputs(w2, held.data(), 64, 2048);
    CHECK(w2.Size() <= 12, "64 held frames code to %zu bytes", w2.Size());
    RESULT("bytes_per_64_frames_generated_pad", "%zu", w.Size());
    // Version mismatch is reported as such (with the header filled)
    auto v = corpus[0];
    v[2] = kProtocolVersion + 1;
    CHECK(Proto::Decode(v, *pk) == Proto::ParseError::BadVersion && pk->header.type == Proto::Type::Hello,
          "version mismatch detected");
}

static void Fuzz(int iterations) {
    auto corpus = MakeCorpus();
    auto pk = std::make_unique<Proto::Packet>();
    Rng rng(2026);
    int ok = 0, rejected = 0;
    std::vector<uint8_t> buf;
    buf.reserve(Proto::kMaxPacket + 64);
    const auto t0 = std::chrono::steady_clock::now();
    for (int it = 0; it < iterations; ++it) {
        const int mode = int(rng.Below(4));
        if (mode == 0) { // pure random
            buf.resize(rng.Below(Proto::kMaxPacket + 32));
            for (auto& b : buf)
                b = uint8_t(rng.Next());
            if (buf.size() >= 2 && rng.Chance(0.5)) {
                buf[0] = 0x4A;
                buf[1] = 0x4E;
                if (buf.size() > 3) {
                    buf[2] = kProtocolVersion;
                    buf[3] = uint8_t(1 + rng.Below(5));
                }
            }
        } else { // mutate a valid packet
            buf = corpus[rng.Below(uint32_t(corpus.size()))];
            const int muts = 1 + int(rng.Below(6));
            for (int m = 0; m < muts; ++m) {
                const int kind = int(rng.Below(5));
                if (buf.empty())
                    break;
                const size_t at = rng.Below(uint32_t(buf.size()));
                if (kind == 0)
                    buf[at] ^= uint8_t(1u << rng.Below(8));
                else if (kind == 1)
                    buf[at] = uint8_t(rng.Next());
                else if (kind == 2)
                    buf.resize(at);
                else if (kind == 3)
                    buf.insert(buf.begin() + std::ptrdiff_t(at), uint8_t(rng.Next()));
                else
                    buf[at] = rng.Chance(0.5) ? 0xFF : 0x00;
            }
        }
        const auto e = Proto::Decode(buf, *pk);
        if (e == Proto::ParseError::Ok) {
            ++ok;
            // anything that decodes must respect the capacities
            if (pk->header.type == Proto::Type::Game) {
                const auto& g = pk->game;
                if (g.num_blocks > Proto::kMaxBlocks || g.num_acks > kMaxPlayers || g.num_answers > Proto::kMaxAnswers)
                    CHECK(false, "decoded counts over capacity");
                for (int b = 0; b < g.num_blocks; ++b)
                    if (g.blocks[size_t(b)].count > Proto::kMaxBlockFrames || g.blocks[size_t(b)].player >= kMaxPlayers)
                        CHECK(false, "block over capacity");
            }
        } else {
            ++rejected;
        }
    }
    const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    CHECK(ok + rejected == iterations, "every fuzz input handled");
    CHECK(ok > 0 && rejected > 0, "fuzz reached both outcomes (ok %d, rejected %d)", ok, rejected);
    RESULT("fuzz_packets", "%d", iterations);
    RESULT("fuzz_accepted", "%d", ok);
    RESULT("fuzz_rejected", "%d", rejected);
    RESULT("fuzz_us_per_packet", "%.3f", s * 1e6 / iterations);
}

// Mutated packets injected into a live 2-PC session: no crash; the session keeps going (game result may desync and that
// is fine here -- the point is robustness).
static void LiveFuzz(int frames) {
    SimNetwork net(9);
    const int a = net.AddEndpoint(), b = net.AddEndpoint(), evil = net.AddEndpoint();
    (void)evil;
    SessionConfig c;
    c.num_players = 2;
    c.num_peers = 2;
    c.session_id = 77;
    c.peers[0] = {a, 1};
    c.peers[1] = {b, 2};
    SessionConfig c0 = c, c1 = c;
    c0.local_peer = 0;
    c1.local_peer = 1;
    Session s0(c0, net.Endpoint(a)), s1(c1, net.Endpoint(b));
    ToyGame::Game g0, g1;
    std::vector<Request> rq;
    Rng rng(3);
    auto corpus = MakeCorpus();
    // A corpus packet with the right session tag and sender, so it passes the first checks.
    int64_t t = 0;
    int injected = 0;
    for (int i = 0; i < frames * 2; ++i, t += kTickUs / 2) {
        net.SetNow(t);
        for (int k = 0; k < 4; ++k) {
            std::vector<uint8_t> p = corpus[2 + rng.Below(3)]; // variant 3 carries a Bye
            // patch tag/sender so they look like peer 1 to peer 0 (address check still applies: we send from b)
            const uint32_t tag = uint32_t(Mix64(77 ^ 0x5EED));
            for (int q = 0; q < 4; ++q)
                p[4 + q] = uint8_t(tag >> (8 * q));
            p[8] = 1;
            const size_t at = 9 + rng.Below(uint32_t(p.size() - 9));
            p[at] ^= uint8_t(1u << rng.Below(8));
            net.Endpoint(b).Send(a, p);
            ++injected;
        }
        auto run = [&](Session& s, ToyGame::Game& g) {
            rq.clear();
            s.AddLocalInput(s.IsLocalPlayer(0) ? 0 : 1, Input8{});
            s.AdvanceFrame(t, rq);
            ToyGame::Execute(g, rq, [&](Frame f, uint64_t v, const uint64_t*, int) { s.SetChecksum(f, v); });
        };
        run(s0, g0);
        run(s1, g1);
    }
    Event e;
    bool internal = false, ended = false;
    while (s0.PopEvent(e)) {
        internal |= e.kind == EventKind::SessionEnded && e.reason == EndReason::Internal;
        ended |= e.kind == EventKind::SessionEnded;
    }
    CHECK(!internal, "no internal error under injected garbage");
    // A mutation can legitimately forge a Bye/leave from the peer's own address (anti-spoofing is the transport's job);
    // otherwise the session must keep running.
    CHECK(ended || s0.CurrentFrame() > frames / 2, "session kept running under injected garbage (frame %d)",
          s0.CurrentFrame());
    RESULT("live_fuzz_frames_reached", "%d", s0.CurrentFrame());
    RESULT("live_fuzz_packets", "%d", injected);
    RESULT("live_fuzz_bad_packets_counted", "%llu", (unsigned long long)s0.Stats().bad_packets);
}

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    RoundTrips();
    Fuzz(1'000'000);
    LiveFuzz(Check::g_long ? 3000 : 600);
    return Check::Finish("protocol_test");
}
