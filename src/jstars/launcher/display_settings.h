// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

// The launcher's Display and Resolution rows over shadPS4's own window settings (EmulatorSettings GPU group,
// sdl_window.cpp): full_screen, full_screen_mode ("Windowed" / "Fullscreen" / "Fullscreen (Borderless)", the strings of
// the emulator's own settings dialog), window_width, window_height. The game reads them when it starts. Presentation
// only: the game's internal render size (internal_screen_width/height) is not touched, and none of these is in the
// netplay handshake (its match settings are JSTARS_* environment words, net/netplay_profile.cpp ConfigText). Pure.
namespace JStars::Launcher::Display {

enum class Mode : std::uint8_t { Windowed, Fullscreen, Borderless };

inline constexpr const char* kModeWindowed = "Windowed";
inline constexpr const char* kModeFullscreen = "Fullscreen";
inline constexpr const char* kModeBorderless = "Fullscreen (Borderless)";

/// The emulator's window keys, as read from and written to EmulatorSettings.
struct Config {
    bool full_screen = false;
    std::string full_screen_mode = kModeWindowed;
    std::uint32_t width = 1280;
    std::uint32_t height = 720;
    bool operator==(const Config&) const = default;
};

struct Size {
    std::uint32_t w = 0, h = 0;
    bool operator==(const Size&) const = default;
};

/// What the game does with `c` (sdl_window.cpp): not full screen = a window; full screen with the mode "Fullscreen" =
/// exclusive full screen; full screen with any other mode (also the old "Windowed" + full_screen of the launcher's
/// earlier On / Off row) = the desktop-sized borderless window.
inline Mode ModeOf(const Config& c) {
    if (!c.full_screen) {
        return Mode::Windowed;
    }
    return c.full_screen_mode == kModeFullscreen ? Mode::Fullscreen : Mode::Borderless;
}

inline void SetMode(Config& c, Mode m) {
    c.full_screen = m != Mode::Windowed;
    c.full_screen_mode = m == Mode::Windowed     ? kModeWindowed
                         : m == Mode::Fullscreen ? kModeFullscreen
                                                 : kModeBorderless;
}

/// The row's words.
inline const char* ModeName(Mode m) {
    switch (m) {
    case Mode::Windowed:
        return "Windowed";
    case Mode::Fullscreen:
        return "Full screen";
    case Mode::Borderless:
        return "Borderless full screen";
    }
    return "";
}

/// Left / Right / Confirm: the next mode (dir -1 = back, otherwise forward), wrapping.
inline Mode NextMode(Mode m, int dir) {
    const int n = 3;
    return static_cast<Mode>((static_cast<int>(m) + (dir < 0 ? n - 1 : 1)) % n);
}

/// The 16:9 sizes the row offers.
inline const std::vector<Size>& CommonSizes() {
    static const std::vector<Size> sizes{{1280, 720}, {1600, 900}, {1920, 1080}, {2560, 1440}, {3840, 2160}};
    return sizes;
}

/// The sizes to cycle through: the common ones that fit `screen` (all of them when the screen size is unknown, 0),
/// smallest first, plus `current` when it is none of them (a size set elsewhere stays reachable).
inline std::vector<Size> SizeChoices(Size screen, Size current) {
    std::vector<Size> out;
    for (const Size& s : CommonSizes()) {
        if (screen.w == 0 || screen.h == 0 || (s.w <= screen.w && s.h <= screen.h)) {
            out.push_back(s);
        }
    }
    if (current.w != 0 && current.h != 0 && std::find(out.begin(), out.end(), current) == out.end()) {
        out.push_back(current);
        std::sort(out.begin(), out.end(), [](const Size& a, const Size& b) {
            const std::uint64_t pa = std::uint64_t(a.w) * a.h, pb = std::uint64_t(b.w) * b.h;
            return pa < pb || (pa == pb && a.w < b.w);
        });
    }
    return out;
}

/// Left / Right / Confirm on the Resolution row: the next choice after `current` (dir -1 = back), wrapping.
inline Size NextSize(Size screen, Size current, int dir) {
    const auto choices = SizeChoices(screen, current);
    if (choices.empty()) {
        return current;
    }
    const auto it = std::find(choices.begin(), choices.end(), current);
    const int n = static_cast<int>(choices.size());
    const int i = it == choices.end() ? 0 : static_cast<int>(it - choices.begin());
    return choices[static_cast<size_t>((i + (dir < 0 ? n - 1 : 1)) % n)];
}

/// "1920 x 1080", with " (your screen)" when it is the screen's own size.
inline std::string SizeText(Size s, Size screen) {
    std::string t = std::to_string(s.w) + " x " + std::to_string(s.h);
    if (screen.w != 0 && s == screen) {
        t += " (your screen)";
    }
    return t;
}

/// The size the game shows at: the screen's in Borderless (when known), else the chosen one.
inline Size ShownSize(const Config& c, Size screen) {
    if (ModeOf(c) == Mode::Borderless && screen.w != 0 && screen.h != 0) {
        return screen;
    }
    return Size{c.width, c.height};
}

} // namespace JStars::Launcher::Display
