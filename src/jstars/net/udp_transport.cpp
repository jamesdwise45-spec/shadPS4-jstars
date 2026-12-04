// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "udp_transport.h"
#include <algorithm>
#include <chrono>

#include <cstring>
#include <mutex>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace JStars::Net {
namespace {

#ifdef _WIN32
using Sock = SOCKET;
constexpr Sock kBad = INVALID_SOCKET;
std::mutex g_wsa_mutex;
int g_wsa_refs = 0;
bool WsaAcquire() {
    std::lock_guard lk(g_wsa_mutex);
    if (g_wsa_refs == 0) {
        WSADATA d;
        if (WSAStartup(MAKEWORD(2, 2), &d) != 0)
            return false;
    }
    ++g_wsa_refs;
    return true;
}
void WsaRelease() {
    std::lock_guard lk(g_wsa_mutex);
    if (g_wsa_refs > 0 && --g_wsa_refs == 0)
        WSACleanup();
}
int LastErr() { return WSAGetLastError(); }
bool WouldBlock(int e) { return e == WSAEWOULDBLOCK; }
bool AddrInUse(int e) { return e == WSAEADDRINUSE || e == WSAEACCES; }
void CloseSock(Sock s) { closesocket(s); }
using SockLen = int;
#else
using Sock = int;
constexpr Sock kBad = -1;
bool WsaAcquire() { return true; }
void WsaRelease() {}
int LastErr() { return errno; }
bool WouldBlock(int e) { return e == EAGAIN || e == EWOULDBLOCK; }
bool AddrInUse(int e) { return e == EADDRINUSE; }
void CloseSock(Sock s) { ::close(s); }
using SockLen = socklen_t;
#endif

Sock S(uint64_t v) { return Sock(v); }

// Fill a sockaddr for `a` as seen from a socket of family v6sock.
SockLen ToSockaddr(const NetAddress& a0, bool v6sock, sockaddr_storage& ss) {
    std::memset(&ss, 0, sizeof(ss));
    const NetAddress a = a0.Normalized();
    if (!v6sock) {
        if (a.v6)
            return 0; // an IPv6 peer cannot be reached from an IPv4 socket
        auto* s4 = reinterpret_cast<sockaddr_in*>(&ss);
        s4->sin_family = AF_INET;
        s4->sin_port = htons(a.port);
        std::memcpy(&s4->sin_addr, a.ip.data(), 4);
        return SockLen(sizeof(sockaddr_in));
    }
    auto* s6 = reinterpret_cast<sockaddr_in6*>(&ss);
    s6->sin6_family = AF_INET6;
    s6->sin6_port = htons(a.port);
    uint8_t* d = reinterpret_cast<uint8_t*>(&s6->sin6_addr);
    if (a.v6) {
        std::memcpy(d, a.ip.data(), 16);
    } else { // v4-mapped
        d[10] = 0xFF;
        d[11] = 0xFF;
        std::memcpy(d + 12, a.ip.data(), 4);
    }
    return SockLen(sizeof(sockaddr_in6));
}

NetAddress FromSockaddr(const sockaddr_storage& ss) {
    NetAddress a;
    if (ss.ss_family == AF_INET) {
        const auto* s4 = reinterpret_cast<const sockaddr_in*>(&ss);
        std::memcpy(a.ip.data(), &s4->sin_addr, 4);
        a.port = ntohs(s4->sin_port);
    } else if (ss.ss_family == AF_INET6) {
        const auto* s6 = reinterpret_cast<const sockaddr_in6*>(&ss);
        a.v6 = true;
        std::memcpy(a.ip.data(), &s6->sin6_addr, 16);
        a.port = ntohs(s6->sin6_port);
    }
    return a.Normalized();
}

bool SetNonBlocking(Sock s) {
#ifdef _WIN32
    u_long on = 1;
    return ioctlsocket(s, FIONBIO, &on) == 0;
#else
    const int fl = fcntl(s, F_GETFL, 0);
    return fl >= 0 && fcntl(s, F_SETFL, fl | O_NONBLOCK) == 0;
#endif
}

} // namespace

UdpTransport::~UdpTransport() { Close(); }

