// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// udp_transport.h -- netcore's Transport over one real non-blocking UDP socket (Winsock on Windows, BSD sockets elsewhere).
//
// Offline safety (same rule as the fork's game P2P socket): unless online was explicitly switched on, the socket binds
// 127.0.0.1 (or ::1), so nothing outside this PC can reach it and no firewall prompt appears.
//
// Addresses are small slots: slot 0 = host (peer0), slot 1 = joiner (peer1). The joiner fills slot 0 from the join code.
// The host does not know the joiner's address in advance: a datagram from an unknown sender is handed up with
// from = kUnknownBase + k, and the netplay layer adopts it into slot 1 (Adopt) only after a handshake packet with the right
// session nonce. Sends to an unknown index reach that sender (used for one short "wrong session" reply).
//
// Nothing here logs. Addresses are never printed anywhere; logs say "peer0" / "peer1" (SlotName).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <vector>
#include <span>
#include <string>

#include "address.h"
#include "jstars/netcore/transport.h"

namespace JStars::Net {

inline constexpr uint16_t kDefaultPort = 31415;

// Implemented by transports that can bind an unknown sender to a peer slot after it proved itself.
class AddressAdopter {
public:
    virtual ~AddressAdopter() = default;
    virtual bool Adopt(int from, int address) = 0;
};

struct UdpConfig {
    uint16_t port = kDefaultPort; // 0 = any free port
    bool online = false;          // false: bind loopback only (the default until the player clicks Host/Join)
    bool ipv6 = false;            // IPv6 socket (dual-stack when online)
    bool allow_fallback = true;   // port busy (second instance on this PC): try the next 16 ports
    bool has_bind = false;        // online + IPv4 socket: bind this one address instead of every adapter
    NetAddress bind;
};

struct UdpStats {
    uint64_t sent = 0, received = 0, bytes_sent = 0, bytes_received = 0;
    uint64_t send_errors = 0, dropped_oversize = 0, dropped_no_slot = 0, unknown_senders = 0;
    uint64_t largest_sent = 0;  // bytes of the largest datagram handed to Send
    uint64_t over_vpn_size = 0; // datagrams above kVpnSafeDatagram (sent anyway; would fragment inside a VPN tunnel)
};

// Every netplay datagram stays at or below this (netcore kMaxPacket, state sync kSyncPacketCap): WireGuard tunnels
// (Tailscale) carry 1280-byte IP packets, so anything larger is fragmented on the VPN route.
inline constexpr size_t kVpnSafeDatagram = 1200;

class UdpTransport final : public Netcore::Transport, public AddressAdopter {
public:
    static constexpr int kSlots = 8;
    static constexpr int kUnknownBase = 1000;
    static constexpr int kUnknownRing = 8;
    static constexpr size_t kMaxDatagram = 1500;

    UdpTransport() = default;
    ~UdpTransport() override;
    UdpTransport(const UdpTransport&) = delete;
    UdpTransport& operator=(const UdpTransport&) = delete;

    // Opens and binds. On failure returns false and a plain-language reason in *error.
    bool Open(const UdpConfig& cfg, std::string* error = nullptr);
    void Close();
    bool IsOpen() const { return open_; }
    uint16_t BoundPort() const { return port_; }
    bool BoundToLoopback() const { return loopback_; }

    void SetPeer(int address, const NetAddress& addr);
    void ClearPeer(int address);
    bool PeerBound(int address) const;
    bool Adopt(int from, int address) override;
    const UdpStats& Stats() const { return stats_; }

    // "peer0", "peer1", ... ("unknown" for an unbound sender). The only way a PC is ever named in a log.
    static const char* SlotName(int address);

    // Netcore::Transport
    void Send(int to, std::span<const uint8_t> data) override;
    int Receive(int& from, uint8_t* buf, size_t cap) override;

    // Test-only impairment (netplay test switches JSTARS_NETPLAY_TEST_LAG_MS / _LOSS_PCT; off by default): every
    // received datagram is held `lag_us` before Receive hands it up (both copies set it: lag each way), and every
    // sent datagram is dropped with probability `loss_pct` / 100 (deterministic per seed).
    void SetTestImpairment(int64_t lag_us, double loss_pct, uint64_t seed);
    struct ImpairStats {
        uint64_t held = 0, dropped = 0;
    };
    const ImpairStats& Impairment() const { return impair_stats_; }

private:
    int ReceiveRaw(int& from, uint8_t* buf, size_t cap);
    struct Held {
        int64_t due;
        int from;
        std::vector<uint8_t> bytes;
    };
    int64_t lag_us_ = 0;
    uint32_t loss_ppm_ = 0;
    uint64_t rng_ = 0;
    std::deque<Held> held_;
    std::array<uint8_t, kMaxDatagram> rx_held_{};
    ImpairStats impair_stats_;

    struct Slot {
        bool bound = false;
        NetAddress addr;
    };
    bool SendTo(const NetAddress& a, const uint8_t* p, size_t n);

    uint64_t sock_ = ~uint64_t(0);
    bool open_ = false;
    bool v6_ = false;
    bool loopback_ = true;
    bool wsa_ = false;
    uint16_t port_ = 0;
    std::array<Slot, kSlots> slots_{};
    std::array<Slot, kUnknownRing> unknown_{};
    int unknown_next_ = 0;
    UdpStats stats_;
    std::array<uint8_t, 2048> rx_{}; // larger than kMaxDatagram: an oversize datagram is seen whole (or as 2048) and dropped
};

} // namespace JStars::Net
