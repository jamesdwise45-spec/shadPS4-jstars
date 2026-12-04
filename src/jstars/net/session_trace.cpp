// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "session_trace.h"

#include <algorithm>
#include <cstdio>

namespace JStars::Net::Trace {

using Netcore::Frame;
using Netcore::kNoFrame;

namespace {
constexpr int kRewindLinesPerSecond = 10;
constexpr uint64_t kMaxHitchLines = 500;

std::string Hex8(uint8_t v) {
    char b[8];
    std::snprintf(b, sizeof b, "0x%02x", v);
    return b;
}
} // namespace

bool Session::Open(const Config& c, int64_t now_us, std::string* err) {
    std::lock_guard lk(m_);
    if (open_) {
        return true;
    }
    cfg_ = c;
    cfg_.check_every = std::max(cfg_.check_every, 1);
    cfg_.header.check_every = uint32_t(cfg_.check_every);
    cfg_.header.frame_flags |= Replay::kFrameFlagPredicting; // Ran() keeps the phase of every first run
    hitch_ = Events::HitchMeter(cfg_.hitch_ms);
    t0_us_ = now_us;
    last_net_us_ = now_us;
    std::string e1, e2;
    const bool r = cfg_.replay && writer_.Open(cfg_.dir, cfg_.header, cfg_.writer, &e1);
    const bool l = cfg_.log && log_.Open(cfg_.dir, cfg_.events, &e2);
    open_ = r || l;
    if (!open_) {
        if (err != nullptr) {
            *err = !e1.empty() ? e1 : !e2.empty() ? e2 : std::string("nothing to record");
        }
        return false;
    }
    if (err != nullptr && (!e1.empty() || !e2.empty())) {
        *err = !e1.empty() ? e1 : e2; // one of the two is missing: said, but the other one runs
    }
    const Replay::Header& h = cfg_.header;
    log_.Write(0, -1, "session",
               Events::Json()
                   .Hex("session_id", h.session_id)
                   .Str("side", h.side)
                   .Int("local_player", h.local_player + 1)
                   .Bool("netplay", h.netplay != 0)
                   .Str("build", h.build_label)
                   .Str("mode", h.mode)
                   .Str("title", h.title)
                   .Int("game_version", h.game_version)
                   .Int("window", h.window)
                   .Str("created", h.created)
                   .Bool("replay", r)
                   .Int("check_every", cfg_.check_every),
               true);
    log_.Write(0, -1, "settings",
               Events::Json()
                   .Str("config", h.config_text)
                   .Hex("config_digest", h.config_digest)
                   .Str("det", h.det)
                   .Int("epoch_s", static_cast<long long>(h.epoch_us / 1'000'000))
                   .Str("fightstate", h.fightstate)
                   .Str("env", Replay::EnvText(h.env)),
               true);
    return true;
}

bool Session::On() const {
    std::lock_guard lk(m_);
    return open_ && !ended_;
}

bool Session::Ended() const {
    std::lock_guard lk(m_);
    return ended_;
}

std::string Session::ReplayPath() const {
    return writer_.Finished() ? writer_.FinalPath() : writer_.PartPath();
}

void Session::Ran(Frame f, const Netcore::InputFrame& in, bool rerun, const Replay::LocalRaw* local, int reader,
                  bool predicting) {
    std::lock_guard lk(m_);
    if (!open_ || ended_ || f < 0) {
        return;
    }
    Slot& s = At(f);
    const bool known = s.frame == f;
    if (!known) {
        s = Slot{};
        s.frame = f;
        s.first = in;
        s.reader = int8_t(reader < 0 ? -1 : reader > 1 ? 2 : reader);
        s.predicting = predicting;
        if (local != nullptr) {
            s.has_local = true;
            s.local = *local;
        }
    } else if (!rerun && local != nullptr && !s.has_local) {
        s.has_local = true;
        s.local = *local;
    }
    if (pending_active_) {
        // The re-run after a rewind: the first frame whose inputs changed is the misprediction (the rewind target is
        // the newest save at or before it, so it can be earlier).
        if (rerun && f >= pending_.to && f <= pending_.from && pending_.cause == 0 && known) {
            for (int p = 0; p < Replay::kPlayers; ++p) {
                const uint8_t d = Replay::DiffFields(s.last[size_t(p)], in[size_t(p)]);
                if (d != 0) {
                    pending_.player = uint8_t(p);
                    pending_.fields = d;
                    pending_.wrong = f;
                    pending_.cause = uint8_t(Replay::RewindCause::Misprediction);
                    pending_old_ = s.last[size_t(p)];
                    pending_new_ = in[size_t(p)];
                    break;
                }
            }
        }
        if (!rerun || f >= pending_.from) {
            FinishRewind();
        }
    }
    s.last = in;
}

void Session::FinishRewind() {
    if (!pending_active_) {
        return;
    }
    pending_active_ = false;
    const Replay::RewindRec& r = pending_;
    writer_.AddRewind(r);
    // At most kRewindLinesPerSecond lines a second; the rest are counted in the next net line.
    if (rewind_lines_ >= kRewindLinesPerSecond) {
        ++rewinds_unlogged_;
        return;
    }
    ++rewind_lines_;
    Events::Json j;
    j.Int("from", r.from).Int("to", r.to).Int("depth", r.depth);
    if (r.cause == uint8_t(Replay::RewindCause::Misprediction)) {
        j.Str("cause", "misprediction").Int("player", r.player + 1).Int("wrong_frame", r.wrong);
        j.Str("fields", Replay::FieldNames(r.fields));
        if (r.fields & Replay::kFieldButtons) {
            char b[48];
            std::snprintf(b, sizeof b, "0x%04x->0x%04x", pending_old_.buttons, pending_new_.buttons);
            j.Str("buttons", b);
        }
    } else {
        j.Str("cause", "unknown");
    }
    log_.Write(Ms(pending_us_), r.to, "rewind", j);
}

void Session::Confirmed(Frame f, const Netcore::InputFrame& in) {
    std::lock_guard lk(m_);
    if (!open_ || ended_ || f < 0 || (last_confirmed_ != kNoFrame && f <= last_confirmed_)) {
        return;
    }
    last_confirmed_ = f;
    Replay::FrameRec r;
    r.frame = f;
    r.in = in;
    const Slot& s = At(f);
    if (s.frame == f) {
        r.reader = s.reader;
        r.predicting = s.predicting;
        r.has_local = s.has_local;
        r.local = s.local;
        const int remote = 1 - int(cfg_.header.local_player);
        if (cfg_.header.netplay != 0 && remote >= 0 && remote < Replay::kPlayers) {
            r.miss = (Replay::DiffFields(s.first[size_t(remote)], in[size_t(remote)]) & ~Replay::kFieldAux) != 0;
        }
    }
    misses_ += r.miss ? 1 : 0;
    writer_.AddFrame(r);
}

void Session::Parts(Frame f, uint64_t value, std::span<const uint64_t> parts) {
    std::lock_guard lk(m_);
    if (!open_ || ended_ || f < 0 || f % cfg_.check_every != 0) {
        return;
    }
    PartSlot& s = parts_[size_t(f) % parts_.size()];
    s.frame = f;
    s.value = value;
    s.n = uint8_t(std::min<size_t>(parts.size(), s.parts.size()));
    std::copy_n(parts.begin(), s.n, s.parts.begin());
}

void Session::Checksum(Frame f, Replay::CheckKind kind, uint64_t value, std::span<const uint64_t> parts) {
    std::lock_guard lk(m_);
    if (!open_ || ended_ || f < 0 || f % cfg_.check_every != 0) {
        return;
    }
    Replay::ChecksumRec c;
    c.frame = f;
    c.kind = uint8_t(kind);
    c.value = value;
    c.parts.assign(parts.begin(), parts.end());
    if (parts.empty()) {
        const PartSlot& s = parts_[size_t(f) % parts_.size()];
        if (s.frame == f && s.value == value) {
            c.parts.assign(s.parts.begin(), s.parts.begin() + s.n);
        }
    }
    writer_.AddChecksum(c);
}

void Session::Rewind(int64_t now_us, Frame from, Frame to, const Netcore::InputFrame& corrected) {
    (void)corrected; // the cause is found frame by frame as the re-run hands its inputs to Ran()
    std::lock_guard lk(m_);
    if (!open_ || ended_ || to < 0) {
        return;
    }
    FinishRewind();
    ++rewinds_;
    pending_ = Replay::RewindRec{};
    pending_.from = std::max(from, to);
    pending_.to = to;
    pending_.depth = pending_.from - to + 1;
    pending_us_ = now_us;
    pending_active_ = true;
}

void Session::Seed(Frame f, uint8_t item, std::span<const uint8_t> bytes, bool sent) {
    std::lock_guard lk(m_);
    if (!open_ || ended_ || f < 0) {
        return;
    }
    Replay::SeedRec r;
    r.frame = f;
    r.item = item;
    r.bytes.assign(bytes.begin(), bytes.end());
    writer_.AddSeed(r);
    log_.Write(Ms(t0_us_), f, "seed", Events::Json().Int("item", item).Int("bytes", long(bytes.size())).Bool("sent", sent));
}

void Session::Event(int64_t now_us, Frame f, const char* ev, const Events::Json& j, bool flush, int replay_kind,
                    const std::string& replay_text) {
    std::lock_guard lk(m_);
    if (!open_ || ended_) {
        return;
    }
    log_.Write(Ms(now_us), f, ev, j, flush);
    if (replay_kind >= 0) {
        writer_.AddEvent({std::max<Frame>(f, 0), uint8_t(replay_kind), replay_text});
    }
}

void Session::Boundary(int64_t now_us, Frame f, int64_t held_us) {
    std::lock_guard lk(m_);
    if (!open_ || ended_) {
        return;
    }
    const double ms = hitch_.OnBoundary(now_us, held_us);
    if (ms >= 0 && hitch_lines_ < kMaxHitchLines) {
        ++hitch_lines_;
        log_.Write(Ms(now_us), f, "hitch",
                   Events::Json().Num("main_ms", ms, 1).Num("held_ms", double(held_us) / 1000.0, 1).Int("count",
                                                                                                         long(hitch_.Hitches())));
    }
}

void Session::Net(int64_t now_us, Frame f, const NetSample& s) {
    std::lock_guard lk(m_);
    if (!open_ || ended_) {
        return;
    }
    link_.AddRtt(s.rtt_ms);
    if (now_us - last_net_us_ < 1'000'000) {
        return;
    }
    const double secs = double(now_us - last_net_us_) / 1e6;
    last_net_us_ = now_us;
    uint64_t ds = 0, dr = 0;
    const double loss = link_.Window(s.sent, s.received, &ds, &dr);
    const NetSample p = have_prev_ ? prev_ : NetSample{};
    const auto d = [](uint64_t a, uint64_t b) { return a >= b ? a - b : 0; };
    Events::Json j;
    j.Num("ping_ms", s.rtt_ms, 1)
        .Num("jitter_ms", link_.Jitter(), 1)
        .Num("loss_est", loss, 3)
        .Int("sent", long(ds))
        .Int("received", long(dr))
        .Int("kb_out", long(d(s.bytes_sent, p.bytes_sent) / 1024))
        .Int("kb_in", long(d(s.bytes_received, p.bytes_received) / 1024))
        .Int("delay", s.delay)
        .Num("rate", s.rate, 4)
        .Int("held_frames", long(d(s.held_frames, p.held_frames)))
        .Num("held_ms", double(d(s.held_us, p.held_us)) / 1000.0, 1)
        .Int("resims", long(d(s.resims, p.resims)))
        .Int("resim_frames", long(d(s.resim_frames, p.resim_frames)))
        .Int("mispredicted", long(d(s.mispredicted, p.mispredicted)))
        .Int("predicted", long(d(s.predicted, p.predicted)))
        .Int("resends", long(d(s.resends, p.resends)))
        .Int("confirmed", s.confirmed)
        .Int("lag", s.confirmed >= 0 ? s.current - s.confirmed : -1)
        .Int("limit", s.prediction_limit)
        .Bool("interrupted", s.interrupted)
        .Num("window_s", secs, 2);
    if (rewinds_unlogged_ != 0) {
        j.Int("rewinds_not_listed", long(rewinds_unlogged_));
    }
    log_.Write(Ms(now_us), f, "net", j);
    rewind_lines_ = 0;
    rewinds_unlogged_ = 0;
    prev_ = s;
    have_prev_ = true;
}

void Session::Voice(int64_t now_us, Frame f, const VoiceSample& v, uint8_t aux0, uint8_t aux1) {
    std::lock_guard lk(m_);
    if (!open_ || ended_) {
        return;
    }
    if (v.ends_seen == voice_.ends_seen && v.ends_released == voice_.ends_released && v.timeouts == voice_.timeouts &&
        v.cancelled == voice_.cancelled) {
        return;
    }
    const auto d = [](uint64_t a, uint64_t b) { return long(a >= b ? a - b : 0); };
    log_.Write(Ms(now_us), f, "voice",
               Events::Json()
                   .Int("seen", d(v.ends_seen, voice_.ends_seen))
                   .Int("released", d(v.ends_released, voice_.ends_released))
                   .Int("timeouts", d(v.timeouts, voice_.timeouts))
                   .Int("cancelled", d(v.cancelled, voice_.cancelled))
                   .Str("aux_p1", Hex8(aux0))
                   .Str("aux_p2", Hex8(aux1)));
    char text[160];
    std::snprintf(text, sizeof text, "voice ends seen +%ld released +%ld timeouts +%ld cancelled +%ld; aux p1 0x%02x p2 0x%02x",
                  d(v.ends_seen, voice_.ends_seen), d(v.ends_released, voice_.ends_released),
                  d(v.timeouts, voice_.timeouts), d(v.cancelled, voice_.cancelled), aux0, aux1);
    writer_.AddEvent({std::max<Frame>(f, 0), uint8_t(Replay::EventKind::Voice), text});
    voice_ = v;
}

void Session::Audio(int64_t now_us, Frame f, const AudioSample& a) {
    std::lock_guard lk(m_);
    if (!open_ || ended_) {
        return;
    }
    if (a.free_episodes != audio_.free_episodes || a.timeouts != audio_.timeouts) {
        log_.Write(Ms(now_us), f, "audio",
                   Events::Json()
                       .Int("free_runs", long(a.free_episodes - std::min(a.free_episodes, audio_.free_episodes)))
                       .Num("last_gap_ms", double(a.free_last_gap_us) / 1000.0, 1)
                       .Int("timeouts", long(a.timeouts - std::min(a.timeouts, audio_.timeouts)))
                       .Int("free_runs_total", long(a.free_episodes)));
        char text[120];
        std::snprintf(text, sizeof text, "audio gate: free runs %llu (last gap %lld ms), timeouts %llu",
                      static_cast<unsigned long long>(a.free_episodes), static_cast<long long>(a.free_last_gap_us / 1000),
                      static_cast<unsigned long long>(a.timeouts));
        writer_.AddEvent({std::max<Frame>(f, 0), uint8_t(Replay::EventKind::Audio), text});
    }
    audio_ = a;
}

void Session::End(int64_t now_us, const EndInfo& e) {
    std::lock_guard lk(m_);
    if (!open_ || ended_) {
        return;
    }
    FinishRewind();
    if (e.reason == "desync") {
        Events::Json j;
        j.Int("frame", e.frame).Bool("by_peer", e.by_peer).Int("part", e.part).Str("items", e.part_names);
        j.Hex("local", e.local_value).Hex("remote", e.remote_value);
        log_.Write(Ms(now_us), e.frame, "desync", j, true);
        char text[200];
        std::snprintf(text, sizeof text, "desync at frame %d part %d (%s) local 0x%016llx remote 0x%016llx", e.frame,
                      e.part, e.part_names.c_str(), static_cast<unsigned long long>(e.local_value),
                      static_cast<unsigned long long>(e.remote_value));
        writer_.AddEvent({std::max<Frame>(e.frame, 0), uint8_t(Replay::EventKind::Desync), text});
    }
    std::string err;
    const Frame last = writer_.LastFrame();
    const bool ok = writer_.Finish({std::max<Frame>(e.frame >= 0 ? e.frame : last, 0), e.code, e.reason, e.message}, &err);
    log_.Write(Ms(now_us), e.frame, "end",
               Events::Json()
                   .Str("reason", e.reason.empty() ? std::string("closed") : e.reason)
                   .Str("message", e.message)
                   .Int("last_confirmed", last_confirmed_)
                   .Int("frames_recorded", long(writer_.FramesWritten()))
                   .Int("replay_bytes", long(writer_.BytesWritten()))
                   .Int("prediction_misses", long(misses_))
                   .Int("rewinds", long(rewinds_))
                   .Int("hitches", long(hitch_.Hitches()))
                   .Num("worst_hitch_ms", hitch_.WorstMs(), 1)
                   .Bool("replay_complete", ok),
               true);
    log_.Close();
    ended_ = true;
}

} // namespace JStars::Net::Trace
