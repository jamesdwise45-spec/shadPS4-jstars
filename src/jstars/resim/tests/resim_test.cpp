// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// resim_test.cpp -- the resim driver with a fake game: two PCs (host + joiner), each a HostLoop in resim mode (window 8)
// over netcore's simulated network, a snapshot Session over the fake game's memory, and a Driver run at every frame
// boundary. One thread, virtual clock. The fake game is plain memory stepped once per frame by the inputs the driver
// hands out; Load is simulated without the real thunk: the engine restores the memory, RequestResume marks the
// boundary frame (frame->resume), and the fake "guest" just carries on from the restored memory.
//
// Asserted per run: both PCs end with the same inputs and the same checksums for every frame (game hash and the
// snapshot checksums sent to the session), no desync, rewinds happen at 60 ms and 130 ms, each player's own pad drives
// only its own entity (markers, exact delay, and positions = sum of own inputs), InResim() is true exactly on frames
// that were already run once, a resumed boundary carries the context saved at the target frame, presentation-only
// state (excluded bytes) counts each frame once. Refusals (stack position, a busy worker) and a forced desync end the
// match on both PCs with a plain reason.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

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

// Refused saves (a game thread busy at the boundary): Session::Save asks this before copying (SetWakesInFlight); the
// side sets it around its boundary call on the frames it should refuse at. Loads do not ask.
uint64_t g_busy = 0;
// A wake-up that gets through at once (one reopen of the gate): the save goes on, but its threads moved since the
// settle, so it is not settled (Session::LastSettled). Consumed by the first ask.
uint64_t g_unsettle = 0;
uint64_t Busy() {
    if (g_unsettle != 0) {
        --g_unsettle;
        return 1;
    }
    return g_busy;
}
// A woken thread that gets through after a while (SaveBudget).
std::chrono::steady_clock::time_point g_busy_until{};
uint64_t BusyUntil() {
    return std::chrono::steady_clock::now() < g_busy_until ? 1 : 0;
}

// ------------------------------------------------------------------------------------------------------- fake game
struct alignas(64) World {
    uint32_t frame;   // frames simulated (the guest's own frame counter)
    uint32_t rng;
    int32_t x[2], y[2];
    int32_t hp[2];
    uint64_t trail[2]; // fold of every input each entity received
    uint64_t presented; // presentation only: excluded from the snapshot, counts frames shown (never re-runs)
    uint8_t pad_[8];
};
constexpr size_t kBulk = 64 * 1024;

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
        // Zero all of it: bulk starts 64 bytes past World, so its last 64 bytes lie beyond
        // sizeof(World) + kBulk (left uninitialized, they made both sides hash heap garbage).
        mem.reset(new uint8_t[sizeof(World) + kBulk + 128]());
        uint8_t* p = mem.get();
        p += (64 - (reinterpret_cast<uintptr_t>(p) & 63)) & 63;
        w = reinterpret_cast<World*>(p);
        std::memset(p, 0, sizeof(World) + kBulk);
        bulk = p + sizeof(World) + 64; // a gap between the two regions
        w->rng = 0x12345678u;
        w->hp[0] = w->hp[1] = 1000;
    }
    void Step(const InputFrame& in, bool resim) {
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
            w->hp[w->rng & 1] -= 1; // both inputs matter here: a wrong prediction changes the state
        }
        for (int k = 0; k < 6; ++k) {
            bulk[(w->rng >> (k * 3)) % kBulk] ^= uint8_t(w->frame + uint32_t(k));
        }
        ++w->frame;
        if (!resim) {
            ++w->presented;
        }
    }
    uint64_t Hash() const {
        return Netcore::HashCombine(Netcore::HashBytes(w, offsetof(World, presented)), Netcore::HashBytes(bulk, kBulk));
    }
};

// ------------------------------------------------------------------------------------------------ source recorder
struct Recorder final : Resim::RequestSource {
    Resim::RequestSource* inner = nullptr;
    std::vector<uint64_t> cs; // last snapshot checksum sent per frame
    std::vector<int> nreg;
    Kind Next(const Input8& local, std::vector<Netcore::Request>& out) override { return inner->Next(local, out); }
    void SetChecksum(Frame f, uint64_t v, std::span<const uint64_t> regions) override {
        if (f >= 0) {
            if (cs.size() <= size_t(f)) {
                cs.resize(size_t(f) + 1, 0);
                nreg.resize(size_t(f) + 1, 0);
            }
            cs[size_t(f)] = v;
            nreg[size_t(f)] = int(regions.size());
        }
        inner->SetChecksum(f, v, regions);
    }
    void Abort(const std::string& r) override { inner->Abort(r); }
    std::string EndText() const override { return inner->EndText(); }
};

// ------------------------------------------------------------------------------------------------------------ PC
struct Side {
    int index = 0;
    Game game;
    ToyGame::InputGen pad;
    Snapshot::RegionSet regions;
    Snapshot::Session snap;
    int64_t now = 0;
    std::unique_ptr<Net::HostLoop> loop;
    std::unique_ptr<Resim::HostLoopSource> hsrc;
    Recorder rec;
    std::unique_ptr<Resim::Driver> drv;

    Input8 cur{};
    bool have_cur = false;
    Frame reached = 0;
    std::vector<InputFrame> fin;   // inputs of the last run of frame f
    std::vector<uint64_t> cs;      // game hash after the last run of frame f
    std::vector<int> runs;         // how often frame f ran
    std::vector<Input8> given;     // the pad handed in when frame f first ran
    std::vector<std::string> failures;
    uint64_t resim_seen = 0, rewinds_seen = 0, wait_resim_set = 0;
    uint64_t flag_errors = 0, resume_errors = 0, frame_errors = 0;
    Frame stack_flip_from = -1;    // from this frame on, odd frames read the pad at another stack position
    Frame worker_busy_at = -1;     // a registered worker never parks from this frame on
    Frame corrupt_at = -1;         // the state is changed outside the inputs on every run of this frame
    Frame refuse_from = -1, refuse_to = -1; // saves at these boundaries are refused (first runs and re-runs)
    // saves at these boundaries settle (gate on, as resim_link) but are not settled (a wake-up let through)
    Frame unsettle_from = -1, unsettle_to = -1;
    // loads of frames in [site_from, site_to) with f % 6 in {2, 3} (or every frame: site_all) find a thread waiting
    // elsewhere than when the frame was saved (WorkerSiteMismatch from the parked hook, memory untouched)
    Frame site_from = -1, site_to = -1;
    bool site_all = false;
    uint64_t site_refused = 0;
    uint64_t saves_at_unsettle_from = 0;
    bool drain = false;            // turn prediction off while the driver asks for lockstep (as resim_link)
    bool drained = false;
    uint64_t lockstep_asks = 0, drains = 0;
    // re-join (as resim_link after a local drain): at rejoin_at prediction off; once every frame is confirmed a new
    // snapshot session (Driver::BeginSession); prediction on again only once the driver has its anchor save
    Frame rejoin_at = -1;
    int rj = 0;                    // 0 before, 1 draining, 2 waiting for the anchor, 3 predicting again
    Frame rj_begin = -1, rj_on = -1;
    uint64_t rj_reruns_waiting = 0; // re-runs while waiting for the anchor (must stay 0: prediction is off)

