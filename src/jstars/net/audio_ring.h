// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// audio_ring.h -- the host half of frame-paced guest audio (audio_gate.h). Pure and fmt-free (host-tested).
//
// With JSTARS_NETPLAY_DET_AUDIO on, the guest's audio threads complete their buffers in bursts at each frame boundary
// (one frame's budget, ~1600 samples at 30 Hz / 48 kHz), while the host device wants a steady 48 kHz. One Ring per
// port sits between the two:
//   * Push: the guest's finished buffer (s16 or float, any channel count), converted to float. On overflow the oldest
//     frames go (the fill drops back to the target latency) and the cut is smoothed (fade out / fade in).
//   * Pop: what the port's host output thread plays each period. Linear interpolation at a step of
//         rate x (1 + clamp(gain x (average fill - target) / target, -max_shift, +max_shift))
//     so a small difference between the game's speed and the device's clock, or the netplay time-sync rate factor
//     (SetRate via AudioGate::SetPlaybackRate), becomes a tiny pitch change instead of under/overruns. On underrun the
//     available frames fade out, the rest is silence, and playback resumes with a fade in once the ring holds the
//     target again.
//   * Join: the next pushed frame starts after a cut in the guest's audio (the first live frame after re-run frames,
//     whose output was not pushed): the tail fades out and the new audio fades in instead of clicking.
// Idea credit: Dolphin's AudioCommon/Mixer.cpp (fill-level controlled resampling rate scaled by emulation speed, fades
// on underrun). No code was taken from it.
#pragma once

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

namespace JStars::Net::AudioRing {

inline constexpr uint32_t kFadeFrames = 64;     // ~1.3 ms at 48 kHz
inline constexpr double kMaxShift = 0.02;       // fill control: at most 2 % pitch
inline constexpr double kControlGain = 0.05;    // shift per (averaged fill error / target)
inline constexpr double kAverageFrames = 12000; // fill average time constant (~0.25 s of output)

// Run totals over every ring (for the end-of-match line).
struct Totals {
    std::atomic<uint64_t> pushed_frames{0};
    std::atomic<uint64_t> popped_frames{0};
    std::atomic<uint64_t> underruns{0};       // Pop that ran dry (an underrun episode starts)
    std::atomic<uint64_t> silent_frames{0};   // frames of silence played while dry
    std::atomic<uint64_t> overflows{0};       // Push that dropped old frames
    std::atomic<uint64_t> dropped_frames{0};
    std::atomic<uint64_t> joins{0};
};
Totals& GlobalTotals();

// Sample conversion (interleaved).
void S16ToFloat(const int16_t* in, float* out, size_t samples);
void FloatToS16(const float* in, int16_t* out, size_t samples);

class Ring {
public:
    // `capacity_frames` >= 2 x `target_frames`; target is the steady fill (host latency).
    Ring(uint32_t channels, uint32_t target_frames, uint32_t capacity_frames);

    uint32_t Channels() const { return ch_; }
    uint32_t Target() const { return target_; }
    uint32_t Capacity() const { return cap_; }
    uint32_t Fill() const;
    bool Starved() const;

    // Guest side. `frames` interleaved frames of Channels() samples each.
    void PushFloat(const float* data, uint32_t frames);
    void PushS16(const int16_t* data, uint32_t frames);
    // The next pushed frame follows a cut in the guest's audio.
    void Join();

    // Host side: fills `out` (frames x Channels()) at playback rate `rate` (1.0 = real time). Returns the frames
    // that came from the ring (the rest is silence).
    uint32_t Pop(float* out, uint32_t frames, double rate);
    // The step Pop would use now (for tests and logs).
    double Step(double rate) const;

    // Per-ring counters (also added to GlobalTotals).
    struct Stats {
        uint64_t pushed = 0, popped = 0, underruns = 0, silent = 0, overflows = 0, dropped = 0, joins = 0;
    };
    Stats GetStats() const;

private:
    float& At(uint32_t i) { return buf_[size_t((head_ + i) % cap_) * ch_]; } // frame i from the head, channel 0
    void PushLocked(const float* data, uint32_t frames);
    void FadeTailLocked(uint32_t frames);
    double StepLocked(double rate) const;

    mutable std::mutex m_;
    uint32_t ch_, target_, cap_;
    std::vector<float> buf_;
    uint32_t head_ = 0;  // first unread frame
    uint32_t count_ = 0; // frames held
    double frac_ = 0.0;  // position between frame head_ and head_ + 1
    double avg_fill_;    // fill averaged over ~kAverageFrames of output
    bool starved_ = true; // until the ring first holds the target
    bool join_ = false;
    uint32_t fade_in_ = 0; // frames of fade in left on the output side
    Stats st_;
    std::vector<float> conv_;
};

// Minimal 16-bit PCM WAV writer for the listen check (JSTARS_NETPLAY_AUDIO_DUMP). The header is patched on Close.
class WavWriter {
public:
    ~WavWriter();
    bool Open(const std::string& path, uint32_t channels, uint32_t rate);
    void Write(const float* data, uint32_t frames);
    void Close();
    bool IsOpen() const { return f_ != nullptr; }
    uint64_t Frames() const { return frames_; }

private:
    std::FILE* f_ = nullptr;
    uint32_t ch_ = 0, rate_ = 0;
    uint64_t frames_ = 0;
    std::vector<int16_t> tmp_;
};

} // namespace JStars::Net::AudioRing
