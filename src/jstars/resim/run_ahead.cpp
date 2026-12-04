// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "jstars/resim/run_ahead.h"

#include "jstars/net/audio_gate.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string_view>

namespace JStars::Resim::RunAhead {

using Netcore::Frame;
using Netcore::kNoFrame;
using Netcore::Request;
using Netcore::RequestKind;

// ---------------------------------------------------------------------------------------------------- options

Options ParseOptions(const char* runahead, const char* det_time, const char* audio, const char* file_reads,
                     const char* budget_ms, const char* red_zone) {
    Options o;
    if (red_zone != nullptr && (red_zone[0] == '0' || red_zone[0] == '1')) {
        o.red_zone = red_zone[0] - '0';
    }
    if (runahead != nullptr && *runahead != '\0') {
        const long n = std::strtol(runahead, nullptr, 10);
        o.depth = int(std::clamp<long>(n, 0, kMaxDepth));
    }
    if (det_time != nullptr && det_time[0] == '0') {
        o.det_time = false;
    }
    if (audio != nullptr && std::string_view(audio) == "free") {
        o.free_audio = true;
    }
    if (file_reads != nullptr && std::string_view(file_reads) == "rewind") {
        o.rewind_file_reads = true;
    }
    if (budget_ms != nullptr && *budget_ms != '\0') {
        const double v = std::strtod(budget_ms, nullptr);
        if (v > 0) {
            o.budget_ms = std::clamp(v, 20.0, 200.0);
        }
    }
    return o;
}

Gate Decide(const Options& o, bool enhanced, bool netplay, bool synctest, bool fight_state) {
    if (o.depth <= 0) {
        return Gate::NotSet;
    }
    if (!enhanced) {
        return Gate::BaseMode;
    }
    if (netplay) {
        return Gate::Netplay;
    }
    if (synctest) {
        return Gate::Synctest;
    }
    if (!fight_state) {
        return Gate::NoFightState;
    }
    return Gate::On;
}

const char* RedZoneWhy() {
    return "the snapshot's page protection faults on every guest thread, and a Windows exception frame overwrites "
           "the System V red zone below rsp";
}

bool WantRedZone(const Options& o, bool dirty_hint) {
    return o.red_zone == 1 || (o.red_zone < 0 && dirty_hint);
}

bool ConfigureAudio(const Options& o) {
    if (o.free_audio) {
        return false;
    }
    Net::AudioGate::Configure(true, Net::AudioGate::Config{});
    return true;
}

AudioCheck CheckAudio(const Options& o, bool gate_on) {
    if (o.free_audio) {
        return AudioCheck::Free;
    }
    return gate_on ? AudioCheck::Paced : AudioCheck::GateOff;
}

const char* AudioCheckText(AudioCheck a) {
    switch (a) {
    case AudioCheck::Paced:
        return "frame-paced";
    case AudioCheck::Free:
        return "FREE (JSTARS_RUNAHEAD_AUDIO=free: sound repeats; latency tests only)";
    case AudioCheck::GateOff:
        return "frame-paced audio gate is OFF: run-ahead does not engage (sound would repeat and CRI's audio "
               "threads would run against rewound memory)";
    }
    return "?";
}

std::string MissingParked(std::span<const std::string> registered) {
    std::string out;
    for (const char* need : kMustPark) {
        bool found = false;
        for (const auto& r : registered) {
            if (r == need) {
                found = true;
                break;
            }
        }
        if (!found) {
            out += out.empty() ? "" : ", ";
            out += need;
        }
    }
    return out;
}

const char* GateText(Gate g) {
    switch (g) {
    case Gate::On:
        return "on";
    case Gate::NotSet:
        return "off (JSTARS_RUNAHEAD not set)";
    case Gate::BaseMode:
        return "off (Base mode: run-ahead is an Enhanced feature)";
    case Gate::Netplay:
        return "off (netplay: offline only for now)";
    case Gate::Synctest:
        return "off (the synctest is on)";
    case Gate::NoFightState:
        return "off (no fight-state region list: set JSTARS_FIGHTSTATE)";
    }
    return "off";
}

const char* PhaseName(FramePhase p) {
    switch (p) {
    case FramePhase::Live:
        return "live";
    case FramePhase::Hidden:
        return "hidden";
    case FramePhase::Speculative:
        return "speculative";
    case FramePhase::Shown:
        return "shown";
    }
    return "?";
}

// ---------------------------------------------------------------------------------------------------- flags

namespace {
std::atomic<bool> g_speculative{false};
std::atomic<uint32_t> g_chain_mask{0};
std::array<std::atomic<uint64_t>, size_t(HostEffect::Count)> g_effect_counts{};
std::mutex g_held_mutex;
std::vector<std::function<void()>> g_held;
} // namespace

namespace Detail {
std::atomic<bool> g_chain_open{false};

void NoteSlow(HostEffect e) {
    const auto i = size_t(e);
    if (i >= size_t(HostEffect::Count)) {
        return;
    }
    g_chain_mask.fetch_or(1u << i, std::memory_order_relaxed);
    g_effect_counts[i].fetch_add(1, std::memory_order_relaxed);
}
} // namespace Detail

bool Speculative() {
    return g_speculative.load(std::memory_order_acquire);
}

void SetSpeculative(bool on) {
    g_speculative.store(on, std::memory_order_release);
}

void OpenChain() {
    g_chain_mask.store(0, std::memory_order_relaxed);
    Detail::g_chain_open.store(true, std::memory_order_release);
}

uint32_t CloseChain() {
    Detail::g_chain_open.store(false, std::memory_order_release);
    return g_chain_mask.exchange(0, std::memory_order_acq_rel);
}

bool ChainOpen() {
    return Detail::g_chain_open.load(std::memory_order_acquire);
}

uint64_t HostEffectCount(HostEffect e) {
    const auto i = size_t(e);
    return i < size_t(HostEffect::Count) ? g_effect_counts[i].load(std::memory_order_relaxed) : 0;
}

const char* HostEffectName(HostEffect e) {
    switch (e) {
    case HostEffect::SeqFileRead:
        return "sequential file read";
    case HostEffect::FileWrite:
        return "file write";
    case HostEffect::RelativeSeek:
        return "relative file seek";
    default:
        return "?";
    }
}

void HoldEffect(std::function<void()> run) {
    if (!run) {
        return;
    }
    std::scoped_lock lock{g_held_mutex};
    g_held.push_back(std::move(run));
}

size_t RunHeld() {
    std::vector<std::function<void()>> todo;
    {
        std::scoped_lock lock{g_held_mutex};
        todo.swap(g_held);
    }
    for (auto& fn : todo) {
        fn(); // outside the lock: the effect may be an HLE call that holds again (it is not speculative now)
    }
    return todo.size();
}

size_t DropHeld() {
    std::scoped_lock lock{g_held_mutex};
    const size_t n = g_held.size();
    g_held.clear();
    return n;
}

size_t HeldCount() {
    std::scoped_lock lock{g_held_mutex};
    return g_held.size();
}

// ---------------------------------------------------------------------------------------------------- schedule

Scheduler::Scheduler(int depth) : depth_(std::clamp(depth, 1, kMaxDepth)) {}

void Scheduler::Start(Frame first) {
    started_ = true;
    done_ = false;
    in_chain_ = false;
    after_real_ = false;
    k_ = 0;
    commit_next_ = false;
    stop_ = Stop::None;
    g_ = first;
    fmax_ = first - 1;
    base_ = kNoFrame;
    end_text_.clear();
}

void Scheduler::RequestStop(StopKind how) {
    if (how == StopKind::Commit) {
        stop_ = Stop::Commit; // a commit (load unsafe) wins over a catch-up
    } else if (stop_ == Stop::None) {
        stop_ = Stop::CatchUp;
    }
}

bool Scheduler::AtChainEnd() const {
    return started_ && !done_ && in_chain_ && (k_ >= depth_ || stop_ != Stop::None || commit_next_);
}

void Scheduler::CommitChain() {
    if (in_chain_) {
        commit_next_ = true;
    }
}

void Scheduler::Abort(const std::string& reason) {
    end_text_ = reason;
    done_ = true;
}

void Scheduler::Emit(std::vector<Request>& out, Frame f, FramePhase p) {
    Request q;
    q.kind = RequestKind::Advance;
    q.resim = !Flags(p).effects; // InResim(): no sound, no rumble
    q.num_players = 1;
    q.frame = f;
    out.push_back(q);
    last_phase_ = p;
    last_frame_ = f;
    fmax_ = std::max(fmax_, f);
    g_ = f + 1;
    ++stats_.frames;
    if (Flags(p).speculative) {
        ++stats_.spec_frames;
        if (p == FramePhase::Shown) {
            ++stats_.shown_frames;
        }
    } else {
        ++stats_.real_frames;
        if (p == FramePhase::Live) {
            ++stats_.live_frames;
        }
    }
}

void Scheduler::Real(std::vector<Request>& out, Frame f) {
    const FramePhase p = f > fmax_ ? FramePhase::Live : FramePhase::Hidden;
    Emit(out, f, p);
    after_real_ = true;
    if (stop_ != Stop::None && p == FramePhase::Live) {
        done_ = true; // the real timeline caught up with the screen: normal play from the next frame on
        ++stats_.stops;
    }
}

RequestSource::Kind Scheduler::Next(const Netcore::Input8&, std::vector<Request>& out) {
    last_saved_ = last_loaded_ = last_committed_ = false;
    if (!started_ || done_) {
        if (end_text_.empty()) {
            end_text_ = "run-ahead is not running";
        }
        return Kind::Ended;
    }
    if (in_chain_) {
        if (!AtChainEnd()) {
            const FramePhase p = g_ > fmax_ ? FramePhase::Shown : FramePhase::Speculative;
            Emit(out, g_, p);
            ++k_;
            return Kind::Requests;
        }
        // Chain end: back to the saved real frame, or keep what the chain did.
        in_chain_ = false;
        k_ = 0;
        if (commit_next_ || stop_ == Stop::Commit) {
            commit_next_ = false;
            last_committed_ = true;
            ++stats_.commits;
            Real(out, g_);
            return Kind::Requests;
        }
        Request l;
        l.kind = RequestKind::Load;
        l.slot = 0;
        l.frame = base_;
        out.push_back(l);
        last_loaded_ = true;
        ++stats_.loads;
        g_ = base_;
        Real(out, g_);
        return Kind::Requests;
    }
    if (after_real_ && stop_ == Stop::None) {
        // The guest is right after a real frame: save it, then run ahead from it.
        Request s;
        s.kind = RequestKind::Save;
        s.slot = 0;
        s.frame = g_;
        out.push_back(s);
        last_saved_ = true;
        ++stats_.saves;
        base_ = g_;
        in_chain_ = true;
        k_ = 1;
        after_real_ = false;
        Emit(out, g_, g_ > fmax_ ? FramePhase::Shown : FramePhase::Speculative);
        return Kind::Requests;
    }
    Real(out, g_);
    return Kind::Requests;
}

// ---------------------------------------------------------------------------------------------------- boundary

bool BoundaryRule::OnRead(uint64_t thread, int32_t handle) {
    if (!have_main_) {
        have_main_ = true;
        main_ = thread;
        lead_ = handle;
    }
    return thread == main_ && handle == lead_;
}

// ---------------------------------------------------------------------------------------------------- input latch

InputLatch::Slot* InputLatch::Find(int32_t handle, bool make) {
    for (auto& s : slots_) {
        if (s.used && s.handle == handle) {
            return &s;
        }
    }
    if (!make) {
        return nullptr;
    }
    for (auto& s : slots_) {
        if (!s.used) {
            s.used = true;
            s.handle = handle;
            s.bytes.clear();
            return &s;
        }
    }
    return nullptr;
}

const InputLatch::Slot* InputLatch::Find(int32_t handle) const {
    for (const auto& s : slots_) {
        if (s.used && s.handle == handle) {
            return &s;
        }
    }
    return nullptr;
}

void InputLatch::Record(int32_t handle, const uint8_t* samples, int count, size_t stride, size_t input_bytes) {
    if (samples == nullptr || count <= 0 || input_bytes == 0 || input_bytes > stride) {
        return;
    }
    Slot* s = Find(handle, true);
    if (s == nullptr) {
        return;
    }
    const uint8_t* newest = samples + size_t(count - 1) * stride;
    s->bytes.assign(newest, newest + input_bytes);
}

bool InputLatch::Apply(int32_t handle, uint8_t* samples, int count, size_t stride) const {
    const Slot* s = Find(handle);
    if (s == nullptr || s->bytes.empty() || samples == nullptr || count <= 0 || s->bytes.size() > stride) {
        return false;
    }
    for (int i = 0; i < count; ++i) {
        std::memcpy(samples + size_t(i) * stride, s->bytes.data(), s->bytes.size());
    }
    return true;
}

bool InputLatch::Has(int32_t handle) const {
    const Slot* s = Find(handle);
    return s != nullptr && !s->bytes.empty();
}

void InputLatch::Clear() {
    for (auto& s : slots_) {
        s = Slot{};
    }
}

// ---------------------------------------------------------------------------------------------------- budget

BudgetGuard::BudgetGuard(const Options& o)
    : budget_ms_(o.budget_ms), window_(std::max(1, o.budget_window)), over_max_(std::max(1, o.budget_over)),
      streak_max_(std::max(1, o.budget_streak)), warmup_(std::max(0, o.budget_warmup)) {
    skip_ = warmup_;
}

void BudgetGuard::Restart() {
    recent_.clear();
    over_in_window_ = 0;
    streak_ = 0;
    skip_ = warmup_;
}

bool BudgetGuard::Add(double frame_ms) {
    if (tripped_) {
        return false;
    }
    if (skip_ > 0) {
        --skip_;
        return false;
    }
    ++judged_;
    const bool over = frame_ms > budget_ms_;
    if (over) {
        ++over_total_;
        ++over_in_window_;
        ++streak_;
    } else {
        streak_ = 0;
    }
    recent_.push_back(over);
    if (int(recent_.size()) > window_) {
        if (recent_.front()) {
            --over_in_window_;
        }
        recent_.pop_front();
    }
    if (streak_ >= streak_max_) {
        why_ = std::to_string(streak_) + " displayed frames in a row took longer than " +
               std::to_string(int(budget_ms_)) + " ms";
    } else if (over_in_window_ >= over_max_) {
        why_ = std::to_string(over_in_window_) + " of the last " + std::to_string(recent_.size()) +
               " displayed frames took longer than " + std::to_string(int(budget_ms_)) + " ms";
    } else {
        return false;
    }
    tripped_ = true;
    return true;
}

} // namespace JStars::Resim::RunAhead
