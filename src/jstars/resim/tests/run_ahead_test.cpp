// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// run_ahead_test.cpp -- run-ahead's frame schedule (run_ahead.h) driven through the real Resim::Driver and snapshot
// Session over a fake game, plus its pure helpers. One thread; the fake "guest" carries on from restored memory after
// a load (as in resim_test.cpp).
//
// The fake game has the same 1-frame reaction lag as the real one: a frame's input becomes visible state in the next
// frame. The test plays the same scripted pad (one value per displayed frame = one tick of wall time) with and
// without run-ahead and asserts:
//   - presents: every frame number is presented exactly once, in order, with no gap, and only on its first run
//     (which is the run that would do the GPU work);
//   - the real timeline (real frames + kept chains) replays bit-exactly from its own inputs: every load restored all
//     of the state, nothing a speculative frame did leaked into it;
//   - side effects: the sound log has each real-timeline frame exactly once, in order (speculative frames hold their
//     effects; a load drops them, a commit runs them), InResim() / PresentHeld() / Speculative() match the phase;
//   - restore order: Live, then [Save, speculative...], then [Load, Hidden] per displayed frame; resumes carry the
//     saved frame's context;
//   - latency: a press shows on screen min(N, 1) displayed frames earlier than without run-ahead;
//   - commits (host effects in a chain), stops (catch-up and commit, mid-chain too) and a refused load leave a
//     consistent game; the budget guard, input latch, boundary rule and options behave as documented;
//   - guest audio: with the netplay audio switch off (its default) run-ahead turns the frame-paced gate on itself and
//     refuses to engage while the gate is off; a writer thread on the real gate, stepped the way the link steps it,
//     plays each real frame's buffers once and mutes the speculative ones (every load rewinds the budget);
//   - the guest threads that must be parked before run-ahead engages (CRI server and audio output).
//
// Test-Resim.ps1 compiles only resim_driver.cpp in its resim library group, so run_ahead.cpp is included here.

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "jstars/net/audio_gate.h"
#include "jstars/netcore/hash.h"
#include "jstars/netcore/tests/check.h"
#include "jstars/resim/resim_driver.h"
#include "jstars/resim/run_ahead.cpp" // NOLINT: see the header comment
#include "jstars/resim/run_ahead.h"

using namespace JStars;
using Netcore::Frame;
using Resim::RunAhead::FramePhase;
using Resim::RunAhead::Scheduler;

