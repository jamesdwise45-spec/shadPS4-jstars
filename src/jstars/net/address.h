// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// address.h -- a plain IPv4/IPv6 address + UDP port, independent of the socket headers. Never printed in logs: the netplay
// layer names the PCs "peer0" (host) and "peer1" (joiner) instead.
#pragma once

#include <array>
#include <cstdint>

namespace JStars::Net {

struct NetAddress {
    bool v6 = false;
    std::array<uint8_t, 16> ip{}; // IPv4 uses ip[0..3] (network order)
    uint16_t port = 0;

    static NetAddress V4(uint8_t a, uint8_t b, uint8_t c, uint8_t d, uint16_t port) {
        NetAddress n;
        n.ip[0] = a;
        n.ip[1] = b;
        n.ip[2] = c;
        n.ip[3] = d;
        n.port = port;
        return n;
    }
    static NetAddress Loopback4(uint16_t port) { return V4(127, 0, 0, 1, port); }

    // ::ffff:a.b.c.d is the same host as a.b.c.d.
    bool IsV4Mapped() const {
        if (!v6)
            return false;
        for (int i = 0; i < 10; ++i)
            if (ip[size_t(i)] != 0)
                return false;
        return ip[10] == 0xFF && ip[11] == 0xFF;
    }
    NetAddress Normalized() const {
        if (!IsV4Mapped())
            return *this;
        NetAddress n;
        n.ip[0] = ip[12];
        n.ip[1] = ip[13];
        n.ip[2] = ip[14];
        n.ip[3] = ip[15];
        n.port = port;
        return n;
    }
    bool IsUnspecified() const {
        const int len = v6 ? 16 : 4;
        for (int i = 0; i < len; ++i)
            if (ip[size_t(i)] != 0)
                return false;
        return true;
    }
    friend bool operator==(const NetAddress& a0, const NetAddress& b0) {
        const NetAddress a = a0.Normalized(), b = b0.Normalized();
        if (a.v6 != b.v6 || a.port != b.port)
            return false;
        const int len = a.v6 ? 16 : 4;
        for (int i = 0; i < len; ++i)
            if (a.ip[size_t(i)] != b.ip[size_t(i)])
                return false;
        return true;
    }
};

} // namespace JStars::Net
