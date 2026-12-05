// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// load_sync_test.cpp -- the netplay load barrier (load_sync.h). Two simulated game copies, each with real threads: a
// file thread ("CRI FS File Access 0"), two job workers ("sp_job_cpu_thread_normal") and a timer-paced server
// ("CRI Server Manager") that hands queued requests to the file thread and marks decoded assets complete, all with
// random real-time latencies (a different seed per copy). The main thread runs frames, observes which assets are
// complete, registers them into a roster in its own order, and requests more assets from what it saw (as the game
// does). Without the barrier the two copies see loads finish on different frames and their per-frame observations
// differ; with it they match frame for frame, and so do the per-frame read fingerprints. Also: scripted-probe tests of
// the barrier's phases, deadlock / spin / blocked-ticker bounds, the tracker, the 'J','L' packets, the exchange and the
// environment switches.

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <map>
#include <mutex>
#include <random>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "jstars/net/load_hooks.h"
#include "jstars/net/load_sync.h"
#include "jstars/netcore/tests/check.h"

using namespace JStars::Net::LoadSync;
using SteadyClock = std::chrono::steady_clock;

namespace {

int64_t NowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(SteadyClock::now().time_since_epoch()).count();
}

void SpinUs(int64_t us) {
    const auto end = SteadyClock::now() + std::chrono::microseconds(us);
    while (SteadyClock::now() < end)
        std::this_thread::yield();
}

// ------------------------------------------------------------------------------------------------- simulated copy

struct AssetDef {
    uint32_t size;
    int follow; // asset the server requests when this one completes (-1: none)
};

const AssetDef kAssets[] = {
    {65536, -1}, {214680, 8}, {2048, -1}, {48736, -1}, {30032, -1}, {131072, -1}, {9024, -1}, {19984, -1}, {33616, -1},
};
constexpr int kAssetCount = int(sizeof(kAssets) / sizeof(kAssets[0]));

enum Stage : int { None = 0, Queued = 1, Reading = 2, Read = 3, Decoded = 4, Complete = 5 };

struct CopyResult {
    std::vector<uint64_t> trace;  // per frame: what the main thread observed
    std::vector<int> roster;      // registration order
    std::vector<Fingerprint> fps; // per frame (barrier on)
    std::vector<int> complete_frame;
    int64_t hold_us = 0;
    uint64_t timeouts = 0;
    uint64_t passes = 0;
    uint64_t light = 0;
    uint64_t early = 0;
};

class Copy {
public:
    // `fast`: the fast gate (light boundaries, early passes); `two_reads`: two boundaries per frame (player 1's read,
    // then player 2's right after it, as the game reads both pads before it runs a frame).
    Copy(uint64_t seed, bool barrier, int frames, bool fast = false, bool two_reads = false)
        : seed_(seed), barrier_on_(barrier), frames_(frames), fast_(fast), two_reads_(two_reads) {
        stage_.assign(kAssetCount, None);
    }

    CopyResult Run() {
        std::vector<std::thread> threads;
        threads.emplace_back([this] { FileThread(); });
        threads.emplace_back([this] { JobThread(1); });
        threads.emplace_back([this] { JobThread(2); });
        threads.emplace_back([this] { ServerThread(); });
        // Let every thread register and park before the first boundary.
        while (tr_.Read().workers + tr_.Read().tickers < 4)
            std::this_thread::yield();
        SpinUs(2000);

        BarrierConfig bc;
        bc.settle_us = 2000; // generous: the test machine may be busy (sanitizer build, other copies)
        bc.max_wait_us = 2'000'000;
        bc.fast = fast_;
        bc.light_gap_us = 1'000'000; // the test machine may be busy: lightness here is about the reads only
        Barrier b(bc, tr_);
        CopyResult res;
        res.complete_frame.assign(kAssetCount, -1);
        std::vector<bool> registered(kAssetCount, false);
        bool asked_dependent = false;
        for (int f = 0; f < frames_; ++f) {
            if (barrier_on_) {
                for (int r = 0; r < (two_reads_ ? 2 : 1); ++r) {
                    const int32_t bf = two_reads_ ? 2 * f + r : f;
                    const int64_t t0 = NowUs();
                    while (b.Step(bf, NowUs(), r == 1) == Verdict::Hold)
                        SpinUs(50);
                    res.hold_us += NowUs() - t0;
                    res.fps.push_back(b.Last().fp);
                }
            }
            {
                std::lock_guard lk(m_);
                // The frame: observe, register in the main thread's own order, decide what to load next.
                uint64_t h = Mix64(uint64_t(f));
                for (int i = 0; i < kAssetCount; ++i) {
                    if (stage_[size_t(i)] == Complete && !registered[size_t(i)]) {
                        registered[size_t(i)] = true;
                        res.roster.push_back(i);
                        res.complete_frame[size_t(i)] = f;
                    }
                    h = Mix64(h ^ uint64_t(stage_[size_t(i)] == Complete ? 1 + i : 0));
                }
                for (int r : res.roster)
                    h = Mix64(h ^ uint64_t(100 + r));
                res.trace.push_back(h);
                if (f == 2) {
                    for (int i = 0; i <= 4; ++i) { // through the server's request list (CRI loader)
                        stage_[size_t(i)] = Queued;
                        server_q_.push_back(i);
                    }
                }
                if (f == 3) {
                    for (int i = 5; i <= 6; ++i) { // straight to the file thread (sp_file_server style)
                        stage_[size_t(i)] = Queued;
                        io_q_.push_back(i);
                    }
                }
                bool first_five = true;
                for (int i = 0; i <= 4; ++i)
                    first_five = first_five && registered[size_t(i)];
                if (first_five && !asked_dependent) { // a load that depends on what the frame saw
                    asked_dependent = true;
                    stage_[7] = Queued;
                    server_q_.push_back(7);
                }
            }
            cv_.notify_all();
            SpinUs(1500); // the rest of the frame (real time; the copies differ in everything else)
        }
        {
            std::lock_guard lk(m_);
            stop_ = true;
        }
        cv_.notify_all();
        stop_flag_.store(true);
        for (auto& t : threads)
            t.join();
        res.timeouts = b.Stats().timeouts;
        res.passes = b.Stats().passes;
        res.light = b.Stats().light;
        res.early = b.Stats().early_passes;
        return res;
    }

private:
    int64_t Latency(std::mt19937_64& rng, int64_t lo, int64_t hi) {
        return lo + int64_t(rng() % uint64_t(hi - lo + 1));
    }

