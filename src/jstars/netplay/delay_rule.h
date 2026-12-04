// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// delay_rule.h -- adaptive input delay for netplay. Pure (no game, no network library, no OS): the caller reads its settings once into
// Params, reports resims (note_resim) and calls step() once per live tick with a reader for the session's network stats; step() says when
// to set a new delay. Host test: tests/delay_rule_test.cpp.
//
// Each peer sets only its OWN input delay. Every input is stamped with the tick it applies to and both PCs simulate the same stamped
// inputs, so a delay change only moves which tick a local input lands on; the peers need not agree and determinism is not touched.
//
// Rule 1 (kept for A/B): every 2 s from 10 s after the sync, ticks = ceil(((ping - min(ping/2, 33.3)) / 2 + EMA(jitter) + margin) / 33.3);
// a raise of one needs two readings in a row, a lower five. It reacted late, the EMA hid spikes, and it ignored the resims that happened.
//
// Rule 2 (default): the same trip formula on a window of single round-trip samples (the session measures one about every 500 ms; the window
// keeps 16, about 8 s). A sample enters the window only when the session's round-trip count (Reading::rtt_seq) moved since the last one
// taken, so a poll with no new answer adds nothing; polls run every 250 ms (twice the ping rate) so no answer is missed.
//   one way = (median RTT - min(median / 2, 33.3)) / 2           (the answer wait taken off, as rule 1)
//   spread  = RTT at the pct percentile (90) - median RTT          (all of it, as if the whole excursion were one way)
//   margin  = margin_ms (8), or high_margin_ms (16) once the median RTT is >= high_ping_ms (80)
//   ticks   = ceil((one way + spread + margin) / 33.3), clamped to lo..hi (1..4)
// First reading first_ms (4000) after the sync, then every 2 s; samples are kept from 2 s after the sync.
// Fight-start guard (the fight's first seconds build pipelines and answer pings late): before guard_ms (10 s) the spread is mirrored from
// the low side (median - 10th percentile: a stall only makes answers late) and no decision goes above the start delay + 1; from 10 s on,
// samples taken in the first 5 s are no longer used. A rematch on the same link starts at settled() of the match before (carry_start).
// One reading raises (up_votes, 1); lowering is one tick at a time after five calm readings (10 s).
// Deadband (deadband_ms, 4): a reading raises only when the need is more than the current ticks x 33.3 + 4 ms, and votes to lower only
// when the lower count covers the need + 4 ms; inside the band it counts as "keep". This stops 2 <-> 3 flapping on a link right at the line.
//
// Resim depth: resims deeper than deep_ticks (2) are events (resims within 300 ms of the last one are the same event: deep ones come in
// pairs on consecutive ticks). deep_count (2) events within deep_window_ms (10000) raise the delay by one at once, and no reading lowers it
// for hold_ms (20000). Resims in the first first_ms after the sync are not counted (the start stall). What this peer sees is the other
// peer's inputs arriving late, which the OTHER peer's delay covers; on a two-PC link both directions see much the same, so both raise.
// deep_count = 0 turns the depth trigger off.
// While this PC stretches its ticks for a slower peer (Reading::stretch_us, the time sync's largest stretch in about the last second) by
// more than deep_stretch_us (3000), the trigger raises nothing and holds nothing (counted in deep_skips): the time sync, not this PC's
// input delay, is what answers a slow peer. 0 = never skip.
//
// Slow-link start (rule 2; slow_ms = 0 turns it off): from the sync until the first reading, every new round trip is noted (the one the
// session measured before the sync counts as the first); once slow_samples (3) are in, or slow_by_ms (2 s) after the sync with at least
// one, the smallest of them (and of the session's average) decides once: slow_ms (100) or more raises the delay to slow_delay (3), capped
// at hi, never lowering. The smallest, because the fight-start stall only makes answers late. The line is a MEASURED round trip, which
// carries up to a tick or two of answer wait, hence 100 and not 80. The guard's base stays the delay before this raise. Rule 2 lowers it
// later as usual if the link does not need it.
//
// Worst remote (2v2): the reading is the worst remote's (worst_of), not the first remote's: this PC's inputs must reach every other PC in
// time. With one remote PC it is that PC.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

#include "tick.h"

