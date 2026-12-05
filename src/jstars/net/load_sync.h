// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// load_sync.h -- deterministic loading under delay-based netplay. Pure logic and fmt-free: the kernel hooks
// (load_hooks.h) feed a Tracker, the frame boundary runs a Barrier, and an Exchange compares per-frame load progress
// with the other PC. Host tests drive all three with real threads.
//
// Why (M0 pair run 20261204-003349, probes m0\pair_h / pair_j): both copies ran identical inputs and the synced global
// RNG, yet the CRI file thread and the sp_job / sp_file_server threads finished the fight load on different frames
// (33 vs 92 reads in the first load frame, read order different from read 631 on), the fighter slots came out in a
// different order, and the whole fight setup ran 2 frames apart. The game's main thread polls asynchronous loads once
// per frame, so "loaded" is seen on whatever frame the real-time threads happen to finish.
//
// The barrier: at the frame boundary (main thread, after the inputs of the frame are known) hold the main thread while
// any tracked loader thread is still working, so every frame starts with all loading work issued before it finished:
//   worker   (sp_job_cpu_thread*, sp_file_server_load_thread, CRI FS * threads): event-driven; quiet = blocked in a
//            wait (any wait counts, so a worker waiting for the main thread never deadlocks the barrier), its wake
//            counter unchanged, no guest file read in flight, all of that stable for settle_us.
//   ticker   (CRI Server Manager): wakes on a timer, hands queued requests to the CRI threads and moves CRI loader
//            states (read -> complete). Once the workers are quiet, the barrier kicks the ticker out of its sleep and
//            waits for one full pass that started after the kick, then for quiet again; a pass that starts more reads
//            gets another pass.
// Every frame waits at least settle_us (a worker signalled just before the boundary may not be awake yet) and, by
// default (JSTARS_NETPLAY_LOAD_TICK=2), one ticker pass (a request queued for the CRI server has no worker awake yet).
// Fast gate (JSTARS_NETPLAY_LOAD_FAST=1, the default; tester pair 7a7c769 spent ~3.3 ms per boundary here, ~20 % of
// every lockstep step in menus):
//   light boundary  the second pad read of a game frame (player 2's read right after player 1's): no game code ran
//                   since the previous release. With nothing moved since that release (counters equal, no worker
//                   busy, no read in flight) and the release under light_gap_us ago, the frame goes at once: the
//                   previous release already settled and ran the pass. Anything that moved: the full gate.
//   early pass      a boundary with no file I/O since the previous release and no worker running: the ticker pass
//                   starts at once instead of after the first settle (there is no read to see complete before it);
//                   the settle after the pass covers a worker signalled just before the boundary, and any worker
//                   activity seen after the early kick gets a normal pass of its own (settle, pass, settle).
// JSTARS_NETPLAY_LOAD_FAST=0: the old gate on every boundary (for desync hunts).
// Bounded: max_wait_us per frame, a shorter cap after degrade_after timeouts in a row; a ticker blocked in a non-sleep
// wait (e.g. on a lock the main thread holds) ends its pass early instead of timing out.
//
// The exchange: after each release both PCs send that frame's fingerprint (reads finished since the previous release:
// count, bytes, an order-free mix, an order hash) on 'J','L' packets, newest 8 per packet; frames are compared once
// both sides are 4 frames past them. Mode 1 only logs; mode 2 ("agreed release") also holds the frame until the other
// PC's fingerprint is here and, if the other PC finished more reads, runs the barrier again for the same frame so
// late local reads count into it (bounded by strict_wait_ms).
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jstars/netcore/transport.h"