namespace {

// --------------------------------------------------------------------------------------------------- fake game
struct alignas(64) World {
    uint32_t frame;   // frames simulated
    uint32_t pending; // input of the previous frame (becomes state next frame: the 1-frame reaction lag)
    uint32_t state;   // what the screen shows of the fighter
    int32_t x;
    uint32_t rng;
    uint8_t pad_[44];
    uint8_t bulk[4096];
};

struct Game {
    std::unique_ptr<uint8_t[]> mem;
    World* w = nullptr;
    Game() {
        mem.reset(new uint8_t[sizeof(World) + 64]());
        uint8_t* p = mem.get();
        p += (64 - (reinterpret_cast<uintptr_t>(p) & 63)) & 63;
        w = reinterpret_cast<World*>(p);
        std::memset(w, 0, sizeof(World));
        w->rng = 0x9E3779B9u;
    }
    void Step(uint32_t in) {
        w->state = w->pending;
        w->pending = in;
        w->x += (in & 1) ? 3 : ((in & 2) ? -2 : 0);
        w->rng ^= w->rng << 13;
        w->rng ^= w->rng >> 17;
        w->rng ^= w->rng << 5;
        w->bulk[w->rng % sizeof(w->bulk)] ^= uint8_t(w->frame + in);
        ++w->frame;
    }
    uint64_t Hash() const { return Netcore::HashBytes(w, sizeof(World)); }
};

// The scripted pad: one value per tick (displayed frame), held for a few ticks.
uint32_t PadAt(uint64_t tick, uint64_t seed) {
    const uint64_t seg = tick / 7;
    uint64_t h = (seg + 1) * 0x9E3779B97F4A7C15ull ^ seed;
    h ^= h >> 29;
    h *= 0xBF58476D1CE4E5B9ull;
    h ^= h >> 32;
    return uint32_t(h % 5 == 0 ? 0 : (h & 3));
}

struct Sample {
    uint32_t buttons;
    uint32_t stamp; // not input: stays live
};

struct Config {
    const char* name = "";
    int depth = 1;
    Frame frames = 900;          // stop once this many frames are on the real timeline
    uint64_t seed = 1;
    Frame engage_at = 40;        // boundary (frame) at which run-ahead starts
    Frame stop_at = -1;          // real frame at which RequestStop is called (-1 = never)
    Scheduler::StopKind stop = Scheduler::StopKind::CatchUp;
    bool stop_mid_chain = false; // request the stop while a chain is half done
    int commit_every = 0;        // CommitChain at every n-th chain end (host effects seen)
    Frame refuse_at = -1;        // from this frame on odd frames read the pad deeper in the stack (a load refused)
    Frame press_at = -1;         // latency: a single press at this tick, nothing else pressed
    Frame reengage_after = -1;   // after a stop, engage again this many frames later
    Net::AudioGate::Gate* audio = nullptr; // stepped before every frame as the link's RaFrameClock does
};

struct Outcome {
    std::vector<Frame> presented;          // frame numbers in present order
    std::vector<uint64_t> present_tick;    // tick of each present
    std::vector<uint32_t> present_state;   // fighter state shown
    std::vector<Frame> sounds;             // frames whose side effects happened
    std::vector<uint32_t> tl_input;        // real timeline: input of frame f
    std::vector<uint64_t> tl_hash;         // ... state hash after frame f
    std::vector<int> runs;                 // runs per frame number
    uint64_t flag_errors = 0, resume_errors = 0, frame_errors = 0, present_rerun = 0, order_errors = 0;
    uint64_t latched = 0, loads = 0, saves = 0, commits = 0, ended = 0, stops = 0;
    int reaction_tick = -1;
    Frame reached = 0;
    std::string end_text;
};

template <class T> T& At(std::vector<T>& v, Frame f, T fill = T{}) {
    if (v.size() <= size_t(f)) {
        v.resize(size_t(f) + 1, fill);
    }
    return v[size_t(f)];
}

Outcome Play(const Config& cfg) {
    Outcome o;
    Game game;
    Snapshot::RegionSet regions;
    regions.Add("world", game.w, sizeof(World));
    CHECK(regions.Finalize() == Snapshot::Status::Ok, "%s: regions", cfg.name);
    Snapshot::Session snap;
    Snapshot::SessionConfig sc;
    sc.engine.threads = 1;
    sc.engine.chunk_size = 256;
    sc.engine.max_frames = uint32_t(cfg.depth + 4);
    CHECK(snap.Configure(regions, sc) == Snapshot::Status::Ok, "%s: snapshot configure", cfg.name);

    std::unique_ptr<Scheduler> sched;
    std::unique_ptr<Resim::Driver> drv;
    Resim::RunAhead::InputLatch latch;
    bool engaged = false, done_once = false;
    uint64_t tick = 0;       // wall time in displayed frames
    Frame done_at = -1;
    std::vector<Frame> chain_frames; // spec frames run since the save (for the timeline undo)
    int chain_ends = 0;
    Frame base = Netcore::kNoFrame;

    for (int guard = 0; guard < cfg.frames * 6 + 100 && o.reached < cfg.frames; ++guard) {
        const uint32_t live = cfg.press_at >= 0 ? (tick == uint64_t(cfg.press_at) ? 1u : 0u) : PadAt(tick, cfg.seed);
        Sample pad{live, uint32_t(tick)};
        const Frame gf = Frame(game.w->frame);
        Snapshot::BoundaryFrame bf{};
        bf.ctx.rbx = game.w->frame;
        bf.ctx.rsp = 0x7FF0'0000ull + ((cfg.refuse_at >= 0 && gf >= cfg.refuse_at && (gf & 1)) ? 32 : 0);
        bf.ctx.rip = 0x80'0000'1000ull;
        const Snapshot::FpControl fp = Snapshot::ReadFpControl();
        bf.ctx.mxcsr = fp.mxcsr;
        bf.ctx.fcw = fp.fcw;

        if (!engaged && gf >= cfg.engage_at && (!done_once || (cfg.reengage_after >= 0 &&
                                                              gf >= done_at + cfg.reengage_after))) {
            sched = std::make_unique<Scheduler>(cfg.depth);
            sched->Start(gf);
            drv = std::make_unique<Resim::Driver>(snap, *sched);
            engaged = true;
        }
        FramePhase phase = FramePhase::Live;
        Frame f = gf;
        if (engaged) {
            if (cfg.stop_at >= 0 && !sched->Stopping() && gf >= cfg.stop_at &&
                (!cfg.stop_mid_chain || (sched->Base() != Netcore::kNoFrame && !sched->AtChainEnd()))) {
                sched->RequestStop(cfg.stop);
            }
            if (sched->AtChainEnd() && cfg.commit_every > 0 && (++chain_ends % cfg.commit_every) == 0) {
                sched->CommitChain();
            }
            const Resim::Driver::Result r = drv->Boundary(&bf, Netcore::Input8{});
            if (r.kind != Resim::Driver::Kind::Run) {
                // A refusal: as the link does, keep what is in memory and go on as normal play.
                ++o.ended;
                o.end_text = drv->EndText();
                Resim::SetPresentHeld(false);
                Resim::RunAhead::SetSpeculative(false);
                o.commits += Resim::RunAhead::RunHeld() > 0 ? 1 : 0;
                chain_frames.clear();
                engaged = false;
                done_once = true;
                done_at = gf;
                drv.reset();
                sched.reset();
                f = gf;
                phase = FramePhase::Live;
            } else {
                f = r.frame;
                phase = sched->LastPhase();
                const auto fl = Resim::RunAhead::Flags(phase);
                Resim::SetPresentHeld(!fl.present);
                Resim::RunAhead::SetSpeculative(fl.speculative);
                if (Resim::InResim() != !fl.effects || Resim::PresentHeld() != !fl.present ||
                    Resim::RunAhead::Speculative() != fl.speculative || r.resim != !fl.effects) {
                    ++o.flag_errors;
                }
                if (f != gf && !sched->LastLoaded()) {
                    ++o.frame_errors;
                }
                if (sched->LastLoaded()) {
                    ++o.loads;
                    if (!r.rewound || bf.resume == nullptr || bf.resume->rbx != uint64_t(f) ||
                        Frame(game.w->frame) != f || phase != FramePhase::Hidden) {
                        ++o.resume_errors;
                    }
                    Resim::RunAhead::DropHeld();
                    // The chain's frames are undone: they leave the real timeline.
                    o.tl_input.resize(std::min(o.tl_input.size(), size_t(f)));
                    o.tl_hash.resize(std::min(o.tl_hash.size(), size_t(f)));
                    chain_frames.clear();
                } else if (bf.resume != nullptr) {
                    ++o.resume_errors;
                }
                if (sched->LastCommitted()) {
                    ++o.commits;
                    Resim::RunAhead::RunHeld();
                    chain_frames.clear();
                }
                if (sched->LastSaved()) {
                    ++o.saves;
                    base = f;
                    if (phase != FramePhase::Shown && phase != FramePhase::Speculative) {
                        ++o.order_errors;
                    }
                }
                // Order: a real frame only right after a load, a commit, or a real frame (stop / start).
                if (!fl.speculative && !sched->LastLoaded() && !sched->LastCommitted() && phase == FramePhase::Hidden &&
                    !sched->Stopping()) {
                    ++o.order_errors;
                }
            }
        }
        const auto fl = Resim::RunAhead::Flags(phase);
        // The pad read of this boundary: real frames read live, speculative frames the held input.
        if (fl.speculative) {
            if (latch.Apply(1, reinterpret_cast<uint8_t*>(&pad), 1, sizeof(Sample))) {
                ++o.latched;
            }
            if (pad.stamp != uint32_t(tick)) {
                ++o.flag_errors; // the live part of the sample must stay
            }
        } else {
            latch.Record(1, reinterpret_cast<const uint8_t*>(&pad), 1, sizeof(Sample), offsetof(Sample, stamp));
        }
        // The guest runs frame f.
        int& n = At(o.runs, f);
        ++n;
        if (cfg.audio != nullptr) {
            cfg.audio->Step(int64_t(f), !fl.effects, 1); // speculative frames muted; an earlier frame rewinds
        }
        game.Step(pad.buttons);
        if (fl.present) {
            if (n != 1) {
                ++o.present_rerun; // presented on a later run: its GPU work would have been skipped first
            }
            o.presented.push_back(f);
            o.present_tick.push_back(tick);
            o.present_state.push_back(game.w->state);
            if (o.reaction_tick < 0 && game.w->state != 0) {
                o.reaction_tick = int(tick);
            }
        }
        if (fl.effects) {
            o.sounds.push_back(f);
        } else {
            Resim::RunAhead::HoldEffect([&o, f] { o.sounds.push_back(f); });
            chain_frames.push_back(f);
        }
        // Real timeline (speculative frames are written too; a load cuts them off again).
        At(o.tl_input, f, 0u) = pad.buttons;
        At(o.tl_hash, f, uint64_t{0}) = game.Hash();
        if (fl.present) {
            ++tick;
        }
        if (engaged && sched->Done()) {
            ++o.stops;
            engaged = false;
            done_once = true;
            done_at = f;
            Resim::SetPresentHeld(false);
            Resim::RunAhead::SetSpeculative(false);
            drv.reset();
            sched.reset();
        }
        if (!fl.speculative) {
            o.reached = std::max(o.reached, f + 1);
        }
        (void)base;
    }
    Resim::SetPresentHeld(false);
    Resim::RunAhead::SetSpeculative(false);
    Resim::RunAhead::DropHeld();
    // Sounds of a chain that is still open at the end (never decided) are not on the real timeline.
    o.tl_input.resize(std::min(o.tl_input.size(), size_t(o.reached)));
    o.tl_hash.resize(std::min(o.tl_hash.size(), size_t(o.reached)));
    return o;
}

void CheckOutcome(const Config& cfg, const Outcome& o) {
    CHECK(o.reached >= cfg.frames, "%s: reached %d of %d", cfg.name, o.reached, cfg.frames);
    // Presents: 0, 1, 2, ... each once, in order.
    bool consecutive = !o.presented.empty() && o.presented.front() == 0;
    for (size_t i = 1; i < o.presented.size(); ++i) {
        if (o.presented[i] != o.presented[i - 1] + 1) {
            consecutive = false;
            std::printf("  %s: present %zu is frame %d after frame %d\n", cfg.name, i, o.presented[i],
                        o.presented[i - 1]);
            break;
        }
    }
    CHECK(consecutive, "%s: presented frames are not 0, 1, 2, ... each once", cfg.name);
    CHECK(o.present_rerun == 0, "%s: %llu presents on a later run", cfg.name, (unsigned long long)o.present_rerun);
    // One present per tick: the screen never stalls or doubles.
    bool one_per_tick = true;
    for (size_t i = 0; i < o.present_tick.size(); ++i) {
        one_per_tick = one_per_tick && o.present_tick[i] == i;
    }
    CHECK(one_per_tick, "%s: a tick presented twice or not at all", cfg.name);
    // Real timeline replays exactly.
    Game ref;
    bool same = true;
    Frame bad = -1;
    for (size_t f = 0; f < o.tl_input.size(); ++f) {
        ref.Step(o.tl_input[f]);
        if (ref.Hash() != o.tl_hash[f]) {
            same = false;
            bad = Frame(f);
            break;
        }
    }
    CHECK(same, "%s: real timeline differs from a replay of its inputs at frame %d", cfg.name, bad);
    CHECK(o.tl_input.size() >= size_t(cfg.frames), "%s: timeline %zu frames", cfg.name, o.tl_input.size());
    // Sounds: each real-timeline frame once, in order.
    bool sounds_ok = o.sounds.size() >= o.tl_input.size();
    for (size_t i = 0; sounds_ok && i < o.tl_input.size(); ++i) {
        sounds_ok = o.sounds[i] == Frame(i);
    }
    if (!sounds_ok) {
        for (size_t i = 0; i < o.sounds.size() && i < o.tl_input.size(); ++i) {
            if (o.sounds[i] != Frame(i)) {
                std::printf("  %s: sound %zu is frame %d\n", cfg.name, i, o.sounds[i]);
                break;
            }
        }
    }
    CHECK(sounds_ok, "%s: side effects not once per real frame in order (%zu sounds, %zu frames)", cfg.name,
          o.sounds.size(), o.tl_input.size());
    CHECK(o.flag_errors == 0, "%s: %llu flag errors", cfg.name, (unsigned long long)o.flag_errors);
    CHECK(o.resume_errors == 0, "%s: %llu resume errors", cfg.name, (unsigned long long)o.resume_errors);
    CHECK(o.frame_errors == 0, "%s: %llu frame errors", cfg.name, (unsigned long long)o.frame_errors);
    CHECK(o.order_errors == 0, "%s: %llu order errors", cfg.name, (unsigned long long)o.order_errors);
}

// Request kinds of one Next() call as text ("S A:shown", "L A:hidden", "A:live").
std::string Step(Scheduler& s) {
    std::vector<Netcore::Request> out;
    s.Next(Netcore::Input8{}, out);
    std::string t;
    for (const auto& q : out) {
        if (!t.empty()) {
            t += ' ';
        }
        switch (q.kind) {
        case Netcore::RequestKind::Save:
            t += "S" + std::to_string(q.frame);
            break;
        case Netcore::RequestKind::Load:
            t += "L" + std::to_string(q.frame);
            break;
        case Netcore::RequestKind::Advance:
            t += "A" + std::to_string(q.frame) + ":" + Resim::RunAhead::PhaseName(s.LastPhase());
            break;
        default:
            t += "?";
        }
    }
    return t;
}

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    namespace RA = Resim::RunAhead;

