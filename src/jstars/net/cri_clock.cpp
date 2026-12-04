// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "cri_clock.h"

#include <string_view>

namespace JStars::Net::CriClock {

bool ParseOn(const char* netplay, const char* det_cri) {
    const bool netplay_on = netplay != nullptr && *netplay != '\0' && std::string_view(netplay) != "0";
    return netplay_on && det_cri != nullptr && det_cri[0] == '1';
}

uint64_t FrameUs(uint64_t units) {
    return kBaseUs + units * kStepUs;
}

uint64_t TicksFor(uint64_t tsc0, uint64_t freq, uint64_t us) {
    // ceil(us x freq / 1e6) without overflowing: whole seconds, then the rest.
    const uint64_t s = us / 1'000'000ull, r = us % 1'000'000ull;
    return tsc0 + s * freq + (r * freq + 999'999ull) / 1'000'000ull;
}

uint64_t CriMs(uint64_t ticks, uint64_t tsc0, uint64_t freq) {
    return (ticks - tsc0) * 1000ull / freq;
}

uint64_t CriUsStep(uint64_t ticks, uint64_t last, uint64_t freq) {
    return (ticks - last) * 1'000'000ull / freq;
}

} // namespace JStars::Net::CriClock