namespace JStars::Net::LoadSync {

// ------------------------------------------------------------------------------------------------- thread roles

enum class Role : uint8_t { None = 0, Worker = 1, IoWorker = 2, Ticker = 3 };

struct NameRule {
    std::string prefix;
    Role role = Role::None;
};

inline constexpr const char* kDefaultWorkers =
    "CRI FS File Access+;CRI FS Data Decompression+;CRI FS Memory File System+;sp_file_server_load_thread;"
    "sp_job_cpu_thread";
inline constexpr const char* kDefaultTickers = "CRI Server Manager";

// ';'-separated name prefixes. Workers: a trailing '+' marks an I/O worker (its activity needs a ticker pass).
std::vector<NameRule> ParseRules(std::string_view workers, std::string_view tickers);
// Tickers first, then the longest matching worker prefix. None = not tracked.
Role Classify(const std::vector<NameRule>& rules, std::string_view name);

// ------------------------------------------------------------------------------------------------- tracker

inline constexpr int kMaxTickers = 4;

struct TickerState {
    uint64_t passed_gen = 0; // kick generation seen at the start of its last finished pass
    bool asleep = false;     // in its timed sleep
    bool blocked = false;    // in some other wait (mid-pass)
};

struct Sample {
    uint32_t workers = 0;
    uint32_t busy = 0;    // workers not in a wait
    uint32_t busy_io = 0; // of those, I/O workers
    uint64_t wakes = 0;   // worker wait exits (sleeps excluded), cumulative
    uint64_t io_wakes = 0;
    uint32_t tickers = 0;
    std::array<TickerState, kMaxTickers> ticker{};
    uint64_t gen = 0; // kick generation now
    uint32_t reads_in_flight = 0;
    uint64_t reads_started = 0;
    uint64_t reads_done = 0;
    uint64_t bytes_done = 0;
    uint64_t read_mix = 0; // sum of Mix64(size): order-free
    int busy_slot = -1;    // one worker still busy (for logs)
};

// What the barrier needs from the threads (the Tracker; tests may fake it).
class Probe {
public:
    virtual ~Probe() = default;
    virtual Sample Read() = 0;
    // Wakes tickers from their sleep; returns the new kick generation.
    virtual uint64_t Kick() = 0;
    // Order-sensitive hash of the sizes of reads number [from, to) (completion order).
    virtual uint64_t OrderHash(uint64_t from, uint64_t to) = 0;
    virtual std::string SlotName(int slot) = 0;
};

// Lock-free on the wait hooks (each thread writes only its own slot); file reads take a short lock.
class Tracker final : public Probe {
public:
    static constexpr int kMaxSlots = 64;
    static constexpr size_t kRing = 4096;

    Tracker();
    // Registers the calling thread's slot (any thread may call; the slot is then driven by one thread). -1 if full.
    int Register(Role role, std::string_view name);
    void Unregister(int slot);
    void WaitBegin(int slot, bool sleep);
    void WaitEnd(int slot, bool sleep);
    void ReadBegin();
    void ReadEnd(uint64_t bytes);
    // Ticker sleeps: token for TickerKicked (0 if `slot` is not a ticker).
    uint64_t TickerSleepBegin(int slot) const;
    bool TickerKicked(uint64_t token) const;
    Role SlotRole(int slot) const;
    // "4 workers (CRI FS File Access 0, ...), 1 ticker (CRI Server Manager)"
    std::string Describe();

