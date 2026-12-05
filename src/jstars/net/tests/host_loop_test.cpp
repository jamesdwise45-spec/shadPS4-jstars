// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// host_loop_test.cpp -- two HostLoops over netcore's simulated network (one thread, virtual clock): 10,000-frame matches at
// links 0/0/0, 60/10/1 and 130/36/2 (one-way delay ms / jitter ms / loss %), forced desync, refusals, quit, lost link.

#include <cstdio>
#include <cstring>

#include "jstars/netcore/tests/check.h"
#include "pair.h"

using namespace JStars;
using Pair::SimRun;

static Netcore::LinkParams Link(double d, double j, double loss) {
    Netcore::LinkParams p;
    p.delay_ms = d;
    p.jitter_ms = j;
    p.loss = loss;
    return p;
}

static void Match(const char* name, Netcore::LinkParams link, bool adaptive, uint64_t seed, Netcore::Frame frames) {
    SimRun r = Pair::DefaultSim(0x5EED0000ULL + seed);
    r.link = link;
    r.adaptive = adaptive;
    r.seed = seed;
    r.frames = frames;
    const auto res = Pair::RunSim(r);
    const auto o = Pair::Compare(*res.s0, *res.s1);
    CHECK(res.finished, "%s: did not finish (stall): reached %d / %d, ended %s / %s", name, res.s0->reached,
          res.s1->reached, Net::EndKindName(res.s0->loop->End().kind), Net::EndKindName(res.s1->loop->End().kind));
    CHECK(!res.s0->loop->Ended() && !res.s1->loop->Ended(), "%s: ended early: %s | %s", name,
          res.s0->loop->End().message.c_str(), res.s1->loop->End().message.c_str());
    CHECK(o.compared >= frames, "%s: compared %d frames", name, o.compared);
    CHECK(o.same_inputs && o.same_checksums, "%s: %s", name, o.why.c_str());
    CHECK(o.ownership, "%s: %s", name, o.why.c_str());
    CHECK(res.s0->failures.empty() && res.s1->failures.empty(), "%s: %s", name,
          res.s0->failures.empty() ? res.s1->failures[0].c_str() : res.s0->failures[0].c_str());
    const auto* ss0 = res.s0->loop->GetSession();
    const auto* ss1 = res.s1->loop->GetSession();
    CHECK(ss0 && ss1, "%s: no session", name);
    if (ss0 && ss1) {
        CHECK(ss0->Stats().resim_frames == 0 && ss1->Stats().resim_frames == 0, "%s: re-simulated frames at window 0",
              name);
        CHECK(ss0->FinalizedFrame() >= frames - 64 && ss1->FinalizedFrame() >= frames - 64,
              "%s: checksums not exchanged to the end (finalized %d / %d)", name, ss0->FinalizedFrame(),
              ss1->FinalizedFrame());
    }
    CHECK(res.max_rate_dev <= 0.0101, "%s: clock slew %.4f beyond 1 %%", name, res.max_rate_dev);
    char key[96];
    // each Wait in the simulation holds the frame for one 0.25 ms step
    std::snprintf(key, sizeof key, "%s_wait_ms_per_frame", name);
    RESULT(key, "%.2f", 0.25 * double(res.s0->waits + res.s1->waits) / double(res.s0->runs + res.s1->runs));
    std::snprintf(key, sizeof key, "%s_virtual_seconds", name);
    RESULT(key, "%.1f", double(res.end_us) / 1e6);
    std::snprintf(key, sizeof key, "%s_final_delay", name);
    RESULT(key, "%d", ss0 ? ss0->InputDelay() : -1);
    if (!adaptive) {
        std::string why;
        CHECK(Pair::ExactDelayOwnership(*res.s0, *res.s1, 2, why), "%s: %s", name, why.c_str());
        CHECK(Pair::ExactDelayOwnership(*res.s1, *res.s0, 2, why), "%s: %s", name, why.c_str());
    }
}

