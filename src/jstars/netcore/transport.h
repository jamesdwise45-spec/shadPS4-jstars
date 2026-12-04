// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// transport.h -- what the session needs from the network: unreliable datagrams to/from small integer addresses.
// The session never blocks on it. A UDP transport maps addresses to sockaddrs (punch/relay are its business); the
// simulated transport lives in sim_network.h.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace JStars::Netcore {

class Transport {
public:
    virtual ~Transport() = default;
    // Fire and forget. `to` is an address from the session config. Datagrams up to Proto::kMaxPacket bytes.
    virtual void Send(int to, std::span<const uint8_t> data) = 0;
    // Pop one received datagram into buf (truncated datagrams must be dropped by the transport).
    // Returns its length, or -1 when nothing is pending. `from` is the sender's address.
    virtual int Receive(int& from, uint8_t* buf, size_t cap) = 0;
    // When the datagram the last Receive returned arrived (same clock as the session's now_us), or -1 if unknown.
    // A transport with a receive thread stamps each datagram on arrival; the session can then measure round trips and
    // the time-sync offset without the time it sat in a queue while the game was busy.
    virtual int64_t LastArrivalUs() const { return -1; }
};

} // namespace JStars::Netcore
