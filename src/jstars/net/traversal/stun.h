// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// stun.h -- STUN (RFC 8489) and TURN (RFC 8656) messages and a small TURN client over UDP. Own code written from the
// RFCs: the public address comes from a STUN Binding request (stun.cloudflare.com by default), the last-resort relay is
// a standard TURN server (Cloudflare Realtime TURN) with short-lived credentials from our Worker.
//
// Nothing here owns a socket or a clock: the caller passes datagrams in and gets datagrams out (SendFn), so the host
// tests drive it with a fake TURN server. Nothing logs; Error() is plain words without addresses.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "jstars/net/address.h"

namespace JStars::Net::Traversal {

inline constexpr uint32_t kStunCookie = 0x2112A442;
using StunTxid = std::array<uint8_t, 12>;

// A STUN message (first two bits 00, magic cookie at byte 4) or TURN ChannelData (first byte 0x40-0x7F).
bool IsStun(const uint8_t* p, size_t n);
bool IsChannelData(const uint8_t* p, size_t n);

// Binding request with FINGERPRINT. The answer's XOR-MAPPED-ADDRESS is this socket's public address.
std::vector<uint8_t> BuildBindingRequest(const StunTxid& txid);
// True for a Binding success response with this txid; *mapped = XOR-MAPPED-ADDRESS (or MAPPED-ADDRESS).
bool ParseBindingResponse(const uint8_t* p, size_t n, const StunTxid& txid, NetAddress* mapped);

// ---- TURN client (one allocation, UDP) ----------------------------------------------------------------------------
class TurnClient {
public:
    struct Config {
        NetAddress server;       // the TURN server (UDP)
        std::string username, password;
        uint32_t lifetime_s = 600;
    };
    using SendFn = std::function<void(const NetAddress& to, const uint8_t* p, size_t n)>;

    TurnClient(Config cfg, SendFn send);

    // Sends the Allocate request (the 401 challenge is answered with the long-term credential).
    void Start(int64_t now_us);
    // Every datagram that came from cfg.server. Returns true when it was TURN traffic (consumed). When it carried
    // data from a peer (Data indication or ChannelData), *has_data is true and *from_peer / *payload are set.
    bool OnDatagram(const uint8_t* p, size_t n, int64_t now_us, NetAddress* from_peer, std::vector<uint8_t>* payload,
                    bool* has_data);
    // The same for a socket anyone can send to: a datagram whose sender is not the TURN server (address and port) is
    // dropped and counted, never parsed (a forged ChannelData would otherwise reach the game as the other PC's data).
    bool OnDatagramFrom(const NetAddress& from, const uint8_t* p, size_t n, int64_t now_us, NetAddress* from_peer,
                        std::vector<uint8_t>* payload, bool* has_data);
    uint64_t DroppedForeign() const; // datagrams OnDatagramFrom dropped
    NetAddress Server() const;
    // Retransmissions, and refreshes before expiry: allocation (lifetime), permissions (5 min), channels (10 min).
    void Tick(int64_t now_us);

    bool Allocated() const;
    bool Failed() const;
    const std::string& Error() const;
    NetAddress Relayed() const; // XOR-RELAYED-ADDRESS: give this to the other PC as the relay candidate
    NetAddress Mapped() const;  // XOR-MAPPED-ADDRESS from the Allocate answer (this socket's public address)

    // CreatePermission for peer's IP and ChannelBind for peer's ip:port (both kept fresh by Tick).
    void Permit(const NetAddress& peer, int64_t now_us);
    // Sends to a peer through the relay: ChannelData once the channel is bound, else a Send indication. False when
    // not allocated.
    bool SendTo(const NetAddress& peer, const uint8_t* p, size_t n, int64_t now_us);
    // Refresh with lifetime 0 (frees the allocation on the server).
    void Close(int64_t now_us);

    // Renewed credentials (the Worker's last 20 minutes, API v1.3): requests in flight go again with them and a Refresh
    // checks them at once. RFC 8656 lets a server insist on the username the allocation was made with: a server that
    // refuses the new ones (441, or 401 with no new nonce) gets the previous ones back and RenewRefused() turns true.
    void SetCredentials(const std::string& username, const std::string& password, int64_t now_us);
    bool RenewRefused() const;

    ~TurnClient();
    TurnClient(const TurnClient&) = delete;
    TurnClient& operator=(const TurnClient&) = delete;

private:
    struct Impl;
    Impl* impl_;
};

} // namespace JStars::Net::Traversal
