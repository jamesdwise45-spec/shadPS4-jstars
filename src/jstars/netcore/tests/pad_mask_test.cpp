// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// pad_mask_test.cpp -- the prediction check that ignores pad fields the game does not read (pad_mask.h).
// 1. The stick tests against a float copy of the game's own pad reader (.text+0x34f5e0): every position the mask calls
//    "inside the deadzone" gives the game exactly 0 on both axes, every "no direction" position sets no direction bit.
// 2. Two sessions over the simulated network (60 ms, 5 ms jitter, 2% loss), the toy game seeing only what J-Stars
//    sees (unread button bit cleared, sticks inside the deadzone centred):
//    - noise only in unread fields: with the mask, exactly the re-runs of the run without the noise; without the
//      mask, many more; no desync either way;
//    - noise in a read field (a button): still costs re-runs with the mask;
//    - confirmed inputs: byte-identical on both PCs and equal to what the sending PC produced (noise included);
//    - a masked field the game DOES read (toy kicks on bit 0): the cross-PC checksums report the desync.

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "check.h"
#include "jstars/netcore/pad_mask.h"
#include "jstars/netcore/rng.h"
#include "jstars/netcore/session.h"
#include "jstars/netcore/sim_network.h"
#include "toy_game.h"

using namespace JStars::Netcore;

