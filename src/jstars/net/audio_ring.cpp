// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "audio_ring.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace JStars::Net::AudioRing {

Totals& GlobalTotals() {
    static Totals t;
    return t;
}

void S16ToFloat(const int16_t* in, float* out, size_t samples) {
    for (size_t i = 0; i < samples; ++i) {
        out[i] = float(in[i]) * (1.0f / 32768.0f);
    }
}

void FloatToS16(const float* in, int16_t* out, size_t samples) {
    for (size_t i = 0; i < samples; ++i) {
        const float v = std::clamp(in[i], -1.0f, 1.0f) * 32767.0f;
        out[i] = int16_t(std::lrint(v));
    }
}

Ring::Ring(uint32_t channels, uint32_t target_frames, uint32_t capacity_frames)
    : ch_(std::max<uint32_t>(channels, 1)), target_(std::max<uint32_t>(target_frames, 2)),
      cap_(std::max<uint32_t>(capacity_frames, 2 * std::max<uint32_t>(target_frames, 2))), avg_fill_(target_) {
    buf_.assign(size_t(cap_) * ch_, 0.0f);
}

uint32_t Ring::Fill() const {
    std::lock_guard lk(m_);
    return count_;
}

bool Ring::Starved() const {
    std::lock_guard lk(m_);
    return starved_;
}

Ring::Stats Ring::GetStats() const {
    std::lock_guard lk(m_);
    return st_;
}

void Ring::Join() {
    std::lock_guard lk(m_);
    join_ = true;
}

void Ring::FadeTailLocked(uint32_t frames) {
    const uint32_t n = std::min(frames, count_);
    for (uint32_t j = 0; j < n; ++j) {
        // Last frame of the tail gets the smallest gain (not zero: the new audio fades in from zero).
        const float g = float(n - j) / float(n + 1);
        float* f = &At(count_ - n + j);
        for (uint32_t c = 0; c < ch_; ++c) {
            f[c] *= g;
        }
    }
}

void Ring::PushLocked(const float* data, uint32_t frames) {
    if (frames == 0) {
        return;
    }
    auto& tot = GlobalTotals();
    // Overflow: drop the oldest frames so the fill after this push is back at the target (bounded latency).
    if (uint64_t(count_) + frames > cap_) {
        const uint32_t want = frames >= cap_ ? cap_ : std::max<uint32_t>(target_, frames);
        const uint32_t keep_total = std::min<uint32_t>(want, cap_);
        const uint32_t keep_old = keep_total > frames ? keep_total - frames : 0;
        const uint32_t drop = count_ > keep_old ? count_ - keep_old : 0;
        head_ = (head_ + drop) % cap_;
        count_ -= drop;
        frac_ = 0.0;
        fade_in_ = kFadeFrames; // the output jumps: ramp in instead of a click
        ++st_.overflows;
        st_.dropped += drop;
        tot.overflows.fetch_add(1, std::memory_order_relaxed);
        tot.dropped_frames.fetch_add(drop, std::memory_order_relaxed);
        if (frames > cap_) {
            data += size_t(frames - cap_) * ch_;
            st_.dropped += frames - cap_;
            tot.dropped_frames.fetch_add(frames - cap_, std::memory_order_relaxed);
            frames = cap_;
        }
    }
    const bool join = join_;
    if (join) {
        join_ = false;
        FadeTailLocked(kFadeFrames);
        ++st_.joins;
        tot.joins.fetch_add(1, std::memory_order_relaxed);
    }
    for (uint32_t i = 0; i < frames; ++i) {
        float* dst = &buf_[size_t((head_ + count_ + i) % cap_) * ch_];
        const float* src = data + size_t(i) * ch_;
        if (join && i < kFadeFrames) {
            const float g = float(i + 1) / float(kFadeFrames + 1);
            for (uint32_t c = 0; c < ch_; ++c) {
                dst[c] = src[c] * g;
            }
        } else {
            std::memcpy(dst, src, sizeof(float) * ch_);
        }
    }
    count_ += frames;
    st_.pushed += frames;
    tot.pushed_frames.fetch_add(frames, std::memory_order_relaxed);
}

void Ring::PushFloat(const float* data, uint32_t frames) {
    std::lock_guard lk(m_);
    PushLocked(data, frames);
}

void Ring::PushS16(const int16_t* data, uint32_t frames) {
    std::lock_guard lk(m_);
    conv_.resize(size_t(frames) * ch_);
    S16ToFloat(data, conv_.data(), conv_.size());
    PushLocked(conv_.data(), frames);
}

double Ring::StepLocked(double rate) const {
    const double r = std::clamp(rate > 0.0 ? rate : 1.0, 0.25, 4.0);
    // Averaged fill: the guest pushes a whole frame's budget at once, so the instantaneous fill swings by ~1600
    // frames 30 times a second; controlling on it would warble the pitch.
    const double err = (avg_fill_ - double(target_)) / double(target_);
    const double shift = std::clamp(err * kControlGain, -kMaxShift, kMaxShift);
    return r * (1.0 + shift);
}

double Ring::Step(double rate) const {
    std::lock_guard lk(m_);
    return StepLocked(rate);
}