    void FileThread() {
        const int slot = tr_.Register(Role::IoWorker, "CRI FS File Access 0");
        std::mt19937_64 rng(seed_ * 31 + 1);
        for (;;) {
            int i;
            {
                std::unique_lock lk(m_);
                tr_.WaitBegin(slot, false);
                cv_.wait(lk, [&] { return stop_ || !io_q_.empty(); });
                tr_.WaitEnd(slot, false);
                if (stop_)
                    break;
                i = io_q_.front();
                io_q_.pop_front();
                stage_[size_t(i)] = Reading;
            }
            tr_.ReadBegin();
            SpinUs(Latency(rng, 200, 3000));
            tr_.ReadEnd(kAssets[i].size);
            {
                std::lock_guard lk(m_);
                stage_[size_t(i)] = Read;
                job_q_.push_back(i);
            }
            cv_.notify_all();
        }
        tr_.Unregister(slot);
    }

    void JobThread(int k) {
        const int slot = tr_.Register(Role::Worker, "sp_job_cpu_thread_normal");
        std::mt19937_64 rng(seed_ * 31 + 10 + uint64_t(k));
        for (;;) {
            int i;
            {
                std::unique_lock lk(m_);
                tr_.WaitBegin(slot, false);
                cv_.wait(lk, [&] { return stop_ || !job_q_.empty(); });
                tr_.WaitEnd(slot, false);
                if (stop_)
                    break;
                i = job_q_.front();
                job_q_.pop_front();
            }
            SpinUs(Latency(rng, 100, 1500));
            std::lock_guard lk(m_);
            stage_[size_t(i)] = Decoded; // decoded, not yet published: the server marks it complete
        }
        tr_.Unregister(slot);
    }

    void ServerThread() {
        const int slot = tr_.Register(Role::Ticker, "CRI Server Manager");
        std::mt19937_64 rng(seed_ * 31 + 20);
        while (!stop_flag_.load()) {
            const uint64_t token = tr_.TickerSleepBegin(slot);
            tr_.WaitBegin(slot, true);
            const auto end = SteadyClock::now() + std::chrono::microseconds(Latency(rng, 3000, 5000));
            while (SteadyClock::now() < end && !tr_.TickerKicked(token) && !stop_flag_.load())
                std::this_thread::yield();
            tr_.WaitEnd(slot, true);
            bool woke = false;
            {
                std::lock_guard lk(m_);
                while (!server_q_.empty()) {
                    io_q_.push_back(server_q_.front());
                    server_q_.pop_front();
                    woke = true;
                }
                for (int i = 0; i < kAssetCount; ++i) {
                    if (stage_[size_t(i)] != Decoded)
                        continue;
                    stage_[size_t(i)] = Complete;
                    const int fo = kAssets[i].follow;
                    if (fo >= 0 && stage_[size_t(fo)] == None) {
                        stage_[size_t(fo)] = Queued;
                        io_q_.push_back(fo);
                        woke = true;
                    }
                }
            }
            if (woke)
                cv_.notify_all();
            SpinUs(100); // the rest of the pass
        }
        tr_.Unregister(slot);
    }

    uint64_t seed_;
    bool barrier_on_;
    int frames_;
    bool fast_ = false;
    bool two_reads_ = false;
    Tracker tr_;
    std::mutex m_;
    std::condition_variable cv_;
    std::deque<int> server_q_, io_q_, job_q_;
    std::vector<int> stage_;
    bool stop_ = false;
    std::atomic<bool> stop_flag_{false};
};

// ------------------------------------------------------------------------------------------------- scripted probe

class FakeProbe final : public Probe {
public:
    Sample s;
    int kicks = 0;
    Sample Read() override { return s; }
    uint64_t Kick() override {
        ++kicks;
        return ++s.gen;
    }
    uint64_t OrderHash(uint64_t from, uint64_t to) override { return Mix64(from * 1000003 + to); }
    std::string SlotName(int slot) override { return "slot" + std::to_string(slot); }
};

// Runs Step until Proceed or `limit` steps of `dt` us; returns the steps taken (-1: never opened).
int StepUntilOpen(Barrier& b, int32_t frame, int64_t& now, int64_t dt, int limit) {
    for (int k = 0; k < limit; ++k) {
        if (b.Step(frame, now) == Verdict::Proceed)
            return k;
        now += dt;
    }
    return -1;
}

