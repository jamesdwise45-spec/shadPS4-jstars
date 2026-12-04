// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// connect.h -- runs the connection ladder (ladder.h) for the game before the netplay handshake: opens the ladder's
// sockets on the port the game will use, gathers this PC's addresses, opens a router port while hosting (removed again
// at exit), talks to the meeting Worker when one is set, writes the join code (host) and the status file the launcher
// shows, and returns where the game's socket should go. A relay path keeps a small loopback proxy running for the
// game (the joiner's TURN allocation), so the game's own socket code does not change.
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "jstars/net/address.h"
#include "jstars/net/traversal/wire.h"

namespace JStars::Net::Traversal {

struct ConnectOptions {
    bool joiner = false;
    bool lobby = false;             // a lobby session: both PCs meet through the Worker, nothing is typed
    uint64_t nonce = 0;             // the session nonce (host: chosen by the caller)
    uint16_t port = 0;              // host: the port to open (the next 16 are tried when busy); joiner: 0 = any
    std::vector<Candidate> remote;  // joiner: the host's candidates from the join code (empty in a lobby session)
    std::string signal_url;         // launcher.json signal_url / JSTARS_SIGNAL_URL; "" = steps 1-4 only
    std::string token;              // lobby member token (JSTARS_NETPLAY_TOKEN), "" for join codes
    std::string key;                // lobby role key (JSTARS_NETPLAY_KEY, API v1.3), "" for join codes
    std::string stun_server = "stun.cloudflare.com:3478";
    std::string code_file;          // host, join-code games: the join code goes here once the candidates are known
    std::string status_file;        // status.h; "" = none
    std::string events_file;        // one JSON line about the chosen path is appended here; "" = none
    bool port_map = true;           // host: try UPnP / NAT-PMP / PCP (JSTARS_NETPLAY_PORT_MAP=0 turns it off)
    bool loopback_only = false;     // tests: one 127.0.0.1 candidate, no broadcast, no router, loopback sockets
    std::function<void(const std::string&)> on_status; // plain status line ("Connecting...", the reason)
};

struct ConnectPlan {
    bool ok = false;
    uint16_t port = 0;       // open the game's socket on this port (allow no fallback; relay: the proxy's game port)
    bool loopback = false;   // relay: the game talks to the local proxy only
    bool ipv6 = false;       // the peer is an IPv6 address: open a dual-stack socket
    NetAddress peer;         // joiner: SetPeer(0, peer); host: the game adopts the first handshake sender
    std::string path;        // lan / vpn / ipv6 / router / punch / peer / relay
    int rtt_ms = -1;
    std::string detail;      // one line per path kind for the log and the status file
    std::string reason;      // plain words when !ok
    std::string event_json;  // the events.jsonl line (no addresses)
};

// Blocking (the game thread, before the handshake). A join-code host waits until a joiner links; Shutdown() from
// another thread (the window was closed) makes it return a failed plan within about 50 ms.
ConnectPlan Connect(const ConnectOptions& opt);

// At exit: stops the relay proxy, removes the router port mapping, says bye to the Worker when not linked. Blocks at
// most about 3 s. Safe to call when Connect never ran, and more than once.
void Shutdown();

// The relay proxy's game-side rule (exposed for the tests): loopback IPv4 only; with the game's port known, only
// 127.0.0.1:<game_port>; else the first loopback sender and then only that one.
bool AcceptGameSide(const NetAddress& from, uint16_t game_port, bool have_game, const NetAddress& game);
// The events.jsonl line written when the relay proxy stops: datagrams dropped from senders other than the TURN server
// (dropped_relay) and other than the game's socket (dropped_local).
std::string RelayEndJson(uint64_t dropped_relay, uint64_t dropped_local);

// The events.jsonl line (exposed for the tests).
std::string EventJson(bool joiner, bool ok, const std::string& path, int rtt_ms, int64_t elapsed_ms,
                      const std::string& tried, bool server, const std::string& reason);

} // namespace JStars::Net::Traversal
