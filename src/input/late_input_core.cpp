// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdlib>
#include <cstring>

#include "input/late_input_core.h"

namespace Input::LateInput {

namespace {

void Recenter(int slot, const PadSample& old, std::vector<Change>& out) {
    for (int b = 0; b < kButtons; ++b) {
        if (old.buttons[b]) {
            out.push_back({slot, Change::Kind::Button, b, false, 0});
        }
    }
    for (int a = 0; a < kAxes; ++a) {
        if (old.axes[a] != 0) {
            out.push_back({slot, Change::Kind::Axis, a, false, 0});
        }
    }
}

} // namespace

void Differ::Diff(int slot, const PadSample& now, std::vector<Change>& out) {
    if (slot < 0 || slot >= kSlots) {
        return;
    }
    PadSample& last = last_[slot];
    if (now.pad != last.pad) {
        if (last.pad != nullptr) {
            Recenter(slot, last, out);
        }
        last = PadSample{};
        last.pad = now.pad;
    }
    if (now.pad == nullptr) {
        return;
    }
    for (int b = 0; b < kButtons; ++b) {
        if (now.buttons[b] != last.buttons[b]) {
            out.push_back({slot, Change::Kind::Button, b, now.buttons[b], 0});
        }
    }
    for (int a = 0; a < kAxes; ++a) {
        if (now.axes[a] != last.axes[a]) {
            out.push_back({slot, Change::Kind::Axis, a, false, now.axes[a]});
        }
    }
    last = now;
}

void Differ::Reset() {
    last_ = {};
}

bool Gate::ShouldSample(uint64_t now_us) {
    if (have_ && now_us >= sample_us_ && now_us - sample_us_ < reuse_us_) {
        return false;
    }
    have_ = true;
    sample_us_ = now_us;
    return true;
}

bool ParseEnabled(const char* value) {
    if (value == nullptr) {
        return false;
    }
    return std::strcmp(value, "1") == 0 || std::strcmp(value, "on") == 0 || std::strcmp(value, "true") == 0;
}

uint64_t ParseReuseUs(const char* value) {
    if (value == nullptr || *value == '\0') {
        return 2000;
    }
    char* end = nullptr;
    const long long v = std::strtoll(value, &end, 10);
    if (end == value || *end != '\0' || v < 0 || v > 33000) {
        return 2000;
    }
    return static_cast<uint64_t>(v);
}

} // namespace Input::LateInput
