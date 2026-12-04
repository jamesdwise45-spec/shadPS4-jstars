// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// ladder.h -- the connection ladder: both PCs probe every candidate path at once and the joiner locks in the best one
// before the netplay handshake. ICE-like (RFC 8445 ideas: candidates, checks on every pair, learned "peer" candidates,
// nomination by one side), much smaller. Paths, best first when equally fast:
//   1 same home network (+ one LAN broadcast probe), 2 VPN app addresses (Tailscale / ZeroTier / Radmin),
//   3 IPv6 (both PCs send first, so home routers open their firewall), 4 a router port opened by UPnP / NAT-PMP / PCP,
//   5 hole punching (public addresses from STUN, exchanged through the meeting Worker), 6 a TURN relay (joiner side).
// Steps 5 and 6 need the Worker (signal.h); without it the ladder uses 1-4 and the candidates in the join code.
//
// Pure state machine: no socket, no clock, no thread. The driver (connect.cpp) feeds datagrams and time; the host
// tests drive two ladders over a simulated network with NATs. Nothing logs; reports name path kinds, never addresses.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "jstars/net/address.h"
#include "jstars/net/traversal/signal.h"
#include "jstars/net/traversal/stun.h"
#include "jstars/net/traversal/wire.h"

namespace JStars::Net::Traversal {

struct LadderConfig {
    bool joiner = false;
    uint64_t session = 0;                 // the join code's nonce
    std::vector<Candidate> local;         // this PC's candidates (ports = the ladder socket's port)
    std::vector<Candidate> remote;        // joiner: from the join code
    bool ipv6_socket = true;              // false: IPv4-only socket, IPv6 candidates are skipped
    uint16_t broadcast_port = 0;          // joiner: send one probe to 255.255.255.255:<port> (0 = no broadcast)
    bool expect_mapping = false;          // host: a router port mapping is on its way (MappingDone)
    int64_t timeout_us = 15'000'000;      // joiner: give up after this (0 = never: the host waits)
    int64_t relay_after_us = 3'000'000;   // joiner: ask for the relay when no direct path answered by then
    int64_t settle_us = 250'000;          // after the first answer, wait this long for faster paths
    int64_t nominate_us = 1'000'000;      // joiner: nominate this long at most, then go anyway
    int64_t linger_us = 300'000;          // host: keep answering this long after the nomination
    // Lobby sessions (both roles) and joiners: give up when the Worker says the other PC said bye or has not posted
    // for 45 s. A join-code host keeps waiting instead (a friend may try the same code again).
    bool give_up_on_peer_loss = false;
    int64_t hard_cap_us = 0;              // give up after this whatever happens (lobby: 4 minutes; 0 = none)
    // A lobby session meets only through the meeting server: when the server refuses the session or is closed for
    // today, both PCs give up at once; when it stays busy / unavailable for service_busy_us, too.
    bool lobby = false;
    int64_t service_busy_us = 30'000'000;
    // API v1.3: the Worker gives relay credentials to lobby sessions only. false (join-code sessions): no relay is
    // asked for, and the support line says why.
    bool relay_allowed = true;
};

struct PathReport {
    PathKind kind{};
    bool tried = false;     // a probe went to a path of this kind
    bool ok = false;        // and an answer came back
    int64_t rtt_us = -1;    // best round trip of this kind
};

struct LadderResult {
    bool done = false, ok = false;
    PathKind kind{};
    NetAddress peer;        // where the game sends (for a relay path: the other PC as the relay sees it)
    bool via_relay = false; // joiner: the chosen path goes through this PC's TURN allocation
    int64_t rtt_us = -1;
    int64_t elapsed_us = 0;
    std::vector<PathReport> paths;
    std::string reason;     // plain words when !ok
};

class Ladder {
public:
    using SendFn = std::function<void(const NetAddress& to, const uint8_t* p, size_t n)>;

    // `signal` may be null (no Worker configured). It must outlive the ladder.
    Ladder(LadderConfig cfg, SendFn send, SignalPort* signal);
    ~Ladder();
    Ladder(const Ladder&) = delete;
    Ladder& operator=(const Ladder&) = delete;

    void Start(int64_t now_us);
    void OnDatagram(const NetAddress& from, const uint8_t* p, size_t n, int64_t now_us);
    // Timers: probes, retransmissions, STUN, relay, nomination, timeout. Call every few ms (the driver: <= 20 ms).
    void Step(int64_t now_us);

    // Host: a router mapping arrived (or failed: pass nullptr).
    void MappingDone(const Candidate* mapped, int64_t now_us);

    // Host: the join code can be written (STUN answered or gave up, the mapping finished).
    bool CodeReady() const;
    // The candidates for the join code, best first, at most `max`.
    std::vector<Candidate> CodeCandidates(size_t max) const;
    // A probe from the other PC arrived (host: "your friend is connecting").
    bool PeerSeen() const;

    bool Done() const;
    const LadderResult& Result() const;
    // Joiner with a relay path: hands over the TURN client (the relay proxy keeps it alive). Null otherwise.
    std::unique_ptr<TurnClient> TakeTurn();
    // The relay credentials in use: when they came (the ladder's clock) and how long they last (0 = not said). For
    // RelayRenewer.
    int64_t TurnCredsAtUs() const;
    int TurnTtlS() const;
    // One line per path kind for the support bundle: "lan ok 3 ms; vpn none; ipv6 no answer; ..."
    std::string Detail() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Ranks and trims a candidate list the way the join code wants it (by kind, de-duplicated, at most `max`).
std::vector<Candidate> RankCandidates(std::vector<Candidate> c, size_t max);

} // namespace JStars::Net::Traversal