    Sample Read() override;
    uint64_t Kick() override;
    uint64_t OrderHash(uint64_t from, uint64_t to) override;
    std::string SlotName(int slot) override;

private:
    struct Slot {
        std::atomic<bool> claimed{false};
        std::atomic<uint8_t> role{0}; // published last
        std::atomic<uint32_t> depth{0};
        std::atomic<bool> outer_sleep{false};
        std::atomic<uint64_t> wakes{0};
        std::atomic<uint64_t> gen_at_wake{0};
        std::atomic<uint64_t> passed_gen{0};
        char name[40]{};
    };
    std::array<Slot, kMaxSlots> slots_;
    std::atomic<uint64_t> gen_{1};
    std::atomic<uint64_t> wakes_{0};
    std::atomic<uint64_t> io_wakes_{0};
    std::atomic<uint32_t> in_flight_{0};
    std::atomic<uint64_t> started_{0};
    std::mutex read_mutex_;
    uint64_t done_ = 0, bytes_ = 0, mix_ = 0;
    std::vector<uint64_t> ring_;
};

uint64_t Mix64(uint64_t x);

// ------------------------------------------------------------------------------------------------- barrier

struct BarrierConfig {
    int64_t settle_us = 1000;        // quiet this long before the frame goes
    int64_t max_wait_us = 500000;    // per frame
    int64_t degraded_wait_us = 20000;
    int degrade_after = 3;           // timeouts in a row -> degraded cap
    int recover_after = 60;          // clean frames -> normal cap again
    bool ticker_pass = true;
    // Kick the tickers once at every boundary, not only after file I/O: a load request the main thread queued during
    // the frame may sit in the CRI server's list until its next pass, with no worker awake yet.
    bool pass_every_frame = true;
    int64_t kick_every_us = 500;
    int max_passes = 8;
    // Fast gate (see the top of this file): light boundaries and early passes.
    bool fast = true;
    int64_t light_gap_us = 4000; // a light boundary this long after the previous release runs the full gate
};

struct Fingerprint {
    uint32_t reads = 0;
    uint64_t bytes = 0;
    uint64_t mix = 0;
    uint64_t order = 0;
    bool SameSet(const Fingerprint& o) const { return reads == o.reads && bytes == o.bytes && mix == o.mix; }
    bool operator==(const Fingerprint& o) const { return SameSet(o) && order == o.order; }
};

enum class Verdict : uint8_t { Proceed, Hold };

struct Release {
    int32_t frame = -1;
    Fingerprint fp;           // reads finished since the previous release
    int64_t waited_us = 0;
    bool gated = false;       // there was loader activity (the barrier waited for it to end)
    bool timed_out = false;
    uint32_t passes = 0;      // ticker passes
    bool ticker_blocked = false;
    int busy_slot = -1;       // at a timeout: a worker still busy
    bool in_flight = false;   // at a timeout: a read still in flight
    uint64_t total_reads = 0; // reads finished since start-up, at the release
};

struct BarrierStats {
    uint64_t boundaries = 0;
    uint64_t gated = 0;
    uint64_t timeouts = 0;
    uint64_t passes = 0;
    uint64_t kicks = 0;
    uint64_t ticker_blocked = 0;
    uint64_t degraded_entries = 0;
    int64_t total_wait_us = 0;
    int64_t max_wait_us = 0;
    int32_t max_wait_frame = -1;
    uint64_t light = 0;       // light boundaries let go at once (fast gate)
    uint64_t early_passes = 0; // ticker passes started at the boundary (fast gate)
};

class Barrier {
public:
    Barrier(const BarrierConfig& cfg, Probe& probe);
    // At the boundary right before `frame` runs. Call again with the same frame while it answers Hold. `light`: this
    // boundary is the second pad read of the game frame the previous boundary started (no game code ran since).
    Verdict Step(int32_t frame, int64_t now_us, bool light = false);
    // Agreed release: run the gate again for the frame just released; its fingerprint then also counts reads that
    // finished since (the next Step with that frame waits for quiet even without new activity).
    void Reopen();
    const Release& Last() const { return last_; }
    const BarrierStats& Stats() const { return stats_; }
    bool Degraded() const { return degraded_; }

private:
    enum class Phase : uint8_t { Idle, Settle, Pass, AfterPass };
    struct Key {
        uint64_t wakes = 0, io_wakes = 0, started = 0, done = 0;
        bool operator==(const Key&) const = default;
    };
    static Key KeyOf(const Sample& s) { return {s.wakes, s.io_wakes, s.reads_started, s.reads_done}; }
    Verdict Open(const Sample& s, int64_t now, bool timed_out);
    void StartPass(const Sample& s, int64_t now);

