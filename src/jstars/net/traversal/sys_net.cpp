// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "jstars/net/traversal/sys_net.h"

#include <algorithm>
#include <cctype>
#include <cstring>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <mstcpip.h>
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#endif

namespace JStars::Net::Traversal {

bool IsVpnAdapterName(const std::string& name) {
    std::string n(name);
    std::transform(n.begin(), n.end(), n.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    for (const char* k : {"tailscale", "zerotier", "radmin"}) {
        if (n.find(k) != std::string::npos) {
            return true;
        }
    }
    return false;
}

bool ClassifyAddress(const NetAddress& a0, bool vpn_adapter, PathKind* kind) {
    const NetAddress a = a0.Normalized();
    if (a.IsUnspecified()) {
        return false;
    }
    if (!a.v6) {
        const uint8_t b0 = a.ip[0], b1 = a.ip[1];
        if (b0 == 127 || b0 == 0 || b0 >= 224 || (b0 == 169 && b1 == 254)) {
            return false;
        }
        const bool priv = b0 == 10 || (b0 == 172 && (b1 & 0xF0) == 16) || (b0 == 192 && b1 == 168);
        const bool shared = b0 == 100 && (b1 & 0xC0) == 64; // 100.64/10: Tailscale hands these out
        if (vpn_adapter || shared) {
            *kind = PathKind::Vpn;
        } else {
            *kind = priv ? PathKind::Lan : PathKind::Public;
        }
        return true;
    }
    const uint8_t b0 = a.ip[0], b1 = a.ip[1];
    if (b0 == 0xFF || (b0 == 0xFE && (b1 & 0xC0) == 0x80)) {
        return false; // multicast, link-local
    }
    bool loop = true;
    for (int i = 0; i < 15; ++i) {
        loop = loop && a.ip[size_t(i)] == 0;
    }
    if (loop) {
        return false; // ::1
    }
    if ((b0 & 0xFE) == 0xFC) { // unique-local: only meaningful inside a VPN app (Tailscale fd7a:115c:a1e0::/48)
        if (!vpn_adapter) {
            return false;
        }
        *kind = PathKind::Vpn;
        return true;
    }
    if ((b0 & 0xE0) != 0x20) {
        return false; // not global unicast
    }
    if ((b0 == 0x20 && b1 == 0x01 && a.ip[2] == 0 && a.ip[3] == 0) || (b0 == 0x20 && b1 == 0x02)) {
        return false; // Teredo, 6to4
    }
    *kind = vpn_adapter ? PathKind::Vpn : PathKind::Ipv6;
    return true;
}

#ifdef _WIN32

namespace {

NetAddress FromSockaddr(const sockaddr* sa) {
    NetAddress n;
    if (sa->sa_family == AF_INET) {
        const auto* s4 = reinterpret_cast<const sockaddr_in*>(sa);
        std::memcpy(n.ip.data(), &s4->sin_addr, 4);
        n.port = ntohs(s4->sin_port);
    } else if (sa->sa_family == AF_INET6) {
        const auto* s6 = reinterpret_cast<const sockaddr_in6*>(sa);
        n.v6 = true;
        std::memcpy(n.ip.data(), &s6->sin6_addr, 16);
        n.port = ntohs(s6->sin6_port);
        n = n.Normalized();
    }
    return n;
}

std::string Narrow(const wchar_t* w) {
    std::string s;
    for (; w != nullptr && *w != 0; ++w) {
        s += *w < 128 ? char(*w) : '?';
    }
    return s;
}

SOCKET Sk(uint64_t v) {
    return static_cast<SOCKET>(v);
}
constexpr uint64_t kNone = ~0ull;

} // namespace

LocalNet GatherLocal() {
    LocalNet out;
    ULONG size = 16 * 1024;
    std::vector<uint8_t> buf;
    ULONG r = ERROR_BUFFER_OVERFLOW;
    for (int t = 0; t < 4 && r == ERROR_BUFFER_OVERFLOW; ++t) {
        buf.resize(size);
        r = GetAdaptersAddresses(AF_UNSPEC,
                                 GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER |
                                     GAA_FLAG_INCLUDE_GATEWAYS,
                                 nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()), &size);
    }
    if (r != NO_ERROR) {
        return out;
    }
    int v6_count = 0;
    for (auto* ad = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()); ad != nullptr; ad = ad->Next) {
        if (ad->OperStatus != IfOperStatusUp || ad->IfType == IF_TYPE_SOFTWARE_LOOPBACK) {
            continue;
        }
        const bool vpn = IsVpnAdapterName(Narrow(ad->FriendlyName)) || IsVpnAdapterName(Narrow(ad->Description));
        NetAddress gw4;
        bool has_gw4 = false;
        for (auto* g = ad->FirstGatewayAddress; g != nullptr; g = g->Next) {
            const NetAddress g0 = FromSockaddr(g->Address.lpSockaddr);
            if (!g0.v6 && !g0.IsUnspecified()) {
                gw4 = g0;
                has_gw4 = true;
                break;
            }
        }
        for (auto* u = ad->FirstUnicastAddress; u != nullptr; u = u->Next) {
            if (u->DadState != IpDadStatePreferred) {
                continue;
            }
            NetAddress a = FromSockaddr(u->Address.lpSockaddr);
            a.port = 0;
            PathKind k{};
            if (!ClassifyAddress(a, vpn, &k)) {
                continue;
            }
            if (k == PathKind::Ipv6) {
                // Stable addresses first (temporary privacy addresses change); at most 3 in all.
                if (u->SuffixOrigin == IpSuffixOriginRandom || v6_count >= 3) {
                    continue;
                }
                ++v6_count;
            }
            out.cands.push_back({k, a});
            if (k == PathKind::Lan && has_gw4 && !out.have_gateway) {
                out.have_gateway = true;
                out.gateway = gw4;
                out.gateway_local = a;
            }
        }
    }
    return out;
}

