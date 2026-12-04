// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// wire.h -- the connection ladder's datagrams: the meeting server (rendezvous, address echo, relay) and the probes the
// two PCs send each other before the netplay handshake. Own code, written from the ideas of ICE (RFC 8445: candidates,
// connectivity checks, nomination) and STUN (RFC 8489: the server tells a client the address it saw); the bytes are our
// own, much smaller format. tools/jstars-lobby/meet.py speaks the server side of the same format.
//
// Every datagram starts with a 20-byte header, all numbers big-endian:
//   0  magic 'J','S','M','1'   (netplay packets start 'J','N': the two never collide)
//   4  type  u8                (MsgType)
//   5  flags u8                bit 0: sender role (0 = host, 1 = joiner)
//   6  zero  u16
//   8  session u64             the join code's session nonce (64 random bits: only the two players know it)
//   16 txid u32                chosen by the sender of a request, echoed in the answer
// ADDR = family u8 (4 or 6) | port u16 | 4 or 16 address bytes.
// CAND = kind u8 (PathKind) | ADDR.         CANDS = count u8 (at most kMaxCandidates) | CAND * count.
//
//  type  name            direction            body
//  0x01  Echo            PC -> server         zero padding up to kEchoMinSize (never answered bigger than asked)
//  0x02  EchoReply       server -> PC         ADDR the server saw
//  0x03  Register        PC -> server         CANDS, zero padding up to kRegisterMinSize
//  0x04  RegisterReply   server -> PC         ADDR seen | peer u8 (0/1) | [ADDR peer seen | CANDS of peer] if peer
//                                             The server also sends one to the waiting PC when the second PC arrives.
//  0x05  RelayBind       PC -> relay port     zero padding up to kEchoMinSize
//  0x06  RelayBindReply  relay port -> PC     ADDR seen | peer bound u8 (0/1)
//  0x10  Probe           PC -> PC             t_us u64 | CANDS of the sender (so a host learns the joiner's list)
//  0x11  ProbeReply      PC -> PC             t_us u64 (echoed) | ADDR the probe came from
//  0x12  Nominate        joiner -> host       t_us u64: "this path is the one", sent on the chosen path
//  0x13  NominateReply   host -> joiner       t_us u64 (echoed)
//
// The relay port (meeting port + 1) forwards every datagram that is not a RelayBind from one bound PC of a session to
// the other bound PC, unchanged; anything from an address that is not bound is dropped. So the game itself needs no
// relay framing: it just sends to the relay's address.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "jstars/net/address.h"

namespace JStars::Net::Traversal {

inline constexpr uint8_t kMagic[4] = {'J', 'S', 'M', '1'};
inline constexpr size_t kHeaderSize = 20;
inline constexpr size_t kMaxCandidates = 12;
inline constexpr size_t kEchoMinSize = 64;      // Echo / RelayBind are padded to this (anti-amplification)
inline constexpr size_t kRegisterMinSize = 512; // Register is padded to this: the reply is never larger
inline constexpr size_t kMaxWire = 1200;
inline constexpr uint16_t kDefaultMeetPort = 31400; // the relay is on the next port

enum class MsgType : uint8_t {
    Echo = 0x01,
    EchoReply = 0x02,
    Register = 0x03,
    RegisterReply = 0x04,
    RelayBind = 0x05,
    RelayBindReply = 0x06,
    Probe = 0x10,
    ProbeReply = 0x11,
    Nominate = 0x12,
    NominateReply = 0x13,
};

// What a path is. The order is the tie-break when two paths answer equally fast (lower = preferred).
enum class PathKind : uint8_t {
    Lan = 1,       // an address on the home network (same router)
    Vpn = 2,       // Tailscale, ZeroTier or Radmin VPN address
    Ipv6 = 3,      // a global IPv6 address (no NAT; the router's firewall opens on outbound traffic)
    Public = 4,    // a public IPv4 address held by the PC itself (no router)
    Mapped = 5,    // a port the router opened for us (UPnP / NAT-PMP / PCP)
    Reflexive = 6, // the address the meeting server saw (hole punching)
    Peer = 7,      // an address a probe came from that neither list held (learned on the way)
    Relay = 8,     // through the meeting server's relay
};
const char* PathKindName(PathKind k);   // "lan", "vpn", "ipv6", "public", "router", "punch", "peer", "relay"
bool ValidPathKind(uint8_t k);

struct Candidate {
    PathKind kind = PathKind::Lan;
    NetAddress addr;
};

struct Header {
    MsgType type = MsgType::Echo;
    bool joiner = false;
    uint64_t session = 0;
    uint32_t txid = 0;
};

// One decoded datagram (fields not used by its type stay empty).
struct Message {
    Header h;
    NetAddress addr;                 // EchoReply / RegisterReply / RelayBindReply / ProbeReply: the address seen
    bool peer = false;               // RegisterReply: the other PC is registered; RelayBindReply: it is bound
    NetAddress peer_addr;            // RegisterReply
    std::vector<Candidate> cands;    // Register, Probe; RegisterReply: the peer's
    uint64_t t_us = 0;               // Probe / ProbeReply / Nominate / NominateReply
};

// True when the datagram starts with the ladder's magic (else it is a game packet).
bool IsLadderPacket(const uint8_t* p, size_t n);
std::vector<uint8_t> Encode(const Message& m);
bool Decode(const uint8_t* p, size_t n, Message& out);

} // namespace JStars::Net::Traversal