    BarrierConfig cfg_;
    Probe& probe_;
    Phase phase_ = Phase::Idle;
    int32_t cur_ = INT32_MIN;
    int64_t start_us_ = 0;
    int64_t quiet_since_ = 0;
    int64_t last_kick_ = 0;
    int64_t blocked_since_ = -1;
    Key key_{};
    bool need_pass_ = false;
    bool early_ = false;  // the current pass was started at the boundary (fast gate)
    Key pass_key_{};      // counters when the early pass was kicked
    int64_t released_us_ = INT64_MIN; // time of the last release
    bool active_ = false;
    bool force_ = false;
    uint64_t target_ = 0;
    uint64_t pass_reads_ = 0;
    uint32_t passes_ = 0;
    bool ticker_blocked_ = false;
    Sample base_{};      // at the last release
    Sample prev_base_{}; // at the release before (Reopen)
    Release last_{};
    BarrierStats stats_{};
    bool degraded_ = false;
    int consecutive_timeouts_ = 0;
    int clean_ = 0;
};

// ------------------------------------------------------------------------------------------------- exchange

inline constexpr uint8_t kLoadVersion = 1;
inline constexpr size_t kReportsPerPacket = 8;
inline constexpr int32_t kCompareLag = 4; // frames both sides must be past a frame before it is compared

struct FrameReport {
    int32_t frame = 0;
    Fingerprint fp;
    uint8_t flags = 0; // bit 0: the barrier timed out on this frame
};

bool IsLoadPacket(const uint8_t* p, size_t n);
size_t EncodeReports(uint64_t nonce, std::span<const FrameReport> reports, uint8_t* buf, size_t cap);
bool DecodeReports(std::span<const uint8_t> data, uint64_t& nonce, std::vector<FrameReport>& out);

struct ExchangeConfig {
    uint64_t nonce = 0;
    int peer_address = 1;
    int resend_ms = 50;
    int log_mismatches = 10; // frame-by-frame lines after the first, then every 100th
};

struct ExchangeStats {
    uint64_t packets_sent = 0;
    uint64_t entries_received = 0;
    uint64_t rejects = 0;
    uint64_t compared = 0;
    uint64_t matched = 0;
    uint64_t mismatched = 0;   // different set of reads
    uint64_t order_only = 0;   // same reads, other completion order
    uint64_t missing = 0;      // the other PC's report never arrived
    int32_t first_mismatch_frame = -1;
    int32_t last_mismatch_frame = -1;
    int32_t first_order_frame = -1;
};

class Exchange {
public:
    using LogFn = std::function<void(bool warning, const std::string&)>;
    Exchange(ExchangeConfig cfg, Netcore::Transport& transport, LogFn log);
    // This PC's fingerprint for `r.frame` (again with the same frame: replaces it). Sends the newest reports.
    void Report(const FrameReport& r, int64_t now_us);
    void OnPacket(const uint8_t* p, size_t n, int64_t now_us);
    void Poll(int64_t now_us);
    const FrameReport* Remote(int32_t frame) const;
    const ExchangeStats& Stats() const { return stats_; }

private:
    void Send(int64_t now_us);
    void Compare();

    ExchangeConfig cfg_;
    Netcore::Transport& tr_;
    LogFn log_;
    std::map<int32_t, FrameReport> local_, remote_;
    int32_t compared_upto_ = INT32_MIN;
    int64_t last_send_us_ = 0;
    ExchangeStats stats_;
};

// Agreed release (mode 2): what to do with frame `local.frame` given the other PC's report (null: not here yet).
enum class Agree : uint8_t { Wait, CatchUp, Go };
Agree Decide(const FrameReport& local, const FrameReport* remote);

// ------------------------------------------------------------------------------------------------- configuration

struct Config {
    int mode = 0; // 0 off, 1 barrier + compare, 2 barrier + agreed release
    BarrierConfig barrier;
    std::string workers = kDefaultWorkers;
    std::string tickers = kDefaultTickers;
    int strict_wait_ms = 1000;
};

// JSTARS_NETPLAY (host / host:<port> / join:<code>; off when unset, empty or 0), JSTARS_NETPLAY_WINDOW (> 0: resim
// mode: the gate runs in its lockstep phase only), JSTARS_NETPLAY_LOAD_SYNC (0 off, 1 default, 2 agreed release), JSTARS_NETPLAY_LOAD_SETTLE_US,
// JSTARS_NETPLAY_LOAD_MAX_MS, JSTARS_NETPLAY_LOAD_TICK (2 every frame, 1 after I/O, 0 never), JSTARS_NETPLAY_LOAD_WORKERS,
// JSTARS_NETPLAY_LOAD_TICKERS, JSTARS_NETPLAY_LOAD_STRICT_MS, JSTARS_NETPLAY_LOAD_FAST (1 default, 0 old gate).
using GetEnvFn = std::function<const char*(const char*)>;
Config ConfigFromEnv(const GetEnvFn& getenv_fn);

// ------------------------------------------------------------------------------------------------- process-wide

// The tracker the kernel hooks feed (null when the hooks are off) and the configuration read at start-up.
Tracker* GlobalTracker();
const Config& GlobalConfig();
/// Reads the configuration again from the environment (it is first read before main(), from the process's start-up
/// environment). For the replay player, which sets the recorded switches in main() (game_link.h ApplyReplayEnv).
/// False (nothing changed) once a thread is tracked.
bool ReloadFromEnv();

} // namespace JStars::Net::LoadSync