    { // restore order, request by request (no driver)
        Scheduler s(1);
        s.Start(10);
        const char* want1[] = {"A10:live", "S11 A11:shown", "L11 A11:hidden", "S12 A12:shown", "L12 A12:hidden"};
        for (const char* w : want1) {
            const std::string got = Step(s);
            CHECK(got == w, "depth 1: got '%s' want '%s'", got.c_str(), w);
        }
        Scheduler d(2);
        d.Start(0);
        const char* want2[] = {"A0:live",        "S1 A1:shown",          "A2:shown",
                               "L1 A1:hidden",   "S2 A2:speculative",    "A3:shown",
                               "L2 A2:hidden",   "S3 A3:speculative",    "A4:shown"};
        for (const char* w : want2) {
            const std::string got = Step(d);
            CHECK(got == w, "depth 2: got '%s' want '%s'", got.c_str(), w);
        }
        CHECK(d.AtChainEnd(), "depth 2: chain end after two speculative frames");
        d.CommitChain();
        CHECK(Step(d) == "A5:live", "commit: the next frame runs live");
        CHECK(Step(d) == "S6 A6:shown", "after a commit a fresh chain starts");
        d.RequestStop(Scheduler::StopKind::CatchUp);
        CHECK(d.AtChainEnd(), "a stop ends the chain at once");
        CHECK(Step(d) == "L6 A6:hidden", "catch-up: load back, the shown frame runs hidden");
        CHECK(!d.Done(), "not done while the screen is ahead");
        CHECK(Step(d) == "A7:live", "then live");
        CHECK(d.Done(), "done once live");
        std::vector<Netcore::Request> out;
        CHECK(d.Next(Netcore::Input8{}, out) == Resim::RequestSource::Kind::Ended && out.empty(), "ended after done");

        Scheduler c(1);
        c.Start(0);
        Step(c);
        Step(c); // S1 A1:shown
        c.RequestStop(Scheduler::StopKind::Commit);
        CHECK(Step(c) == "A2:live" && c.Done(), "stop with commit keeps the chain, runs on live");
        CHECK(c.Stats().commits == 1 && c.Stats().loads == 0, "commit counted");

        Scheduler m(3);
        m.Start(0);
        Step(m);
        Step(m);           // S1 A1:shown
        Step(m);           // A2:shown
        Step(m);           // A3:shown
        Step(m);           // L1 A1:hidden
        Step(m);           // S2 A2:speculative
        m.RequestStop(Scheduler::StopKind::Commit); // mid-chain: frames 2 kept, 3 already shown
        CHECK(Step(m) == "A3:hidden", "mid-chain commit: an already shown frame runs hidden");
        CHECK(Step(m) == "A4:live" && m.Done(), "then live");
        Scheduler late(1);
        late.Start(0);
        Step(late); // A0:live
        late.RequestStop(Scheduler::StopKind::CatchUp);
        CHECK(Step(late) == "A1:live" && late.Done(), "stop right after a real frame: no chain");
    }