LadderSocket::~LadderSocket() {
    Close();
}

bool LadderSocket::IsOpen() const {
    return s4_ != kNone;
}

bool LadderSocket::HasV6() const {
    return s6_ != kNone;
}

void LadderSocket::Close() {
    if (s4_ != kNone) {
        closesocket(Sk(s4_));
        s4_ = kNone;
    }
    if (s6_ != kNone) {
        closesocket(Sk(s6_));
        s6_ = kNone;
    }
    if (wsa_) {
        WSACleanup();
        wsa_ = false;
    }
    port_ = 0;
}

bool LadderSocket::Open(uint16_t port, bool loopback, std::string* error) {
    Close();
    auto fail = [&](const char* why) {
        if (error != nullptr) {
            *error = why;
        }
        Close();
        return false;
    };
    WSADATA wd{};
    if (WSAStartup(MAKEWORD(2, 2), &wd) != 0) {
        return fail("The network could not be started on this PC.");
    }
    wsa_ = true;
    auto setup = [](SOCKET s) {
        BOOL excl = TRUE;
        setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof excl);
        u_long nb = 1;
        ioctlsocket(s, FIONBIO, &nb);
        BOOL off = FALSE;
        DWORD ret = 0;
        WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof off, nullptr, 0, &ret, nullptr, nullptr);
    };
    SOCKET s4 = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s4 == INVALID_SOCKET) {
        return fail("A network socket could not be created on this PC.");
    }
    s4_ = uint64_t(s4);
    setup(s4);
    sockaddr_in a4{};
    a4.sin_family = AF_INET;
    a4.sin_port = htons(port);
    a4.sin_addr.s_addr = htonl(loopback ? INADDR_LOOPBACK : INADDR_ANY);
    if (bind(s4, reinterpret_cast<sockaddr*>(&a4), sizeof a4) != 0) {
        return fail(WSAGetLastError() == WSAEADDRINUSE
                        ? "The netplay port is in use by another program (or another copy of the game)."
                        : "The netplay port could not be opened on this PC.");
    }
    int len = sizeof a4;
    getsockname(s4, reinterpret_cast<sockaddr*>(&a4), &len);
    port_ = ntohs(a4.sin_port);
    if (!loopback) {
        BOOL bc = TRUE;
        setsockopt(s4, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&bc), sizeof bc);
        SOCKET s6 = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
        if (s6 != INVALID_SOCKET) {
            setup(s6);
            DWORD v6only = 1;
            setsockopt(s6, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&v6only), sizeof v6only);
            sockaddr_in6 a6{};
            a6.sin6_family = AF_INET6;
            a6.sin6_port = htons(port_);
            a6.sin6_addr = in6addr_any;
            if (bind(s6, reinterpret_cast<sockaddr*>(&a6), sizeof a6) == 0) {
                s6_ = uint64_t(s6);
            } else {
                closesocket(s6); // no IPv6 on this PC (or the port is taken there): IPv4 paths only
            }
        }
    }
    int b = 256 * 1024;
    setsockopt(s4, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&b), sizeof b);
    return true;
}