static void ForcedDesync(int flip_side, Netcore::LinkParams link, uint64_t seed) {
    SimRun r = Pair::DefaultSim(0xDE5C0000ULL + seed);
    r.link = link;
    r.seed = seed;
    r.frames = 3000;
    r.flip_frame = 777;
    r.flip_side = flip_side;
    const auto res = Pair::RunSim(r);
    for (const Pair::Side* s : {res.s0.get(), res.s1.get()}) {
        const auto& e = s->loop->End();
        CHECK(e.kind == Net::EndKind::Desync, "desync side %d: ended %s (%s)", s->index, Net::EndKindName(e.kind),
              e.message.c_str());
        CHECK(e.frame == 777, "desync side %d: frame %d, expected 777", s->index, e.frame);
        CHECK(std::strstr(e.message.c_str(), "frame 777") != nullptr, "desync side %d: message '%s'", s->index,
              e.message.c_str());
        CHECK(s->reached < 777 + 200, "desync side %d: kept running to %d", s->index, s->reached);
    }
    // at least one side found it itself (with region data), so a bundle can name the region
    const auto& a = res.s0->loop->End();
    const auto& b = res.s1->loop->End();
    CHECK(!a.by_peer || !b.by_peer, "desync: neither side detected it itself");
    const auto& own = a.by_peer ? b : a;
    CHECK(own.region == 0, "desync: first differing region %d, expected 0", own.region);
    CHECK(own.local_part != own.remote_part && own.local_part != own.local_value,
          "desync: the differing region's own values (here %016llx, other PC %016llx)",
          (unsigned long long)own.local_part, (unsigned long long)own.remote_part);
}

