// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// input_queue.h -- one player's confirmed input stream (ring, out-of-order arrival, contiguous frontier, agreed "left" frame)
// and the input predictor.
//
// Prediction: repeat the last confirmed input (sticks arrive already snapped to the game's deadzone, so they are stable).
// Adaptive mode adds one input-change-aware rule: a button the player TAPS (recent presses were 1-2 frames long) is predicted
// released once it has been held for its typical tap length, instead of being predicted held. Mashing then costs a resim only
// when a new press arrives, not also when the press ends.
#pragma once

#include <array>
#include <cstdint>
#include <vector>

#include "types.h"

namespace JStars::Netcore {

enum class PredictionMode : uint8_t { RepeatLast, Adaptive };

class Predictor {
public:
    void Reset() { *this = Predictor{}; }
    void Observe(Frame f, const Input8& in);
    Input8 Predict(Frame f, PredictionMode mode) const;
    const Input8& Last() const { return last_; }

private:
    Input8 last_{};
    Frame last_frame_ = kNoFrame;
    std::array<Frame, 16> press_start_{};
    std::array<uint8_t, 16> tap_score_{};  // 0..8: grows with short presses, drops with long ones
    std::array<uint8_t, 16> tap_len_{};    // typical tap length (frames)
};

class InputQueue {
public:
    static constexpr int kRing = 4096;
    static constexpr int kRetain = kRing / 2; // frames behind the frontier that stay readable

    InputQueue() : ring_(kRing) {}
    void Reset(Frame prefilled_upto); // frames 0..prefilled_upto are Neutral (initial input delay)

    // Returns true if the frame was new. Out-of-window or duplicate frames are ignored.
    bool Confirm(Frame f, const Input8& in);
    // Last frame of the contiguous run of real inputs.
    Frame Contiguous() const { return contiguous_; }
    // Like Contiguous(), but kFrameMax once the player has left and all real inputs before the agreed frame are in.
    Frame Frontier() const {
        return (left_from_ != kFrameMax && contiguous_ >= left_from_ - 1) ? kFrameMax : contiguous_;
    }
    bool Get(Frame f, Input8& out) const;
    void SetLeftFrom(Frame f);
    Frame LeftFrom() const { return left_from_; }
    const Predictor& Pred() const { return pred_; }

private:
    struct Entry {
        Frame frame = kNoFrame;
        Input8 in{};
    };
    std::vector<Entry> ring_;
    Frame contiguous_ = kNoFrame;
    Frame left_from_ = kFrameMax;
    Predictor pred_;
};

} // namespace JStars::Netcore
