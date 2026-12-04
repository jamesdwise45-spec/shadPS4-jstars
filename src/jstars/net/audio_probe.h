// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>

#include "common/types.h"

// Diagnostic counters for the intro desync work: buffers the guest handed to sceAudioOutOutput,
// per port (relaxed atomics; counting changes nothing the game sees).
namespace JStars::Net::AudioProbe {
inline constexpr int kPorts = 32;
inline std::array<std::atomic<u64>, kPorts> outputs{};
inline void CountOutput(int port) {
    if (port >= 0 && port < kPorts) {
        outputs[static_cast<size_t>(port)].fetch_add(1, std::memory_order_relaxed);
    }
}
} // namespace JStars::Net::AudioProbe
