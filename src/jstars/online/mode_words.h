// SPDX-FileCopyrightText: Copyright 2026 jamesdwise45-spec
// SPDX-License-Identifier: GPL-2.0-or-later
//
// mode_words.h -- the one plain sentence for a Base / Enhanced mismatch (owner 2026-12-04: the two modes never play each
// other). Used by the in-game lobby (caught before any relaunch) and by the link handshake (the backstop). Pure, no deps.
#ifndef JSTARS_ONLINE_MODE_WORDS_H
#define JSTARS_ONLINE_MODE_WORDS_H

#include <string>
#include <string_view>

namespace JStars::Online {

// "enhanced" / "Enhanced" -> "Enhanced", "base" / "Base" -> "Base"; anything else as given.
inline std::string ModeWord(std::string_view m)
{
    if (m == "enhanced" || m == "Enhanced") return "Enhanced";
    if (m == "base" || m == "Base") return "Base";
    return std::string(m);
}

// who: "This room" (lobby) or "The other player" (handshake). theirs / yours: mode names or keys.
inline std::string ModeMismatchText(std::string_view who, std::string_view theirs, std::string_view yours)
{
    return std::string(who) + " is set to " + ModeWord(theirs) + " mode and you are on " + ModeWord(yours) +
           ". Both players need the same mode: change Mode in the launcher.";
}

} // namespace JStars::Online

#endif