uint32_t Ring::Pop(float* out, uint32_t frames, double rate) {
    std::lock_guard lk(m_);
    auto& tot = GlobalTotals();
    if (starved_) {
        if (count_ >= target_) {
            starved_ = false;
            frac_ = 0.0;
            fade_in_ = kFadeFrames;
        } else {
            std::memset(out, 0, sizeof(float) * size_t(frames) * ch_);
            st_.silent += frames;
            tot.silent_frames.fetch_add(frames, std::memory_order_relaxed);
            return 0;
        }
    }
    const double alpha = std::min(1.0, double(frames) / kAverageFrames);
    avg_fill_ += (double(count_) - avg_fill_) * alpha;
    const double step = StepLocked(rate);
    uint32_t produced = 0;
    for (; produced < frames; ++produced) {
        if (count_ < 2) {
            break;
        }
        const float* a = &At(0);
        const float* b = &At(1);
        const float t = float(frac_);
        float g = 1.0f;
        if (fade_in_ > 0) {
            g = float(kFadeFrames - fade_in_ + 1) / float(kFadeFrames + 1);
            --fade_in_;
        }
        float* o = out + size_t(produced) * ch_;
        for (uint32_t c = 0; c < ch_; ++c) {
            o[c] = (a[c] + (b[c] - a[c]) * t) * g;
        }
        frac_ += step;
        while (frac_ >= 1.0 && count_ > 1) {
            head_ = (head_ + 1) % cap_;
            --count_;
            frac_ -= 1.0;
        }
    }
    if (produced < frames) {
        // Ran dry: fade the last frames out, silence for the rest, wait for the target fill again.
        const uint32_t n = std::min(kFadeFrames, produced);
        for (uint32_t j = 0; j < n; ++j) {
            const float g = float(n - j) / float(n + 1);
            float* o = out + size_t(produced - n + j) * ch_;
            for (uint32_t c = 0; c < ch_; ++c) {
                o[c] *= g;
            }
        }
        std::memset(out + size_t(produced) * ch_, 0, sizeof(float) * size_t(frames - produced) * ch_);
        // The last frame (no neighbour to interpolate with) is dropped: playback restarts clean at the target.
        head_ = (head_ + count_) % cap_;
        count_ = 0;
        frac_ = 0.0;
        starved_ = true;
        ++st_.underruns;
        st_.silent += frames - produced;
        tot.underruns.fetch_add(1, std::memory_order_relaxed);
        tot.silent_frames.fetch_add(frames - produced, std::memory_order_relaxed);
    }
    st_.popped += produced;
    tot.popped_frames.fetch_add(produced, std::memory_order_relaxed);
    return produced;
}

// ------------------------------------------------------------------------------------------------ WAV dump

namespace {
void Put32(std::FILE* f, uint32_t v) {
    const uint8_t b[4] = {uint8_t(v), uint8_t(v >> 8), uint8_t(v >> 16), uint8_t(v >> 24)};
    std::fwrite(b, 1, 4, f);
}
void Put16(std::FILE* f, uint16_t v) {
    const uint8_t b[2] = {uint8_t(v), uint8_t(v >> 8)};
    std::fwrite(b, 1, 2, f);
}
void Header(std::FILE* f, uint32_t ch, uint32_t rate, uint64_t frames) {
    const uint64_t bytes64 = frames * ch * 2;
    const uint32_t bytes = bytes64 > 0xFFFFFF00ull ? 0xFFFFFF00u : uint32_t(bytes64);
    std::fwrite("RIFF", 1, 4, f);
    Put32(f, 36 + bytes);
    std::fwrite("WAVEfmt ", 1, 8, f);
    Put32(f, 16);
    Put16(f, 1); // PCM
    Put16(f, uint16_t(ch));
    Put32(f, rate);
    Put32(f, rate * ch * 2);
    Put16(f, uint16_t(ch * 2));
    Put16(f, 16);
    std::fwrite("data", 1, 4, f);
    Put32(f, bytes);
}
} // namespace

WavWriter::~WavWriter() {
    Close();
}

bool WavWriter::Open(const std::string& path, uint32_t channels, uint32_t rate) {
    Close();
    f_ = std::fopen(path.c_str(), "wb");
    if (f_ == nullptr) {
        return false;
    }
    ch_ = std::max<uint32_t>(channels, 1);
    rate_ = rate;
    frames_ = 0;
    Header(f_, ch_, rate_, 0);
    return true;
}

void WavWriter::Write(const float* data, uint32_t frames) {
    if (f_ == nullptr || frames == 0) {
        return;
    }
    tmp_.resize(size_t(frames) * ch_);
    FloatToS16(data, tmp_.data(), tmp_.size());
    std::fwrite(tmp_.data(), sizeof(int16_t), tmp_.size(), f_);
    frames_ += frames;
}

void WavWriter::Close() {
    if (f_ == nullptr) {
        return;
    }
    std::fflush(f_);
    std::fseek(f_, 0, SEEK_SET);
    Header(f_, ch_, rate_, frames_);
    std::fclose(f_);
    f_ = nullptr;
}

} // namespace JStars::Net::AudioRing