namespace {

// ---------------------------------------------------------------------------------------- the game's pad reader
struct GameStick {
    float x = 0, y = 0;
    uint32_t dir_bits = 0; // 0x1000 up, 0x2000 down, 0x4000 left, 0x8000 right (left stick numbering)
};

// Float copy of .text+0x34f6d8..0x34f7c9 (left stick; the right stick is the same code at 0x34f7ce..0x34f85e) and the
// direction bits at .text+0x34f905..0x34f947. Deadzone 0.25 (.text+0x34ef49), threshold 0.5 (.text+0x84939).
GameStick GameReads(uint8_t bx, uint8_t by) {
    volatile float dz = 0.25f, one = 1.0f, thr = 0.5f; // volatile: no constant folding across the float steps
    float x = float(int(bx)) / 255.0f * 2.0f + -1.0f;
    float y = float(int(by)) / 255.0f * 2.0f + -1.0f;
    const float m2 = x * x + y * y;
    if (m2 > 0.0f) {
        const float m = std::sqrt(m2);
        if (m > 0.0f) {
            float s = 0.0f;
            if (!(dz >= one)) {
                const float m1 = m < one ? m : one;
                if (m1 > dz)
                    s = (m1 - dz) / (one - dz);
            }
            const float k = s / m;
            x = k * x;
            y = k * y;
        }
    }
    GameStick g;
    g.x = x;
    g.y = y;
    const float nt = -thr;
    if (nt > x)
        g.dir_bits |= 0x4000;
    if (x > thr)
        g.dir_bits |= 0x8000;
    if (nt > y)
        g.dir_bits |= 0x1000;
    if (y > thr)
        g.dir_bits |= 0x2000;
    return g;
}

void StickTests() {
    std::printf("-- stick classes against the game's pad reader\n");
    int dz = 0, dz_bad = 0, nodir = 0, nodir_bad = 0, game_zero = 0, game_nodir = 0;
    for (int bx = 0; bx < 256; ++bx)
        for (int by = 0; by < 256; ++by) {
            const GameStick g = GameReads(uint8_t(bx), uint8_t(by));
            const bool zero = g.x == 0.0f && g.y == 0.0f;
            game_zero += zero ? 1 : 0;
            game_nodir += g.dir_bits == 0 ? 1 : 0;
            if (StickInDeadzone(uint8_t(bx), uint8_t(by))) {
                ++dz;
                dz_bad += zero ? 0 : 1;
            }
            if (StickNoDirection(uint8_t(bx), uint8_t(by))) {
                ++nodir;
                nodir_bad += g.dir_bits == 0 ? 0 : 1;
            }
        }
    CHECK(dz_bad == 0, "every deadzone position reads as exactly 0 in the game (%d of %d do not)", dz_bad, dz);
    CHECK(nodir_bad == 0, "every no-direction position sets no direction bit (%d of %d do)", nodir_bad, nodir);
    CHECK(dz > 2800 && dz <= game_zero, "deadzone class is large but inside the game's (%d of %d)", dz, game_zero);
    CHECK(nodir > 10000 && nodir <= game_nodir, "no-direction class is large but inside the game's (%d of %d)", nodir,
          game_nodir);
    CHECK(StickInDeadzone(128, 128) && StickInDeadzone(127, 127) && StickInDeadzone(110, 140), "centre positions");
    CHECK(!StickInDeadzone(0, 128) && !StickInDeadzone(255, 255) && !StickInDeadzone(160, 160), "outside positions");
    CHECK(StickNoDirection(170, 128) && !StickNoDirection(220, 128) && !StickNoDirection(0, 0), "direction edge");
    RESULT("stick_deadzone_positions", "%d of %d", dz, game_zero);
    RESULT("stick_no_direction_positions", "%d of %d", nodir, game_nodir);

    std::printf("-- SameForGame field rules\n");
    Input8 a{};
    a.flags = kInputFlagConnected;
    Input8 b = a;
    b.aux = 7;
    CHECK(SameForGame(a, b, PadMask::Exact), "aux never counts");
    b = a;
    b.buttons = 0x0001;
    CHECK(!SameForGame(a, b, PadMask::Exact) && SameForGame(a, b, PadMask::Deadzone), "unread button bit 0x0001");
    for (int bit = 1; bit < 16; ++bit) {
        b = a;
        b.buttons = uint16_t(1u << bit);
        CHECK(!SameForGame(a, b, PadMask::StickGate), "button bit %d is read", bit);
    }
    b = a;
    b.rx = 150;
    b.ry = 110;
    CHECK(!SameForGame(a, b, PadMask::Exact) && SameForGame(a, b, PadMask::Deadzone), "right stick inside deadzone");
    b.rx = 200;
    CHECK(!SameForGame(a, b, PadMask::StickGate), "right stick outside the deadzone is read (camera, L1 logic)");
    b = a;
    b.lx = 110;
    b.ly = 140;
    CHECK(!SameForGame(a, b, PadMask::Exact) && SameForGame(a, b, PadMask::Deadzone), "left stick inside deadzone");
    b.lx = 175; // outside the deadzone, no direction bit
    CHECK(!SameForGame(a, b, PadMask::Deadzone) && SameForGame(a, b, PadMask::StickGate),
          "left stick without a direction: equal only at StickGate");
    b.lx = 230;
    CHECK(!SameForGame(a, b, PadMask::StickGate), "left stick holding a direction is read");
    b = a;
    b.flags = 0;
    CHECK(!SameForGame(a, b, PadMask::StickGate), "flags are always compared");
}

// ------------------------------------------------------------------------------------------- session scenarios
enum class Noise { None, Unread, ReadButton, Bit0 };

struct Outcome {
    SessionStats s0, s1;
    int desyncs = 0;
    int compared = 0, confirmed_mismatch = 0, sender_mismatch = 0;
    Frame reached = 0;
};

// What J-Stars sees of an input (the toy game reads lx, ly and buttons bits 0..1): `bit0_read` false = bit 0 cleared
// like the game's pad reader does; sticks inside the deadzone centred.
Input8 GameView(Input8 in, bool bit0_read) {
    if (!bit0_read)
        in.buttons = uint16_t(in.buttons & ~kUnreadButtons);
    if (StickInDeadzone(in.lx, in.ly))
        in.lx = in.ly = 128;
    if (StickInDeadzone(in.rx, in.ry))
        in.rx = in.ry = 128;
    return in;
}

Outcome RunPair(PadMask mask, Noise noise, bool bit0_read) {
    SimNetwork net(23);
    const int ea = net.AddEndpoint(), eb = net.AddEndpoint();
    LinkParams lp;
    lp.delay_ms = 30;
    lp.jitter_ms = 5;
    lp.loss = 0.02;
    net.SetAllLinks(lp);
    SessionConfig c;
    c.num_players = 2;
    c.num_peers = 2;
    c.session_id = 11;
    c.peers[0] = {ea, 1};
    c.peers[1] = {eb, 2};
    c.initial_delay = 1;
    c.pad_mask = mask;
    SessionConfig c0 = c, c1 = c;
    c1.local_peer = 1;
    Session s0(c0, net.Endpoint(ea)), s1(c1, net.Endpoint(eb));
    ToyGame::Game g0, g1;
    ToyGame::InputGen i0(3), i1(4);
    Rng nrng(99);
    Outcome o;
    std::vector<Request> rq;
    // The generator's kick (bit 0) moves to bit 1 so a game that ignores bit 0 still has a read button.
    auto base = [](ToyGame::InputGen& ig) {
        Input8 in = ig.Next();
        in.buttons = uint16_t((in.buttons & 3u) << 1);
        return in;
    };
    auto noisy = [&](Input8 in) {
        switch (noise) {
        case Noise::None:
            break;
        case Noise::Unread: // right stick resting off-centre, bit 0, left stick drift while centred
            in.rx = uint8_t(128 + int(nrng.Below(41)) - 20);
            in.ry = uint8_t(128 + int(nrng.Below(41)) - 20);
            if (nrng.Chance(0.5))
                in.buttons = uint16_t(in.buttons | 1u);
            if (in.lx == 128 && in.ly == 128) {
                in.lx = uint8_t(128 + int(nrng.Below(31)) - 15);
                in.ly = uint8_t(128 + int(nrng.Below(31)) - 15);
            }
            break;
        case Noise::ReadButton: // a read button (Cross) toggling at random
            if (nrng.Chance(0.3))
                in.buttons = uint16_t(in.buttons ^ 0x4000u);
            break;
        case Noise::Bit0:
            if (nrng.Chance(0.3))
                in.buttons = uint16_t(in.buttons ^ 1u);
            break;
        }
        return in;
    };
    auto exec = [&](Session& s, ToyGame::Game& g) {
        for (const Request& r : rq) {
            switch (r.kind) {
            case RequestKind::Save: g.Save(r.slot); break;
            case RequestKind::Load: g.Load(r.slot); break;
            case RequestKind::Advance: {
                InputFrame v = r.inputs;
                for (int p = 0; p < r.num_players; ++p)
                    v[size_t(p)] = GameView(v[size_t(p)], bit0_read);
                g.Advance(v, r.num_players);
                break;
            }
            case RequestKind::Checksum: {
                uint64_t reg[3];
                const int n = g.Regions(reg);
                s.SetChecksum(r.frame, g.Checksum(), std::span<const uint64_t>(reg, size_t(n)));
                break;
            }
            }
        }
        Event e;
        while (s.PopEvent(e))
            if (e.kind == EventKind::Desync)
                ++o.desyncs;
    };
    for (int64_t t = 0; t < 25'000'000; t += 1000) {
        net.SetNow(t);
        if (t % kTickUs < 1000) {
            rq.clear();
            s0.AddLocalInput(0, base(i0));
            s0.AdvanceFrame(t, rq);
            exec(s0, g0);
            rq.clear();
            s1.AddLocalInput(1, noisy(base(i1)));
            s1.AdvanceFrame(t, rq);
            exec(s1, g1);
        } else {
            s0.Poll(t);
            s1.Poll(t);
        }
    }
    o.s0 = s0.Stats();
    o.s1 = s1.Stats();
    o.reached = std::min(s0.CurrentFrame(), s1.CurrentFrame());
    const Frame last = std::min(s0.ConfirmedFrame(), s1.ConfirmedFrame());
    for (Frame f = std::max<Frame>(0, last - 1500); f <= last; ++f)
        for (int p = 0; p < 2; ++p) {
            Input8 x0, x1;
            if (!s0.ConfirmedInput(f, p, x0) || !s1.ConfirmedInput(f, p, x1))
                continue;
            ++o.compared;
            if (!(x0 == x1))
                ++o.confirmed_mismatch;
        }
    // The sender's own record is what it produced; regenerate player 1's stream to compare noise bytes too.
    {
        ToyGame::InputGen regen(4);
        Rng rr(99);
        std::swap(nrng, rr);
        std::vector<Input8> produced;
        for (int k = 0; k < 2000; ++k)
            produced.push_back(noisy(base(regen)));
        // Player 1's k-th local input is stamped at frame k + delay; the delay is adaptive, so look for the stream
        // as a whole: every confirmed frame's input must be one of the produced inputs in order. Frames before the
        // first local input (initial delay) hold the session's neutral input.
        size_t at = 0;
        for (Frame f = c.initial_delay; f <= last && at < produced.size(); ++f) {
            Input8 x;
            if (!s0.ConfirmedInput(f, 1, x))
                continue;
            while (at < produced.size() && !(produced[at] == x))
                ++at;
            if (at == produced.size())
                ++o.sender_mismatch;
        }
    }
    return o;
}

void Print(const char* name, const Outcome& o) {
    std::printf("  %-34s frames %d, PC0: %llu wrong (%llu masked) of %llu predicted, %llu re-runs (%llu frames); "
                "PC1: %llu wrong (%llu masked), %llu re-runs; desyncs %d, checkpoints agreed %llu\n",
                name, int(o.reached), (unsigned long long)o.s0.mispredicted_inputs,
                (unsigned long long)o.s0.masked_predictions, (unsigned long long)o.s0.predicted_inputs,
                (unsigned long long)o.s0.resims, (unsigned long long)o.s0.resim_frames,
                (unsigned long long)o.s1.mispredicted_inputs, (unsigned long long)o.s1.masked_predictions,
                (unsigned long long)o.s1.resims, o.desyncs, (unsigned long long)o.s0.checkpoints_agreed);
}

void SessionTests() {
    std::printf("-- sessions: masked fields cost no re-run, read fields still do\n");
    const Outcome clean = RunPair(PadMask::Deadzone, Noise::None, false);
    const Outcome masked = RunPair(PadMask::Deadzone, Noise::Unread, false);
    const Outcome exact = RunPair(PadMask::Exact, Noise::Unread, false);
    const Outcome read = RunPair(PadMask::Deadzone, Noise::ReadButton, false);
    const Outcome guard = RunPair(PadMask::Deadzone, Noise::Bit0, true);
    Print("no noise, mask on", clean);
    Print("unread-field noise, mask on", masked);
    Print("unread-field noise, mask off", exact);
    Print("read-button noise, mask on", read);
    Print("bit-0 noise, game reads bit 0", guard);

    CHECK(clean.reached > 600 && masked.reached > 600 && exact.reached > 600 && read.reached > 600,
          "all runs advanced (%d %d %d %d)", int(clean.reached), int(masked.reached), int(exact.reached),
          int(read.reached));
    CHECK(clean.desyncs == 0 && masked.desyncs == 0 && exact.desyncs == 0 && read.desyncs == 0,
          "no desync (%d %d %d %d)", clean.desyncs, masked.desyncs, exact.desyncs, read.desyncs);
    CHECK(masked.s0.checkpoints_agreed > 10, "checkpoints agreed with masked noise (%llu)",
          (unsigned long long)masked.s0.checkpoints_agreed);
    // PC0 predicts player 1 (the noisy one): masked noise adds no wrong prediction and no re-run.
    CHECK(masked.s0.mispredicted_inputs == clean.s0.mispredicted_inputs,
          "unread-field noise adds no wrong prediction with the mask (%llu vs %llu without noise)",
          (unsigned long long)masked.s0.mispredicted_inputs, (unsigned long long)clean.s0.mispredicted_inputs);
    CHECK(masked.s0.resims == clean.s0.resims && masked.s0.resim_frames == clean.s0.resim_frames,
          "unread-field noise adds no re-run with the mask (%llu/%llu vs %llu/%llu)",
          (unsigned long long)masked.s0.resims, (unsigned long long)masked.s0.resim_frames,
          (unsigned long long)clean.s0.resims, (unsigned long long)clean.s0.resim_frames);
    CHECK(masked.s0.masked_predictions > 100, "the noise was predicted wrong byte-wise and masked (%llu)",
          (unsigned long long)masked.s0.masked_predictions);
    CHECK(exact.s0.mispredicted_inputs > 3 * clean.s0.mispredicted_inputs + 50 && exact.s0.resims > clean.s0.resims,
          "without the mask the same noise costs re-runs (%llu wrong, %llu re-runs)",
          (unsigned long long)exact.s0.mispredicted_inputs, (unsigned long long)exact.s0.resims);
    CHECK(exact.s0.masked_predictions == 0, "mask off counts nothing as masked");
    CHECK(read.s0.mispredicted_inputs > clean.s0.mispredicted_inputs + 100 && read.s0.resims > clean.s0.resims + 100,
          "a read button still costs re-runs with the mask (%llu wrong, %llu re-runs)",
          (unsigned long long)read.s0.mispredicted_inputs, (unsigned long long)read.s0.resims);
    for (const Outcome* o : {&clean, &masked, &exact, &read}) {
        CHECK(o->compared > 1000 && o->confirmed_mismatch == 0,
              "confirmed inputs byte-identical on both PCs (%d of %d differ)", o->confirmed_mismatch, o->compared);
        CHECK(o->sender_mismatch == 0, "confirmed player-2 inputs are the sender's bytes, noise included (%d not)",
              o->sender_mismatch);
    }
    CHECK(guard.desyncs > 0, "masking a field the game reads is caught by the checksums (%d desync events)",
          guard.desyncs);
    RESULT("padmask_wrong_predictions_unread_noise_mask_on", "%llu", (unsigned long long)masked.s0.mispredicted_inputs);
    RESULT("padmask_wrong_predictions_unread_noise_mask_off", "%llu", (unsigned long long)exact.s0.mispredicted_inputs);
    RESULT("padmask_reruns_unread_noise_mask_on_off", "%llu %llu", (unsigned long long)masked.s0.resims,
           (unsigned long long)exact.s0.resims);
}

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    StickTests();
    SessionTests();
    return Check::Finish("pad_mask_test");
}
