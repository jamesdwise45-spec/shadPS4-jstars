// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// match_perf.h -- the end-of-match netplay summary: what a match felt like on THIS PC, as a few compact log lines, so the logs of two
// PCs (direct and relay) can be compared line by line. Pure (no game, no network library, no OS); host test: tests/match_perf_test.cpp.
// One thread only (the one that drives the session).
//
// What it measures (all wall time on this PC, milliseconds):
//   input    press -> shown: a button newly pressed on the local pad until the frame that runs the tick with that press is presented (the
//            first live advance whose local input holds the press, then the next presented frame). It includes the input delay.
//            The press's own tick is the first live advance at or after the tick the press lands on (the last live tick + 1 + this PC's
//            input delay at the press, as the session stamps local input); a tick before that holding the same button is an earlier press
//            still inside the delay pipeline.
//            press -> remote ack: until the other PC acknowledged the tick that carries the press (read at each frame while a press waits:
//            boundary resolution, about one tick). One press is followed at a time; presses while one waits are not sampled, a press not
//            seen within 2 s is dropped (counted as timed out).
//   resims   the depth of every resim (ticks gone back), as counts per depth 1..7 and 8+, and the deepest.
//   hitches  the gap between two presented frames above 50 ms (re-run ticks are not presented, so a replay's catch-up is inside the gap).
//   replay shown  from a resim until the first presented frame after its replay (the first frame that shows the corrected state).
// Cost: a few adds per frame; one stats read per frame only while a press waits for its ack. Histograms of 2 ms buckets (percentiles are
// bucket tops).
#pragma once
#include <cstdint>
#include <cstdio>
#include <string>

