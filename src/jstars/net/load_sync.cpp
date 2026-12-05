// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "load_sync.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

#include "load_hooks.h"

namespace JStars::Net::LoadSync {

// ------------------------------------------------------------------------------------------------- rules

namespace {

std::string_view Trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
        s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n'))
        s.remove_suffix(1);
    return s;
}

template <typename F>
void Split(std::string_view text, F&& f) {
    while (!text.empty()) {
        const size_t p = text.find(';');
        const std::string_view item = Trim(text.substr(0, p));
        if (!item.empty())
            f(item);
        if (p == std::string_view::npos)
            break;
        text.remove_prefix(p + 1);
    }
}

} // namespace

std::vector<NameRule> ParseRules(std::string_view workers, std::string_view tickers) {
    std::vector<NameRule> out;
    Split(tickers, [&](std::string_view item) { out.push_back({std::string(item), Role::Ticker}); });
    Split(workers, [&](std::string_view item) {
        if (item.back() == '+') {
            item = Trim(item.substr(0, item.size() - 1));
            if (!item.empty())
                out.push_back({std::string(item), Role::IoWorker});
        } else {
            out.push_back({std::string(item), Role::Worker});
        }
    });
    return out;
}

Role Classify(const std::vector<NameRule>& rules, std::string_view name) {
    Role best = Role::None;
    size_t best_len = 0;
    for (const auto& r : rules) {
        if (r.prefix.empty() || name.substr(0, r.prefix.size()) != r.prefix)
            continue;
        if (r.role == Role::Ticker)
            return Role::Ticker;
        if (r.prefix.size() > best_len) {
            best = r.role;
            best_len = r.prefix.size();
        }
    }
    return best;
}

// ------------------------------------------------------------------------------------------------- tracker