// In-memory transport: what one side sends lands in the other's inbox.
class Wire final : public JStars::Netcore::Transport {
public:
    std::deque<std::vector<uint8_t>> out;
    void Send(int, std::span<const uint8_t> data) override { out.emplace_back(data.begin(), data.end()); }
    int Receive(int&, uint8_t*, size_t) override { return -1; }
};

void Deliver(Wire& from, Exchange& to) {
    while (!from.out.empty()) {
        to.OnPacket(from.out.front().data(), from.out.front().size(), 0);
        from.out.pop_front();
    }
}

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);

    { // name rules
        const auto rules = ParseRules(kDefaultWorkers, kDefaultTickers);
        CHECK(Classify(rules, "CRI FS File Access 0") == Role::IoWorker, "file thread is an I/O worker");
        CHECK(Classify(rules, "CRI FS Data Decompression 0") == Role::IoWorker, "decompression is an I/O worker");
        CHECK(Classify(rules, "sp_job_cpu_thread_high") == Role::Worker, "job thread is a worker");
        CHECK(Classify(rules, "sp_file_server_load_thread") == Role::Worker, "file server is a worker");
        CHECK(Classify(rules, "CRI Server Manager") == Role::Ticker, "server is the ticker");
        CHECK(Classify(rules, "CRI Audio Output") == Role::None, "audio output not tracked");
        CHECK(Classify(rules, "Thread100028") == Role::None, "unnamed audio-paced thread not tracked");
        CHECK(Classify(rules, "sp_game_server_video_thread") == Role::None, "video thread not tracked");
        CHECK(Classify(rules, "Game:Main") == Role::None, "main thread not tracked");
        const auto custom = ParseRules(" a+ ; abc ;; x +", "tick");
        CHECK(custom.size() == 4, "custom rules parsed (%zu)", custom.size());
        CHECK(Classify(custom, "abcd") == Role::Worker && Classify(custom, "a1") == Role::IoWorker,
              "longest prefix wins");
        CHECK(Classify(custom, "x9") == Role::IoWorker && Classify(custom, "ticker") == Role::Ticker, "trimmed '+'");
    }

    { // tracker basics
        Tracker t;
        const int w = t.Register(Role::Worker, "w");
        const int k = t.Register(Role::Ticker, "k");
        Sample s = t.Read();
        CHECK(s.workers == 1 && s.busy == 1 && s.tickers == 1, "registered threads start busy");
        t.WaitBegin(w, false);
        t.WaitBegin(w, false); // nested (cond wait re-locking its mutex)
        t.WaitEnd(w, false);
        s = t.Read();
        CHECK(s.busy == 0 && s.wakes == 0, "still parked inside a nested wait");
        t.WaitEnd(w, false);
        s = t.Read();
        CHECK(s.busy == 1 && s.wakes == 1, "one wake after the outer wait");
        t.WaitBegin(w, true);
        t.WaitEnd(w, true);
        CHECK(t.Read().wakes == 1, "a timed sleep is not activity");
        const uint64_t tok = t.TickerSleepBegin(k);
        CHECK(tok != 0 && t.TickerSleepBegin(w) == 0, "only tickers get a sleep token");
        t.WaitBegin(k, true);
        CHECK(t.Read().ticker[0].asleep && !t.TickerKicked(tok), "ticker asleep, not kicked");
        const uint64_t g = t.Kick();
        CHECK(t.TickerKicked(tok), "kick seen");
        t.WaitEnd(k, true);
        t.WaitBegin(k, false);
        CHECK(t.Read().ticker[0].blocked, "ticker mid-pass in a wait = blocked");
        t.WaitEnd(k, false);
        CHECK(t.Read().ticker[0].passed_gen < g, "pass not finished yet");
        t.WaitBegin(k, true);
        CHECK(t.Read().ticker[0].passed_gen == g, "pass that started after the kick finished");
        t.ReadBegin();
        CHECK(t.Read().reads_in_flight == 1, "read in flight");
        t.ReadEnd(100);
        t.ReadBegin();
        t.ReadEnd(200);
        s = t.Read();
        CHECK(s.reads_in_flight == 0 && s.reads_done == 2 && s.bytes_done == 300, "read counters");
        const uint64_t h12 = t.OrderHash(0, 2);
        Tracker t2;
        t2.ReadBegin();
        t2.ReadEnd(200);
        t2.ReadBegin();
        t2.ReadEnd(100);
        CHECK(t2.OrderHash(0, 2) != h12 && t2.Read().read_mix == s.read_mix, "order hash sees order, mix does not");
        t.Unregister(w);
        CHECK(t.Read().workers == 0, "unregistered");
        CHECK(t.Register(Role::Worker, "again") == w, "slot reused");
        CHECK(t.Describe().find("again") != std::string::npos, "describe names threads");
    }

    { // scripted barrier: quiet frame, no tickers -> settle only
        FakeProbe p;
        p.s.workers = 2;
        BarrierConfig c;
        c.settle_us = 1000;
        Barrier b(c, p);
        int64_t now = 1'000'000;
        const int steps = StepUntilOpen(b, 0, now, 100, 1000);
        CHECK(steps >= 10 && steps <= 12, "quiet frame waits one settle (%d steps of 100 us)", steps);
        CHECK(!b.Last().gated && b.Last().passes == 0, "not gated, no pass without tickers");
    }
    { // scripted barrier: activity, then a ticker pass that starts more reads -> second pass
        FakeProbe p;
        p.s.workers = 1;
        p.s.tickers = 1;
        p.s.ticker[0].asleep = true;
        BarrierConfig c;
        c.settle_us = 1000;
        Barrier b(c, p);
        int64_t now = 0;
        p.s.busy = 1;
        p.s.reads_started = 3;
        p.s.reads_in_flight = 1;
        CHECK(b.Step(0, now) == Verdict::Hold, "busy: hold");
        now += 5000;
        CHECK(b.Step(0, now) == Verdict::Hold, "still busy");
        p.s.busy = 0;
        p.s.reads_in_flight = 0;
        p.s.reads_done = 3;
        p.s.bytes_done = 3000;
        for (int k = 0; k < 12; ++k, now += 100)
            b.Step(0, now);
        CHECK(p.kicks == 1, "kicked once after settle (%d)", p.kicks);
        // The ticker wakes, runs a pass that queues one more read, goes back to sleep.
        p.s.ticker[0].asleep = false;
        b.Step(0, now += 100);
        p.s.ticker[0].passed_gen = p.s.gen;
        p.s.ticker[0].asleep = true;
        p.s.reads_started = 4;
        p.s.reads_done = 4;
        p.s.bytes_done = 4000;
        int opened = StepUntilOpen(b, 0, now, 100, 40); // 4 ms: the second pass is still outstanding
        CHECK(opened == -1 && p.kicks >= 2, "a second pass for the read the first one started (kicks %d)", p.kicks);
        p.s.ticker[0].passed_gen = p.s.gen; // the ticker runs that pass
        opened = StepUntilOpen(b, 0, now, 100, 200);
        CHECK(opened >= 0 && b.Last().passes == 2, "opens after the second pass (passes %u)", b.Last().passes);
        CHECK(b.Last().fp.reads == 4 && b.Last().fp.bytes == 4000 && b.Last().gated, "fingerprint of the window");
        CHECK(!b.Last().timed_out, "no timeout");
    }
    { // scripted barrier: ticker blocked mid-pass (waiting on the held main thread) -> pass given up, no timeout
        FakeProbe p;
        p.s.tickers = 1;
        p.s.ticker[0].asleep = false;
        p.s.ticker[0].blocked = true;
        BarrierConfig c;
        c.settle_us = 1000;
        c.max_wait_us = 1'000'000;
        Barrier b(c, p);
        int64_t now = 0;
        const int steps = StepUntilOpen(b, 0, now, 100, 10000);
        CHECK(steps > 0 && steps < 100, "opens after about two settles (%d steps)", steps);
        CHECK(b.Last().ticker_blocked && !b.Last().timed_out, "marked ticker-blocked");
    }
    { // scripted barrier, fast gate: early pass on a quiet frame (no first settle), light boundary right after it
        FakeProbe p;
        p.s.workers = 2;
        p.s.tickers = 1;
        p.s.ticker[0].asleep = true;
        BarrierConfig c;
        c.settle_us = 1000;
        Barrier b(c, p);
        CHECK(c.fast, "fast gate on by default");
        int64_t now = 1'000'000;
        p.s.wakes = 3; // job workers ran during the frame, parked again: no file I/O
        CHECK(b.Step(0, now) == Verdict::Hold && p.kicks == 1, "quiet, no I/O: the pass is kicked at the boundary");
        now += 100;
        b.Step(0, now);
        p.s.ticker[0].passed_gen = p.s.gen; // the ticker ran its pass, nothing moved
        const int64_t t0 = now;
        const int steps = StepUntilOpen(b, 0, now, 100, 1000);
        CHECK(steps >= 10 && steps <= 12 && p.kicks == 1, "one settle after the pass (%d steps, %d kicks)", steps,
              p.kicks);
        CHECK(b.Last().passes == 1 && b.Last().gated && now - t0 <= 1200, "one pass, gated (job activity)");
        CHECK(b.Stats().early_passes == 1, "counted as early");
        // Player 2's read right after: nothing moved -> goes at once, no kick.
        now += 50;
        CHECK(b.Step(1, now, true) == Verdict::Proceed && p.kicks == 1, "light boundary goes at once");
        CHECK(b.Stats().light == 1 && b.Last().frame == 1 && b.Last().waited_us == 0 && b.Last().fp.reads == 0,
              "light release recorded");
        // Not light: a worker woke since the release -> the gate runs.
        p.s.wakes += 1;
        now += 50;
        CHECK(b.Step(2, now, true) == Verdict::Hold, "light flag, but a worker moved: the gate runs");
        StepUntilOpen(b, 2, now, 100, 1000);
        // Light flag but long after the release -> the gate runs.
        now += 10'000;
        CHECK(b.Step(3, now, true) == Verdict::Hold, "light flag, but long after the release: the gate runs");
        StepUntilOpen(b, 3, now, 100, 1000);
        // Light flag on a frame that does not follow the previous one -> the gate runs.
        now += 50;
        CHECK(b.Step(5, now, true) == Verdict::Hold, "light flag, but not the next frame: the gate runs");
        StepUntilOpen(b, 5, now, 100, 1000);
        // A read in flight -> the gate runs.
        p.s.reads_in_flight = 1;
        p.s.reads_started += 1;
        now += 50;
        CHECK(b.Step(6, now, true) == Verdict::Hold, "light flag, but a read in flight: the gate runs");
        p.s.reads_in_flight = 0;
        p.s.reads_done += 1;
        StepUntilOpen(b, 6, now, 100, 1000);
        CHECK(b.Stats().light == 1, "only the one light boundary");
    }
    { // scripted barrier, fast gate: a worker moves after the early kick -> a normal pass after it, then settle
        FakeProbe p;
        p.s.workers = 1;
        p.s.tickers = 1;
        p.s.ticker[0].asleep = true;
        BarrierConfig c;
        c.settle_us = 1000;
        Barrier b(c, p);
        int64_t now = 0;
        CHECK(b.Step(0, now) == Verdict::Hold && p.kicks == 1, "early kick");
        p.s.wakes = 1; // a worker signalled before the boundary wakes now (it may queue a request)
        p.s.ticker[0].passed_gen = p.s.gen;
        int opened = StepUntilOpen(b, 0, now += 100, 100, 15); // 1.5 ms
        CHECK(opened == -1, "held: the worker moved after the kick");
        opened = StepUntilOpen(b, 0, now, 100, 30);
        CHECK(opened == -1 && b.Stats().passes == 2, "a normal pass after it (passes %llu)",
              (unsigned long long)b.Stats().passes);
        p.s.ticker[0].passed_gen = p.s.gen;
        opened = StepUntilOpen(b, 0, now, 100, 1000);
        CHECK(opened >= 0 && b.Last().passes == 2 && !b.Last().timed_out, "opens after the second pass (%u)",
              b.Last().passes);
    }
    { // scripted barrier, old gate (JSTARS_NETPLAY_LOAD_FAST=0): settle first, no light boundaries
        FakeProbe p;
        p.s.tickers = 1;
        p.s.ticker[0].asleep = true;
        BarrierConfig c;
        c.settle_us = 1000;
        c.fast = false;
        Barrier b(c, p);
        int64_t now = 0;
        CHECK(b.Step(0, now) == Verdict::Hold && p.kicks == 0, "old gate: no kick at the boundary");
        for (int k = 0; k < 12; ++k)
            b.Step(0, now += 100);
        CHECK(p.kicks == 1, "old gate: kick after the settle");
        p.s.ticker[0].passed_gen = p.s.gen;
        StepUntilOpen(b, 0, now, 100, 1000);
        CHECK(b.Step(1, now + 50, true) == Verdict::Hold, "old gate: no light boundary");
        CHECK(b.Stats().light == 0 && b.Stats().early_passes == 0, "old gate: no fast-gate counts");
    }
    { // scripted barrier: a worker that never parks -> timeout, then the degraded cap
        FakeProbe p;
        p.s.workers = 1;
        p.s.busy = 1;
        p.s.busy_slot = 7;
        BarrierConfig c;
        c.settle_us = 1000;
        c.max_wait_us = 50'000;
        c.degraded_wait_us = 5'000;
        c.degrade_after = 3;
        c.recover_after = 2;
        Barrier b(c, p);
        int64_t now = 0;
        for (int f = 0; f < 3; ++f) {
            const int64_t t0 = now;
            StepUntilOpen(b, f, now, 1000, 1000);
            CHECK(b.Last().timed_out && now - t0 >= 50'000 && now - t0 <= 52'000, "frame %d timed out at the cap", f);
        }
        CHECK(b.Degraded() && b.Last().busy_slot == 7, "degraded after 3 timeouts, offender named");
        const int64_t t0 = now;
        StepUntilOpen(b, 3, now, 1000, 1000);
        CHECK(b.Last().timed_out && now - t0 <= 6'000, "degraded cap applies (%lld us)", (long long)(now - t0));
        p.s.busy = 0;
        StepUntilOpen(b, 4, now, 100, 1000);
        StepUntilOpen(b, 5, now, 100, 1000);
        CHECK(!b.Degraded(), "recovers after clean frames");
        CHECK(b.Stats().timeouts == 4 && b.Stats().degraded_entries == 1, "stats");
    }
    { // scripted barrier: Reopen counts late reads into the same frame
        FakeProbe p;
        BarrierConfig c;
        c.settle_us = 500;
        Barrier b(c, p);
        int64_t now = 0;
        p.s.reads_started = p.s.reads_done = 2;
        p.s.bytes_done = 20;
        StepUntilOpen(b, 0, now, 100, 1000);
        CHECK(b.Last().fp.reads == 2, "frame 0: two reads");
        p.s.reads_started = p.s.reads_done = 5;
        p.s.bytes_done = 50;
        b.Reopen();
        StepUntilOpen(b, 0, now, 100, 1000);
        CHECK(b.Last().frame == 0 && b.Last().fp.reads == 5 && b.Last().fp.bytes == 50, "reopened frame 0: five");
        StepUntilOpen(b, 1, now, 100, 1000);
        CHECK(b.Last().fp.reads == 0, "frame 1 starts after the reopened release");
    }

    { // real threads: a worker blocked on the held main thread does not deadlock the barrier
        Tracker t;
        std::mutex m;
        std::condition_variable cv;
        bool go = false, done = false;
        std::thread w([&] {
            const int slot = t.Register(Role::Worker, "sp_job_cpu_thread_normal");
            std::unique_lock lk(m);
            t.WaitBegin(slot, false);
            cv.wait(lk, [&] { return go; }); // only the main thread's next frame sets this
            t.WaitEnd(slot, false);
            done = true;
            t.WaitBegin(slot, false);
            cv.wait(lk, [&] { return !go; });
            t.WaitEnd(slot, false);
            t.Unregister(slot);
        });
        while (t.Read().workers == 0 || t.Read().busy != 0)
            std::this_thread::yield();
        BarrierConfig c;
        c.settle_us = 1000;
        c.max_wait_us = 2'000'000;
        Barrier b(c, t);
        const int64_t t0 = NowUs();
        while (b.Step(0, NowUs()) == Verdict::Hold)
            SpinUs(50);
        const int64_t waited = NowUs() - t0;
        CHECK(!b.Last().timed_out && waited < 200'000, "released while the worker waits for main (%lld us)",
              (long long)waited);
        {
            std::lock_guard lk(m);
            go = true;
        }
        cv.notify_all();
        while (true) {
            std::lock_guard lk(m);
            if (done)
                break;
        }
        {
            std::lock_guard lk(m);
            go = false;
        }
        cv.notify_all();
        w.join();
        RESULT("load_sync_deadlock_release_us", "%lld", (long long)waited);
    }

    // ---- the two-copy simulation
    const int pairs = Check::g_long ? 8 : 4;
    const int frames = 40;
    int same_with = 0, diverged_without = 0, fp_same = 0;
    int64_t hold_total = 0;
    int64_t hold_frames = 0;
    uint64_t timeouts = 0, passes = 0;
    for (int p = 0; p < pairs; ++p) {
        const uint64_t sa = 1000 + uint64_t(p) * 2, sb = 1001 + uint64_t(p) * 2;
        const CopyResult wa = Copy(sa, true, frames).Run();
        const CopyResult wb = Copy(sb, true, frames).Run();
        const CopyResult na = Copy(sa, false, frames).Run();
        const CopyResult nb = Copy(sb, false, frames).Run();
        const bool same = wa.trace == wb.trace && wa.roster == wb.roster;
        same_with += same ? 1 : 0;
        fp_same += wa.fps == wb.fps ? 1 : 0;
        diverged_without += (na.trace != nb.trace) ? 1 : 0;
        hold_total += wa.hold_us + wb.hold_us;
        hold_frames += 2 * frames;
        timeouts += wa.timeouts + wb.timeouts;
        passes += wa.passes + wb.passes;
        CHECK(same, "pair %d: with the barrier both copies observe the same thing every frame", p);
        CHECK(wa.fps == wb.fps, "pair %d: per-frame read fingerprints agree", p);
        CHECK(wa.roster.size() == size_t(kAssetCount), "pair %d: every asset loaded (%zu)", p, wa.roster.size());
        CHECK(wa.timeouts == 0 && wb.timeouts == 0, "pair %d: no barrier timeout", p);
        if (p == 0) {
            std::string line = "  with barrier, asset complete frames:";
            for (int i = 0; i < kAssetCount; ++i)
                line += " " + std::to_string(wa.complete_frame[size_t(i)]);
            std::printf("%s\n", line.c_str());
            line = "  without, copy A:";
            for (int i = 0; i < kAssetCount; ++i)
                line += " " + std::to_string(na.complete_frame[size_t(i)]);
            line += " | copy B:";
            for (int i = 0; i < kAssetCount; ++i)
                line += " " + std::to_string(nb.complete_frame[size_t(i)]);
            std::printf("%s\n", line.c_str());
        }
        // Exchange: the two copies' reports over the wire.
        Wire wa_wire, wb_wire;
        ExchangeConfig xc;
        xc.nonce = 0x1234;
        Exchange xa(xc, wa_wire, nullptr), xb(xc, wb_wire, nullptr);
        for (int f = 0; f < frames; ++f) {
            xa.Report({f, wa.fps[size_t(f)], 0}, 0);
            xb.Report({f, wb.fps[size_t(f)], 0}, 0);
            Deliver(wa_wire, xb);
            Deliver(wb_wire, xa);
        }
        CHECK(xa.Stats().compared >= uint64_t(frames - kCompareLag - 1) && xa.Stats().mismatched == 0 &&
                  xb.Stats().mismatched == 0,
              "pair %d: exchange compared %llu frames, %llu different", p, (unsigned long long)xa.Stats().compared,
              (unsigned long long)xa.Stats().mismatched);
    }
    CHECK(diverged_without >= 1, "without the barrier the copies diverge (%d of %d pairs)", diverged_without, pairs);
    RESULT("load_sync_pairs_same_with_barrier", "%d/%d", same_with, pairs);
    RESULT("load_sync_pairs_fp_same_with_barrier", "%d/%d", fp_same, pairs);
    RESULT("load_sync_pairs_diverged_without", "%d/%d", diverged_without, pairs);
    RESULT("load_sync_avg_hold_us_per_frame", "%lld", (long long)(hold_frames ? hold_total / hold_frames : 0));
    RESULT("load_sync_ticker_passes", "%llu", (unsigned long long)passes);
    RESULT("load_sync_timeouts", "%llu", (unsigned long long)timeouts);

    // ---- the same two-copy simulation with the fast gate (default in the game): one and two boundaries per frame.
    //      Both copies must still observe the same thing every frame and agree on every read fingerprint.
    for (const bool two : {false, true}) {
        int same_fast = 0;
        int64_t hold_fast = 0, hold_old = 0;
        uint64_t light = 0, early = 0;
        for (int p = 0; p < pairs; ++p) {
            const uint64_t sa = 3000 + uint64_t(p) * 2, sb = 3001 + uint64_t(p) * 2;
            const CopyResult fa = Copy(sa, true, frames, true, two).Run();
            const CopyResult fb = Copy(sb, true, frames, true, two).Run();
            const CopyResult oa = Copy(sa, true, frames, false, two).Run();
            const bool same = fa.trace == fb.trace && fa.roster == fb.roster && fa.fps == fb.fps;
            same_fast += same ? 1 : 0;
            CHECK(same, "fast gate%s, pair %d: both copies observe the same thing and agree on the fingerprints",
                  two ? " (two reads per frame)" : "", p);
            CHECK(fa.trace == oa.trace && fa.roster == oa.roster,
                  "fast gate%s, pair %d: same observations as the old gate", two ? " (two reads per frame)" : "", p);
            CHECK(fa.roster.size() == size_t(kAssetCount) && fa.timeouts == 0 && fb.timeouts == 0,
                  "fast gate%s, pair %d: every asset loaded, no timeout", two ? " (two reads per frame)" : "", p);
            hold_fast += fa.hold_us + fb.hold_us;
            hold_old += 2 * oa.hold_us;
            light += fa.light + fb.light;
            early += fa.early + fb.early;
        }
        if (two) {
            CHECK(light > 0, "two reads per frame: light boundaries let go (%llu)", (unsigned long long)light);
        }
        CHECK(early > 0, "early passes taken (%llu)", (unsigned long long)early);
        const char* tag = two ? "two_reads" : "one_read";
        RESULT((std::string("load_sync_fast_") + tag + "_same").c_str(), "%d/%d", same_fast, pairs);
        RESULT((std::string("load_sync_fast_") + tag + "_hold_us_total").c_str(), "%lld (old gate %lld)", (long long)hold_fast,
               (long long)hold_old);
        RESULT((std::string("load_sync_fast_") + tag + "_light_early").c_str(), "%llu / %llu", (unsigned long long)light,
               (unsigned long long)early);
    }

    { // exchange: a real difference is reported once both sides are past it; order-only is told apart
        Wire a_wire, b_wire;
        ExchangeConfig xc;
        xc.nonce = 77;
        std::vector<std::string> log;
        Exchange xa(xc, a_wire, [&](bool warning, const std::string& m) { log.push_back((warning ? "W " : "I ") + m); });
        Exchange xb(xc, b_wire, nullptr);
        for (int f = 0; f < 20; ++f) {
            Fingerprint fa, fb;
            fa.reads = fb.reads = uint32_t(f % 3);
            fa.bytes = fb.bytes = uint64_t(f) * 10;
            fa.order = fb.order = 5;
            if (f == 7)
                fb.order = 6; // same reads, other order
            if (f == 9) {
                fb.reads += 1; // one more read on the other PC
                fb.bytes += 4;
            }
            xa.Report({f, fa, 0}, 0);
            xb.Report({f, fb, uint8_t(f == 9 ? 1 : 0)}, 0);
            Deliver(a_wire, xb);
            Deliver(b_wire, xa);
        }
        const auto& st = xa.Stats();
        CHECK(st.mismatched == 1 && st.first_mismatch_frame == 9, "difference at frame 9 (%llu, first %d)",
              (unsigned long long)st.mismatched, st.first_mismatch_frame);
        CHECK(st.order_only == 1 && st.first_order_frame == 7, "order-only at frame 7");
        CHECK(st.compared == 20 - uint64_t(kCompareLag), "compared up to the lag (%llu)",
              (unsigned long long)st.compared);
        bool warned = false;
        for (const auto& l : log)
            warned |= l.find("W load sync: frame 9") == 0 && l.find("timed out") != std::string::npos;
        CHECK(warned, "warning names frame 9 and the timeout");
        // Remote lookup and the agreed-release decision.
        const FrameReport* r9 = xa.Remote(19);
        CHECK(r9 != nullptr, "remote report kept");
        FrameReport mine{19, Fingerprint{}, 0};
        mine.fp.reads = r9 != nullptr ? r9->fp.reads : 0;
        CHECK(Decide(mine, r9) == Agree::Go, "equal -> go");
        mine.fp.reads += 1;
        CHECK(Decide(mine, r9) == Agree::Go, "ahead -> go (the other PC catches up)");
        if (r9 != nullptr) {
            FrameReport more = *r9;
            more.fp.reads += 2;
            CHECK(Decide(mine, &more) == Agree::CatchUp, "behind -> catch up");
        }
        CHECK(Decide(mine, nullptr) == Agree::Wait, "no report -> wait");
        // Bad packets: other session, truncated, wrong version.
        std::array<uint8_t, 512> buf{};
        FrameReport one{3, Fingerprint{}, 0};
        size_t n = EncodeReports(78, std::span<const FrameReport>(&one, 1), buf.data(), buf.size());
        const uint64_t rejects0 = xa.Stats().rejects;
        xa.OnPacket(buf.data(), n, 0);
        xa.OnPacket(buf.data(), n - 1, 0);
        n = EncodeReports(77, std::span<const FrameReport>(&one, 1), buf.data(), buf.size());
        buf[2] = 99;
        xa.OnPacket(buf.data(), n, 0);
        CHECK(xa.Stats().rejects == rejects0 + 3, "three bad packets rejected");
        std::vector<FrameReport> many(kReportsPerPacket + 1);
        CHECK(EncodeReports(1, many, buf.data(), buf.size()) == 0, "too many reports refused");
        std::vector<FrameReport> dec;
        uint64_t nonce = 0;
        FrameReport rt{-5, Fingerprint{7, 8, 9, 10}, 1};
        n = EncodeReports(42, std::span<const FrameReport>(&rt, 1), buf.data(), buf.size());
        CHECK(DecodeReports(std::span<const uint8_t>(buf.data(), n), nonce, dec) && nonce == 42 && dec.size() == 1 &&
                  dec[0].frame == -5 && dec[0].fp == rt.fp && dec[0].flags == 1,
              "round trip");
        CHECK(IsLoadPacket(buf.data(), n) && !IsLoadPacket(buf.data(), 1), "magic");
    }

    { // environment switches
        std::map<std::string, std::string> env;
        const GetEnvFn get = [&](const char* k) -> const char* {
            const auto it = env.find(k);
            return it == env.end() ? nullptr : it->second.c_str();
        };
        CHECK(ConfigFromEnv(get).mode == 0, "off without JSTARS_NETPLAY");
        env["JSTARS_NETPLAY"] = "0";
        CHECK(ConfigFromEnv(get).mode == 0, "off with JSTARS_NETPLAY=0");
        env["JSTARS_NETPLAY"] = "host";
        Config c = ConfigFromEnv(get);
        CHECK(c.mode == 1 && c.barrier.ticker_pass && c.barrier.pass_every_frame && c.barrier.settle_us == 1000 &&
                  c.barrier.max_wait_us == 500'000 && c.workers == kDefaultWorkers,
              "default on under netplay");
        env["JSTARS_NETPLAY_WINDOW"] = "8";
        CHECK(ConfigFromEnv(get).mode == 1, "on in resim mode too (lockstep phase)");
        env["JSTARS_NETPLAY_WINDOW"] = "0";
        env["JSTARS_NETPLAY_LOAD_SYNC"] = "0";
        CHECK(ConfigFromEnv(get).mode == 0, "JSTARS_NETPLAY_LOAD_SYNC=0");
        env["JSTARS_NETPLAY_LOAD_SYNC"] = "2";
        env["JSTARS_NETPLAY_LOAD_SETTLE_US"] = "10";
        env["JSTARS_NETPLAY_LOAD_MAX_MS"] = "99999";
        env["JSTARS_NETPLAY_LOAD_TICK"] = "1";
        env["JSTARS_NETPLAY_LOAD_WORKERS"] = "foo+";
        env["JSTARS_NETPLAY_LOAD_STRICT_MS"] = "250";
        c = ConfigFromEnv(get);
        CHECK(c.mode == 2 && c.barrier.settle_us == 50 && c.barrier.max_wait_us == 10'000'000 &&
                  c.barrier.ticker_pass && !c.barrier.pass_every_frame && c.workers == "foo+" &&
                  c.strict_wait_ms == 250,
              "overrides and clamps");
        env["JSTARS_NETPLAY_LOAD_TICK"] = "0";
        CHECK(!ConfigFromEnv(get).barrier.ticker_pass, "no ticker passes");
        CHECK(ConfigFromEnv(get).barrier.fast, "fast gate on by default");
        env["JSTARS_NETPLAY_LOAD_FAST"] = "0";
        CHECK(!ConfigFromEnv(get).barrier.fast, "JSTARS_NETPLAY_LOAD_FAST=0: the old gate");
        CHECK(GlobalTracker() == nullptr && !HooksOn(), "hooks off in this process (no JSTARS_NETPLAY)");
    }

    // ---- the replay player sets JSTARS_NETPLAY=replay + the recorded switches in main(), after the start-up read:
    //      ReloadFromEnv takes them (session a30d5d17's replay ran without the load barrier the live run had)
    {
        const auto put = [](const char* k, const char* v) {
#ifdef _WIN32
            _putenv_s(k, v);
#else
            if (*v == '\0') {
                unsetenv(k);
            } else {
                setenv(k, v, 1);
            }
#endif
        };
        put("JSTARS_NETPLAY", "replay");
        put("JSTARS_NETPLAY_LOAD_SYNC", "1");
        put("JSTARS_NETPLAY_LOAD_SETTLE_US", "777");
        CHECK(ReloadFromEnv(), "reload before any thread is tracked");
        CHECK(GlobalTracker() != nullptr && HooksOn() && GlobalConfig().mode == 1 &&
                  GlobalConfig().barrier.settle_us == 777,
              "replay: load sync on with the recorded switches");
        put("JSTARS_NETPLAY_LOAD_SYNC", "0");
        CHECK(ReloadFromEnv() && GlobalTracker() == nullptr && !HooksOn() && GlobalConfig().mode == 0,
              "recorded LOAD_SYNC=0: off again");
        put("JSTARS_NETPLAY_LOAD_SYNC", "1");
        CHECK(ReloadFromEnv() && HooksOn(), "on");
        HookThreadStart("sp_job_cpu_thread_low"); // a tracked loader thread: the tracker is in use from now on
        put("JSTARS_NETPLAY", "");
        CHECK(!ReloadFromEnv() && HooksOn() && GlobalTracker() != nullptr, "no reload once a thread is tracked");
        put("JSTARS_NETPLAY_LOAD_SYNC", "");
        put("JSTARS_NETPLAY_LOAD_SETTLE_US", "");
    }

    return Check::Finish("load_sync_test");
}