void LadderSocket::Send(const NetAddress& to0, const uint8_t* p, size_t n) {
    const NetAddress to = to0.Normalized();
    if (!to.v6) {
        if (s4_ == kNone) {
            return;
        }
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(to.port);
        std::memcpy(&a.sin_addr, to.ip.data(), 4);
        sendto(Sk(s4_), reinterpret_cast<const char*>(p), int(n), 0, reinterpret_cast<sockaddr*>(&a), sizeof a);
    } else {
        if (s6_ == kNone) {
            return;
        }
        sockaddr_in6 a{};
        a.sin6_family = AF_INET6;
        a.sin6_port = htons(to.port);
        std::memcpy(&a.sin6_addr, to.ip.data(), 16);
        sendto(Sk(s6_), reinterpret_cast<const char*>(p), int(n), 0, reinterpret_cast<sockaddr*>(&a), sizeof a);
    }
}

size_t LadderSocket::Receive(uint8_t* buf, size_t cap, NetAddress* from, int timeout_ms) {
    if (s4_ == kNone) {
        return 0;
    }
    auto try_one = [&](uint64_t s) -> size_t {
        if (s == kNone) {
            return 0;
        }
        sockaddr_storage ss{};
        int len = sizeof ss;
        const int r = recvfrom(Sk(s), reinterpret_cast<char*>(buf), int(cap), 0, reinterpret_cast<sockaddr*>(&ss), &len);
        if (r <= 0) {
            return 0;
        }
        *from = FromSockaddr(reinterpret_cast<sockaddr*>(&ss));
        return size_t(r);
    };
    if (size_t n = try_one(s4_); n > 0) {
        return n;
    }
    if (size_t n = try_one(s6_); n > 0) {
        return n;
    }
    if (timeout_ms <= 0) {
        return 0;
    }
    fd_set rs;
    FD_ZERO(&rs);
    FD_SET(Sk(s4_), &rs);
    if (s6_ != kNone) {
        FD_SET(Sk(s6_), &rs);
    }
    timeval tv{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
    if (select(0, &rs, nullptr, nullptr, &tv) <= 0) {
        return 0;
    }
    if (size_t n = try_one(s4_); n > 0) {
        return n;
    }
    return try_one(s6_);
}

void LadderSocket::WaitAny(const LadderSocket& a, const LadderSocket& b, int timeout_ms) {
    fd_set rs;
    FD_ZERO(&rs);
    int n = 0;
    for (uint64_t s : {a.s4_, a.s6_, b.s4_, b.s6_}) {
        if (s != kNone) {
            FD_SET(Sk(s), &rs);
            ++n;
        }
    }
    if (n == 0) {
        return;
    }
    timeval tv{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
    select(0, &rs, nullptr, nullptr, &tv);
}

#else

void LadderSocket::WaitAny(const LadderSocket&, const LadderSocket&, int) {}

LocalNet GatherLocal() {
    return {};
}
LadderSocket::~LadderSocket() = default;
bool LadderSocket::Open(uint16_t, bool, std::string* error) {
    if (error != nullptr) {
        *error = "Online play needs Windows.";
    }
    return false;
}
void LadderSocket::Close() {}
bool LadderSocket::IsOpen() const {
    return false;
}
bool LadderSocket::HasV6() const {
    return false;
}
void LadderSocket::Send(const NetAddress&, const uint8_t*, size_t) {}
size_t LadderSocket::Receive(uint8_t*, size_t, NetAddress*, int) {
    return 0;
}

#endif

} // namespace JStars::Net::Traversal