    bool SiteBad(Frame f) const {
        return f >= site_from && f < site_to && (site_all || f % 6 == 2 || f % 6 == 3);
    }
    static Snapshot::Status SiteHook(void* user, bool load, Snapshot::Frame frame, const Snapshot::Quiescence::Token&) {
        Side& s = *static_cast<Side*>(user);
        if (load && s.SiteBad(Frame(frame))) {
            ++s.site_refused;
            return Snapshot::Status::WorkerSiteMismatch;
        }
        return Snapshot::Status::Ok;
    }

    Side(int i, uint64_t seed) : index(i), pad(seed) {
        regions.Add("world", game.w, sizeof(World));
        regions.Exclude(0, offsetof(World, presented), 8);
        regions.Add("bulk", game.bulk, kBulk);
        CHECK(regions.Finalize() == Snapshot::Status::Ok, "side %d: region list rejected", i);
        CHECK(snap.Configure(regions, SideConfig()) == Snapshot::Status::Ok, "side %d: snapshot configure", i);
    }

    static Snapshot::SessionConfig SideConfig() {
        Snapshot::SessionConfig sc;
        sc.engine.threads = 1;
        sc.engine.chunk_size = 256;
        sc.engine.max_frames = kWindow + 4 + 8;
        return sc;
    }

    Input8 Pad() {
        if (!have_cur) {
            cur = pad.Next();
            cur.buttons = uint16_t((cur.buttons & 0x3FFF) | Pair::kMarker[index]);
            cur.flags = Netcore::kInputFlagConnected;
            have_cur = true;
        }
        return cur;
    }

    template <class T> static T& At(std::vector<T>& v, Frame f) {
        if (v.size() <= size_t(f))
            v.resize(size_t(f) + 1, T{});
        return v[size_t(f)];
    }

    // One boundary. Returns the driver's answer.
    Resim::Driver::Result Boundary() {
        Snapshot::BoundaryFrame bf{};
        const Frame gf = Frame(game.w->frame);
        bf.ctx.rbx = game.w->frame; // marks which frame a context was captured at
        bf.ctx.rsp = 0x7FF0'0000ull + uint64_t(index) * 0x1000 +
                     ((stack_flip_from >= 0 && gf >= stack_flip_from && (gf & 1)) ? 16 : 0);
        bf.ctx.rip = 0x80'0000'1234ull;
        const Snapshot::FpControl fp = Snapshot::ReadFpControl();
        bf.ctx.mxcsr = fp.mxcsr;
        bf.ctx.fcw = fp.fcw;
        if (worker_busy_at >= 0 && gf == worker_busy_at && snap.Workers().WorkerCount() == 0)
            snap.Workers().Register("busy worker"); // registered, never parked
        const Input8 in = Pad();
        g_busy = (gf >= refuse_from && gf < refuse_to) ? 1 : 0;
        const bool unsettle = gf >= unsettle_from && gf < unsettle_to;
        if (unsettle_from >= 0) {
            snap.SettleNextSave(true);
            g_unsettle = unsettle ? 1 : 0;
            if (gf == unsettle_from && saves_at_unsettle_from == 0)
                saves_at_unsettle_from = drv->Stats().saves;
        }
        const Resim::Driver::Result r = drv->Boundary(&bf, in);
        g_busy = 0;
        g_unsettle = 0;
        snap.SettleNextSave(false);
        if (drv->WantsLockstep()) {
            ++lockstep_asks;
            if (drain && !drained) {
                drained = true;
                ++drains;
                loop->SetPredictionLimit(0);
            }
        }
        if (drained) {
            const Netcore::Session* ss = loop->GetSession();
            if (ss != nullptr && ss->ConfirmedFrame() != Netcore::kFrameMax && ss->ConfirmedFrame() + 1 >= ss->CurrentFrame() &&
                !ss->CorrectionPending() && drv->Idle() && gf >= refuse_to) {
                drv->ResetSaveFailures();
                loop->SetPredictionLimit(kWindow);
                drained = false;
            }
        }
        if (rejoin_at >= 0) {
            const Netcore::Session* ss = loop->GetSession();
            if (rj == 0 && gf >= rejoin_at) {
                rj = 1;
                loop->SetPredictionLimit(0);
            } else if (rj == 1 && ss != nullptr && ss->ConfirmedFrame() != Netcore::kFrameMax &&
                       ss->ConfirmedFrame() + 1 >= ss->CurrentFrame() && !ss->CorrectionPending() && drv->Idle()) {
                CHECK(snap.Configure(regions, SideConfig()) == Snapshot::Status::Ok, "side %d: re-configure", index);
                drv->BeginSession();
                rj = 2;
                rj_begin = gf;
            } else if (rj == 2 && drv->HasAnchor()) {
                loop->SetPredictionLimit(kWindow);
                rj = 3;
                rj_on = gf;
            }
        }
        if (r.kind == Resim::Driver::Kind::Run && rj == 2 && r.resim) {
            ++rj_reruns_waiting;
        }
        if (r.kind != Resim::Driver::Kind::Run) {
            if (Resim::InResim())
                ++wait_resim_set;
            return r;
        }
        const Frame f = r.frame;
        if (Frame(game.w->frame) != f) {
            if (frame_errors++ == 0)
                failures.push_back("side " + std::to_string(index) + ": driver runs frame " + std::to_string(f) +
                                   " but the game is at " + std::to_string(game.w->frame));
        }
        if (r.rewound) {
            ++rewinds_seen;
            // The thunk would now return into the saved frame's pad read with that frame's registers.
            if (bf.resume == nullptr || bf.resume->rbx != uint64_t(f) || bf.resume->rsp != bf.ctx.rsp)
                ++resume_errors;
        } else if (bf.resume != nullptr) {
            ++resume_errors;
        }
        int& n = At(runs, f);
        const bool rerun = n > 0;
        if (Resim::InResim() != rerun || r.resim != rerun)
            ++flag_errors;
        if (r.resim)
            ++resim_seen;
        game.Step(r.inputs, r.resim);
        if (f == corrupt_at)
            game.w->hp[1] ^= 0x40;
        ++n;
        At(fin, f) = r.inputs;
        At(cs, f) = game.Hash();
        if (!r.resim) {
            At(given, f) = in;
            have_cur = false;
            reached = f + 1;
        }
        return r;
    }
};

