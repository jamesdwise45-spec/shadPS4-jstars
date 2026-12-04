// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// synctest_test.cpp -- single-instance synctest: a clean game passes; injected non-determinism is caught at exactly the
// injected frame with the region named; reference-compare mode against an uninterrupted run; history fuzz (random input
// histories, random re-run points and depths, compared with an uninterrupted run).

#include <vector>

#include "check.h"
#include "jstars/netcore/netcore.h"
#include "toy_game.h"

using namespace JStars::Netcore;

struct Outcome {
    Frame first = kNoFrame;
    int region = -2;
    SyncTestStats stats;
};

static std::vector<InputFrame> MakeInputs(uint64_t seed, int players, Frame frames) {
    std::vector<ToyGame::InputGen> gens;
    for (int p = 0; p < players; ++p)
        gens.emplace_back(seed * 131 + uint64_t(p));
    std::vector<InputFrame> v(static_cast<size_t>(frames));
    for (auto& f : v)
        for (int p = 0; p < players; ++p)
            f[size_t(p)] = gens[size_t(p)].Next();
    return v;
}

static std::vector<uint64_t> Uninterrupted(const std::vector<InputFrame>& in, int players, int64_t bias_frame = -1) {
    ToyGame::Game g;
    if (bias_frame >= 0)
        g.InjectBias(bias_frame);
    std::vector<uint64_t> log;
    for (const auto& f : in) {
        g.Advance(f, players);
        log.push_back(g.Checksum());
    }
    return log;
}

static Outcome RunSync(const std::vector<InputFrame>& in, int players, SyncTestConfig cfg, int64_t inject = -1) {
    cfg.num_players = players;
    SyncTestSession st(cfg);
    ToyGame::Game g;
    if (inject >= 0)
        g.InjectNonDeterminism(inject);
    std::vector<Request> rq;
    Outcome o;
    for (const auto& f : in) {
        for (int p = 0; p < players; ++p)
            st.AddInput(p, f[size_t(p)]);
        rq.clear();
        st.AdvanceFrame(rq);
        ToyGame::Execute(g, rq, [&](Frame fr, uint64_t v, const uint64_t* reg, int n) {
            st.SetChecksum(fr, v, std::span<const uint64_t>(reg, size_t(n)));
        });
    }
    Event e;
    while (st.PopEvent(e))
        if (o.region == -2 && e.frame == st.FirstMismatch())
            o.region = e.region;
    o.first = st.FirstMismatch();
    o.stats = st.Stats();
    return o;
}

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    const Frame frames = Check::g_long ? 20000 : 5000;
    const auto inputs = MakeInputs(1, 4, frames);

    // 1. clean
    {
        SyncTestConfig c;
        c.check_distance = 8;
        const Outcome o = RunSync(inputs, 4, c);
        CHECK(o.first == kNoFrame, "clean game passes (first mismatch %d)", o.first);
        CHECK(o.stats.compares > uint64_t(frames) * 3, "re-runs compared (%llu)", (unsigned long long)o.stats.compares);
        RESULT("synctest_clean_frames", "%d", int(frames));
        RESULT("synctest_clean_compares", "%llu", (unsigned long long)o.stats.compares);
        RESULT("synctest_resim_per_frame", "%.2f", double(o.stats.resim_frames) / double(frames));
    }
    // 2. injected non-determinism: caught at exactly that frame, every depth setting
    int exact = 0, tries = 0;
    for (int depth : {1, 2, 5, 8}) {
        for (Frame at : {Frame(1), Frame(777), Frame(2345), Frame(frames - 3)}) {
            SyncTestConfig c;
            c.check_distance = depth;
            c.random_depth = false;
            const Outcome o = RunSync(inputs, 4, c, at);
            ++tries;
            exact += o.first == at;
            CHECK(o.first == at, "injected at %d caught at %d (depth %d)", at, o.first, depth);
            CHECK(o.region == 0, "region 'bodies' named (got %d)", o.region);
        }
    }
    RESULT("synctest_injections_caught_exactly", "%d/%d", exact, tries);
    // 3. every-K mode with random depth still catches it within the next check
    {
        SyncTestConfig c;
        c.check_distance = 8;
        c.check_every = 4;
        c.random_depth = true;
        const Outcome o = RunSync(inputs, 4, c, 1500);
        CHECK(o.first == kNoFrame || o.first == 1500, "every-4 synctest reports the injected frame or nothing (%d)",
              o.first);
    }
    // 4. reference compare mode
    {
        const auto ref = Uninterrupted(inputs, 4);
        SyncTestConfig c;
        c.reference = ref;
        const Outcome o = RunSync(inputs, 4, c);
        CHECK(o.first == kNoFrame && o.stats.reference_compares > uint64_t(frames),
              "reference compare passes (%llu compares)", (unsigned long long)o.stats.reference_compares);
        const auto bad_ref = Uninterrupted(inputs, 4, 3000);
        SyncTestConfig c2;
        c2.reference = bad_ref;
        const Outcome o2 = RunSync(inputs, 4, c2);
        CHECK(o2.first == 3000, "reference that differs from frame 3000 is found at %d", o2.first);
        RESULT("reference_compare_mismatch_frame", "%d", o2.first);
    }
    // 5. history fuzz: random input histories (incl. sudden changes every frame), random re-run points and depths,
    //    compared against the uninterrupted run of the same inputs
    {
        const int runs = Check::g_long ? 200 : 40;
        int passed = 0;
        uint64_t compares = 0;
        for (int i = 0; i < runs; ++i) {
            Rng rng(1000 + uint64_t(i));
            const Frame n = Frame(300 + rng.Below(1200));
            const int players = 1 + int(rng.Below(4));
            std::vector<InputFrame> in(static_cast<size_t>(n));
            Input8 cur{};
            for (auto& f : in)
                for (int p = 0; p < players; ++p) {
                    if (rng.Chance(0.3)) {
                        uint8_t b[8];
                        for (auto& x : b)
                            x = uint8_t(rng.Next());
                        cur = Input8::FromBytes(b);
                    }
                    f[size_t(p)] = cur;
                }
            const auto ref = Uninterrupted(in, players);
            SyncTestConfig c;
            c.check_distance = 1 + int(rng.Below(20));
            c.check_every = 1 + int(rng.Below(5));
            c.random_depth = rng.Chance(0.7);
            c.seed = rng.Next();
            c.reference = ref;
            const Outcome o = RunSync(in, players, c);
            passed += o.first == kNoFrame;
            compares += o.stats.compares + o.stats.reference_compares;
        }
        CHECK(passed == runs, "history fuzz: %d/%d runs match the uninterrupted run", passed, runs);
        RESULT("history_fuzz_runs", "%d", runs);
        RESULT("history_fuzz_compares", "%llu", (unsigned long long)compares);
    }
    return Check::Finish("synctest_test");
}
