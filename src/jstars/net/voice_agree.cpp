// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "jstars/net/voice_agree.h"

#include <algorithm>
#include <string_view>

namespace JStars::Net::Voice {

uint8_t Agree::Hash(uint64_t id, uint32_t status) {
    uint64_t x = id * 0x9E3779B97F4A7C15ull ^ (uint64_t(status) + 1) * 0xC2B2AE3D27D4EB4Full;
    x ^= x >> 29;
    x *= 0xBF58476D1CE4E5B9ull;
    x ^= x >> 32;
    const uint8_t h = uint8_t(x);
    return h == 0 ? 1 : h; // never 0: every end moves the sum
}

uint32_t Agree::OnStatus(uint64_t id, uint32_t real) {
    Track& t = track_[id];
    if (!Terminal(real)) {
        // Active again (the game played a new line). An end of this player that was never released
        // is taken back out of the running sum: the other PC may never have seen it (a short gap
        // between two lines that its polls missed), and it would block every later agreement.
        for (const size_t i : t.ends) {
            End& e = ends_[i];
            if (e.released < 0 && !e.cancelled) {
                const uint8_t h = Hash(e.id, e.status);
                sum_ = uint8_t(sum_ - h);
                for (size_t k = i + 1; k < ends_.size(); ++k) {
                    ends_[k].sum_after = uint8_t(ends_[k].sum_after - h);
                }
                e.cancelled = true;
                e.cancelled_frame = frame_;
                ++stats_.cancelled;
            }
        }
        t.seen_active = true;
        t.active = real;
        t.ends.clear();
        return real;
    }
    if (!t.seen_active) {
        return real; // never active since we started watching (initial STOP)
    }
    // What the game sees: the newest end of this player released by this frame, else the last
    // active status. Released ends form a prefix of the list, so this is monotone in the frame.
    uint32_t shown = t.active;
    for (const size_t i : t.ends) {
        const End& e = ends_[i];
        if (e.released >= 0 && frame_ >= e.released) {
            shown = e.status;
        }
    }
    const uint32_t newest = t.ends.empty() ? t.active : ends_[t.ends.back()].status;
    if (real != newest) {
        sum_ = uint8_t(sum_ + Hash(id, real));
        ends_.push_back({id, real, sum_, frame_, -1, false});
        t.ends.push_back(ends_.size() - 1);
        ++stats_.ends_seen;
    }
    if (shown != real) {
        ++stats_.masked_reads;
    }
    return shown;
}

void Agree::BeginFrame(int64_t frame) {
    if (frame <= frame_) {
        ++stats_.rewinds;
        Kept& k = kept_[size_t(uint64_t(frame) % uint64_t(kKeepFrames))];
        if (frame >= 0 && k.frame == frame) {
            // Back to the state the first run of `frame` began with: ends taken back since then are
            // counted again, ends seen since then are forgotten (the re-run sees them anew), each
            // player's track is what the game's reads found then.
            const size_t n = std::min(k.ends, ends_.size());
            for (size_t i = 0; i < n; ++i) {
                End& e = ends_[i];
                if (e.cancelled && e.cancelled_frame >= frame) {
                    const uint8_t h = Hash(e.id, e.status);
                    for (size_t j = i + 1; j < n; ++j) {
                        ends_[j].sum_after = uint8_t(ends_[j].sum_after + h);
                    }
                    e.cancelled = false;
                    e.cancelled_frame = -1;
                    first_open_ = std::min(first_open_, i);
                }
            }
            ends_.resize(n);
            track_ = k.track;
            sum_ = k.sum;
            mismatch_since_ = k.mismatch_since;
            base_local_ = k.base_local;
            base0_ = k.base0;
            base1_ = k.base1;
            first_open_ = std::min(first_open_, ends_.size());
        } else {
            ++stats_.rewinds_unrestored;
            if (mismatch_since_ >= frame) {
                mismatch_since_ = -1;
            }
        }
        for (size_t i = 0; i < ends_.size(); ++i) {
            if (ends_[i].released >= frame) {
                ends_[i].released = -1;
                first_open_ = std::min(first_open_, i);
            }
        }
    }
    frame_ = frame;
    if (frame >= 0) {
        Kept& k = kept_[size_t(uint64_t(frame) % uint64_t(kKeepFrames))];
        k.frame = frame;
        k.track = track_;
        k.ends = ends_.size();
        k.sum = sum_;
        k.mismatch_since = mismatch_since_;
        k.base_local = base_local_;
        k.base0 = base0_;
        k.base1 = base1_;
    }
}

void Agree::OnFrameUnknown(int64_t frame) {
    BeginFrame(frame);
}

void Agree::OnFrame(int64_t frame, uint8_t aux0, uint8_t aux1, int me) {
    BeginFrame(frame);
    const uint8_t x0 = uint8_t(aux0 - base0_);
    const uint8_t x1 = uint8_t(aux1 - base1_);
    if (x0 == x1) {
        mismatch_since_ = -1;
        // The two PCs agree on running sum x0. If that is already the sum of the released ends,
        // nothing new; else release up to the first unreleased end whose sum is x0 (the first, so a
        // newer end whose sum happens to repeat an older value is not taken early).
        size_t open = first_open_;
        while (open < ends_.size() && (ends_[open].released >= 0 || ends_[open].cancelled)) {
            ++open;
        }
        size_t last_real = open;
        while (last_real > 0 && ends_[last_real - 1].cancelled) {
            --last_real;
        }
        const uint8_t agreed = last_real == 0 ? 0 : uint8_t(ends_[last_real - 1].sum_after - base_local_);
        if (agreed != x0) {
            for (size_t i = open; i < ends_.size(); ++i) {
                if (!ends_[i].cancelled && uint8_t(ends_[i].sum_after - base_local_) == x0) {
                    for (size_t k = open; k <= i; ++k) {
                        if (ends_[k].cancelled || ends_[k].released >= 0) {
                            continue;
                        }
                        ends_[k].released = frame;
                        ++stats_.ends_released;
                        stats_.max_wait = std::max(stats_.max_wait, frame - ends_[k].seen_frame);
                    }
                    break;
                }
            }
        }
        AdvanceOpen();
        return;
    }
    if (mismatch_since_ < 0) {
        mismatch_since_ = frame;
    }
    if (frame - mismatch_since_ >= kTimeoutFrames) {
        for (End& e : ends_) {
            if (e.released < 0 && !e.cancelled) {
                e.released = frame;
                ++stats_.ends_released;
            }
        }
        AdvanceOpen();
        base0_ = aux0;
        base1_ = aux1;
        base_local_ = me == 0 ? aux0 : aux1;
        mismatch_since_ = -1;
        ++stats_.timeouts;
    }
}

void Agree::AdvanceOpen() {
    // Ends released more than kKeepFrames ago cannot be un-released by a rewind: skip them.
    while (first_open_ < ends_.size() &&
           (ends_[first_open_].cancelled ||
            (ends_[first_open_].released >= 0 && ends_[first_open_].released + kKeepFrames < frame_))) {
        ++first_open_;
    }
}

bool ParseOn(const char* netplay, const char* det_voice) {
    if (netplay == nullptr || *netplay == '\0' || std::string_view(netplay) == "0") {
        return false;
    }
    return !(det_voice != nullptr && det_voice[0] == '0');
}

} // namespace JStars::Net::Voice