namespace JStars::Netplay::Delay {

inline constexpr double kTickMs = kFightTickMs;
inline constexpr int kMaxSamples = 32;
inline constexpr int kMaxDeep = 8;

struct Params {
    int rule = 2;                 // 1 = the older rule, 2 = percentile + resim depth
    int lo = 1, hi = 4;           // delay range in ticks
    int margin_ms = 8;
    // rule 2
    int first_ms = 4000;          // the first reading after the sync (rule 1: 10000)
    int every_ms = 2000;          // a reading every 2 s
    int sample_from_ms = 2000;    // RTT samples are kept from this long after the sync
    int sample_ms = 250;          // the stats poll: the session pings about every 500 ms; a poll keeps only a new round trip (rtt_seq)
    int samples = 16;             // the window (16 x 500 ms = 8 s)
    int pct = 90;
    int high_ping_ms = 80;
    int high_margin_ms = 16;
    int guard_ms = 10000;         // fight-start guard: before this, no decision goes above the start delay + guard_raise
    int guard_raise = 1;
    int early_ms = 5000;          // samples taken before this are used only by the guarded readings (the stall answers pings late)
    int guard_spread = 1;         // guarded readings: 1 = the spread is mirrored from the low side (median - the (100 - pct) percentile),
                                  // 0 = no spread
    int up_votes = 1;
    int down_votes = 5;
    int deep_ticks = 2;
    int deep_count = 2;           // 0 = off
    int deep_window_ms = 10000;
    int deep_merge_ms = 300;
    int hold_ms = 20000;
    int deadband_ms = 4;          // rule 2's trip; 0 = none
    int deep_stretch_us = 3000;   // no depth trigger while the time sync stretches more than this (0 = never skip)
    // slow-link start (rule 2)
    int slow_ms = 100;            // a measured round trip; 0 = off
    int slow_delay = 3;
    int slow_samples = 3;         // decide once this many round trips are in
    int slow_by_ms = 2000;        // ... or this long after the sync, with at least one