    { // phase flags
        CHECK(RA::Flags(FramePhase::Live).present && RA::Flags(FramePhase::Live).effects, "live");
        CHECK(!RA::Flags(FramePhase::Hidden).present && RA::Flags(FramePhase::Hidden).effects, "hidden");
        CHECK(!RA::Flags(FramePhase::Speculative).present && !RA::Flags(FramePhase::Speculative).effects &&
                  RA::Flags(FramePhase::Speculative).speculative,
              "speculative");
        CHECK(RA::Flags(FramePhase::Shown).present && !RA::Flags(FramePhase::Shown).effects &&
                  RA::Flags(FramePhase::Shown).speculative,
              "shown");
        Resim::SetPresentGateEnabled(false);
        Resim::SetPresentHeld(true);
        CHECK(!Resim::PresentHeld(), "gate off: never held");
        Resim::SetPresentGateEnabled(true);
        Resim::SetPresentHeld(false);
    }

    { // games: invariants with the real driver and snapshot
        std::vector<Config> runs;
        for (int d = 1; d <= 3; ++d) {
            Config c;
            c.name = d == 1 ? "depth1" : (d == 2 ? "depth2" : "depth3");
            c.depth = d;
            c.seed = uint64_t(d) * 17;
            runs.push_back(c);
        }
        {
            Config c;
            c.name = "catchup_stop_reengage";
            c.depth = 2;
            c.stop_at = 300;
            c.reengage_after = 50;
            runs.push_back(c);
        }
        {
            Config c;
            c.name = "commit_stop_mid_chain";
            c.depth = 3;
            c.stop_at = 301;
            c.stop = Scheduler::StopKind::Commit;
            c.stop_mid_chain = true;
            c.reengage_after = 20;
            runs.push_back(c);
        }
        {
            Config c;
            c.name = "commits";
            c.depth = 2;
            c.commit_every = 5;
            runs.push_back(c);
        }
        {
            Config c;
            c.name = "commits_depth1";
            c.depth = 1;
            c.commit_every = 3;
            runs.push_back(c);
        }
        {
            Config c;
            c.name = "refused_load";
            c.depth = 1;
            c.refuse_at = 200;
            runs.push_back(c);
        }
        for (const Config& c : runs) {
            const Outcome o = Play(c);
            CheckOutcome(c, o);
            CHECK(o.loads > 0 || c.commit_every == 1, "%s: no loads", c.name);
            CHECK(o.latched > 0, "%s: speculative reads never used the held input", c.name);
            if (c.refuse_at >= 0) {
                CHECK(o.ended == 1, "%s: refusal ended run-ahead once (%llu)", c.name, (unsigned long long)o.ended);
                CHECK(o.end_text.find("pad") != std::string::npos, "%s: end text '%s'", c.name, o.end_text.c_str());
            } else {
                CHECK(o.ended == 0, "%s: ended: %s", c.name, o.end_text.c_str());
            }
            if (c.stop_at >= 0) {
                CHECK(o.stops >= 1, "%s: never stopped", c.name);
            }
            if (c.commit_every > 0) {
                CHECK(o.commits > 10, "%s: %llu commits", c.name, (unsigned long long)o.commits);
            }
            RESULT((std::string(c.name) + "_loads").c_str(), "%llu", (unsigned long long)o.loads);
        }
    }