bool UdpTransport::Open(const UdpConfig& cfg, std::string* error) {
    Close();
    auto fail = [&](const char* why) {
        if (error)
            *error = why;
        Close();
        return false;
    };
    if (!WsaAcquire())
        return fail("The network could not be started on this PC.");
    wsa_ = true;
    v6_ = cfg.ipv6;
    loopback_ = !cfg.online;
    const int fam = v6_ ? AF_INET6 : AF_INET;

    const int tries = (cfg.allow_fallback && cfg.port != 0) ? 17 : 1;
    bool in_use = false;
    for (int t = 0; t < tries; ++t) {
        const uint32_t port = uint32_t(cfg.port) + uint32_t(t);
        if (port > 0xFFFF)
            break;
        Sock s = ::socket(fam, SOCK_DGRAM, IPPROTO_UDP);
        if (s == kBad)
            return fail("A network socket could not be created on this PC.");
#ifdef _WIN32
        BOOL excl = TRUE; // nobody else may bind the same port while we hold it
        setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof(excl));
#endif
        if (v6_) {
            int v6only = cfg.online ? 0 : 1; // dual-stack only when online
            setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&v6only), sizeof(v6only));
        }
        sockaddr_storage ss{};
        SockLen len;
        if (v6_) {
            auto* s6 = reinterpret_cast<sockaddr_in6*>(&ss);
            s6->sin6_family = AF_INET6;
            s6->sin6_port = htons(uint16_t(port));
            s6->sin6_addr = cfg.online ? in6addr_any : in6addr_loopback;
            len = SockLen(sizeof(sockaddr_in6));
        } else {
            auto* s4 = reinterpret_cast<sockaddr_in*>(&ss);
            s4->sin_family = AF_INET;
            s4->sin_port = htons(uint16_t(port));
            s4->sin_addr.s_addr = htonl(cfg.online ? INADDR_ANY : INADDR_LOOPBACK);
            if (cfg.online && cfg.has_bind && !cfg.bind.v6)
                std::memcpy(&s4->sin_addr.s_addr, cfg.bind.ip.data(), 4); // one adapter only (ip[] is network order)
            len = SockLen(sizeof(sockaddr_in));
        }
        if (::bind(s, reinterpret_cast<sockaddr*>(&ss), len) != 0) {
            const int e = LastErr();
            CloseSock(s);
            if (AddrInUse(e)) {
                in_use = true;
                continue;
            }
            return fail("The netplay port could not be opened on this PC.");
        }
        sock_ = uint64_t(s);
        break;
    }
    if (S(sock_) == kBad)
        return fail(in_use ? "The netplay port is in use by another program (or another copy of the game)."
                           : "The netplay port could not be opened on this PC.");
    if (!SetNonBlocking(S(sock_)))
        return fail("The netplay socket could not be set up.");
    int buf = 256 * 1024;
    setsockopt(S(sock_), SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&buf), sizeof(buf));
    setsockopt(S(sock_), SOL_SOCKET, SO_SNDBUF, reinterpret_cast<const char*>(&buf), sizeof(buf));
#ifdef _WIN32
    { // an ICMP "port unreachable" must not turn into WSAECONNRESET on the next receive
        BOOL off = FALSE;
        DWORD ret = 0;
        WSAIoctl(S(sock_), SIO_UDP_CONNRESET, &off, sizeof(off), nullptr, 0, &ret, nullptr, nullptr);
    }
#endif
    sockaddr_storage bound{};
    SockLen blen = SockLen(sizeof(bound));
    if (::getsockname(S(sock_), reinterpret_cast<sockaddr*>(&bound), &blen) != 0)
        return fail("The netplay socket could not be set up.");
    port_ = FromSockaddr(bound).port;
    open_ = true;
    return true;
}

void UdpTransport::Close() {
    if (S(sock_) != kBad)
        CloseSock(S(sock_));
    sock_ = ~uint64_t(0); // INVALID_SOCKET on Windows, -1 elsewhere
    open_ = false;
    port_ = 0;
    unknown_ = {};
    if (wsa_) {
        WsaRelease();
        wsa_ = false;
    }
}

void UdpTransport::SetPeer(int address, const NetAddress& addr) {
    if (address < 0 || address >= kSlots)
        return;
    slots_[size_t(address)].bound = true;
    slots_[size_t(address)].addr = addr.Normalized();
}

void UdpTransport::ClearPeer(int address) {
    if (address >= 0 && address < kSlots)
        slots_[size_t(address)] = Slot{};
}

bool UdpTransport::PeerBound(int address) const {
    return address >= 0 && address < kSlots && slots_[size_t(address)].bound;
}

bool UdpTransport::Adopt(int from, int address) {
    const int k = from - kUnknownBase;
    if (k < 0 || k >= kUnknownRing || address < 0 || address >= kSlots || !unknown_[size_t(k)].bound)
        return false;
    SetPeer(address, unknown_[size_t(k)].addr);
    unknown_[size_t(k)] = Slot{};
    return true;
}

const char* UdpTransport::SlotName(int address) {
    static const char* names[kSlots] = {"peer0", "peer1", "peer2", "peer3", "peer4", "peer5", "peer6", "peer7"};
    return (address >= 0 && address < kSlots) ? names[address] : "unknown";
}

bool UdpTransport::SendTo(const NetAddress& a, const uint8_t* p, size_t n) {
    sockaddr_storage ss;
    const SockLen len = ToSockaddr(a, v6_, ss);
    if (!len)
        return false;
    const auto r = ::sendto(S(sock_), reinterpret_cast<const char*>(p), int(n), 0, reinterpret_cast<sockaddr*>(&ss), len);
    return r == decltype(r)(n);
}

