// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// The J-Stars Online hub overlay (an ImGui layer drawn over the game). Off unless JSTARS_HUB=1.
namespace JStars::Overlay::Hub {

/// Adds the hub layer to the overlay (call once the ImGui renderer is up).
void Register();

} // namespace JStars::Overlay::Hub