uint64_t Mix64(uint64_t x) {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

Tracker::Tracker() {
    ring_.assign(kRing, 0);
}

int Tracker::Register(Role role, std::string_view name) {
    if (role == Role::None)
        return -1;
    for (int i = 0; i < kMaxSlots; ++i) {
        Slot& s = slots_[size_t(i)];
        bool expected = false;
        if (!s.claimed.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
            continue;
        s.depth.store(0, std::memory_order_relaxed);
        s.outer_sleep.store(false, std::memory_order_relaxed);
        s.wakes.store(0, std::memory_order_relaxed);
        s.gen_at_wake.store(0, std::memory_order_relaxed);
        s.passed_gen.store(0, std::memory_order_relaxed);
        const size_t n = std::min(name.size(), sizeof(s.name) - 1);
        std::memcpy(s.name, name.data(), n);
        s.name[n] = '\0';
        s.role.store(uint8_t(role), std::memory_order_release);
        return i;
    }
    return -1;
}

void Tracker::Unregister(int slot) {
    if (slot < 0 || slot >= kMaxSlots)
        return;
    Slot& s = slots_[size_t(slot)];
    s.role.store(0, std::memory_order_release);
    s.depth.store(0, std::memory_order_relaxed);
    s.claimed.store(false, std::memory_order_release);
}

Role Tracker::SlotRole(int slot) const {
    if (slot < 0 || slot >= kMaxSlots)
        return Role::None;
    return Role(slots_[size_t(slot)].role.load(std::memory_order_acquire));
}

void Tracker::WaitBegin(int slot, bool sleep) {
    if (slot < 0 || slot >= kMaxSlots)
        return;
    Slot& s = slots_[size_t(slot)];
    const uint32_t d = s.depth.load(std::memory_order_relaxed) + 1;
    if (d == 1) {
        s.outer_sleep.store(sleep, std::memory_order_relaxed);
        // A ticker going to sleep has finished the pass it started when it last woke.
        if (sleep && Role(s.role.load(std::memory_order_relaxed)) == Role::Ticker)
            s.passed_gen.store(s.gen_at_wake.load(std::memory_order_relaxed), std::memory_order_relaxed);
    }
    s.depth.store(d, std::memory_order_release);
}

void Tracker::WaitEnd(int slot, bool sleep) {
    (void)sleep;
    if (slot < 0 || slot >= kMaxSlots)
        return;
    Slot& s = slots_[size_t(slot)];
    const uint32_t d = s.depth.load(std::memory_order_relaxed);
    if (d == 0)
        return; // unbalanced (registered inside a wait)
    if (d == 1) {
        const bool outer_sleep = s.outer_sleep.load(std::memory_order_relaxed);
        const Role role = Role(s.role.load(std::memory_order_relaxed));
        if (role == Role::Ticker) {
            if (outer_sleep)
                s.gen_at_wake.store(gen_.load(std::memory_order_acquire), std::memory_order_relaxed);
        } else if (!outer_sleep) {
            // A worker woken by another thread: activity. Timed sleeps are not (a timer, not work).
            s.wakes.fetch_add(1, std::memory_order_relaxed);
            wakes_.fetch_add(1, std::memory_order_acq_rel);
            if (role == Role::IoWorker)
                io_wakes_.fetch_add(1, std::memory_order_acq_rel);
        }
    }
    s.depth.store(d - 1, std::memory_order_release);
}

void Tracker::ReadBegin() {
    started_.fetch_add(1, std::memory_order_acq_rel);
    in_flight_.fetch_add(1, std::memory_order_acq_rel);
}

void Tracker::ReadEnd(uint64_t bytes) {
    {
        std::lock_guard lk(read_mutex_);
        ring_[size_t(done_ % kRing)] = bytes;
        ++done_;
        bytes_ += bytes;
        mix_ += Mix64(bytes ^ 0x6A09E667F3BCC908ull);
    }
    in_flight_.fetch_sub(1, std::memory_order_acq_rel);
}

uint64_t Tracker::TickerSleepBegin(int slot) const {
    if (SlotRole(slot) != Role::Ticker)
        return 0;
    return gen_.load(std::memory_order_acquire) + 1;
}

bool Tracker::TickerKicked(uint64_t token) const {
    return token != 0 && gen_.load(std::memory_order_acquire) != token - 1;
}

Sample Tracker::Read() {
    Sample s;
    s.gen = gen_.load(std::memory_order_acquire);
    s.wakes = wakes_.load(std::memory_order_acquire);
    s.io_wakes = io_wakes_.load(std::memory_order_acquire);
    for (int i = 0; i < kMaxSlots; ++i) {
        const Slot& sl = slots_[size_t(i)];
        const Role role = Role(sl.role.load(std::memory_order_acquire));
        if (role == Role::None)
            continue;
        const uint32_t depth = sl.depth.load(std::memory_order_acquire);
        const bool outer_sleep = sl.outer_sleep.load(std::memory_order_relaxed);
        if (role == Role::Ticker) {
            if (s.tickers < uint32_t(kMaxTickers)) {
                TickerState& t = s.ticker[s.tickers];
                t.passed_gen = sl.passed_gen.load(std::memory_order_relaxed);
                t.asleep = depth > 0 && outer_sleep;
                t.blocked = depth > 0 && !outer_sleep;
            }
            ++s.tickers;
            continue;
        }
        ++s.workers;
        if (depth == 0) {
            ++s.busy;
            if (role == Role::IoWorker)
                ++s.busy_io;
            if (s.busy_slot < 0)
                s.busy_slot = i;
        }
    }
    s.reads_in_flight = in_flight_.load(std::memory_order_acquire);
    s.reads_started = started_.load(std::memory_order_acquire);
    std::lock_guard lk(read_mutex_);
    s.reads_done = done_;
    s.bytes_done = bytes_;
    s.read_mix = mix_;
    return s;
}

uint64_t Tracker::Kick() {
    return gen_.fetch_add(1, std::memory_order_acq_rel) + 1;
}

uint64_t Tracker::OrderHash(uint64_t from, uint64_t to) {
    if (to < from)
        std::swap(from, to);
    std::lock_guard lk(read_mutex_);
    if (to > done_ || to - from > kRing || done_ - from > kRing)
        return Mix64(to - from) ^ 0xA5A5A5A5A5A5A5A5ull; // no longer in the ring: count only
    uint64_t h = 0x510E527FADE682D1ull;
    for (uint64_t k = from; k < to; ++k)
        h = Mix64(h ^ ring_[size_t(k % kRing)]);
    return h;
}

std::string Tracker::SlotName(int slot) {
    if (SlotRole(slot) == Role::None)
        return "?";
    return slots_[size_t(slot)].name;
}

std::string Tracker::Describe() {
    std::string workers, tickers;
    int nw = 0, nt = 0;
    for (int i = 0; i < kMaxSlots; ++i) {
        const Role role = SlotRole(i);
        if (role == Role::None)
            continue;
        std::string& out = role == Role::Ticker ? tickers : workers;
        (role == Role::Ticker ? nt : nw) += 1;
        if (!out.empty())
            out += ", ";
        out += slots_[size_t(i)].name;
        if (role == Role::IoWorker)
            out += " (io)";
    }
    return std::to_string(nw) + " worker thread(s) [" + workers + "], " + std::to_string(nt) + " ticker(s) [" +
           tickers + "]";
}

// ------------------------------------------------------------------------------------------------- barrier

Barrier::Barrier(const BarrierConfig& cfg, Probe& probe) : cfg_(cfg), probe_(probe) {}

void Barrier::StartPass(const Sample& s, int64_t now) {
    phase_ = Phase::Pass;
    target_ = probe_.Kick();
    ++stats_.kicks;
    last_kick_ = now;
    pass_reads_ = s.reads_started;
    blocked_since_ = -1;
    ++passes_;
    ++stats_.passes;
}

Verdict Barrier::Step(int32_t frame, int64_t now, bool light) {
    const Sample s = probe_.Read();
    if (phase_ == Phase::Idle || frame != cur_) {
        const int32_t prev = cur_;
        cur_ = frame;
        start_us_ = now;
        passes_ = 0;
        ticker_blocked_ = false;
        blocked_since_ = -1;
        early_ = false;
        ++stats_.boundaries;
        const bool io = s.reads_started != base_.reads_started || s.io_wakes != base_.io_wakes || s.busy_io > 0 ||
                        s.reads_in_flight > 0;
        const bool moved = io || s.wakes != base_.wakes || s.busy > 0 || s.reads_done != base_.reads_done;
        active_ = force_ || moved;
        need_pass_ = cfg_.ticker_pass && s.tickers > 0 && (io || force_ || cfg_.pass_every_frame);
        // Fast gate, light boundary: player 2's read right after player 1's, nothing moved since that release (which
        // settled and ran the pass): go at once.
        if (cfg_.fast && light && !force_ && !moved && prev != INT32_MIN && frame == prev + 1 &&
            released_us_ != INT64_MIN && now - released_us_ < cfg_.light_gap_us) {
            ++stats_.light;
            phase_ = Phase::Settle;
            return Open(s, now, false);
        }
        force_ = false;
        if (active_)
            ++stats_.gated;
        key_ = KeyOf(s);
        // Fast gate, early pass: no file I/O since the previous release and no worker running, so no read waits to
        // be seen complete by the pass: kick it now. The settle after it covers a worker signalled just before the
        // boundary; worker activity after the kick gets a normal pass of its own (AfterPass).
        if (cfg_.fast && need_pass_ && !io && s.busy == 0 && s.reads_done == base_.reads_done) {
            StartPass(s, now);
            early_ = true;
            pass_key_ = key_;
            ++stats_.early_passes;
            quiet_since_ = now - cfg_.settle_us; // the Pass phase may end as soon as the ticker finished its pass
            return Verdict::Hold;
        }
        // Even with nothing moving: settle once (a worker signalled just before the boundary is not awake yet).
        phase_ = Phase::Settle;
        quiet_since_ = now;
        return Verdict::Hold;
    }
    const int64_t cap = degraded_ ? cfg_.degraded_wait_us : cfg_.max_wait_us;
    if (now - start_us_ >= cap)
        return Open(s, now, true);

    // Still moving: any worker running, a read in flight, or a counter changed since the last look.
    const Key k = KeyOf(s);
    if (s.busy > 0 || s.reads_in_flight > 0 || !(k == key_)) {
        if (k.started != key_.started || k.io_wakes != key_.io_wakes || s.busy_io > 0 || s.reads_in_flight > 0)
            need_pass_ = cfg_.ticker_pass && s.tickers > 0;
        if (!active_) {
            active_ = true;
            ++stats_.gated;
        }
        key_ = k;
        quiet_since_ = now;
        return Verdict::Hold;
    }
    if (now - quiet_since_ < cfg_.settle_us)
        return Verdict::Hold;

    // Quiet for settle_us.
    switch (phase_) {
    case Phase::Settle:
        if (!need_pass_)
            return Open(s, now, false);
        StartPass(s, now);
        return Verdict::Hold;
    case Phase::Pass: {
        bool asleep = false, blocked = false, running = false;
        const uint32_t n = std::min<uint32_t>(s.tickers, uint32_t(kMaxTickers));
        for (uint32_t i = 0; i < n; ++i) {
            const TickerState& t = s.ticker[i];
            if (t.passed_gen >= target_)
                continue;
            if (t.asleep)
                asleep = true;
            else if (t.blocked)
                blocked = true;
            else
                running = true;
        }
        if (!asleep && !blocked && !running) {
            // Every ticker finished a pass that started after the kick: quiet once more, then go.
            phase_ = Phase::AfterPass;
            quiet_since_ = now;
            return Verdict::Hold;
        }
        if (asleep && now - last_kick_ >= cfg_.kick_every_us) {
            probe_.Kick(); // it went back to sleep before the kick reached it, or ran a pass started earlier
            ++stats_.kicks;
            last_kick_ = now;
        }
        if (blocked && !asleep && !running) {
            // Stuck mid-pass in a wait (likely on the main thread, which is held here): give the pass up.
            if (blocked_since_ < 0) {
                blocked_since_ = now;
            } else if (now - blocked_since_ >= cfg_.settle_us) {
                ticker_blocked_ = true;
                ++stats_.ticker_blocked;
                return Open(s, now, false);
            }
        } else {
            blocked_since_ = -1;
        }
        return Verdict::Hold;
    }
    case Phase::AfterPass:
        if (early_ && !(KeyOf(s) == pass_key_) && int(passes_) < cfg_.max_passes) {
            // A worker moved after the early kick (it may have queued a request the pass did not see yet): now quiet
            // for settle_us, so a normal pass, then settle again.
            early_ = false;
            StartPass(s, now);
            return Verdict::Hold;
        }
        if (s.reads_started != pass_reads_ && int(passes_) < cfg_.max_passes) {
            early_ = false;
            StartPass(s, now); // the pass started more reads: they need a pass of their own
            return Verdict::Hold;
        }
        return Open(s, now, false);
    case Phase::Idle:
        break;
    }
    return Open(s, now, false);
}

Verdict Barrier::Open(const Sample& s, int64_t now, bool timed_out) {
    Release r;
    r.frame = cur_;
    r.fp.reads = uint32_t(s.reads_done - base_.reads_done);
    r.fp.bytes = s.bytes_done - base_.bytes_done;
    r.fp.mix = s.read_mix - base_.read_mix;
    r.fp.order = probe_.OrderHash(base_.reads_done, s.reads_done);
    r.waited_us = now - start_us_;
    r.gated = active_;
    r.timed_out = timed_out;
    r.passes = passes_;
    r.ticker_blocked = ticker_blocked_;
    r.total_reads = s.reads_done;
    if (timed_out) {
        r.busy_slot = s.busy_slot;
        r.in_flight = s.reads_in_flight > 0;
        ++stats_.timeouts;
        ++consecutive_timeouts_;
        clean_ = 0;
        if (!degraded_ && consecutive_timeouts_ >= cfg_.degrade_after) {
            degraded_ = true;
            ++stats_.degraded_entries;
        }
    } else {
        consecutive_timeouts_ = 0;
        if (degraded_ && ++clean_ >= cfg_.recover_after) {
            degraded_ = false;
            clean_ = 0;
        }
    }
    stats_.total_wait_us += r.waited_us;
    if (r.waited_us > stats_.max_wait_us) {
        stats_.max_wait_us = r.waited_us;
        stats_.max_wait_frame = cur_;
    }
    prev_base_ = base_;
    base_ = s;
    last_ = r;
    phase_ = Phase::Idle;
    released_us_ = now;
    return Verdict::Proceed;
}

void Barrier::Reopen() {
    base_ = prev_base_;
    force_ = true;
    phase_ = Phase::Idle;
}

// ------------------------------------------------------------------------------------------------- exchange

namespace {

constexpr uint8_t kTypeReports = 1;
constexpr size_t kHeaderBytes = 2 + 1 + 1 + 8 + 1;
constexpr size_t kEntryBytes = 4 + 4 + 8 + 8 + 8 + 1;

void Put(uint8_t*& p, uint64_t v, int bytes) {
    for (int i = 0; i < bytes; ++i)
        *p++ = uint8_t(v >> (8 * i));
}

uint64_t Get(const uint8_t*& p, int bytes) {
    uint64_t v = 0;
    for (int i = 0; i < bytes; ++i)
        v |= uint64_t(*p++) << (8 * i);
    return v;
}

std::string Describe(const Fingerprint& f) {
    return std::to_string(f.reads) + " reads / " + std::to_string(f.bytes) + " bytes";
}

} // namespace

bool IsLoadPacket(const uint8_t* p, size_t n) {
    return p != nullptr && n >= 2 && p[0] == 'J' && p[1] == 'L';
}

size_t EncodeReports(uint64_t nonce, std::span<const FrameReport> reports, uint8_t* buf, size_t cap) {
    if (reports.size() > kReportsPerPacket)
        return 0;
    const size_t need = kHeaderBytes + reports.size() * kEntryBytes;
    if (buf == nullptr || cap < need)
        return 0;
    uint8_t* p = buf;
    *p++ = 'J';
    *p++ = 'L';
    *p++ = kLoadVersion;
    *p++ = kTypeReports;
    Put(p, nonce, 8);
    *p++ = uint8_t(reports.size());
    for (const FrameReport& r : reports) {
        Put(p, uint32_t(r.frame), 4);
        Put(p, r.fp.reads, 4);
        Put(p, r.fp.bytes, 8);
        Put(p, r.fp.mix, 8);
        Put(p, r.fp.order, 8);
        *p++ = r.flags;
    }
    return need;
}

bool DecodeReports(std::span<const uint8_t> data, uint64_t& nonce, std::vector<FrameReport>& out) {
    out.clear();
    if (data.size() < kHeaderBytes || !IsLoadPacket(data.data(), data.size()) || data[2] != kLoadVersion ||
        data[3] != kTypeReports)
        return false;
    const uint8_t* p = data.data() + 4;
    nonce = Get(p, 8);
    const size_t count = *p++;
    if (count > kReportsPerPacket || data.size() != kHeaderBytes + count * kEntryBytes)
        return false;
    for (size_t i = 0; i < count; ++i) {
        FrameReport r;
        r.frame = int32_t(uint32_t(Get(p, 4)));
        r.fp.reads = uint32_t(Get(p, 4));
        r.fp.bytes = Get(p, 8);
        r.fp.mix = Get(p, 8);
        r.fp.order = Get(p, 8);
        r.flags = *p++;
        out.push_back(r);
    }
    return true;
}

Exchange::Exchange(ExchangeConfig cfg, Netcore::Transport& transport, LogFn log)
    : cfg_(cfg), tr_(transport), log_(std::move(log)) {}

void Exchange::Send(int64_t now_us) {
    if (local_.empty())
        return;
    std::array<FrameReport, kReportsPerPacket> batch{};
    size_t n = 0;
    for (auto it = local_.rbegin(); it != local_.rend() && n < kReportsPerPacket; ++it)
        batch[n++] = it->second;
    std::array<uint8_t, kHeaderBytes + kReportsPerPacket * kEntryBytes> buf{};
    const size_t len = EncodeReports(cfg_.nonce, std::span<const FrameReport>(batch.data(), n), buf.data(),
                                     buf.size());
    if (len == 0)
        return;
    tr_.Send(cfg_.peer_address, std::span<const uint8_t>(buf.data(), len));
    ++stats_.packets_sent;
    last_send_us_ = now_us;
}

void Exchange::Report(const FrameReport& r, int64_t now_us) {
    local_[r.frame] = r;
    Send(now_us);
    Compare();
}

void Exchange::Poll(int64_t now_us) {
    if (!local_.empty() && now_us - last_send_us_ >= int64_t(cfg_.resend_ms) * 1000)
        Send(now_us);
}

void Exchange::OnPacket(const uint8_t* p, size_t n, int64_t now_us) {
    (void)now_us;
    uint64_t nonce = 0;
    std::vector<FrameReport> in;
    if (!DecodeReports(std::span<const uint8_t>(p, n), nonce, in) || nonce != cfg_.nonce) {
        ++stats_.rejects;
        return;
    }
    for (const FrameReport& r : in) {
        if (r.frame <= compared_upto_)
            continue;
        remote_[r.frame] = r;
        ++stats_.entries_received;
    }
    Compare();
}

const FrameReport* Exchange::Remote(int32_t frame) const {
    const auto it = remote_.find(frame);
    return it == remote_.end() ? nullptr : &it->second;
}

void Exchange::Compare() {
    if (local_.empty() || remote_.empty())
        return;
    const int64_t lim = int64_t(std::min(local_.rbegin()->first, remote_.rbegin()->first)) - kCompareLag;
    for (auto it = local_.upper_bound(compared_upto_); it != local_.end() && int64_t(it->first) <= lim; ++it) {
        const int32_t f = it->first;
        compared_upto_ = f;
        const auto rit = remote_.find(f);
        if (rit == remote_.end()) {
            ++stats_.missing;
            continue;
        }
        ++stats_.compared;
        const Fingerprint& a = it->second.fp;
        const Fingerprint& b = rit->second.fp;
        if (a == b) {
            ++stats_.matched;
            continue;
        }
        if (a.SameSet(b)) {
            ++stats_.order_only;
            if (stats_.first_order_frame < 0) {
                stats_.first_order_frame = f;
                if (log_)
                    log_(false, "load sync: frame " + std::to_string(f) +
                                    ": same reads as the other PC but finished in another order (" + Describe(a) +
                                    "); logged once");
            }
            continue;
        }
        ++stats_.mismatched;
        stats_.last_mismatch_frame = f;
        const bool first = stats_.first_mismatch_frame < 0;
        if (first)
            stats_.first_mismatch_frame = f;
        const uint64_t k = stats_.mismatched;
        if (log_ && (k <= uint64_t(cfg_.log_mismatches) + 1 || k % 100 == 0)) {
            std::string msg = "load sync: frame " + std::to_string(f) + ": load progress differs: here " +
                              Describe(a) + ", other PC " + Describe(b);
            if (first)
                msg += " (first difference)";
            else
                msg += " (" + std::to_string(k) + " frames so far)";
            if ((it->second.flags | rit->second.flags) & 1)
                msg += "; a barrier timed out on this frame";
            log_(true, msg);
        }
    }
    // Keep a short tail only.
    const int64_t keep_from = int64_t(compared_upto_) - 64; // 64-bit: compared_upto_ starts at INT32_MIN
    while (!local_.empty() && int64_t(local_.begin()->first) < keep_from)
        local_.erase(local_.begin());
    while (!remote_.empty() && int64_t(remote_.begin()->first) < keep_from)
        remote_.erase(remote_.begin());
}

Agree Decide(const FrameReport& local, const FrameReport* remote) {
    if (remote == nullptr)
        return Agree::Wait;
    if (remote->fp.reads > local.fp.reads)
        return Agree::CatchUp;
    return Agree::Go;
}

// ------------------------------------------------------------------------------------------------- configuration

namespace {

long ToLong(const char* v, long fallback) {
    if (v == nullptr || *v == '\0')
        return fallback;
    char* end = nullptr;
    const long x = std::strtol(v, &end, 10);
    return end == v ? fallback : x;
}

} // namespace

Config ConfigFromEnv(const GetEnvFn& getenv_fn) {
    Config c;
    const auto get = [&](const char* name) -> const char* { return getenv_fn ? getenv_fn(name) : nullptr; };
    const char* np = get("JSTARS_NETPLAY");
    if (np == nullptr || *np == '\0' || std::strcmp(np, "0") == 0)
        return c;
    c.mode = int(std::clamp<long>(ToLong(get("JSTARS_NETPLAY_LOAD_SYNC"), 1), 0, 2));
    if (c.mode == 0)
        return c;
    c.barrier.settle_us = std::clamp<long>(ToLong(get("JSTARS_NETPLAY_LOAD_SETTLE_US"), 1000), 50, 100000);
    c.barrier.max_wait_us = int64_t(std::clamp<long>(ToLong(get("JSTARS_NETPLAY_LOAD_MAX_MS"), 500), 1, 10000)) * 1000;
    c.barrier.degraded_wait_us = std::min<int64_t>(20000, c.barrier.max_wait_us);
    // 2 (default): a ticker pass at every boundary; 1: only after file I/O; 0: never.
    const long tick = std::clamp<long>(ToLong(get("JSTARS_NETPLAY_LOAD_TICK"), 2), 0, 2);
    c.barrier.ticker_pass = tick > 0;
    c.barrier.pass_every_frame = tick == 2;
    if (const char* w = get("JSTARS_NETPLAY_LOAD_WORKERS"); w != nullptr)
        c.workers = w;
    if (const char* t = get("JSTARS_NETPLAY_LOAD_TICKERS"); t != nullptr)
        c.tickers = t;
    c.strict_wait_ms = int(std::clamp<long>(ToLong(get("JSTARS_NETPLAY_LOAD_STRICT_MS"), 1000), 0, 60000));
    // 1 (default): light boundaries and early passes (load_sync.h); 0: the full gate on every boundary.
    c.barrier.fast = ToLong(get("JSTARS_NETPLAY_LOAD_FAST"), 1) != 0;
    return c;
}

// ------------------------------------------------------------------------------------------------- process-wide

namespace {

struct GlobalState {
    Config cfg;
    std::vector<NameRule> rules;
    Tracker tracker;
};

GlobalState* MakeGlobal() {
    const Config c = ConfigFromEnv([](const char* n) -> const char* { return std::getenv(n); });
    if (c.mode == 0)
        return nullptr;
    auto* g = new GlobalState(); // lives as long as the process (threads may exit during shutdown)
    g->cfg = c;
    g->rules = ParseRules(c.workers, c.tickers);
    return g;
}

// Constant-initialised (null) before any dynamic initialiser runs; set by the g_hooks_on initialiser below at
// process start and, once more, by ReloadFromEnv() (the replay player sets the recorded switches in main()).
std::atomic<GlobalState*> g_global{nullptr};
std::atomic<int> g_registered{0}; // threads ever tracked (ReloadFromEnv refuses after the first)

GlobalState* G() {
    return g_global.load(std::memory_order_acquire);
}

GlobalState* InitGlobal() {
    GlobalState* g = MakeGlobal();
    g_global.store(g, std::memory_order_release);
    return g;
}

// The calling thread's tracker slot; the destructor runs when the host thread exits.
struct ThreadSlot {
    int slot = -1;
    ~ThreadSlot() {
        if (slot >= 0) {
            if (GlobalState* g = G())
                g->tracker.Unregister(slot);
            slot = -1;
        }
    }
};
thread_local ThreadSlot tl_slot;

} // namespace

std::atomic<bool> g_hooks_on{InitGlobal() != nullptr};

bool ReloadFromEnv() {
    if (g_registered.load(std::memory_order_acquire) != 0) {
        return false; // threads already feed the old tracker
    }
    // The old state is not freed: a hook may still hold it (it lives as long as the process anyway).
    GlobalState* g = InitGlobal();
    g_hooks_on.store(g != nullptr, std::memory_order_release);
    return true;
}

Tracker* GlobalTracker() {
    GlobalState* g = G();
    return g != nullptr ? &g->tracker : nullptr;
}

const Config& GlobalConfig() {
    static const Config off{};
    GlobalState* g = G();
    return g != nullptr ? g->cfg : off;
}

void HookThreadStart(const char* name) {
    GlobalState* g = G();
    if (g == nullptr || name == nullptr || tl_slot.slot >= 0)
        return;
    const Role role = Classify(g->rules, name);
    if (role != Role::None) {
        tl_slot.slot = g->tracker.Register(role, name);
        g_registered.fetch_add(1, std::memory_order_acq_rel);
    }
}

void HookWaitBegin(bool sleep) {
    if (const int s = tl_slot.slot; s >= 0)
        G()->tracker.WaitBegin(s, sleep);
}

void HookWaitEnd(bool sleep) {
    if (const int s = tl_slot.slot; s >= 0)
        G()->tracker.WaitEnd(s, sleep);
}

void HookReadBegin() {
    if (GlobalState* g = G())
        g->tracker.ReadBegin();
}

void HookReadEnd(uint64_t bytes) {
    if (GlobalState* g = G())
        g->tracker.ReadEnd(bytes);
}

uint64_t HookTickerSleepBegin() {
    if (const int s = tl_slot.slot; s >= 0)
        return G()->tracker.TickerSleepBegin(s);
    return 0;
}

bool HookTickerKicked(uint64_t token) {
    GlobalState* g = G();
    return g != nullptr && g->tracker.TickerKicked(token);
}

} // namespace JStars::Net::LoadSync