namespace JStars::Netplay::Perf {

inline constexpr double kHitchMs = 50.0;
inline constexpr double kPressTimeoutMs = 2000.0;

// A distribution in 2 ms buckets up to 1 s, the overflow in the last bucket (its percentile is the max).
struct Dist {
    static constexpr int kBuckets = 512; static constexpr double kStep = 2.0;
    uint32_t b[kBuckets] = {}; uint32_t n = 0; double sum = 0, max = 0;
    void add(double ms)
    {
        if (ms < 0) ms = 0;
        int i = (int)(ms / kStep); if (i >= kBuckets) i = kBuckets - 1;
        b[i]++; n++; sum += ms; if (ms > max) max = ms;
    }
    double pct(int p) const   // the top of the bucket that holds the p-th percentile (the max for the overflow bucket or when smaller)
    {
        if (!n) return 0;
        uint64_t want = ((uint64_t)n * (uint64_t)p + 99) / 100; if (want < 1) want = 1;
        uint64_t c = 0;
        for (int i = 0; i < kBuckets; i++) { c += b[i]; if (c >= want) { const double top = (i + 1) * kStep; return i == kBuckets - 1 || top > max ? max : top; } }
        return max;
    }
};

struct Match {
    // frames and hitches
    double last_frame = -1; uint64_t frames = 0; Dist hitch; double hitch_total = 0;
    double at_delay[9] = {};   // ms between presented frames spent at each input delay (the delay passed to on_frame)
    // resims and the first frame shown after one
    uint32_t depth[8] = {}; uint32_t resims = 0, deepest = 0;
    double replay_t = -1; Dist shown;
    // input
    uint16_t prev_buttons = 0;
    bool waiting = false; double press_t = 0; uint16_t press_bits = 0; int press_frame = -1; bool applied = false, acked = false;
    int last_live = -1;    // the newest live (not re-run) advance tick seen
    int press_min = -1;    // the tick the waiting press lands on: earlier ticks are not its own
    int max_stamp = -1;    // the highest tick a local input was stamped for so far (on_local): the session adds local inputs in sequence only
    struct Ack { int frame; double t; } ack[32] = {}; int ack_n = 0; int ack_last = -2;
    uint32_t presses = 0, timeouts = 0; Dist apply, confirm;
};

// The press is done when both its times are in (or it timed out).
inline void press_check(Match& m, double now)
{
    if (!m.waiting) return;
    if (m.applied && m.acked) { m.waiting = false; return; }
    if (now - m.press_t > kPressTimeoutMs) { m.waiting = false; m.timeouts++; }
}

// A presented frame at `now` (ms), with this PC's input delay `delay` in ticks. presented = false for an iteration that ran a re-run tick
// (nothing shown): it neither ends a gap nor shows a replay.
inline void on_frame(Match& m, double now, bool presented, int delay = -1)
{
    if (!presented) return;
    if (m.last_frame >= 0) {
        const double gap = now - m.last_frame; if (gap > kHitchMs) { m.hitch.add(gap); m.hitch_total += gap; }
        if (delay >= 0 && delay <= 8) m.at_delay[delay] += gap;
    }
    m.last_frame = now; m.frames++;
    if (m.replay_t >= 0) { m.shown.add(now - m.replay_t); m.replay_t = -1; }
    if (m.waiting && m.press_frame >= 0 && !m.applied) { m.applied = true; m.apply.add(now - m.press_t); }
    press_check(m, now);
}

// A resim of `depth` ticks at `now`. Back-to-back resims before anything is shown count once for "replay shown" (from the first).
inline void on_resim(Match& m, double now, int64_t depth)
{
    if (depth <= 0) return;
    m.resims++; m.depth[depth >= 8 ? 7 : depth - 1]++; if ((uint64_t)depth > m.deepest) m.deepest = (uint32_t)depth;
    if (m.replay_t < 0) m.replay_t = now;
}

// The local pad's buttons sampled for an update (local player 0), with this PC's input delay now (ticks). A newly pressed button starts a
// sample when none waits; it lands on the tick after the last live one + the delay (before any live tick was seen: on tick `delay`), or,
// when that tick is already filled, the tick after the highest one stamped so far (after a delay decrease the session drops new local
// inputs until the clock catches up, because it accepts only the next tick in sequence).
inline void on_local(Match& m, double now, uint16_t buttons, int delay = 0)
{
    const int stamp = m.last_live + 1 + (delay > 0 ? delay : 0), prev_max = m.max_stamp;
    if (stamp > m.max_stamp) m.max_stamp = stamp;
    const uint16_t fresh = (uint16_t)(buttons & ~m.prev_buttons);
    m.prev_buttons = buttons;
    press_check(m, now);
    if (!fresh || m.waiting) return;
    m.waiting = true; m.press_t = now; m.press_bits = fresh; m.press_frame = -1; m.applied = m.acked = false; m.ack_n = 0; m.ack_last = -2; m.presses++;
    m.press_min = stamp > prev_max + 1 ? stamp : prev_max + 1;
}

inline void ack_resolve(Match& m)
{
    if (m.press_frame < 0 || m.acked) return;
    for (int i = 0; i < m.ack_n; i++) if (m.ack[i].frame >= m.press_frame) { m.acked = true; m.confirm.add(m.ack[i].t - m.press_t); return; }
}

// An advance event for tick `frame` whose input of this PC's local player 0 is `local_buttons`. The first live one at or after the tick
// the press lands on (press_min) and holding the press is its tick.
inline void on_advance(Match& m, int frame, bool rerun, uint16_t local_buttons)
{
    if (rerun) return;
    if (frame > m.last_live) m.last_live = frame;
    if (!m.waiting || m.press_frame >= 0 || frame < m.press_min || (local_buttons & m.press_bits) != m.press_bits) return;
    m.press_frame = frame;
    ack_resolve(m);
}

inline bool wants_ack(const Match& m) { return m.waiting && !m.acked; }

// The other PC's ack of this PC's input (the newest tick it acknowledged, -1 none) read at `now`; call it each frame while wants_ack().
inline void on_ack(Match& m, double now, int acked_frame)
{
    if (!wants_ack(m) || acked_frame == m.ack_last) return;
    m.ack_last = acked_frame;
    if (m.ack_n == 32) { for (int i = 1; i < 32; i++) m.ack[i - 1] = m.ack[i]; m.ack_n--; }
    m.ack[m.ack_n++] = {acked_frame, now};
    ack_resolve(m);
    press_check(m, now);
}

// The summary: five lines, each starting "[perf] ", with the same fields in the same order on every PC. `path`: "direct", "relay" or ""
// (unknown); `via`: how the peers found each other (e.g. "lobby" or "direct IP"). The input line ends with the time spent at each input delay.
inline std::string lines(const Match& m, const char* path, const char* via, const char* role, uint32_t match_k, double secs)
{
    std::string s; char b[512];
    auto d3 = [](const Dist& d, char* o, size_t n) { std::snprintf(o, n, "p50 %.0f p90 %.0f max %.0f", d.pct(50), d.pct(90), d.max); };
    std::snprintf(b, sizeof b, "[perf] match %u: path %s, via %s, %s, %.1f s, %llu frames shown\n", (unsigned)match_k, path && path[0] ? path : "unknown", via, role, secs,
                  (unsigned long long)m.frames);
    s += b;
    char a[96], c[96]; d3(m.apply, a, sizeof a); d3(m.confirm, c, sizeof c);
    std::string dl;
    for (int d = 0; d <= 8; d++) if (m.at_delay[d] >= 500) { std::snprintf(b, sizeof b, " %d:%.0fs", d, m.at_delay[d] / 1000.0); dl += b; }
    std::snprintf(b, sizeof b, "[perf] input: %u presses sampled, %u timed out | press->shown ms (%u) %s | press->remote ack ms (%u) %s | delay%s\n", m.presses, m.timeouts,
                  m.apply.n, a, m.confirm.n, c, dl.empty() ? " -" : dl.c_str());
    s += b;
    std::snprintf(b, sizeof b, "[perf] resims: %u | depth 1:%u 2:%u 3:%u 4:%u 5:%u 6:%u 7:%u 8+:%u | deepest %u\n", m.resims, m.depth[0], m.depth[1], m.depth[2], m.depth[3],
                  m.depth[4], m.depth[5], m.depth[6], m.depth[7], m.deepest);
    s += b;
    d3(m.hitch, a, sizeof a);
    std::snprintf(b, sizeof b, "[perf] hitches: %u gaps > %.0f ms | %.2f s in them | ms %s\n", m.hitch.n, kHitchMs, m.hitch_total / 1000.0, a);
    s += b;
    d3(m.shown, a, sizeof a);
    std::snprintf(b, sizeof b, "[perf] replay shown: %u | resim->first shown frame ms %s\n", m.shown.n, a);
    s += b;
    return s;
}

} // namespace JStars::Netplay::Perf
