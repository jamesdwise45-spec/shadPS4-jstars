// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// replay_test.cpp -- a netplay match (2 PCs, lossy link) captured into a replay file; the file read back and played
// through a fresh game reproduces every recorded checksum; corrupted/truncated files are refused without a crash.
// argv[1] (optional): scratch folder for the file.

#include <cstdio>
#include <string>
#include <vector>

#include "check.h"
#include "harness.h"

using namespace JStars::Netcore;

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    std::string dir = ".";
    for (int i = 1; i < argc; ++i)
        if (argv[i][0] != '-')
            dir = argv[i];

    // Record: run a match by hand and capture peer 0's confirmed stream + checksums.
    SimNetwork net(21);
    const int a = net.AddEndpoint(), b = net.AddEndpoint();
    net.SetAllLinks(Harness::Link(110, 10, 0.08));
    SessionConfig c;
    c.num_players = 2;
    c.num_peers = 2;
    c.session_id = 3;
    c.peers[0] = {a, 1};
    c.peers[1] = {b, 2};
    c.manifest.game_version = 102;
    c.manifest.settings_hash = 0xABC;
    SessionConfig c0 = c, c1 = c;
    c1.local_peer = 1;
    Session s0(c0, net.Endpoint(a)), s1(c1, net.Endpoint(b));
    ToyGame::Game g0, g1;
    ToyGame::InputGen i0(8), i1(9);
    ReplayHeader h;
    h.manifest = c.manifest;
    h.num_players = 2;
    h.setup = {1, 2, 3, 4, 5};
    ReplayWriter w(h);
    const Frame N = Check::g_long ? 9000 : 3000;
    std::vector<Request> rq;
    for (int64_t t = 0; t < int64_t(N + 600) * kTickUs; t += 1000) {
        net.SetNow(t);
        auto step = [&](Session& s, ToyGame::Game& g, ToyGame::InputGen& ig, int pl) {
            rq.clear();
            if (t % kTickUs < 1000 && s.CurrentFrame() < N) {
                s.AddLocalInput(pl, ig.Next());
                s.AdvanceFrame(t, rq);
            } else {
                s.Poll(t);
                if (s.CurrentFrame() >= N)
                    s.SynchronizeState(rq);
            }
            ToyGame::Execute(g, rq, [&](Frame f, uint64_t v, const uint64_t*, int) { s.SetChecksum(f, v); });
        };
        step(s0, g0, i0, 0);
        step(s1, g1, i1, 1);
        w.Capture(s0);
        if (s0.FinalizedFrame() >= N - 1 && w.Frames() >= N)
            break;
    }
    CHECK(w.Frames() >= N, "captured %d frames", w.Frames());
    const std::string path = dir + "/match.jsnr";
    CHECK(w.WriteFile(path), "replay written");
    ReplayReader r;
    CHECK(r.ReadFile(path), "replay read back: %s", r.Error().c_str());
    CHECK(r.Frames() == w.Frames() && r.Header().setup == h.setup && r.Header().manifest.settings_hash == 0xABC,
          "header and frame count survive");
    CHECK(r.Checksums().size() >= size_t(N) - 1, "checksum log captured (%zu)", r.Checksums().size());

    // Playback through a fresh game reproduces every checksum, and frame N's state equals the PC's state at frame N.
    ToyGame::Game pg;
    ReplayPlayer player(r);
    while (!player.Done()) {
        rq.clear();
        player.Next(rq);
        ToyGame::Execute(pg, rq, [&](Frame f, uint64_t v, const uint64_t*, int) { player.SetChecksum(f, v); });
        if (player.CurrentFrame() == N)
            CHECK(g0.Frame() == uint32_t(N) && pg.Checksum() == g0.Checksum(), "replay state at frame N == PC state");
    }
    CHECK(player.FirstMismatch() == kNoFrame && player.Compared() >= N - 1, "playback identical (%d compared)",
          player.Compared());
    RESULT("replay_frames", "%d", r.Frames());
    RESULT("replay_checksums_reproduced", "%d", player.Compared());
    const auto bytes = w.Serialize();
    RESULT("replay_bytes_per_frame", "%.2f", double(bytes.size()) / double(w.Frames()));

    // Corrupted files: refused or parsed, never a crash.
    Rng rng(4);
    int refused = 0;
    for (int i = 0; i < 20000; ++i) {
        auto m = bytes;
        const int k = 1 + int(rng.Below(8));
        for (int j = 0; j < k; ++j) {
            const size_t at = rng.Below(uint32_t(m.size()));
            if (rng.Chance(0.2))
                m.resize(at);
            else if (!m.empty())
                m[at] ^= uint8_t(1u << rng.Below(8));
            if (m.empty())
                break;
        }
        ReplayReader rr;
        if (!rr.Parse(m))
            ++refused;
        else
            CHECK(rr.Frames() <= ReplayReader::kMaxFrames, "bounded");
    }
    CHECK(refused > 0, "corrupted replays refused (%d / 20000)", refused);
    RESULT("replay_corrupt_refused", "%d/20000", refused);
    std::remove(path.c_str());
    return Check::Finish("replay_test");
}
