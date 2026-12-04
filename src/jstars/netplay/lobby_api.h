// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// lobby_api.h -- the contract for opening and closing a netplay link at RUNTIME (from the menus) and for several matches on one open link, as
// an interface the PS4 glue implements. Declarations only (no implementation, no host test of its own: match_flow.h, which the rematch part
// rests on, is tested). One implementation serves every path (a link opened from the menus, a link opened by the online room pairing).
//
// THREAD: the game's main thread only (the thread that runs the frame hooks), except phase() and match_index(), which any thread may read.
// CONTRACT: open a link from the menus, not while a fight runs: the session starts at the first fight tick after the fight state anchors again
// (an open resets that anchor, so a fight still running would be anchored again mid-fight and the PCs would start on different ticks).
// Not ported: the room-server ("via a room on a relay server") variant of the earlier project's config, whose network layer is not the owner's
// code; the PS4 link comes from netcore and the online lobby (a direct address or a room the lobby resolved to peers).
#pragma once
#include <cstdint>
#include <string>

namespace JStars::Netplay::Lobby {

enum class Role : uint8_t { Host = 0, Join = 1 };
// What phase() returns: no link / settings handshake (waiting for the other players) / settings agreed, waiting for the first fight tick /
// match running / match ended (the link is still open; a new open() replaces it).
enum class Phase : uint8_t { Off = 0, Handshake = 1, Armed = 2, Running = 3, Ended = 4 };
inline const char* phase_text(Phase p)
{
    switch (p) {
    case Phase::Off: return "off";
    case Phase::Handshake: return "handshake";
    case Phase::Armed: return "armed";
    case Phase::Running: return "running";
    case Phase::Ended: return "ended";
    }
    return "?";
}

struct Config {
    Role role = Role::Host;
    uint16_t port = 0;       // host: the UDP port to bind (1..65535; 0 = any). Unused for a join.
    std::string join;        // join: "a.b.c.d:port" of the host (IPv4). Unused for a host.
};

class Api {
public:
    virtual ~Api() = default;
    // true = the link is opening (settings handshake, then the match starts at the first fight tick); false = refused, nothing changed (the
    // reason: reason()). A link in the handshake, armed or running is refused (close it first); an ended one is closed and replaced.
    virtual bool open(const Config& cfg) = 0;
    // Ends whatever is open: the other players are told (a handshake Cancel / leave, or the session's disconnect), the transport and its thread
    // go, and the state is ready for a new open(). Nothing open: does nothing.
    virtual void close() = 0;
    // Why the last open() returned false ("" after a successful one). Valid until the next open.
    virtual std::string reason() const = 0;
    virtual Phase phase() const = 0;

    // Several matches over one open link (match_flow.h). Each match has its own settings handshake under a session id made from the link's plan
    // and a match counter both sides keep; messages of an earlier match are ignored, and a side that is behind follows the other one's newer
    // match. A link opened by the online room pairing re-arms by itself after every match (and waits until the fight that ended is gone); a
    // link of open() stays ended unless the caller arms it here.
    // Arms the next match on the open link: true = armed (or already armed, or the link is still meeting the other players: its first match
    // arms by itself); the session starts at the next fight's anchor. Call it from the menus (it resets the fight anchor, like open()); it also
    // releases a re-armed match that still waits for the ended fight's scene to go. false = no link, or a match is running (end it first).
    virtual bool match_begin() = 0;
    // Ends the current match and keeps the link: a running match ends for every PC (the session's disconnect), a match still in its handshake is
    // cancelled (the others are told). Nothing open: does nothing.
    virtual void match_end() = 0;
    // The match counter of the open link (0 = its first match), for logs and display.
    virtual uint32_t match_index() const = 0;
};

} // namespace JStars::Netplay::Lobby