    { // latency: the press shows min(N, 1) displayed frames earlier (the fake game reacts 1 frame after the read)
        int base_tick = -1;
        for (int d = 0; d <= 3; ++d) {
            Config c;
            c.name = "latency";
            c.depth = std::max(1, d);
            c.engage_at = d == 0 ? 1'000'000 : 20;
            c.press_at = 100;
            c.frames = 160;
            const Outcome o = Play(c);
            CheckOutcome(c, o);
            if (d == 0) {
                base_tick = o.reaction_tick;
                CHECK(base_tick == 101, "without run-ahead the press shows one frame later (tick %d)", base_tick);
            } else {
                const int saved = base_tick - o.reaction_tick;
                CHECK(saved == 1, "depth %d: %d displayed frames earlier (want 1)", d, saved);
                RESULT((std::string("latency_saved_frames_depth") + std::to_string(d)).c_str(), "%d", saved);
            }
        }
    }

    { // input latch
        RA::InputLatch l;
        Sample s[3] = {{1, 100}, {2, 101}, {7, 102}};
        CHECK(!l.Apply(1, reinterpret_cast<uint8_t*>(s), 3, sizeof(Sample)), "nothing recorded");
        l.Record(1, reinterpret_cast<const uint8_t*>(s), 3, sizeof(Sample), offsetof(Sample, stamp));
        Sample t[2] = {{0, 5}, {9, 6}};
        CHECK(l.Apply(1, reinterpret_cast<uint8_t*>(t), 2, sizeof(Sample)), "applied");
        CHECK(t[0].buttons == 7 && t[1].buttons == 7 && t[0].stamp == 5 && t[1].stamp == 6,
              "newest input into every sample, live part kept");
        CHECK(!l.Apply(2, reinterpret_cast<uint8_t*>(t), 2, sizeof(Sample)), "other handle untouched");
        for (int h = 0; h < 12; ++h) {
            l.Record(100 + h, reinterpret_cast<const uint8_t*>(s), 1, sizeof(Sample), 4);
        }
        CHECK(l.Has(1) && l.Has(106) && !l.Has(111), "at most %d handles", RA::InputLatch::kHandles);
        l.Record(3, reinterpret_cast<const uint8_t*>(s), 1, sizeof(Sample), sizeof(Sample) + 1);
        CHECK(!l.Has(3), "input part larger than a sample refused");
        l.Clear();
        CHECK(!l.Has(1), "cleared");
    }

