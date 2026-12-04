// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>
#include <string>

#include "jstars/online/hub_model.h"
#include "jstars/overlay/hub_bridge.h"

// Connects the hub's page model to its backends: the profile store, the saved online settings and
// the firewall question (status read and the elevated helper, each on its own thread, answered through
// Poll()). Lives on the render thread (the overlay's Draw). Online is always on (owner 2026-12-04);
// nothing here contacts a server.
namespace JStars::Overlay::HubController {

/// The folder holding profiles, bindings and online.json (<user dir>/jstars).
std::filesystem::path Root();

/// Builds the model from what is saved (once; later calls do nothing).
void Init();
/// Feeds one hub input; returns true if the hub should close.
bool Feed(Bridge::Input input);
/// Picks up answers from background work. Call once per drawn frame.
void Poll();
/// After a "return" relaunch that offers a rematch (JSTARS_LOBBY_REMATCH): opens the lobby back into a room with the
/// same player. Does nothing otherwise, and only once.
void OpenLobbyRematch();
/// The model's current view.
Online::Hub::View View();

/// Saved online settings (online.json; an older file's "online" key is ignored: always on).
struct Saved {
    Online::Hub::Settings settings;
};
Saved LoadSaved(const std::filesystem::path& file);
bool WriteSaved(const std::filesystem::path& file, const Saved& saved);

} // namespace JStars::Overlay::HubController