    void clamp()
    {
        if (rule != 1) rule = 2;
        lo = std::max(lo, 0); hi = std::min(hi, 8); hi = std::max(hi, lo);
        margin_ms = std::max(margin_ms, 0); high_margin_ms = std::max(high_margin_ms, 0);
        first_ms = std::max(first_ms, 1000);
        samples = std::min(std::max(samples, 3), kMaxSamples);
        pct = std::min(std::max(pct, 50), 100);
        up_votes = std::max(up_votes, 1); down_votes = std::max(down_votes, 1);
        deep_ticks = std::max(deep_ticks, 1); deep_count = std::min(std::max(deep_count, 0), kMaxDeep);
        deep_window_ms = std::max(deep_window_ms, 1000); hold_ms = std::max(hold_ms, 0);
        deadband_ms = std::min(std::max(deadband_ms, 0), 16); deep_stretch_us = std::max(deep_stretch_us, 0);
        slow_ms = std::max(slow_ms, 0); slow_delay = std::min(std::max(slow_delay, 0), 8);
        slow_samples = std::min(std::max(slow_samples, 1), 8); slow_by_ms = std::min(std::max(slow_by_ms, 0), first_ms);
    }
};

// What step() reads from the session (only when it needs it): the average round trip and jitter (ms), the last single round trip (ms),
// how many round trips were measured so far (rtt_seq: last_ping is new only when this moved), this peer's current delay in ticks, and the
// time sync's stretch of this PC's ticks (us, the largest in about the last second; > 0 only while this PC runs ahead of the other).
// Unknown average / round trip: -1.
struct Reading { double ping_avg = -1, jitter = 0, last_ping = -1; uint32_t rtt_seq = 0; int cur = 0; uint32_t stretch_us = 0; };

// One remote slot's network stats, as plain numbers.
struct Remote { int slot = 0; double ping_avg = -1, jitter = 0, last_ping = -1; uint32_t rtt_count = 0; };

// The worst remote of n: the largest average round trip + 2 x jitter among the remotes with a known average; a tie keeps the earlier one
// (the slots of one PC share their stats, and equal links must not flap). Its average, jitter, last single round trip and count are
// reported together, so rule 2's window holds that one link's round trips. The count is per remote, so rtt_seq carries the slot in its
// top byte: when the worst remote changes, the new one's last round trip enters as new, and from then on only its new answers do.
// No remote with a known average: no ping and no single round trip (step() takes no sample).
inline Reading worst_of(const Remote* r, int n, int cur)
{
    Reading w; w.cur = cur;
    int best = -1;
    for (int i = 0; i < n; i++) {
        if (r[i].ping_avg <= 0) continue;
        if (best < 0 || r[i].ping_avg + 2 * r[i].jitter > r[best].ping_avg + 2 * r[best].jitter) best = i;
    }
    if (best < 0) return w;
    const Remote& b = r[best];
    w.ping_avg = b.ping_avg; w.jitter = b.jitter; w.last_ping = b.last_ping;
    w.rtt_seq = ((uint32_t)(b.slot + 1) << 24) | (b.rtt_count & 0xFFFFFFu);
    return w;
}

struct Decision {
    int want = -1;                // >= 0: set this delay now (differs from Reading::cur)
    int cur = 0;
    const char* why = "";         // "trip" (a reading), "resims" (the depth trigger), "slow peer" (the depth trigger skipped: want stays -1)
                                  // or "slow link" (the slow-link start; ping = the round trip it used)
    double ping = 0, jitter = 0;  // rule 1: the session's average and jitter; rule 2: median RTT and spread (percentile - median)
    double need_ms = 0;
    double ping_avg = -1, jitter_avg = 0;   // the session's average and jitter at this reading (for the log line)
};

struct State {
    uint64_t start = 0, next = 0, next_sample = 0;
    double jit_ema = -1; int up = 0, down = 0;
    float rtt[kMaxSamples] = {}; uint64_t rtt_t[kMaxSamples] = {}; int n = 0, head = 0;
    uint32_t rtt_seq = 0;         // the round-trip count of the newest sample taken (Reading::rtt_seq)
    uint32_t rtt_taken = 0, rtt_stale = 0;   // polls that took a new round trip / found none new (diagnostics)
    int start_delay = -1;         // the delay at the first reading (the guard's base)
    uint64_t deep_t[kMaxDeep] = {}; int deep_n = 0; uint64_t last_deep = 0;
    uint64_t hold_until = 0;
    uint32_t deep_raises = 0;
    uint32_t deep_skips = 0;      // depth triggers skipped while this PC stretched its ticks for a slower peer
    uint32_t stretch_us = 0;      // the stretch of the skipped trigger (for the log line)
    uint64_t at_ms[9] = {}; uint64_t last_t = 0;   // time spent at each delay (note_time), for settled()
    // slow-link start: 0 = still looking, 1 = decided (raised or not), 2 = no decision before the first reading (rule 2 alone)
    int slow_state = 0; int slow_n = 0; uint32_t slow_seq = 0; double slow_min = -1; uint64_t slow_next = 0;
};

// Time at the current delay: call once per live tick with the delay in effect (cheap, no stats).
inline void note_time(State& s, uint64_t now, int cur)
{
    if (s.last_t && now > s.last_t && cur >= 0 && cur <= 8) s.at_ms[cur] += now - s.last_t;
    s.last_t = now;
}

// The delay this match spent the most time at (ties: the higher), or -1 before 20 s. A rematch on the same link starts there: the first
// seconds at a delay the link does not cover are where a match's first resims come from.
inline int settled(const State& s)
{
    uint64_t total = 0; int best = -1;
    for (int d = 0; d <= 8; d++) { total += s.at_ms[d]; if (s.at_ms[d] && (best < 0 || s.at_ms[d] >= s.at_ms[best])) best = d; }
    return total >= 20000 ? best : -1;
}

// Rematch carry: what a match leaves for the next match on the SAME link. `link` is a key of the link and its peer (never 0); the caller
// also clears the carry when a link opens or closes, so it never crosses rooms or peers. carry_keep at the end of a match (settled(): -1
// when it ran under 20 s, and then the next match uses the default); carry_start at the next session start: settled() of the match before
// when the key is the same and it is >= 0 (clamped to lo..hi), else `def`. `man` / `def` is the host's configured start delay of that match
// / of the new one: when the host changed it in between, the configured value wins.
struct Carry { uint64_t link = 0; int delay = -1; int man = -1; };
inline void carry_keep(Carry& c, uint64_t link, const State& s, int man) { c.link = link; c.delay = link ? settled(s) : -1; c.man = man; }
inline int carry_start(const Carry& c, uint64_t link, int def, const Params& p)
{
    if (!link || c.link != link || c.delay < 0 || c.man != def) return def;
    return c.delay < p.lo ? p.lo : c.delay > p.hi ? p.hi : c.delay;
}

// A resim of `depth` ticks seen at `now` (ms). Same thread as step().
inline void note_resim(State& s, const Params& p, uint64_t now, int64_t depth)
{
    if (p.rule != 2 || p.deep_count == 0 || !s.start || now < s.start + (uint64_t)p.first_ms || depth <= p.deep_ticks) return;
    if (s.last_deep && now - s.last_deep < (uint64_t)p.deep_merge_ms) { s.last_deep = now; return; }   // the same event
    s.last_deep = now;
    if (s.deep_n == kMaxDeep) { for (int i = 1; i < kMaxDeep; i++) s.deep_t[i - 1] = s.deep_t[i]; s.deep_n--; }
    s.deep_t[s.deep_n++] = now;
}

inline double percentile(float* v, int n, int pct)   // sorts v
{
    std::sort(v, v + n);
    int k = (int)std::ceil(pct / 100.0 * n) - 1; if (k < 0) k = 0; if (k >= n) k = n - 1;
    return v[k];
}

inline int ticks_for(double need_ms, const Params& p)
{
    int want = (int)std::ceil(need_ms / kTickMs);
    return want < p.lo ? p.lo : want > p.hi ? p.hi : want;
}

// Once per live tick while the session is synced; `now` in ms. `read` returns a Reading; it is called only when the stats are needed
// (every 250 ms at most, or a trigger).
template <class Read>
Decision step(State& s, const Params& p, uint64_t now, Read&& read)
{
    Decision d;
    if (!s.start) { s.start = now; s.next = now + (uint64_t)(p.rule == 1 ? 10000 : p.first_ms); s.next_sample = now + (uint64_t)p.sample_from_ms; return d; }
    if (p.rule == 1) {
        if (now < s.next) return d;
        s.next = now + 2000;
        const Reading r = read(); d.cur = r.cur; d.ping_avg = r.ping_avg; d.jitter_avg = r.jitter;
        if (r.ping_avg < 0) return d;
        s.jit_ema = s.jit_ema < 0 ? r.jitter : s.jit_ema * 0.75 + r.jitter * 0.25;
        const double wait_ms = std::min(r.ping_avg * 0.5, kTickMs);
        d.need_ms = (r.ping_avg - wait_ms) / 2.0 + s.jit_ema + p.margin_ms; d.ping = r.ping_avg; d.jitter = r.jitter; d.why = "trip";
        const int want = ticks_for(d.need_ms, p);
        if (want > r.cur) { s.down = 0; if (want < r.cur + 2 && ++s.up < 2) return d; s.up = 0; }
        else if (want < r.cur) { s.up = 0; if (++s.down < 5) return d; s.down = 0; }
        else { s.down = 0; s.up = 0; return d; }
        d.want = want;
        return d;
    }
    // rule 2: the slow-link start, from the sync until it decided or the first reading
    if (p.slow_ms > 0 && s.slow_state == 0) {
        if (now >= s.start + (uint64_t)p.first_ms) s.slow_state = 2;   // no decision before the first reading: rule 2 alone
        else if (now >= s.slow_next) {
            s.slow_next = now + (uint64_t)p.sample_ms;
            const Reading r = read();
            if (r.last_ping > 0 && (s.slow_n == 0 || r.rtt_seq != s.slow_seq)) {   // a round trip not noted yet
                s.slow_seq = r.rtt_seq; s.slow_n++;
                if (s.slow_min < 0 || r.last_ping < s.slow_min) s.slow_min = r.last_ping;
                if (r.ping_avg > 0 && r.ping_avg < s.slow_min) s.slow_min = r.ping_avg;
            }
            if (s.slow_n >= p.slow_samples || (s.slow_n > 0 && now >= s.start + (uint64_t)p.slow_by_ms)) {
                s.slow_state = 1;
                d.cur = r.cur; d.ping = s.slow_min; d.ping_avg = r.ping_avg; d.jitter_avg = r.jitter; d.why = "slow link";
                const int want = std::min(p.slow_delay, p.hi);
                if (s.slow_min >= p.slow_ms && want > r.cur) {
                    if (s.start_delay < 0) s.start_delay = r.cur;   // the guard's base stays the delay before this raise
                    d.want = want;
                }
                return d;
            }
        }
    }
    // the depth trigger
    if (p.deep_count > 0 && s.deep_n >= p.deep_count) {
        int k = 0; for (int i = 0; i < s.deep_n; i++) if (now - s.deep_t[i] <= (uint64_t)p.deep_window_ms) s.deep_t[k++] = s.deep_t[i];
        s.deep_n = k;
        if (s.deep_n >= p.deep_count) {
            s.deep_n = 0;
            const Reading r = read(); d.cur = r.cur; d.why = "resims"; d.ping_avg = r.ping_avg; d.jitter_avg = r.jitter;
            if (p.deep_stretch_us > 0 && r.stretch_us > (uint32_t)p.deep_stretch_us) {   // a slow peer's resims: no raise, no hold
                d.why = "slow peer"; s.deep_skips++; s.stretch_us = r.stretch_us;
                return d;
            }
            s.hold_until = now + (uint64_t)p.hold_ms; s.up = s.down = 0;
            if (s.start_delay < 0) s.start_delay = r.cur;
            const bool capped = now < s.start + (uint64_t)p.guard_ms && r.cur >= s.start_delay + p.guard_raise;
            if (r.cur < p.hi && !capped) { d.want = r.cur + 1; s.deep_raises++; s.next = now + (uint64_t)p.every_ms; }
            return d;
        }
    }
    Reading r; bool have = false;
    if (now >= s.next_sample) {
        s.next_sample = now + (uint64_t)p.sample_ms;
        r = read(); have = true;
        if (r.last_ping > 0 && r.rtt_seq != s.rtt_seq) {   // a round trip measured since the last sample: the only kind that enters the window
            s.rtt_seq = r.rtt_seq; s.rtt_taken++;
            s.rtt[s.head] = (float)r.last_ping; s.rtt_t[s.head] = now; s.head = (s.head + 1) % p.samples; if (s.n < p.samples) s.n++;
        } else s.rtt_stale++;
    }
    if (now < s.next) return d;
    s.next = now + (uint64_t)p.every_ms;
    const bool guarded = now < s.start + (uint64_t)p.guard_ms;
    float v[kMaxSamples]; int m = 0;
    for (int i = 0; i < s.n; i++) if (guarded || s.rtt_t[i] >= s.start + (uint64_t)p.early_ms) v[m++] = s.rtt[i];
    if (m < 3) return d;
    if (!have) r = read();
    if (s.start_delay < 0) s.start_delay = r.cur;
    d.cur = r.cur; d.why = "trip"; d.ping_avg = r.ping_avg; d.jitter_avg = r.jitter;
    const double med = percentile(v, m, 50);
    const double hi = !guarded ? percentile(v, m, p.pct) : p.guard_spread ? med + (med - percentile(v, m, 100 - p.pct)) : med;
    const double wait_ms = std::min(med * 0.5, kTickMs);
    const double margin = med >= p.high_ping_ms ? p.high_margin_ms : p.margin_ms;
    d.ping = med; d.jitter = hi - med;
    d.need_ms = (med - wait_ms) / 2.0 + (hi - med) + margin;
    int want = ticks_for(d.need_ms, p);
    // The deadband: up only past the current ticks + deadband_ms (a delay below lo still goes up to lo), down only when the lower count
    // covers the need + deadband_ms; inside the band the reading is a "keep".
    if (want > r.cur && r.cur >= p.lo && d.need_ms <= r.cur * kTickMs + p.deadband_ms) want = r.cur;
    else if (want < r.cur && ticks_for(d.need_ms + p.deadband_ms, p) >= r.cur) want = r.cur;
    if (guarded && want > s.start_delay + p.guard_raise) want = std::max(r.cur, s.start_delay + p.guard_raise);
    if (want > r.cur) { s.down = 0; if (++s.up < p.up_votes) return d; s.up = 0; }
    else if (want < r.cur) {
        s.up = 0;
        if (now < s.hold_until) { s.down = 0; return d; }
        if (++s.down < p.down_votes) return d;
        s.down = 0; want = r.cur - 1;   // one tick at a time
    } else { s.up = s.down = 0; return d; }
    d.want = want;
    return d;
}

// Time sync: the PC that runs ahead stretches its next tick period by (ticks ahead - 0.5) ms up to 1.5 ticks ahead (1 ms at most, so two
// equal PCs are unchanged); beyond that each further tick ahead adds gain_us, up to max_us a tick, so a PC ahead of a much slower peer
// (say one running 20 ticks a second) settles a few ticks ahead instead of at the prediction window, and its own input delay covers the
// trip. gain_us = 1000, max_us = 2000 is the earlier rule; the defaults the earlier build used were 5000 / 25000.
// The stretch peak for Reading::stretch_us at `now`: 0 when the peak was taken more than `max_age_ms` ago (the peak is updated only on
// iterations where the session updated, so a stall over a second would otherwise keep an old peak).
inline uint32_t stretch_recent(uint32_t peak_us, uint64_t peak_ms, uint64_t now, uint64_t max_age_ms = 1000)
{
    return peak_ms && now >= peak_ms && now - peak_ms <= max_age_ms ? peak_us : 0u;
}

inline uint32_t timesync_stretch_us(float ahead, int gain_us, int max_us)
{
    if (!(ahead > 0.5f)) return 0;
    const double base = (std::min(ahead, 1.5f) - 0.5f) * 1000.0;
    const double more = ahead > 1.5f ? (ahead - 1.5f) * (double)gain_us : 0.0;
    const double us = std::min(base + more, (double)max_us);
    return us > 0 ? (uint32_t)us : 0u;
}

} // namespace JStars::Netplay::Delay
