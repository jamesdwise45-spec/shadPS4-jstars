// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// ping_meter.h -- the in-match ping readout's pure parts (no ImGui, no game): the 1 s average of the netplay link's
// own round-trip samples, the good / fair / poor cue, the text, and where the readout sits in the overlay's
// 1920 x 1080 design space (top left, above the fight HUD's team bars). The overlay draws it; nothing here
// touches the game, so it can't change what either PC simulates.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <deque>
#include <string>
#include <utility>

namespace JStars::Online::Ping {

/// Round-trip samples averaged over the last `window_s` seconds.
class Meter {
public:
    explicit Meter(double window_s = 1.0) : window_s_(window_s) {}

    /// One sample at `now_s` (any monotonic clock in seconds). Samples <= 0 or not finite (no measure yet) are
    /// ignored.
    void Add(double now_s, double rtt_ms) {
        if (!(rtt_ms > 0.0) || !std::isfinite(rtt_ms)) {
            return;
        }
        samples_.emplace_back(now_s, rtt_ms);
        Trim(now_s);
    }

    /// The average over the window, rounded to whole ms; -1 when the window holds no sample.
    int Shown(double now_s) {
        Trim(now_s);
        if (samples_.empty()) {
            return -1;
        }
        double sum = 0.0;
        for (const auto& s : samples_) {
            sum += s.second;
        }
        return static_cast<int>(std::lround(sum / static_cast<double>(samples_.size())));
    }

    void Clear() { samples_.clear(); }
    std::size_t Size() const { return samples_.size(); }

private:
    void Trim(double now_s) {
        while (!samples_.empty() && now_s - samples_.front().first > window_s_) {
            samples_.pop_front();
        }
        while (samples_.size() > kMaxSamples) {
            samples_.pop_front();
        }
    }
    static constexpr std::size_t kMaxSamples = 1024; // ~60 a second; a bound if the clock stalls
    double window_s_;
    std::deque<std::pair<double, double>> samples_;
};

enum class Tier { Good, Fair, Poor };

constexpr int kGoodBelowMs = 60;
constexpr int kFairBelowMs = 120;

/// <60 ms good, <120 ms fair, otherwise poor.
constexpr Tier TierFor(int ms) {
    return ms < kGoodBelowMs ? Tier::Good : ms < kFairBelowMs ? Tier::Fair : Tier::Poor;
}

/// Lit signal bars (of the game's 5-bar art) for a tier: 5, 3, 1.
constexpr int BarsFor(Tier t) {
    return t == Tier::Good ? 5 : t == Tier::Fair ? 3 : 1;
}

/// Text colour (0xRRGGBB) for a tier, from the game's palette: the status white, the notice yellow, the
/// team-bar red.
constexpr unsigned ColourFor(Tier t) {
    return t == Tier::Good ? 0xFFFFFFu : t == Tier::Fair ? 0xFFD23Au : 0xFF4A3Au;
}

/// "Ping 42 ms" (a value over 999 shows as 999).
inline std::string Text(int ms) {
    return "Ping " + std::to_string(std::clamp(ms, 0, 999)) + " ms";
}

/// The readout is drawn only for a linked online match whose link runs and has a measure: never offline.
constexpr bool Visible(bool netplay_session, bool link_running, int shown_ms) {
    return netplay_session && link_running && shown_ms >= 0;
}

// ---- placement (1920 x 1080 design space, letterboxed to the screen like the rest of the overlay) -------------

struct Box {
    float x = 0, y = 0, w = 0, h = 0;
    float x1() const { return x + w; }
    float y1() const { return y + h; }
};

constexpr float kDesignW = 1920.0f, kDesignH = 1080.0f;

/// The part of the screen the readout may use: inside the window with a small margin.
constexpr Box kSafe{24.0f, 6.0f, kDesignW - 48.0f, kDesignH - 12.0f};

/// The fight HUD and the other overlay strips, measured on fight captures (1280 x 720 scaled by 1.5): the team
/// life bars with the clash emblem, the bottom-left fighter panel, the bottom-right map and timer, the tester
/// status strip and the emulator's FPS counter (top right).
constexpr Box kKeepOut[] = {
    {180.0f, 60.0f, 1560.0f, 66.0f},   // team life bars (top edge of their flourish at ~63)
    {780.0f, 60.0f, 360.0f, 140.0f},   // clash emblem under the bars
    {150.0f, 795.0f, 735.0f, 285.0f},  // fighter panel, bottom left
    {1245.0f, 690.0f, 585.0f, 390.0f}, // map and timer, bottom right
    {1330.0f, 20.0f, 570.0f, 54.0f},   // tester status strip (hub_layout.json "status")
    {1760.0f, 0.0f, 160.0f, 56.0f},    // emulator FPS counter
};

// The strip's inner layout (design px): the signal-bar frame and where the text starts.
constexpr float kStripH = 44.0f;
constexpr Box kBarsFrame{36.0f, 6.0f, 64.0f, 32.0f}; // relative to the strip
constexpr float kTextX = 112.0f;                     // relative to the strip
constexpr float kTextPadR = 28.0f;
constexpr float kTextSize = 26.0f;
constexpr float kMaxTextW = 240.0f;

/// The strip for a text `text_w` design px wide (clamped): top left, above the team bars.
inline Box StripBox(float text_w) {
    const float tw = std::clamp(text_w, 0.0f, kMaxTextW);
    return Box{kSafe.x + 8.0f, kSafe.y + 4.0f, kTextX + tw + kTextPadR, kStripH};
}

inline bool Overlaps(const Box& a, const Box& b) {
    return a.x < b.x1() && b.x < a.x1() && a.y < b.y1() && b.y < a.y1();
}

inline bool Inside(const Box& in, const Box& out) {
    return in.x >= out.x && in.y >= out.y && in.x1() <= out.x1() && in.y1() <= out.y1();
}

/// Design space to a `screen_w` x `screen_h` screen, letterboxed (the same mapping as hub_art's ToScreen).
inline Box ToScreen(const Box& b, float screen_w, float screen_h) {
    const float s = std::min(screen_w / kDesignW, screen_h / kDesignH);
    const float ox = (screen_w - kDesignW * s) * 0.5f, oy = (screen_h - kDesignH * s) * 0.5f;
    return Box{ox + b.x * s, oy + b.y * s, b.w * s, b.h * s};
}

} // namespace JStars::Online::Ping
