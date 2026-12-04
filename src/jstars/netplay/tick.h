// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// tick.h -- the fight's simulation rate. The game runs its fight logic at 30 ticks a second (one tick = 33.3 ms), and every netplay
// rule in this folder that converts milliseconds into ticks uses these constants.
#pragma once

namespace JStars::Netplay {

inline constexpr int kFightTickHz = 30;
inline constexpr double kFightTickMs = 1000.0 / kFightTickHz;

} // namespace JStars::Netplay
