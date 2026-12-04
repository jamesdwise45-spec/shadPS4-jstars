// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "jstars/latency_probe_core.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <sstream>

namespace JStars::LatencyProbe {

namespace {

const char* const kSignalNames[] = {"state", "jump", "move", "anim"};

std::string Num(double v) {
    if (v < 0) {
        return "-1";
    }
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.3f", v);
    return buf;
}

} // namespace

std::string SignalNames(uint32_t mask) {
    std::string out;
    for (int i = 0; i < 4; ++i) {
        if (mask & (1u << i)) {
            out += out.empty() ? kSignalNames[i] : std::string("|") + kSignalNames[i];
        }
    }
    return out.empty() ? std::string("-") : out;
}

uint32_t ParseSignals(const std::string& text) {
    uint32_t m = 0;
    std::string word;
    const auto take = [&] {
        for (int i = 0; i < 4; ++i) {
            if (word == kSignalNames[i]) {
                m |= 1u << i;
            }
        }
        word.clear();
    };
    for (const char c : text) {
        if (c == ',' || c == '|' || c == '+' || c == ' ') {
            take();
        } else {
            word += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
    }
    take();
    return m;
}

uint32_t Signals(const FighterSample& base, const FighterSample& prev, const FighterSample& cur, const Config& cfg) {
    if (!base.valid || !cur.valid) {
        return 0;
    }
    uint32_t m = 0;
    if (cur.state != base.state) {
        m |= kState;
    }
    if (std::fabs(cur.y - base.y) > cfg.pos_eps || std::fabs(cur.vy - base.vy) > cfg.vel_eps) {
        m |= kJump;
    }
    // Movement only means something if the fighter stood still at the press.
    if (std::hypot(base.vx, base.vz) <= cfg.vel_eps &&
        (std::hypot(cur.x - base.x, cur.z - base.z) > cfg.pos_eps || std::hypot(cur.vx, cur.vz) > cfg.vel_eps)) {
        m |= kMove;
    }
    if (prev.valid && cur.anim_t + cfg.anim_eps < prev.anim_t) {
        m |= kAnim;
    }
    return m;
}

bool Detector::QuietBefore(int fighter) const {
    if (fighter < 0 || fighter >= kMaxFighters) {
        return false;
    }
    const size_t need = size_t(std::max(cfg_.quiet_frames, 1)) + 1;
    if (history_.size() < need) {
        return false;
    }
    for (size_t i = history_.size() - need; i < history_.size(); ++i) {
        const FighterSample& b = history_[i].fighters[size_t(fighter)];
        if (!b.valid || std::hypot(b.vx, b.vz) > cfg_.vel_eps) {
            return false; // not there, or walking
        }
        if (i == history_.size() - need) {
            continue;
        }
        const FighterSample& a = history_[i - 1].fighters[size_t(fighter)];
        if (Signals(a, a, b, cfg_) & cfg_.triggers) {
            return false;
        }
    }
    return true;
}

int Detector::LearnedOwner(int player) const {
    if (player < 0 || player >= kMaxPlayers) {
        return -1;
    }
    int pressing = 0;
    for (const int c : credited_) {
        pressing += c > 0 ? 1 : 0;
    }
    if (pressing >= 2) {
        return LearnedOwnerFirsts(player);
    }
    const auto& v = votes_[size_t(player)];
    int total = 0, best = -1;
    for (int f = 0; f < kMaxFighters; ++f) {
        total += v[size_t(f)];
        if (best < 0 || v[size_t(f)] > v[size_t(best)]) {
            best = f;
        }
    }
    if (total < cfg_.learn_votes || best < 0 || 2 * v[size_t(best)] <= total) {
        return -1;
    }
    return best;
}

int Detector::LearnedOwnerFirsts(int player) const {
    const auto& own = firsts_[size_t(player)];
    std::array<int, kMaxFighters> net{};
    int best = 0;
    for (int f = 0; f < kMaxFighters; ++f) {
        net[size_t(f)] = own[size_t(f)];
        for (int q = 0; q < kMaxPlayers; ++q) {
            if (q != player) {
                net[size_t(f)] -= firsts_[size_t(q)][size_t(f)];
            }
        }
        if (net[size_t(f)] > net[size_t(best)]) {
            best = f;
        }
    }
    const int best_net = net[size_t(best)];
    int second_net = 0;
    for (int f = 0; f < kMaxFighters; ++f) {
        if (f != best) {
            second_net = std::max(second_net, net[size_t(f)]);
        }
    }
    if (best_net < cfg_.learn_votes || best_net <= second_net || own[size_t(best)] < cfg_.learn_votes ||
        3 * own[size_t(best)] < credited_[size_t(player)]) {
        return -1;
    }
    return best;
}

int Detector::ReadsPerFrame() const {
    if (reads_hist_.empty()) {
        return 1;
    }
    std::array<int, 9> n{};
    for (const int r : reads_hist_) {
        ++n[size_t(std::clamp(r, 1, 8))];
    }
    int best = 1;
    for (int r = 2; r <= 8; ++r) {
        if (n[size_t(r)] > n[size_t(best)]) {
            best = r;
        }
    }
    return best;
}

void Detector::EndGameFrame() {
    reads_hist_.push_back(reads_in_frame_);
    while (reads_hist_.size() > 64) {
        reads_hist_.pop_front();
    }
}

void Detector::StartWatch(Watch& w, int player) {
    w.row.id = next_id_++;
    w.row.player = player;
    w.row.press_frame = have_last_ ? frame_ - 1 : -1;
    w.row.reads_per_frame = ReadsPerFrame();
    uint32_t quiet = 0, valid = 0;
    for (int f = 0; f < kMaxFighters; ++f) {
        w.base[f] = have_last_ ? last_.fighters[size_t(f)] : FighterSample{};
        w.prev[f] = w.base[f];
        w.fighter_fired[f] = -1;
        for (auto& x : w.sig_frame[f]) {
            x = -1;
        }
        if (w.base[f].valid) {
            valid |= 1u << f;
            if (QuietBefore(f)) {
                quiet |= 1u << f;
            }
        }
    }
    const int set = (player >= 0 && player < kMaxPlayers) ? cfg_.fighter_of_player[size_t(player)] : -1;
    const int learned = LearnedOwner(player);
    if (set >= 0 && set < kMaxFighters) {
        w.row.owner_source = "set";
        w.row.fighter = set;
    } else if (learned >= 0) {
        w.row.owner_source = "learned";
        w.row.fighter = learned;
    } else {
        w.row.owner_source = "first";
    }
    if (w.row.fighter >= 0) {
        w.candidates = 1u << w.row.fighter;
        w.row.quiet = (quiet & w.candidates) != 0;
    } else {
        // Auto: any fighter that was idle at the press; if none was, any fighter (and the row is not quiet).
        w.candidates = quiet != 0 ? quiet : valid;
        w.row.quiet = quiet != 0;
    }
    if (player >= 0 && player < kMaxPlayers) {
        last_watch_frame_[size_t(player)] = frame_;
    }
}

void Detector::OnPress(int player, uint32_t buttons, double t_ms, double abs_ms) {
    Watch w{};
    w.row.kind = "script";
    w.row.buttons = buttons;
    w.row.press_ms = t_ms;
    w.row.press_abs_ms = abs_ms;
    StartWatch(w, player);
    watches_.push_back(std::move(w));
}

void Detector::OnGameInput(int player, uint32_t buttons, bool rerun, double t_ms, double abs_ms) {
    if (player < 0 || player >= kMaxPlayers) {
        return;
    }
    const uint32_t rising = buttons & ~last_input_[size_t(player)];
    last_input_[size_t(player)] = buttons;
    const int64_t now = have_last_ ? frame_ - 1 : -1;
    // A scripted press: the first read that hands the button to the game.
    for (auto& w : watches_) {
        if (w.row.player == player && w.row.kind == "script" && w.row.seen_frame < 0 && w.sampling &&
            (buttons & w.row.buttons) != 0) {
            w.row.seen_frame = now;
            w.row.seen_in_rerun = rerun;
            return;
        }
    }
    if ((rising & cfg_.probe_buttons) == 0) {
        return;
    }
    // Another watch of this player started recently (its own press, or a rewind replaying the same press).
    if (frame_ - last_watch_frame_[size_t(player)] <= cfg_.dedupe_frames) {
        return;
    }
    Watch w{};
    w.row.kind = "seen";
    w.row.buttons = rising & cfg_.probe_buttons;
    w.row.press_ms = t_ms;
    w.row.press_abs_ms = abs_ms;
    StartWatch(w, player);
    w.row.seen_frame = now;
    w.row.seen_in_rerun = rerun;
    watches_.push_back(std::move(w));
}

void Detector::OnSample(const Sample& s) {
    // A later pad's read in the same game frame (2P netplay: pad 1, then pad 2): no simulation ran since the
    // previous boundary, so it is not a new frame.
    if (cfg_.group_pad_reads && s.read_pad >= 0 && last_read_pad_ >= 0 && s.read_pad > last_read_pad_) {
        last_read_pad_ = s.read_pad;
        ++reads_in_frame_;
        return;
    }
    if (reads_in_frame_ > 0) {
        EndGameFrame();
    }
    reads_in_frame_ = 1;
    last_read_pad_ = s.read_pad;
    if (s.rerun) {
        for (auto& w : watches_) {
            if (w.sampling) {
                ++w.row.rerun_samples;
            }
        }
        return;
    }
    const int64_t idx = frame_;
    for (auto& w : watches_) {
        if (!w.sampling || w.row.press_frame < 0 || idx <= w.row.press_frame) {
            continue;
        }
        for (int f = 0; f < kMaxFighters; ++f) {
            const FighterSample& cur = s.fighters[size_t(f)];
            const uint32_t sig = Signals(w.base[f], w.prev[f], cur, cfg_);
            if ((sig & cfg_.triggers) && w.fighter_fired[f] < 0) {
                w.fighter_fired[f] = idx;
            }
            for (int b = 0; b < 4; ++b) {
                if ((sig & (1u << b)) && w.sig_frame[f][b] < 0) {
                    w.sig_frame[f][b] = idx;
                }
            }
            if (w.candidates & (1u << f)) {
                if ((sig & cfg_.triggers) && w.row.reaction_frame < 0) {
                    w.row.fighter = f;
                    w.row.reaction_frame = idx;
                    w.row.signals = sig & cfg_.triggers;
                    w.row.reaction_ms = s.t_ms;
                    w.row.latency_frames = idx - w.row.press_frame;
                    w.row.frame_ms = (s.t_ms - w.row.press_ms) / double(idx - w.row.press_frame);
                    w.row.net = s.net;
                    w.reaction_flip = submits_ + 1;
                    w.done_at = idx + cfg_.extra_frames;
                    w.present_deadline = idx + cfg_.present_wait;
                }
            }
            if (cur.valid) {
                w.prev[f] = cur;
            }
        }
        if (w.row.reaction_frame < 0 && idx - w.row.press_frame >= cfg_.timeout_frames) {
            w.row.net = s.net;
            w.sampling = false;
            w.present_deadline = idx; // nothing to wait for
        } else if (w.row.reaction_frame >= 0 && idx >= w.done_at) {
            w.sampling = false;
        }
    }
    // Watches that are done sampling: finished once their present is known (or never will be).
    for (size_t i = 0; i < watches_.size();) {
        Watch& w = watches_[i];
        if (!w.sampling && (w.reaction_flip == 0 || TryPresent(w) || idx >= w.present_deadline)) {
            Finish(w);
            watches_.erase(watches_.begin() + std::ptrdiff_t(i));
        } else {
            ++i;
        }
    }
    last_ = s;
    have_last_ = true;
    history_.push_back(s);
    while (history_.size() > size_t(std::max(cfg_.quiet_frames, 1)) + 2) {
        history_.pop_front();
    }
    ++frame_;
}

void Detector::OnFlipSubmitted(uint64_t seq) {
    submits_ = std::max(submits_, seq);
}

bool Detector::TryPresent(Watch& w) {
    if (w.reaction_flip == 0 || presents_ < w.reaction_flip) {
        return false;
    }
    for (const auto& [seq, t] : present_times_) {
        if (seq == w.reaction_flip) {
            w.row.present_ms = t.first;
            w.row.present_abs_ms = t.second;
        } else if (seq + 1 == w.reaction_flip) {
            w.row.present_lo_ms = t.first;
        }
    }
    return true;
}

void Detector::OnPresent(uint64_t seq, double t_ms, double abs_ms) {
    presents_ = std::max(presents_, seq);
    present_times_.push_back({seq, {t_ms, abs_ms}});
    while (present_times_.size() > 512) {
        present_times_.pop_front();
    }
    for (size_t i = 0; i < watches_.size();) {
        Watch& w = watches_[i];
        if (!w.sampling && TryPresent(w)) {
            Finish(w);
            watches_.erase(watches_.begin() + std::ptrdiff_t(i));
        } else {
            ++i;
        }
    }
}

void Detector::Finish(Watch& w) {
    Row& r = w.row;
    if (r.fighter >= 0) {
        r.state_frame = w.sig_frame[r.fighter][0];
        r.jump_frame = w.sig_frame[r.fighter][1];
        r.move_frame = w.sig_frame[r.fighter][2];
        r.anim_frame = w.sig_frame[r.fighter][3];
    }
    r.fired.clear();
    for (int f = 0; f < kMaxFighters; ++f) {
        if (w.fighter_fired[f] >= 0) {
            r.fired += (r.fired.empty() ? "" : "|") + std::to_string(f) + ":" + std::to_string(w.fighter_fired[f]);
        }
    }
    if (r.fired.empty()) {
        r.fired = "-";
    }
    int64_t first = -1;
    for (int f = 0; f < kMaxFighters; ++f) {
        if (w.fighter_fired[f] >= 0 && (first < 0 || w.fighter_fired[f] < first)) {
            first = w.fighter_fired[f];
        }
    }
    // Auto owner (2P): the fighters that reacted first, soon after the press, get credit for this player.
    if (first >= 0 && r.press_frame >= 0 && first - r.press_frame <= cfg_.learn_window && r.player >= 0 &&
        r.player < kMaxPlayers) {
        ++credited_[size_t(r.player)];
        for (int f = 0; f < kMaxFighters; ++f) {
            if (w.fighter_fired[f] == first) {
                ++firsts_[size_t(r.player)][size_t(f)];
            }
        }
    }
    // Auto owner: a quiet press whose reaction was found votes for its fighter.
    if (r.reaction_frame >= 0 && r.quiet && r.fighter >= 0 && r.player >= 0 && r.player < kMaxPlayers &&
        r.owner_source != "set") {
        ++votes_[size_t(r.player)][size_t(r.fighter)];
    }
    r.first_fighters.clear();
    r.owner_first = false;
    for (int f = 0; f < kMaxFighters && first >= 0; ++f) {
        if (w.fighter_fired[f] == first) {
            r.first_fighters += (r.first_fighters.empty() ? "" : "|") + std::to_string(f);
            r.owner_first |= f == r.fighter;
        }
    }
    if (r.first_fighters.empty()) {
        r.first_fighters = "-";
    }
    r.latency_ms = (r.present_ms >= 0 && r.press_ms >= 0) ? r.present_ms - r.press_ms : -1;
    done_.push_back(r);
}

void Detector::Flush() {
    for (auto& w : watches_) {
        TryPresent(w);
        Finish(w);
    }
    watches_.clear();
}

std::vector<Row> Detector::TakeRows() {
    std::vector<Row> out;
    out.swap(done_);
    return out;
}

bool Detector::Watching() const {
    for (const auto& w : watches_) {
        if (w.sampling) {
            return true;
        }
    }
    return false;
}

std::string Detector::CsvHeader() {
    return "kind,id,player,fighter,owner_source,buttons,press_frame,press_ms,press_abs_ms,seen_frame,seen_in_rerun,"
           "reaction_frame,latency_frames,signals,state_frame,jump_frame,move_frame,anim_frame,first_fighters,fired,"
           "owner_first,quiet,reaction_ms,present_lo_ms,present_ms,present_abs_ms,latency_ms,frame_ms,rerun_samples,"
           "netplay,delay,rtt_ms,resims,max_depth,mispredicted,reads_per_frame";
}

std::string Detector::CsvLine(const Row& r) {
    std::ostringstream o;
    char buttons[16];
    std::snprintf(buttons, sizeof buttons, "0x%x", r.buttons);
    o << r.kind << ',' << r.id << ',' << r.player << ',' << r.fighter << ',' << r.owner_source << ',' << buttons << ',' << r.press_frame
      << ',' << Num(r.press_ms) << ',' << Num(r.press_abs_ms) << ',' << r.seen_frame << ','
      << (r.seen_in_rerun ? 1 : 0) << ',' << r.reaction_frame << ',' << r.latency_frames << ','
      << SignalNames(r.signals) << ',' << r.state_frame << ',' << r.jump_frame << ',' << r.move_frame << ','
      << r.anim_frame << ',' << r.first_fighters << ',' << r.fired << ',' << (r.owner_first ? 1 : 0) << ',' << (r.quiet ? 1 : 0)
      << ',' << Num(r.reaction_ms) << ',' << Num(r.present_lo_ms) << ',' << Num(r.present_ms) << ','
      << Num(r.present_abs_ms) << ',' << Num(r.latency_ms) << ',' << Num(r.frame_ms) << ',' << r.rerun_samples
      << ',' << (r.net.netplay ? 1 : 0) << ',' << r.net.delay << ',' << Num(r.net.rtt_ms) << ',' << r.net.resims
      << ',' << r.net.max_depth << ',' << r.net.mispredicted << ',' << r.reads_per_frame;
    return o.str();
}

} // namespace JStars::LatencyProbe