void UdpTransport::Send(int to, std::span<const uint8_t> data) {
    if (!open_)
        return;
    if (data.size() > kMaxDatagram) {
        ++stats_.dropped_oversize;
        return;
    }
    stats_.largest_sent = std::max<uint64_t>(stats_.largest_sent, data.size());
    if (data.size() > kVpnSafeDatagram)
        ++stats_.over_vpn_size;
    const Slot* slot = nullptr;
    if (to >= 0 && to < kSlots)
        slot = &slots_[size_t(to)];
    else if (to >= kUnknownBase && to < kUnknownBase + kUnknownRing)
        slot = &unknown_[size_t(to - kUnknownBase)];
    if (!slot || !slot->bound) {
        ++stats_.dropped_no_slot;
        return;
    }
    if (loss_ppm_ != 0) {
        // xorshift64*: test loss, the same sequence every run for one seed
        rng_ ^= rng_ >> 12;
        rng_ ^= rng_ << 25;
        rng_ ^= rng_ >> 27;
        if (uint32_t(((rng_ * 0x2545F4914F6CDD1Dull) >> 32) % 1'000'000u) < loss_ppm_) {
            ++impair_stats_.dropped;
            return;
        }
    }
    if (SendTo(slot->addr, data.data(), data.size())) {
        ++stats_.sent;
        stats_.bytes_sent += data.size();
    } else {
        ++stats_.send_errors; // a full send buffer or an unreachable host: UDP is lossy anyway
    }
}

void UdpTransport::SetTestImpairment(int64_t lag_us, double loss_pct, uint64_t seed) {
    lag_us_ = lag_us > 0 ? lag_us : 0;
    loss_ppm_ = loss_pct > 0 ? uint32_t(std::min(loss_pct, 100.0) * 10000.0) : 0u;
    rng_ = seed != 0 ? seed : 0x9E3779B97F4A7C15ull;
}

int UdpTransport::Receive(int& from, uint8_t* buf, size_t cap) {
    if (lag_us_ == 0 && held_.empty())
        return ReceiveRaw(from, buf, cap);
    const int64_t now = std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
    for (;;) {
        int f = -1;
        const int n = ReceiveRaw(f, rx_held_.data(), rx_held_.size());
        if (n < 0)
            break;
        held_.push_back(Held{now + lag_us_, f, std::vector<uint8_t>(rx_held_.begin(), rx_held_.begin() + n)});
        ++impair_stats_.held;
    }
    while (!held_.empty() && held_.front().due <= now) {
        Held h = std::move(held_.front());
        held_.pop_front();
        if (h.bytes.size() > cap)
            continue;
        if (!h.bytes.empty())
            std::memcpy(buf, h.bytes.data(), h.bytes.size());
        from = h.from;
        return int(h.bytes.size());
    }
    return -1;
}

int UdpTransport::ReceiveRaw(int& from, uint8_t* buf, size_t cap) {
    if (!open_)
        return -1;
    for (int guard = 0; guard < 64; ++guard) {
        sockaddr_storage ss{};
        SockLen len = SockLen(sizeof(ss));
        const auto n = ::recvfrom(S(sock_), reinterpret_cast<char*>(rx_.data()), int(rx_.size()), 0,
                                  reinterpret_cast<sockaddr*>(&ss), &len);
        if (n < 0) {
            const int e = LastErr();
            if (WouldBlock(e))
                return -1;
#ifdef _WIN32
            if (e == WSAEMSGSIZE) { // bigger than our buffer: never one of ours
                ++stats_.dropped_oversize;
                continue;
            }
            if (e == WSAECONNRESET || e == WSAENETRESET)
                continue;
#else
            if (e == EINTR || e == ECONNREFUSED)
                continue;
#endif
            return -1;
        }
        const size_t len_rx = size_t(n);
        if (len_rx > kMaxDatagram || len_rx > cap) {
            ++stats_.dropped_oversize; // truncated datagrams are dropped, never handed up
            continue;
        }
        const NetAddress src = FromSockaddr(ss);
        int idx = -1;
        for (int i = 0; i < kSlots; ++i)
            if (slots_[size_t(i)].bound && slots_[size_t(i)].addr == src) {
                idx = i;
                break;
            }
        if (idx < 0) {
            for (int k = 0; k < kUnknownRing; ++k)
                if (unknown_[size_t(k)].bound && unknown_[size_t(k)].addr == src) {
                    idx = kUnknownBase + k;
                    break;
                }
            if (idx < 0) {
                const int k = unknown_next_;
                unknown_next_ = (unknown_next_ + 1) % kUnknownRing;
                unknown_[size_t(k)].bound = true;
                unknown_[size_t(k)].addr = src;
                idx = kUnknownBase + k;
                ++stats_.unknown_senders;
            }
        }
        if (len_rx)
            std::memcpy(buf, rx_.data(), len_rx);
        ++stats_.received;
        stats_.bytes_received += len_rx;
        from = idx;
        return int(len_rx);
    }
    return -1;
}

} // namespace JStars::Net
