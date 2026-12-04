// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// port_map.h -- asks the home router to open a UDP port for this PC while it hosts, and reads the router's internet
// address: PCP (RFC 6887), then NAT-PMP (RFC 6886), then UPnP-IGD (SSDP discovery + SOAP AddPortMapping on
// WANIPConnection / WANPPPConnection). Own code written from the specifications. The mapping has a lease and is removed
// on exit (Unmap); a crash leaves at most the lease.
//
// Every endpoint is a parameter, so the host tests point it at fake routers on 127.0.0.1. Nothing here logs addresses;
// `detail` is plain text without addresses.
#pragma once

#include <array>
#include <cstdint>
#include <string>

#include "jstars/net/address.h"

namespace JStars::Net::Traversal {

enum class MapMethod : uint8_t { None, Pcp, NatPmp, Upnp };
const char* MapMethodName(MapMethod m); // "none", "pcp", "nat-pmp", "upnp"

struct MapRequest {
    uint16_t internal_port = 0;      // the game's UDP port
    uint16_t external_port = 0;      // wished-for external port (0 = same as internal)
    uint32_t lease_s = 7200;
    NetAddress gateway;              // IPv4 default gateway (PCP / NAT-PMP server); port ignored
    NetAddress local;                // this PC's IPv4 address on the gateway's network (UPnP NewInternalClient)
    uint16_t pmp_port = 5351;        // PCP / NAT-PMP server port (tests: a fake router's port)
    NetAddress ssdp_target = NetAddress::V4(239, 255, 255, 250, 1900); // tests: a fake router on 127.0.0.1
    int budget_ms = 2500;            // the whole MapUdpPort, all methods together
    bool try_pcp = true, try_pmp = true, try_upnp = true;
    std::string description = "J-Stars VS+ online";
};

struct MapResult {
    bool ok = false;
    MapMethod method = MapMethod::None;
    NetAddress external;             // the router's internet address + the opened port (when ok)
    uint32_t lease_s = 0;            // granted lease (0 = permanent: UPnP routers that only take permanent leases)
    std::string detail;              // plain words, no addresses: "pcp: no answer; nat-pmp: no answer; upnp: ok"
    // what Unmap / Refresh need
    std::array<uint8_t, 12> pcp_nonce{};
    std::string upnp_control_url;    // absolute http URL of the WAN*Connection control
    std::string upnp_service;        // its service type URN
};

// Blocking, at most req.budget_ms. Tries the methods in order and stops at the first that maps the port.
MapResult MapUdpPort(const MapRequest& req);
// Renews the lease (same method). False when the router said no / did not answer.
bool RefreshUdpPort(const MapRequest& req, MapResult& res);
// Removes the mapping (lease 0 / DeletePortMapping). False when the router did not confirm.
bool UnmapUdpPort(const MapRequest& req, const MapResult& res);

// The router's internet address is not on the internet: 100.64/10 (shared address space, CGNAT), 10/8, 172.16/12,
// 192.168/16, 0/8, 127/8, 169.254/16. Then a mapping on this router cannot help: the provider's NAT is in front.
bool IsNotInternetV4(const NetAddress& a);

} // namespace JStars::Net::Traversal
