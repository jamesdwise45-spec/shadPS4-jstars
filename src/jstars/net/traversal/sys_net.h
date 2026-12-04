// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// sys_net.h -- the operating-system side of the connection ladder: the ladder's sockets (one IPv4 and one IPv6 socket
// on the same port, the IPv4 one allowed to broadcast) and this PC's own addresses, sorted into candidate kinds
// (home network, VPN app, IPv6, public), plus the home router's address for the port mapping. Nothing logs addresses.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "jstars/net/address.h"
#include "jstars/net/traversal/wire.h"

namespace JStars::Net::Traversal {

// Adapter names of the VPN apps the ladder knows (case-insensitive substring of the name or description).
bool IsVpnAdapterName(const std::string& name);

// One unicast address of one adapter -> its candidate kind. False: not a candidate (loopback, link-local, Teredo,
// 6to4, unique-local outside a VPN adapter, unspecified, multicast).
bool ClassifyAddress(const NetAddress& a, bool vpn_adapter, PathKind* kind);

struct LocalNet {
    std::vector<Candidate> cands; // ports = 0 (the caller sets the ladder port)
    bool have_gateway = false;
    NetAddress gateway;           // IPv4 default gateway of the home network adapter
    NetAddress gateway_local;     // this PC's IPv4 address on that network
};
// GetAdaptersAddresses on Windows (adapters that are up); empty elsewhere.
LocalNet GatherLocal();

class LadderSocket {
public:
    LadderSocket() = default;
    ~LadderSocket();
    LadderSocket(const LadderSocket&) = delete;
    LadderSocket& operator=(const LadderSocket&) = delete;

    // Binds IPv4 (every adapter, broadcast allowed) and, when the PC has IPv6, an IPv6-only socket on the same port.
    // port 0 = any free port (both sockets get the same one). loopback: 127.0.0.1 only (the relay proxy's game side).
    bool Open(uint16_t port, bool loopback, std::string* error);
    void Close();
    bool IsOpen() const;
    bool HasV6() const;
    uint16_t Port() const { return port_; }

    void Send(const NetAddress& to, const uint8_t* p, size_t n);
    // Waits up to timeout_ms for one datagram. Returns its size (0 = nothing).
    size_t Receive(uint8_t* buf, size_t cap, NetAddress* from, int timeout_ms);
    // Waits up to timeout_ms until either socket has a datagram (the relay proxy's two sides).
    static void WaitAny(const LadderSocket& a, const LadderSocket& b, int timeout_ms);

private:
    uint64_t s4_ = ~0ull, s6_ = ~0ull;
    uint16_t port_ = 0;
    bool wsa_ = false;
};

} // namespace JStars::Net::Traversal