struct Run {
    const char* name = "";
    Netcore::LinkParams link{};
    uint64_t seed = 1;
    Frame frames = 3000;
    bool adaptive = false;
    int delay = 1;
    Frame stack_flip_from = -1;  // side 1
    Frame worker_busy_at = -1;   // side 1
    Frame corrupt_at = -1;       // side 1
    Frame refuse_from = -1, refuse_to = -1; // side 1: saves refused on these frames
    bool drain = false;          // side 1
    Frame rejoin_at = -1;        // side 1: drain, new snapshot session, re-join (S1)
    bool state_hash = false;     // checksums from a state hash (no checkpoint save), as in the emulator
    Frame unsettle_from = -1, unsettle_to = -1; // side 1: saves not settled on these frames (Side)
    Frame site_from = -1, site_to = -1;         // side 1: loads refused with WorkerSiteMismatch (Side)
    bool site_all = false;
};

struct Outcome {
    std::unique_ptr<Side> s[2];
    bool finished = false;
    int64_t end_us = 0;
};

Outcome Play(const Run& cfg) {
    Outcome o;
    Netcore::SimNetwork net(cfg.seed);
    const int e0 = net.AddEndpoint(), e1 = net.AddEndpoint();
    net.SetAllLinks(cfg.link);
    const uint64_t nonce = 0x5E51'0000ULL + cfg.seed;
    for (int i = 0; i < 2; ++i) {
        o.s[i] = std::make_unique<Side>(i, cfg.seed * 31 + uint64_t(i) + 1);
        Side& s = *o.s[i];
        Net::HostLoopConfig hc;
        hc.info = Pair::BaseInfo(i == 0 ? Net::Role::Host : Net::Role::Join, nonce, cfg.delay);
        hc.peer_address = i == 0 ? e1 : e0;
        hc.process_nonce = 0xABCD0000ULL + uint64_t(i);
        hc.adaptive_delay = cfg.adaptive;
        hc.min_delay = cfg.adaptive ? 1 : cfg.delay;
        hc.max_delay = cfg.adaptive ? 4 : cfg.delay;
        hc.max_prediction = kWindow;
        Net::HostLoopHooks h;
        h.now_us = [&s] { return s.now; };
        s.loop = std::make_unique<Net::HostLoop>(hc, net.Endpoint(i == 0 ? e0 : e1), h);
        s.hsrc = std::make_unique<Resim::HostLoopSource>(*s.loop);
        s.rec.inner = s.hsrc.get();
        s.drv = std::make_unique<Resim::Driver>(s.snap, s.rec);
    }
    o.s[1]->stack_flip_from = cfg.stack_flip_from;
    o.s[1]->worker_busy_at = cfg.worker_busy_at;
    o.s[1]->corrupt_at = cfg.corrupt_at;
    o.s[1]->refuse_from = cfg.refuse_from;
    o.s[1]->refuse_to = cfg.refuse_to;
    o.s[1]->drain = cfg.drain;
    o.s[1]->rejoin_at = cfg.rejoin_at;
    o.s[1]->unsettle_from = cfg.unsettle_from;
    o.s[1]->unsettle_to = cfg.unsettle_to;
    o.s[1]->site_from = cfg.site_from;
    o.s[1]->site_to = cfg.site_to;
    o.s[1]->site_all = cfg.site_all;
    if (cfg.unsettle_from >= 0) {
        o.s[1]->snap.Workers().EnableGate(true); // settling needs the gate (no other thread registered here)
        o.s[1]->drv->SetUnsettledSkip(2);         // as resim_link
    }
    if (cfg.site_from >= 0) {
        o.s[1]->snap.SetParkedHook(&Side::SiteHook, o.s[1].get());
    }
    for (int i = 0; i < 2; ++i) {
        Side& s = *o.s[i];
        s.snap.SetWakesInFlight(&Busy);
        if (cfg.state_hash) {
            s.drv->SetStateHash([&s](std::vector<uint64_t>& out) {
                out = {Netcore::HashBytes(s.game.w, offsetof(World, presented)),
                       Netcore::HashBytes(s.game.bulk, kBulk)};
                return true;
            });
        }
    }

    const int64_t limit = int64_t(cfg.frames) * Netcore::kTickUs * 3 + 60'000'000;
    const int64_t step = 250;
    int64_t next[2] = {0, 0};
    const double skew[2] = {0.0, 0.004};
    const int64_t start[2] = {0, 137'000};
    for (int64_t t = 0; t <= limit; t += step) {
        net.SetNow(t);
        for (int i = 0; i < 2; ++i) {
            Side& s = *o.s[i];
            if (t < start[i])
                continue;
            s.now = start[i] + int64_t(double(t - start[i]) * (1.0 + skew[i]));
            if (s.drv->Ended() || s.reached >= cfg.frames) {
                if ((t / step) % 20 == 0)
                    s.loop->Poll(); // keep answering so the other PC can finish / hear the end
                continue;
            }
            if (s.now < next[i])
                continue;
            // Re-runs follow each other without waiting for the frame period (no present, no vblank wait).
            for (int guard = 0; guard < 4 * kWindow + 8; ++guard) {
                const Resim::Driver::Result r = s.Boundary();
                if (r.kind == Resim::Driver::Kind::Run && r.resim)
                    continue;
                if (r.kind == Resim::Driver::Kind::Run) {
                    const double rate = s.loop->RateMultiplier();
                    const int64_t period = int64_t(double(Netcore::kTickUs) / rate);
                    next[i] = std::max(next[i] + period, s.now - period);
                } else if (r.kind == Resim::Driver::Kind::Handshaking) {
                    next[i] = s.now + 1000;
                }
                break;
            }
        }
        const bool d0 = o.s[0]->reached >= cfg.frames || o.s[0]->drv->Ended();
        const bool d1 = o.s[1]->reached >= cfg.frames || o.s[1]->drv->Ended();
        if (d0 && d1) {
            o.end_us = t;
            o.finished = o.s[0]->reached >= cfg.frames && o.s[1]->reached >= cfg.frames;
            for (int64_t u = t; u < t + 2'000'000; u += 5000) { // drain: late end notices
                net.SetNow(u);
                for (int i = 0; i < 2; ++i) {
                    o.s[i]->now += 5000;
                    o.s[i]->loop->Poll();
                }
            }
            return o;
        }
        o.end_us = t;
    }
    return o;
}

// Positions are the sum of the entity's own inputs only.
bool OwnPositions(const Side& s, Frame frames, std::string& why) {
    for (int p = 0; p < 2; ++p) {
        int64_t x = 0, y = 0;
        for (Frame f = 0; f < frames; ++f) {
            x += Dx(s.fin[size_t(f)][size_t(p)]);
            y += Dy(s.fin[size_t(f)][size_t(p)]);
        }
        if (x != s.game.w->x[p] || y != s.game.w->y[p]) {
            why = "side " + std::to_string(s.index) + ": entity " + std::to_string(p) + " at (" +
                  std::to_string(s.game.w->x[p]) + "," + std::to_string(s.game.w->y[p]) + "), own inputs give (" +
                  std::to_string(x) + "," + std::to_string(y) + ")";
            return false;
        }
    }
    return true;
}

void Match(const Run& cfg) {
    const Outcome o = Play(cfg);
    const Side& a = *o.s[0];
    const Side& b = *o.s[1];
    const char* name = cfg.name;
    CHECK(o.finished, "%s: did not finish: reached %d / %d, ended '%s' | '%s'", name, a.reached, b.reached,
          a.drv->EndText().c_str(), b.drv->EndText().c_str());
    CHECK(!a.drv->Ended() && !b.drv->Ended(), "%s: ended early: '%s' | '%s'", name, a.drv->EndText().c_str(),
          b.drv->EndText().c_str());
    CHECK(a.failures.empty() && b.failures.empty(), "%s: %s", name,
          a.failures.empty() ? (b.failures.empty() ? "" : b.failures[0].c_str()) : a.failures[0].c_str());

    // Every frame the game ran must be final on both sides: compare up to the last frame both confirmed.
    const Frame upto = std::min<Frame>(cfg.frames - 2 * kWindow, Frame(std::min(a.fin.size(), b.fin.size())));
    bool same_in = true, same_game = true, same_snap = true, markers = true;
    std::string why;
    int snap_compared = 0;
    for (Frame f = 0; f < upto; ++f) {
        if (!(a.fin[size_t(f)] == b.fin[size_t(f)]) && same_in) {
            same_in = false;
            why += "inputs differ at frame " + std::to_string(f) + "; ";
        }
        if (a.cs[size_t(f)] != b.cs[size_t(f)] && same_game) {
            same_game = false;
            why += "game hash differs at frame " + std::to_string(f) + "; ";
        }
        if (size_t(f) < a.rec.cs.size() && size_t(f) < b.rec.cs.size()) {
            ++snap_compared;
            if ((a.rec.cs[size_t(f)] != b.rec.cs[size_t(f)] || a.rec.cs[size_t(f)] == 0) && same_snap) {
                same_snap = false;
                why += "snapshot checksum differs at frame " + std::to_string(f) + "; ";
            }
        }
        if (f >= cfg.delay + 1 && markers) {
            for (int p = 0; p < 2; ++p) {
                const uint16_t bt = a.fin[size_t(f)][size_t(p)].buttons;
                if (!(bt & Pair::kMarker[p]) || (bt & Pair::kMarker[1 - p])) {
                    markers = false;
                    why += "player " + std::to_string(p + 1) + " at frame " + std::to_string(f) +
                           " is not driven by its own PC's pad; ";
                    break;
                }
            }
        }
    }
    CHECK(upto >= cfg.frames - 2 * kWindow, "%s: compared only %d frames", name, upto);
    CHECK(same_in, "%s: %s", name, why.c_str());
    CHECK(same_game, "%s: %s", name, why.c_str());
    CHECK(same_snap && snap_compared >= upto, "%s: %s (%d snapshot checksums compared)", name, why.c_str(),
          snap_compared);
    CHECK(markers, "%s: %s", name, why.c_str());
    CHECK(a.rec.nreg.size() > 10 && a.rec.nreg[10] == 2, "%s: region hashes not passed to the session", name);

    // Exact ownership at a fixed delay: the pad a PC handed in when frame f first ran is its player's input at f+d.
    if (!cfg.adaptive) {
        for (const Side* s : {&a, &b}) {
            const Side& other = s == &a ? b : a;
            bool exact = true;
            Frame checked = 0;
            for (Frame f = 0; f + cfg.delay < upto; ++f) {
                const Input8& g = s->given[size_t(f)];
                if (!(s->fin[size_t(f + cfg.delay)][size_t(s->index)] == g) ||
                    !(other.fin[size_t(f + cfg.delay)][size_t(s->index)] == g)) {
                    exact = false;
                    CHECK(false, "%s: side %d pad of frame %d is not player %d's input at frame %d", name, s->index, f,
                          s->index + 1, f + cfg.delay);
                    break;
                }
                ++checked;
            }
            CHECK(exact && checked > 1000, "%s: side %d exact ownership (%d frames)", name, s->index, checked);
        }
    }
    for (const Side* s : {&a, &b}) {
        std::string w;
        CHECK(OwnPositions(*s, Frame(s->game.w->frame), w), "%s: %s", name, w.c_str());
        CHECK(s->flag_errors == 0, "%s: side %d: InResim() wrong on %llu frames", name, s->index,
              (unsigned long long)s->flag_errors);
        CHECK(s->wait_resim_set == 0, "%s: side %d: InResim() set while the guest was held", name, s->index);
        CHECK(s->resume_errors == 0, "%s: side %d: %llu resumes with a wrong context", name, s->index,
              (unsigned long long)s->resume_errors);
        CHECK(s->frame_errors == 0, "%s: side %d: driver and game frame differ %llu times", name, s->index,
              (unsigned long long)s->frame_errors);
        const auto& st = s->drv->Stats();
        CHECK(st.rewinds == s->rewinds_seen && st.resim_frames + st.replayed_frames == s->resim_seen,
              "%s: side %d: stats disagree", name,
              s->index);
        const auto* ss = s->loop->GetSession();
        CHECK(ss != nullptr && ss->Stats().resim_frames == st.resim_frames && ss->Stats().loads == st.rewinds,
              "%s: side %d: session and driver counts differ", name, s->index);
        CHECK(ss != nullptr && ss->FinalizedFrame() >= cfg.frames - 64, "%s: side %d: checksums finalized only to %d",
              name, s->index, ss ? ss->FinalizedFrame() : -1);
        // Presentation-only state is never restored and never advanced by a re-run: one count per frame.
        CHECK(s->game.w->presented == s->game.w->frame, "%s: side %d: presented %llu for %u frames", name, s->index,
              (unsigned long long)s->game.w->presented, s->game.w->frame);
    }
    const uint64_t rewinds = a.drv->Stats().rewinds + b.drv->Stats().rewinds;
    const uint64_t resims = a.drv->Stats().resim_frames + b.drv->Stats().resim_frames;
    if (cfg.link.delay_ms >= 60) {
        CHECK(rewinds > 0 && resims > 0, "%s: no rewind at %.0f ms", name, cfg.link.delay_ms);
    }
    char key[96];
    std::snprintf(key, sizeof key, "%s_rewinds", name);
    RESULT(key, "%llu", (unsigned long long)rewinds);
    std::snprintf(key, sizeof key, "%s_resim_frames", name);
    RESULT(key, "%llu", (unsigned long long)resims);
    std::snprintf(key, sizeof key, "%s_max_rewind_depth", name);
    RESULT(key, "%d", std::max(a.drv->Stats().max_rewind_depth, b.drv->Stats().max_rewind_depth));
    std::snprintf(key, sizeof key, "%s_frames_compared", name);
    RESULT(key, "%d", upto);
    std::snprintf(key, sizeof key, "%s_snapshot_saves", name);
    RESULT(key, "%llu", (unsigned long long)(a.drv->Stats().saves + b.drv->Stats().saves));
    std::snprintf(key, sizeof key, "%s_final_delay", name);
    RESULT(key, "%d", a.loop->GetSession() ? a.loop->GetSession()->InputDelay() : -1);
    std::printf("  %s: %d frames, %llu rewinds, %llu re-run frames, max depth %d, checksums equal %s, ownership %s\n",
                name, upto, (unsigned long long)rewinds, (unsigned long long)resims,
                std::max(a.drv->Stats().max_rewind_depth, b.drv->Stats().max_rewind_depth),
                same_snap && same_game ? "yes" : "NO", markers ? "yes" : "NO");
}

Netcore::LinkParams Link(double d, double j, double loss) {
    Netcore::LinkParams p;
    p.delay_ms = d;
    p.jitter_ms = j;
    p.loss = loss;
    return p;
}

// A refusal on side 1 ends the match on both PCs, with a plain reason here and the internal-error notice there.
void Refusal(const char* name, Run cfg, const char* expect) {
    cfg.name = name;
    const Outcome o = Play(cfg);
    const Side& a = *o.s[0];
    const Side& b = *o.s[1];
    CHECK(b.drv->Ended(), "%s: side 1 did not end (reached %d)", name, b.reached);
    CHECK(std::strstr(b.drv->EndText().c_str(), expect) != nullptr, "%s: side 1 reason '%s'", name,
          b.drv->EndText().c_str());
    CHECK(b.loop->End().kind == Net::EndKind::Internal && b.loop->End().message == b.drv->EndText(),
          "%s: side 1 loop end %s '%s'", name, Net::EndKindName(b.loop->End().kind), b.loop->End().message.c_str());
    CHECK(a.loop->Ended(), "%s: side 0 still running", name);
    CHECK(a.drv->Ended() || a.reached >= cfg.frames, "%s: side 0 driver did not end", name);
    CHECK(!Resim::InResim(), "%s: InResim() left set after the end", name);
    const std::string banned = std::string("roll") + "back"; // R-NET-02 wording
    CHECK(b.drv->EndText().find(banned) == std::string::npos, "%s: wording", name);
    std::printf("  %s: side 1 '%s' | side 0 '%s'\n", name, b.drv->EndText().c_str(), a.loop->End().message.c_str());
}

// Saves refused on side 1 for a stretch shorter than the limit: no checkpoint for those frames, the match goes on,
// rewinds into the stretch load the last good checkpoint and re-run up to the frame asked for, and both PCs still
// agree on every frame's inputs and state (Match).
void SkippedSaves(const char* name, Frame from, Frame to, bool drain) {
    Run r;
    r.name = name;
    r.link = Link(130, 36, 0.02);
    r.seed = 21;
    r.frames = 1500;
    r.refuse_from = from;
    r.refuse_to = to;
    r.drain = drain;
    r.state_hash = true;
    Match(r);
    // Again for the side-1 numbers (Play is deterministic for a seed).
    const Outcome o = Play(r);
    const Side& b = *o.s[1];
    const auto& st = b.drv->Stats();
    CHECK(o.finished && !b.drv->Ended(), "%s: ended: '%s'", name, b.drv->EndText().c_str());
    CHECK(st.skipped_saves > 0, "%s: no save was refused", name);
    CHECK(st.replays > 0 && st.replayed_frames > 0, "%s: no rewind was served from an older checkpoint (%llu skipped)",
          name, (unsigned long long)st.skipped_saves);
    CHECK(b.lockstep_asks > 0, "%s: the driver never asked for lockstep", name);
    if (drain) {
        CHECK(b.drains >= 1 && !b.drained, "%s: drained %llu times, still drained %d", name,
              (unsigned long long)b.drains, int(b.drained));
    }
    std::printf("  %s: side 1 skipped %llu saves, %llu rewinds from an older checkpoint (%llu extra re-runs), "
                "lockstep asked %llu, drains %llu\n",
                name, (unsigned long long)st.skipped_saves, (unsigned long long)st.replays,
                (unsigned long long)st.replayed_frames, (unsigned long long)b.lockstep_asks,
                (unsigned long long)b.drains);
}

// S1 (review of c6ef831): a re-join after a drain starts a new snapshot session. The old session's checkpoints are
// gone; saves are refused right then (the busy thread that caused the drain). The driver's anchor save is retried
// until it goes through, prediction stays off until then (no re-run while waiting), and no Load can end the match
// with FrameNotSaved. Then prediction resumes and both PCs still agree on every frame.
void RejoinRefusedFirstSave() {
    Run r;
    r.name = "rejoin_refused_first_save";
    r.link = Link(130, 36, 0.02);
    r.seed = 23;
    r.frames = 1500;
    r.rejoin_at = 500;
    r.refuse_from = 500; // covers the drain, the new session and its first anchor attempts
    r.refuse_to = 560;
    r.state_hash = true;
    Match(r);
    const Outcome o = Play(r);
    const Side& b = *o.s[1];
    const auto& st = b.drv->Stats();
    CHECK(o.finished && !b.drv->Ended(), "rejoin: ended: '%s'", b.drv->EndText().c_str());
    CHECK(b.rj == 3, "rejoin: prediction never came back (state %d)", b.rj);
    CHECK(st.anchor_refused > 0, "rejoin: no anchor save was refused (begin %d)", b.rj_begin);
    CHECK(st.anchors == 1 && b.drv->AnchorFrame() >= r.refuse_to, "rejoin: anchor %d (anchors %llu)",
          b.drv->AnchorFrame(), (unsigned long long)st.anchors);
    CHECK(b.rj_on >= b.drv->AnchorFrame(), "rejoin: prediction on at %d before the anchor %d", b.rj_on,
          b.drv->AnchorFrame());
    CHECK(b.rj_reruns_waiting == 0, "rejoin: %llu re-runs while waiting for the anchor",
          (unsigned long long)b.rj_reruns_waiting);
    CHECK(st.rewinds > 0, "rejoin: no rewind after prediction came back");
    std::printf("  rejoin_refused_first_save: session %d, %llu anchor saves refused, anchor at %d, prediction on at %d, "
                "%llu rewinds\n",
                b.rj_begin, (unsigned long long)st.anchor_refused, b.drv->AnchorFrame(), b.rj_on,
                (unsigned long long)st.rewinds);
}

// A save with a wake-up in flight waits at most the wake budget (2 ms), not the park timeout: a woken job that does
// not get back to a wait in time costs the frame its checkpoint (skipped by the driver), never a 50 ms stall. The
// first save of a session (nothing to fall back to) still waits up to the park timeout. A wake-up that clears within
// the budget is waited for and the save goes through.
void SaveBudget() {
    using Clock = std::chrono::steady_clock;
    const auto ms = [](Clock::time_point a, Clock::time_point b) {
        return std::chrono::duration<double, std::milli>(b - a).count();
    };
    Game g;
    Snapshot::RegionSet rs;
    rs.Add("world", g.w, sizeof(World));
    CHECK(rs.Finalize() == Snapshot::Status::Ok, "budget: regions");
    Snapshot::Session snap;
    Snapshot::SessionConfig sc;
    sc.engine.threads = 1;
    sc.engine.max_frames = 8;
    sc.park_timeout_us = 50'000; // as the emulator (park_ms 50)
    sc.check_fp = false;
    CHECK(snap.Configure(rs, sc) == Snapshot::Status::Ok, "budget: configure");
    snap.Workers().EnableGate(true);
    snap.SetWakesInFlight(&Busy);
    g_busy = 1;
    auto t0 = Clock::now();
    Snapshot::Status st = snap.Save(1);
    double t = ms(t0, Clock::now());
    CHECK(st == Snapshot::Status::WorkerNotParked && t >= 40, "budget: first save waits the park timeout (%s, %.1f ms)",
          Snapshot::StatusName(st), t);
    g_busy = 0;
    CHECK(snap.Save(2) == Snapshot::Status::Ok, "budget: save 2");
    g_busy = 1;
    t0 = Clock::now();
    st = snap.Save(3);
    t = ms(t0, Clock::now());
    g_busy = 0;
    const double refused_ms = t;
    CHECK(st == Snapshot::Status::WorkerNotParked && t < 10, "budget: refused within the budget (%s, %.2f ms)",
          Snapshot::StatusName(st), t);
    CHECK(snap.GetEngine().Newest() == 2, "budget: nothing saved for the refused frame");
    snap.SetWakesInFlight(&BusyUntil);
    g_busy_until = Clock::now() + std::chrono::microseconds(600);
    t0 = Clock::now();
    st = snap.Save(4);
    t = ms(t0, Clock::now());
    CHECK(st == Snapshot::Status::Ok && snap.WakeSettles() >= 1 && t < 10,
          "budget: a wake-up through within the budget is waited for (%s, %.2f ms, %llu reopens)",
          Snapshot::StatusName(st), t, (unsigned long long)snap.WakeSettles());
    std::printf("  save_budget: refused in %.2f ms with a 50 ms park timeout; waited %.2f ms for a 0.6 ms wake-up\n",
                refused_ms, t);
}

// A request source that never waits and checksums every frame (the session queues Advance(f) then Checksum(f)):
// the previous frame's checksum is still queued whenever a boundary starts. A session begun mid-match must still get
// its anchor at the first boundary after BeginSession, with no wait and no rejoin (GATEB_ARM_FLAGS.md flag 2: the
// anchor was tried only when the queue was empty on entry, so a source without waits never anchored).
struct NoWaitSource final : Resim::RequestSource {
    Frame next = 0;
    uint64_t checksums = 0;
    Kind Next(const Input8&, std::vector<Netcore::Request>& out) override {
        Netcore::Request a;
        a.kind = Netcore::RequestKind::Advance;
        a.frame = next;
        a.num_players = 2;
        Netcore::Request c;
        c.kind = Netcore::RequestKind::Checksum;
        c.frame = next;
        out.push_back(a);
        out.push_back(c);
        ++next;
        return Kind::Requests;
    }
    void SetChecksum(Frame, uint64_t, std::span<const uint64_t>) override {
        ++checksums;
    }
    void Abort(const std::string&) override {}
    std::string EndText() const override {
        return {};
    }
};

void AnchorWithoutWaits() {
    Game g;
    Snapshot::RegionSet rs;
    rs.Add("world", g.w, sizeof(World));
    CHECK(rs.Finalize() == Snapshot::Status::Ok, "anchor: regions");
    Snapshot::Session snap;
    Snapshot::SessionConfig sc;
    sc.engine.threads = 1;
    sc.engine.max_frames = 16;
    sc.check_fp = false;
    CHECK(snap.Configure(rs, sc) == Snapshot::Status::Ok, "anchor: configure");
    NoWaitSource src;
    Resim::Driver drv(snap, src);
    drv.SetStateHash([&g](std::vector<uint64_t>& out) {
        out = {Netcore::HashBytes(g.w, offsetof(World, presented))};
        return true;
    });
    int waits = 0;
    const auto boundary = [&]() {
        Snapshot::BoundaryFrame bf{};
        bf.ctx.rbx = g.w->frame;
        bf.ctx.rsp = 0x7FF0'0000ull;
        bf.ctx.rip = 0x80'0000'1234ull;
        const Snapshot::FpControl fp = Snapshot::ReadFpControl();
        bf.ctx.mxcsr = fp.mxcsr;
        bf.ctx.fcw = fp.fcw;
        for (int k = 0; k < 4; ++k) {
            const Resim::Driver::Result r = drv.Boundary(&bf, Input8{});
            if (r.kind == Resim::Driver::Kind::Run) {
                g.Step(r.inputs, r.resim);
                return true;
            }
            ++waits;
        }
        return false;
    };
    for (int i = 0; i < 20; ++i)
        CHECK(boundary(), "anchor: lockstep frame %d ran", i);
    CHECK(waits == 0, "anchor: the source never waits (%d)", waits);
    CHECK(src.checksums >= 19, "anchor: a checksum every frame (%llu)", (unsigned long long)src.checksums);
    // re-arm mid-match: the checksum of frame 19 is queued when the next boundary starts
    drv.BeginSession();
    const Frame at = Frame(g.w->frame);
    CHECK(boundary(), "anchor: frame %d ran", int(at));
    const auto& st = drv.Stats();
    CHECK(drv.HasAnchor() && drv.AnchorFrame() == at, "anchor: taken at the first boundary after BeginSession (anchor %d, "
          "want %d, anchors %llu, refused %llu)", int(drv.AnchorFrame()), int(at), (unsigned long long)st.anchors,
          (unsigned long long)st.anchor_refused);
    CHECK(st.anchors == 1 && st.anchor_refused == 0 && waits == 0, "anchor: one anchor, no refusal, no wait");
    for (int i = 0; i < 20; ++i)
        CHECK(boundary(), "anchor: frame after the anchor ran");
    CHECK(drv.Stats().anchors == 1 && !drv.Ended(), "anchor: still one anchor, running");
    std::printf("  anchor_without_waits: anchor at frame %d right after BeginSession, %llu checksums, 0 waits\n",
                int(drv.AnchorFrame()), (unsigned long long)src.checksums);
}

// Saves that keep failing end the match after the limit (2 s of first-run frames), not at the first refusal.
void SavesKeepFailing() {
    Run r;
    r.name = "refuse_saves_forever";
    r.link = Link(130, 36, 0.02);
    r.seed = 22;
    r.frames = 2000;
    r.refuse_from = 400;
    r.refuse_to = 1 << 30;
    r.state_hash = true;
    const Outcome o = Play(r);
    const Side& b = *o.s[1];
    CHECK(b.drv->Ended() && std::strstr(b.drv->EndText().c_str(), "still busy") != nullptr,
          "saves failing: side 1 ended %d '%s'", int(b.drv->Ended()), b.drv->EndText().c_str());
    CHECK(b.reached >= 400 + 120, "saves failing: ended at frame %d, before the 2 s limit", b.reached);
    CHECK(o.s[0]->loop->Ended(), "saves failing: side 0 still running");
    std::printf("  refuse_saves_forever: side 1 ended at frame %d: '%s'\n", b.reached, b.drv->EndText().c_str());
}

// Mitigation C (SAVE_REFUSAL_RUN_D.md), session level: a strict save whose threads did not settle is refused with
// nothing copied and the gate open; the same save not strict goes through (not settled); a strict save that settled
// goes through; a strict save that was not asked to settle is never refused for it.
void UnsettledUnit() {
    Game g;
    Snapshot::RegionSet rs;
    rs.Add("world", g.w, sizeof(World));
    CHECK(rs.Finalize() == Snapshot::Status::Ok, "unsettled unit: regions");
    Snapshot::Session snap;
    Snapshot::SessionConfig sc;
    sc.engine.threads = 1;
    sc.engine.max_frames = 8;
    sc.check_fp = false;
    CHECK(snap.Configure(rs, sc) == Snapshot::Status::Ok, "unsettled unit: configure");
    snap.Workers().EnableGate(true);
    snap.SetWakesInFlight(&Busy);
    const auto save = [&](Frame f, bool settle, bool strict, bool unsettle) {
        snap.SettleNextSave(settle);
        snap.RefuseUnsettledNextSave(strict);
        g_unsettle = unsettle ? 1 : 0;
        const Snapshot::Status st = snap.Save(f);
        g_unsettle = 0;
        return st;
    };
    CHECK(save(1, true, false, false) == Snapshot::Status::Ok && snap.LastSettled(), "unsettled unit: first save");
    Snapshot::Status st = save(2, true, true, true);
    CHECK(st == Snapshot::Status::WorkerNotSettled, "unsettled unit: strict + not settled refused (%s)",
          Snapshot::StatusName(st));
    CHECK(!snap.GetEngine().HasFrame(2) && snap.GetEngine().Newest() == 1 && !snap.Workers().Closed(),
          "unsettled unit: nothing saved, gate open");
    st = save(2, true, false, true);
    CHECK(st == Snapshot::Status::Ok && !snap.LastSettled(), "unsettled unit: not strict kept (%s, settled %d)",
          Snapshot::StatusName(st), int(snap.LastSettled()));
    st = save(3, true, true, false);
    CHECK(st == Snapshot::Status::Ok && snap.LastSettled(), "unsettled unit: strict + settled kept (%s)",
          Snapshot::StatusName(st));
    st = save(4, false, true, true);
    CHECK(st == Snapshot::Status::Ok, "unsettled unit: strict without settling kept (%s)", Snapshot::StatusName(st));
    // The flag is for one save only.
    st = save(5, true, false, true);
    CHECK(st == Snapshot::Status::Ok, "unsettled unit: flag cleared by the save before (%s)", Snapshot::StatusName(st));
    snap.RefuseUnsettledNextSave(true);
    CHECK(snap.Save(5) != Snapshot::Status::Ok && snap.Save(6) == Snapshot::Status::Ok,
          "unsettled unit: a refused save (FrameNotNewer) also clears the flag");
    std::printf("  unsettled_unit: strict not-settled save refused (WorkerNotSettled), others kept\n");
}

// Mitigation C in a match: side 1's saves are never settled from frame 400 to the end. At most 2 in a row are
// skipped, then one is kept: the match finishes, both PCs agree on every frame, the driver never asks for lockstep
// (these refusals alone never push the last good checkpoint past the drain limit) and never reaches the
// save-failure limit.
void UnsettledSaves() {
    Run r;
    r.name = "unsettled_saves";
    r.link = Link(130, 36, 0.02);
    r.seed = 24;
    r.frames = 1500;
    r.unsettle_from = 400;
    r.unsettle_to = 1 << 30;
    r.state_hash = true;
    Match(r);
    const Outcome o = Play(r);
    const Side& b = *o.s[1];
    const auto& st = b.drv->Stats();
    CHECK(o.finished && !b.drv->Ended(), "unsettled: ended: '%s'", b.drv->EndText().c_str());
    CHECK(st.unsettled_refused > 0 && st.skipped_saves >= st.unsettled_refused,
          "unsettled: refused %llu, skipped %llu", (unsigned long long)st.unsettled_refused,
          (unsigned long long)st.skipped_saves);
    CHECK(b.lockstep_asks == 0, "unsettled: the driver asked for lockstep %llu times",
          (unsigned long long)b.lockstep_asks);
    CHECK(st.saves > b.saves_at_unsettle_from + 50, "unsettled: only %llu saves kept after frame 400",
          (unsigned long long)(st.saves - b.saves_at_unsettle_from));
    CHECK(st.replays > 0, "unsettled: no rewind was served from an older checkpoint");
    std::printf("  unsettled_saves: side 1 refused %llu not-settled saves, kept %llu saves after frame 400, "
                "%llu rewinds from an older checkpoint (%llu extra re-runs), lockstep asked %llu\n",
                (unsigned long long)st.unsettled_refused, (unsigned long long)(st.saves - b.saves_at_unsettle_from),
                (unsigned long long)st.replays, (unsigned long long)st.replayed_frames,
                (unsigned long long)b.lockstep_asks);
}

// Mitigation A: loads of some frames find a thread waiting elsewhere (refused before memory is touched). The driver
// loads the newest older checkpoint whose sites match and re-runs up to the frame asked for. The match finishes, both
// PCs agree, and side 1's state after every frame equals the run without the fault.
void SiteFallbackMatch() {
    Run r;
    r.name = "site_fallback";
    r.link = Link(130, 36, 0.02);
    r.seed = 25;
    r.frames = 1500;
    r.state_hash = true;
    const Outcome clean = Play(r);
    r.site_from = 300;
    r.site_to = 1200;
    Match(r);
    const Outcome o = Play(r);
    const Side& b = *o.s[1];
    const auto& st = b.drv->Stats();
    CHECK(o.finished && !b.drv->Ended(), "site fallback: ended: '%s'", b.drv->EndText().c_str());
    CHECK(b.site_refused > 0 && st.site_fallbacks > 0, "site fallback: %llu loads refused, %llu fallbacks",
          (unsigned long long)b.site_refused, (unsigned long long)st.site_fallbacks);
    CHECK(st.site_fallback_tries >= st.site_fallbacks && st.replays >= st.site_fallbacks && st.replayed_frames > 0,
          "site fallback: tries %llu, replays %llu, re-runs %llu", (unsigned long long)st.site_fallback_tries,
          (unsigned long long)st.replays, (unsigned long long)st.replayed_frames);
    const Side& c = *clean.s[1];
    const Frame upto = std::min<Frame>(r.frames - 2 * kWindow, Frame(std::min(c.cs.size(), b.cs.size())));
    Frame differ = -1;
    for (Frame f = 0; f < upto && differ < 0; ++f) {
        if (c.cs[size_t(f)] != b.cs[size_t(f)] || !(c.fin[size_t(f)] == b.fin[size_t(f)]))
            differ = f;
    }
    CHECK(clean.finished && upto >= r.frames - 2 * kWindow && differ < 0,
          "site fallback: state differs from the run without the fault at frame %d (compared %d)", differ, upto);
    std::printf("  site_fallback: side 1 %llu loads refused for the thread sites, %llu served from an older "
                "checkpoint (%llu tried, %llu extra re-runs), state equal to the clean run for %d frames\n",
                (unsigned long long)b.site_refused, (unsigned long long)st.site_fallbacks,
                (unsigned long long)st.site_fallback_tries, (unsigned long long)st.replayed_frames, upto);
}

void ForcedDesync() {
    Run cfg;
    cfg.name = "desync_60ms";
    cfg.link = Link(60, 10, 0.01);
    cfg.seed = 9;
    cfg.frames = 1500;
    cfg.corrupt_at = 500;
    const Outcome o = Play(cfg);
    for (int i = 0; i < 2; ++i) {
        const auto& e = o.s[i]->loop->End();
        CHECK(e.kind == Net::EndKind::Desync && e.frame == 500, "desync: side %d ended %s at %d (%s)", i,
              Net::EndKindName(e.kind), e.frame, e.message.c_str());
    }
    std::printf("  desync_60ms: side 0 '%s'\n", o.s[0]->loop->End().message.c_str());
}

void Units() {
    uint64_t in[10];
    for (int i = 0; i < 10; ++i)
        in[i] = 0x1000u + uint64_t(i);
    std::array<uint64_t, Netcore::kMaxRegions> out{};
    CHECK(Resim::Driver::FoldRegions(in, 10, out) == Netcore::kMaxRegions, "fold count");
    CHECK(out[0] == in[0] && out[6] == in[6] &&
              out[7] == Netcore::HashCombine(Netcore::HashCombine(in[7], in[8]), in[9]),
          "fold values");
    CHECK(Resim::Driver::FoldRegions(in, 3, out) == 3 && out[2] == in[2] && out[3] == 0, "fold short");
    for (const auto st : {Snapshot::Status::StackMismatch, Snapshot::Status::WorkerRaced,
                          Snapshot::Status::WorkerNotParked, Snapshot::Status::FrameNotSaved,
                          Snapshot::Status::WorkerNotSettled, Snapshot::Status::WorkerSiteMismatch}) {
        const std::string t = Resim::Driver::RefusalText(st);
        CHECK(t.rfind("Netplay stopped: ", 0) == 0 && t.find(std::string("roll") + "back") == std::string::npos,
              "text '%s'", t.c_str());
    }
    CHECK(!Resim::InResim(), "InResim() set at start");
}

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    Units();
    {
        Run r;
        r.name = "link_0ms";
        r.seed = 1;
        Match(r);
    }
    {
        Run r;
        r.name = "link_60ms_10j_1loss";
        r.link = Link(60, 10, 0.01);
        r.seed = 2;
        Match(r);
    }
    {
        Run r;
        r.name = "link_130ms_36j_2loss";
        r.link = Link(130, 36, 0.02);
        r.seed = 3;
        Match(r);
    }
    {
        Run r;
        r.name = "link_130ms_adaptive";
        r.link = Link(130, 36, 0.02);
        r.seed = 4;
        r.adaptive = true;
        Match(r);
    }
    if (Check::g_long) {
        for (uint64_t seed = 10; seed < 14; ++seed) {
            Run r;
            r.name = "long_100ms_3loss";
            r.link = Link(100, 30, 0.03);
            r.seed = seed;
            r.frames = 6000;
            Match(r);
        }
    }
    {
        Run r;
        r.link = Link(130, 36, 0.02);
        r.seed = 5;
        r.frames = 2000;
        r.stack_flip_from = 300;
        Refusal("refuse_stack", r, "different place");
    }
    {
        Run r;
        r.link = Link(60, 10, 0.01);
        r.seed = 6;
        r.frames = 2000;
        r.worker_busy_at = 400;
        Refusal("refuse_worker", r, "still busy");
    }
    ForcedDesync();
    SkippedSaves("skip_saves_40", 400, 440, false);
    SkippedSaves("skip_saves_40_drain", 600, 640, true);
    SavesKeepFailing();
    RejoinRefusedFirstSave();
    AnchorWithoutWaits();
    SaveBudget();
    UnsettledUnit();
    UnsettledSaves();
    SiteFallbackMatch();
    {
        // No older checkpoint matches either (every load from frame 400 on refused): the match still ends, with the
        // plain reason, after a bounded number of tries.
        Run r;
        r.link = Link(130, 36, 0.02);
        r.seed = 26;
        r.frames = 2000;
        r.site_from = 400;
        r.site_to = 1 << 30;
        r.site_all = true;
        Refusal("refuse_site_everywhere", r, "somewhere else");
    }
    return Check::Finish("resim_test");
}