    { // boundary rule
        RA::BoundaryRule r;
        CHECK(r.OnRead(7, 1), "first read: main thread, lead handle");
        CHECK(!r.OnRead(7, 2), "second pad on the main thread: inside the frame");
        CHECK(!r.OnRead(9, 1), "other thread");
        CHECK(r.OnRead(7, 1) && r.LeadHandle() == 1, "next frame");
    }

    { // budget guard
        RA::Options o;
        o.budget_ms = 40;
        o.budget_warmup = 5;
        o.budget_window = 20;
        o.budget_over = 6;
        o.budget_streak = 4;
        RA::Options so = o;
        so.budget_over = 10; // the streak rule alone
        RA::BudgetGuard g(so);
        for (int i = 0; i < 5; ++i) {
            CHECK(!g.Add(100), "warm-up frames are not judged");
        }
        CHECK(g.Judged() == 0, "warm-up");
        for (int i = 0; i < 3; ++i) {
            CHECK(!g.Add(50), "streak of 3 is fine");
        }
        CHECK(!g.Add(33), "back in budget");
        CHECK(!g.Tripped(), "not tripped");
        bool tripped = false;
        for (int i = 0; i < 4 && !tripped; ++i) {
            tripped = g.Add(41);
        }
        CHECK(tripped && g.Tripped() && g.Why().find("in a row") != std::string::npos, "streak trips: %s",
              g.Why().c_str());
        CHECK(!g.Add(100), "trips once");
        RA::BudgetGuard w(o);
        for (int i = 0; i < 5; ++i) {
            w.Add(0);
        }
        int over = 0;
        for (int i = 0; i < 40 && !w.Tripped(); ++i) {
            if (w.Add(i % 3 == 0 ? 60 : 30)) {
                over = i;
            }
        }
        CHECK(w.Tripped() && w.Why().find("of the last") != std::string::npos, "window trips: %s", w.Why().c_str());
        CHECK(over > 10, "window trips late enough (%d)", over);
        RA::BudgetGuard ok(o);
        for (int i = 0; i < 1000; ++i) {
            ok.Add(i % 50 == 0 ? 70 : 33.3);
        }
        CHECK(!ok.Tripped(), "an occasional hitch does not trip");
        ok.Restart();
        CHECK(!ok.Add(500), "restart: warm-up again");
    }

