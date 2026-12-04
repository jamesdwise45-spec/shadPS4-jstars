// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "pad_mask.h"

#include <algorithm>
#include <cmath>

namespace JStars::Netcore {

namespace {

// The game's axis value is byte/255*2-1 = (2*byte-255)/255; in units of 1/255 that is the odd integer 2*byte-255.
int Axis(uint8_t b) {
    return 2 * int(b) - 255;
}

} // namespace

bool StickInDeadzone(uint8_t x, uint8_t y) {
    // m <= 0.24 with m = sqrt(dx^2 + dy^2) / 255: dx^2 + dy^2 <= (0.24 * 255)^2 = 3745.44 (game boundary: 4064.06).
    const int dx = Axis(x), dy = Axis(y);
    return dx * dx + dy * dy <= 3745;
}

bool StickNoDirection(uint8_t x, uint8_t y) {
    if (StickInDeadzone(x, y))
        return true;
    // Game (.text+0x34f74e..0x34f7c4, then the 0.5 threshold at .text+0x34f915..0x34f947): s = (min(m,1) - 0.25) /
    // 0.75, axis' = axis * s / m; a direction bit is set when |axis'| > 0.5.
    const double nx = Axis(x) / 255.0, ny = Axis(y) / 255.0;
    const double m = std::sqrt(nx * nx + ny * ny);
    const double s = (std::min(m, 1.0) - 0.25) / 0.75;
    const double k = s / m;
    return std::fabs(nx * k) <= 0.45 && std::fabs(ny * k) <= 0.45;
}

bool SameForGame(const Input8& a, const Input8& b, PadMask mask) {
    if (a.flags != b.flags)
        return false;
    if (mask == PadMask::Exact)
        return a.buttons == b.buttons && a.lx == b.lx && a.ly == b.ly && a.rx == b.rx && a.ry == b.ry;
    if (((a.buttons ^ b.buttons) & uint16_t(~kUnreadButtons)) != 0)
        return false;
    const bool left_same = (a.lx == b.lx && a.ly == b.ly) ||
                           (StickInDeadzone(a.lx, a.ly) && StickInDeadzone(b.lx, b.ly)) ||
                           (mask == PadMask::StickGate && StickNoDirection(a.lx, a.ly) &&
                            StickNoDirection(b.lx, b.ly));
    if (!left_same)
        return false;
    return (a.rx == b.rx && a.ry == b.ry) || (StickInDeadzone(a.rx, a.ry) && StickInDeadzone(b.rx, b.ry));
}

} // namespace JStars::Netcore