static void Refusal(const char* name, void (*mutate)(Net::HandshakeInfo&), Net::Refusal want, const char* phrase) {
    SimRun r = Pair::DefaultSim(0xF00DULL);
    r.frames = 100;
    mutate(r.info1);
    const auto res = Pair::RunSim(r);
    for (const Pair::Side* s : {res.s0.get(), res.s1.get()}) {
        const auto& e = s->loop->End();
        CHECK(e.kind == Net::EndKind::Refused, "%s side %d: ended %s", name, s->index, Net::EndKindName(e.kind));
        CHECK(e.refusal == want, "%s side %d: refusal %d, want %d", name, s->index, int(e.refusal), int(want));
        CHECK(std::strstr(e.message.c_str(), phrase) != nullptr, "%s side %d: message '%s' lacks '%s'", name, s->index,
              e.message.c_str(), phrase);
        CHECK(s->reached == 0, "%s side %d: ran %d frames", name, s->index, s->reached);
    }
}

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    const Netcore::Frame N = 10000;

    Match("link_0_0_0_fixed2", Link(0, 0, 0), false, 1, N);
    Match("link_0_0_0_adaptive", Link(0, 0, 0), true, 2, N);
    Match("link_60_10_1", Link(60, 10, 0.01), true, 3, N);
    Match("link_130_36_2", Link(130, 36, 0.02), true, 4, N);
    Match("link_60_10_1_fixed2", Link(60, 10, 0.01), false, 5, N);
    if (Check::g_long)
        for (uint64_t s = 10; s < 18; ++s) {
            Match("long_60_10_1", Link(60, 10, 0.01), true, s, N);
            Match("long_130_36_2", Link(130, 36, 0.02), true, s + 100, N);
        }

    ForcedDesync(1, Link(0, 0, 0), 1);
    ForcedDesync(0, Link(60, 10, 0.01), 2);
    ForcedDesync(1, Link(130, 36, 0.02), 3);

    Refusal("build", [](Net::HandshakeInfo& i) { i.build_id ^= 1; i.build_label = "tb1-other"; }, Net::Refusal::Build,
            "build tb1-test");
    Refusal("build_other_name", [](Net::HandshakeInfo& i) { i.build_id ^= 1; i.build_label = "tb1-other"; },
            Net::Refusal::Build, "tb1-other");
    Refusal("eboot", [](Net::HandshakeInfo& i) { i.eboot_sha256[5] ^= 0x10; }, Net::Refusal::Eboot,
            "Game version differs");
    Refusal("game_version", [](Net::HandshakeInfo& i) { i.game_version = 100; }, Net::Refusal::GameVersion,
            "Game version differs");
    Refusal("config", [](Net::HandshakeInfo& i) { i.config_digest ^= 4; }, Net::Refusal::Config, "settings differ");
    Refusal("cpu_digest", [](Net::HandshakeInfo& i) { i.determinism_digest ^= 8; }, Net::Refusal::CpuMath,
            "These two PCs can't play each other yet. Please send a support bundle from both PCs.");
    Refusal("mxcsr", [](Net::HandshakeInfo& i) { i.mxcsr = 0x9FC0; }, Net::Refusal::CpuMath, "can't play each other yet");
    Refusal("delay", [](Net::HandshakeInfo& i) { i.input_delay = 3; }, Net::Refusal::Delay, "Input delay");
    Refusal("nonce", [](Net::HandshakeInfo& i) { i.session_nonce ^= 99; }, Net::Refusal::Session, "join code");
    Refusal("both_host", [](Net::HandshakeInfo& i) { i.role = Net::Role::Host; }, Net::Refusal::BothHost, "Both players");
    Refusal("core_version", [](Net::HandshakeInfo& i) { i.core_protocol = 99; }, Net::Refusal::CoreVersion,
            "different netplay version");

    // eboot hash unknown on one PC (or both): the handshake skips the game file check AND the netcore manifest
    // agrees, so the match runs (N3a). A known, different hash is still refused (case "eboot" above).
    for (int which = 0; which < 3; ++which) {
        SimRun r = Pair::DefaultSim();
        r.frames = 600;
        if (which != 1)
            r.info0.eboot_sha256 = Net::kEbootUnknown;
        if (which != 0)
            r.info1.eboot_sha256 = Net::kEbootUnknown;
        const auto res = Pair::RunSim(r);
        const char* name = which == 0 ? "host" : which == 1 ? "joiner" : "both";
        CHECK(res.finished, "eboot unknown on %s: match ran (host %s '%s', reached %d/%d)", name,
              Net::EndKindName(res.s0->loop->End().kind), res.s0->loop->End().message.c_str(), res.s0->reached,
              res.s1->reached);
        const auto o = Pair::Compare(*res.s0, *res.s1);
        CHECK(o.same_inputs && o.same_checksums && o.ownership, "eboot unknown on %s: %s", name, o.why.c_str());
    }

    { // nobody there
        SimRun r = Pair::DefaultSim();
        r.only_side1 = true;
        r.frames = 100;
        r.limit_us = 20'000'000;
        const auto res = Pair::RunSim(r);
        const auto& e = res.s1->loop->End();
        CHECK(e.kind == Net::EndKind::Timeout, "timeout: ended %s", Net::EndKindName(e.kind));
        CHECK(std::strstr(e.message.c_str(), "Could not reach") != nullptr, "timeout: message '%s'", e.message.c_str());
    }
    { // host quits mid-match
        SimRun r = Pair::DefaultSim();
        r.link = Link(30, 5, 0.01);
        r.frames = 2000;
        r.quit_frame = 600;
        const auto res = Pair::RunSim(r);
        CHECK(res.s0->loop->End().kind == Net::EndKind::LocalQuit, "quit: host %s",
              Net::EndKindName(res.s0->loop->End().kind));
        CHECK(res.s1->loop->End().kind == Net::EndKind::PeerLeft, "quit: joiner %s (%s)",
              Net::EndKindName(res.s1->loop->End().kind), res.s1->loop->End().message.c_str());
        CHECK(res.s1->reached < 700, "quit: joiner kept running to %d", res.s1->reached);
        const auto o = Pair::Compare(*res.s0, *res.s1);
        CHECK(o.same_inputs && o.same_checksums, "quit: %s", o.why.c_str());
    }
    { // cable pulled
        SimRun r = Pair::DefaultSim();
        r.frames = 2000;
        r.cut_frame = 500;
        const auto res = Pair::RunSim(r);
        for (const Pair::Side* s : {res.s0.get(), res.s1.get()}) {
            CHECK(s->loop->End().kind == Net::EndKind::ConnectionLost, "cut side %d: %s", s->index,
                  Net::EndKindName(s->loop->End().kind));
            CHECK(s->reached < 600, "cut side %d: ran to %d", s->index, s->reached);
        }
    }
    { // status line wording
        SimRun r = Pair::DefaultSim();
        r.frames = 300;
        r.link = Link(20, 0, 0);
        const auto res = Pair::RunSim(r);
        const std::string line = res.s0->loop->StatusLine();
        CHECK(line.rfind("Delay-based - delay ", 0) == 0 && line.find("sync OK") != std::string::npos,
              "status line '%s'", line.c_str());
        std::printf("  status line: %s\n", line.c_str());
        // the on-screen line: plain words, no method / delay / sync jargon (walkthrough Top 10 #1)
        const std::string p0 = res.s0->loop->PlayerLine("same network");
        const std::string p1 = res.s1->loop->PlayerLine();
        CHECK(p0 == "Connected, same network - You are player 1 (host)", "host player line '%s'", p0.c_str());
        CHECK(p1 == "Connected - You are player 2", "joiner player line '%s'", p1.c_str());
        for (const std::string& l : {p0, p1}) {
            CHECK(l.find("esim") == std::string::npos && l.find("elay") == std::string::npos &&
                      l.find("sync") == std::string::npos && l.find("ollback") == std::string::npos,
                  "jargon in '%s'", l.c_str());
        }
        std::printf("  player lines: %s | %s\n", p0.c_str(), p1.c_str());
    }
    return Check::Finish("host_loop_test");
}
