// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "input_queue.h"

namespace JStars::Netcore {

void Predictor::Observe(Frame f, const Input8& in) {
    const uint16_t prev = last_.buttons;
    const uint16_t now = in.buttons;
    for (int b = 0; b < 16; ++b) {
        const uint16_t bit = uint16_t(1u << b);
        if ((now & bit) && !(prev & bit)) {
            press_start_[size_t(b)] = f;
        } else if (!(now & bit) && (prev & bit)) {
            const Frame len = f - press_start_[size_t(b)];
            auto& score = tap_score_[size_t(b)];
            if (len >= 1 && len <= 2) {
                score = uint8_t(score + 2 > 8 ? 8 : score + 2);
                tap_len_[size_t(b)] = uint8_t(len);
            } else {
                score = uint8_t(score >= 3 ? score - 3 : 0);
            }
        }
    }
    last_ = in;
    last_frame_ = f;
}

Input8 Predictor::Predict(Frame f, PredictionMode mode) const {
    Input8 out = last_;
    if (mode != PredictionMode::Adaptive || last_frame_ < 0)
        return out;
    for (int b = 0; b < 16; ++b) {
        const uint16_t bit = uint16_t(1u << b);
        if (!(out.buttons & bit) || tap_score_[size_t(b)] < 4)
            continue;
        const Frame held = f - press_start_[size_t(b)];
        const int typical = tap_len_[size_t(b)] ? tap_len_[size_t(b)] : 1;
        if (held >= typical)
            out.buttons = uint16_t(out.buttons & ~bit);
    }
    return out;
}

void InputQueue::Reset(Frame prefilled_upto) {
    for (auto& e : ring_)
        e = Entry{};
    contiguous_ = kNoFrame;
    left_from_ = kFrameMax;
    pred_.Reset();
    for (Frame f = 0; f <= prefilled_upto; ++f)
        Confirm(f, Input8::Neutral());
}

bool InputQueue::Confirm(Frame f, const Input8& in) {
    if (f <= contiguous_ || f < 0 || f >= left_from_ || f > contiguous_ + kRetain)
        return false;
    Entry& e = ring_[size_t(f % kRing)];
    if (e.frame == f)
        return false;
    e.frame = f;
    e.in = in;
    while (true) {
        const Frame next = contiguous_ + 1;
        const Entry& n = ring_[size_t(next % kRing)];
        if (n.frame != next || next >= left_from_)
            break;
        contiguous_ = next;
        pred_.Observe(next, n.in);
    }
    return true;
}

bool InputQueue::Get(Frame f, Input8& out) const {
    if (f < 0)
        return false;
    if (f >= left_from_) {
        if (contiguous_ >= left_from_ - 1) {
            out = Input8::Left();
            return true;
        }
        return false;
    }
    if (f > contiguous_ || f <= contiguous_ - kRetain)
        return false;
    const Entry& e = ring_[size_t(f % kRing)];
    if (e.frame != f)
        return false;
    out = e.in;
    return true;
}

void InputQueue::SetLeftFrom(Frame f) {
    if (f < 0)
        f = 0;
    left_from_ = f;
    if (contiguous_ >= f)
        contiguous_ = f - 1; // inputs past the agreed frame are void (the session counts this as a conflict)
}

} // namespace JStars::Netcore