    { // options and the gate
        auto o = RA::ParseOptions(nullptr, nullptr, nullptr, nullptr, nullptr);
        CHECK(o.depth == 0 && o.det_time && !o.free_audio && !o.rewind_file_reads && o.budget_ms == 41.0, "defaults");
        CHECK(RA::Decide(o, true, false, false, true) == RA::Gate::NotSet, "default off");
        o = RA::ParseOptions("1", "0", "free", "rewind", "50");
        CHECK(o.depth == 1 && !o.det_time && o.free_audio && o.rewind_file_reads && o.budget_ms == 50.0, "set");
        CHECK(RA::ParseOptions("9", nullptr, nullptr, nullptr, nullptr).depth == RA::kMaxDepth, "clamped");
        CHECK(RA::ParseOptions("-2", nullptr, nullptr, nullptr, nullptr).depth == 0, "negative");
        CHECK(RA::ParseOptions("x", nullptr, "paced", "keep", "5").budget_ms == 20.0, "budget floor");
        CHECK(RA::Decide(o, false, false, false, true) == RA::Gate::BaseMode, "Base: off");
        CHECK(RA::Decide(o, true, true, false, true) == RA::Gate::Netplay, "netplay: off");
        CHECK(RA::Decide(o, true, false, true, true) == RA::Gate::Synctest, "synctest: off");
        CHECK(RA::Decide(o, true, false, false, false) == RA::Gate::NoFightState, "no list: off");
        CHECK(RA::Decide(o, true, false, false, true) == RA::Gate::On, "Enhanced offline: on");
        CHECK(std::string(RA::GateText(RA::Gate::BaseMode)).find("Enhanced") != std::string::npos, "gate text");
    }

    { // red-zone switch
        const auto dflt = RA::ParseOptions("1", nullptr, nullptr, nullptr, nullptr);
        CHECK(!RA::WantRedZone(dflt, false), "unset, dirty-page hint off (the default): no red-zone patching");
        CHECK(RA::WantRedZone(dflt, true), "unset, dirty-page hint on: red-zone patching");
        CHECK(!RA::WantRedZone(RA::ParseOptions("1", nullptr, nullptr, nullptr, nullptr, "0"), true), "=0: never");
        CHECK(RA::WantRedZone(RA::ParseOptions("1", nullptr, nullptr, nullptr, nullptr, "1"), false), "=1: always");
        CHECK(std::string(RA::RedZoneWhy()).find("red zone") != std::string::npos, "why text");
    }

    { // guest audio with the netplay audio switch off (JSTARS_NETPLAY_DET_AUDIO unset: its default since 4a53a3e)
        namespace AG = Net::AudioGate;
        CHECK(!AG::ParseOn(nullptr, nullptr) && !AG::ParseOn("host:7000", nullptr) && !AG::ParseOn(nullptr, "1"),
              "netplay's audio gate is off by default and offline");
        AG::Configure(false, AG::Config{});
        const auto o = RA::ParseOptions("1", nullptr, nullptr, nullptr, nullptr);
        CHECK(RA::CheckAudio(o, AG::On()) == RA::AudioCheck::GateOff, "gate off: run-ahead does not engage");
        CHECK(std::string(RA::AudioCheckText(RA::AudioCheck::GateOff)).find("does not engage") != std::string::npos,
              "gate-off text");
        CHECK(RA::ConfigureAudio(o) && AG::On(), "run-ahead turns the gate on itself");
        CHECK(RA::CheckAudio(o, AG::On()) == RA::AudioCheck::Paced, "then paced");
        AG::Configure(false, AG::Config{});
        const auto fr = RA::ParseOptions("1", nullptr, "free", nullptr, nullptr);
        CHECK(!RA::ConfigureAudio(fr) && !AG::On(), "JSTARS_RUNAHEAD_AUDIO=free leaves the gate off");
        CHECK(RA::CheckAudio(fr, false) == RA::AudioCheck::Free, "free: engagement allowed (diagnostic)");
        AG::Configure(false, AG::Config{});
    }

    { // guest threads that must be parked before run-ahead engages
        std::vector<std::string> regs = {"Game:Main", "CRI FS File Access 0", "CRI Server Manager", "CRI Audio Output",
                                         "CRI Audio Output"};
        CHECK(RA::MissingParked(regs).empty(), "all registered");
        regs.erase(regs.begin() + 2);
        CHECK(RA::MissingParked(regs) == "CRI Server Manager", "server missing: '%s'", RA::MissingParked(regs).c_str());
        CHECK(RA::MissingParked({}) == "CRI Server Manager, CRI Audio Output", "none registered");
    }

    { // a guest audio writer on the real frame-paced gate, stepped the way the link steps it
        namespace AG = Net::AudioGate;
        for (int depth = 1; depth <= 2; ++depth) {
            AG::Gate gate(AG::Config{});
            std::atomic<bool> stop{false};
            std::atomic<uint64_t> play{0}, mute{0}, off{0};
            std::thread writer([&] {
                while (!stop.load(std::memory_order_acquire)) {
                    switch (gate.Acquire(0, 256)) {
                    case AG::Take::Play:
                    case AG::Take::PlayJoin:
                        ++play;
                        break;
                    case AG::Take::Mute:
                        ++mute;
                        break;
                    case AG::Take::Off:
                        ++off;
                        std::this_thread::yield();
                        break;
                    case AG::Take::Closed:
                        break;
                    }
                }
            });
            // The writer joins the gate before the game starts (as CRI's audio thread is long running by the fight).
            gate.Step(-1, false, 1);
            for (int spin = 0; gate.LiveWriters() == 0 && spin < 2000; ++spin) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            CHECK(gate.LiveWriters() == 1, "audio writer joined the gate");
            Config c;
            c.name = depth == 1 ? "audio_gate_depth1" : "audio_gate_depth2";
            c.depth = depth;
            c.frames = 400;
            c.audio = &gate;
            const Outcome o = Play(c);
            stop.store(true, std::memory_order_release);
            gate.Disengage();
            writer.join();
            CheckOutcome(c, o);
            const AG::Stats st = gate.GetStats();
            // Real runs (Live + Hidden) play, speculative runs (Shown + Speculative) are muted.
            uint64_t real_runs = 0, spec_runs = 0;
            for (int n : o.runs) {
                real_runs += n > 0 ? 1 : 0;
                spec_runs += n > 1 ? uint64_t(n - 1) : 0;
            }
            const double per = 48000.0 * 33333.0 / (1e6 * 256.0); // buffers per game frame (6.25)
            const double want_play = per * double(real_runs), want_mute = per * double(spec_runs);
            CHECK(st.rewinds == o.loads && st.rewind_misses == 0, "%s: %llu rewinds for %llu loads, %llu missed",
                  c.name, (unsigned long long)st.rewinds, (unsigned long long)o.loads,
                  (unsigned long long)st.rewind_misses);
            // (a chain still open when the run stops counts as real here: up to `depth` frames of slack)
            CHECK(std::fabs(double(play.load()) - want_play) <= per * (depth + 1) + 1,
                  "%s: %llu buffers played, want %.1f (each real frame's sound once)", c.name,
                  (unsigned long long)play.load(), want_play);
            CHECK(std::fabs(double(mute.load()) - want_mute) <= per * depth + 1,
                  "%s: %llu buffers muted, want %.1f (speculative frames)", c.name, (unsigned long long)mute.load(),
                  want_mute);
            CHECK(st.played == play.load() && st.muted == mute.load(), "%s: gate stats match the writer", c.name);
            RESULT((std::string(c.name) + "_played").c_str(), "%llu", (unsigned long long)play.load());
            RESULT((std::string(c.name) + "_muted").c_str(), "%llu", (unsigned long long)mute.load());
            RESULT((std::string(c.name) + "_timeouts").c_str(), "%llu", (unsigned long long)st.timeouts);
        }
    }

    { // chain host effects and held effects
        RA::NoteHostEffect(RA::HostEffect::FileWrite);
        CHECK(RA::HostEffectCount(RA::HostEffect::FileWrite) == 0, "nothing counted outside a chain");
        RA::OpenChain();
        CHECK(RA::ChainOpen(), "open");
        RA::NoteHostEffect(RA::HostEffect::SeqFileRead);
        RA::NoteHostEffect(RA::HostEffect::RelativeSeek);
        const uint32_t m = RA::CloseChain();
        CHECK(m == ((1u << 0) | (1u << 2)), "mask %x", m);
        CHECK(!RA::ChainOpen() && RA::CloseChain() == 0, "closed and cleared");
        CHECK(RA::HostEffectCount(RA::HostEffect::SeqFileRead) == 1, "counted");
        int ran = 0;
        RA::HoldEffect([&ran] { ++ran; });
        RA::HoldEffect([&ran] { ++ran; });
        RA::HoldEffect({});
        CHECK(RA::HeldCount() == 2, "held");
        CHECK(RA::DropHeld() == 2 && ran == 0 && RA::HeldCount() == 0, "dropped without running");
        RA::HoldEffect([&ran] { ++ran; });
        CHECK(RA::RunHeld() == 1 && ran == 1 && RA::HeldCount() == 0, "run once");
        CHECK(RA::RunHeld() == 0 && ran == 1, "not twice");
        RA::HoldEffect([&ran] {
            ++ran;
            RA::HoldEffect([&ran] { ran += 10; }); // an effect that holds again waits for the next decision
        });
        CHECK(RA::RunHeld() == 1 && ran == 2 && RA::HeldCount() == 1, "re-held during run");
        RA::DropHeld();
    }

    return Check::Finish("run_ahead_test");
}
