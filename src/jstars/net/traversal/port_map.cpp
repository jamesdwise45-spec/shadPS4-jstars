// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// port_map.cpp -- PCP (RFC 6887 MAP), NAT-PMP (RFC 6886) and UPnP-IGD (SSDP + SOAP) port mapping. Own code written from
// the specifications. Nothing here logs; MapResult::detail carries plain words only.

#include "jstars/net/traversal/port_map.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace JStars::Net::Traversal {
namespace {

// ---------------------------------------------------------------------------------------------------------------------
// sockets

#ifdef _WIN32
using Sock = SOCKET;
constexpr Sock kBad = INVALID_SOCKET;
using SockLen = int;
int LastErr() { return WSAGetLastError(); }
void CloseSock(Sock s) { closesocket(s); }
bool IsRefused(int e) { return e == WSAECONNRESET || e == WSAECONNREFUSED; }
bool IsInProgress(int e) { return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS; }
bool IsWouldBlock(int e) { return e == WSAEWOULDBLOCK; }
bool SetNonBlocking(Sock s) {
    u_long on = 1;
    return ioctlsocket(s, FIONBIO, &on) == 0;
}
struct NetInit {
    bool ok = false;
    NetInit() {
        WSADATA d;
        ok = WSAStartup(MAKEWORD(2, 2), &d) == 0;
    }
    ~NetInit() {
        if (ok)
            WSACleanup();
    }
    NetInit(const NetInit&) = delete;
    NetInit& operator=(const NetInit&) = delete;
};
int SendSome(Sock s, const char* p, size_t n) { return send(s, p, int(std::min<size_t>(n, 1 << 20)), 0); }
#else
using Sock = int;
constexpr Sock kBad = -1;
using SockLen = socklen_t;
int LastErr() { return errno; }
void CloseSock(Sock s) { ::close(s); }
bool IsRefused(int e) { return e == ECONNREFUSED || e == ECONNRESET; }
bool IsInProgress(int e) { return e == EINPROGRESS || e == EWOULDBLOCK || e == EAGAIN; }
bool IsWouldBlock(int e) { return e == EWOULDBLOCK || e == EAGAIN || e == EINTR; }
bool SetNonBlocking(Sock s) {
    const int fl = fcntl(s, F_GETFL, 0);
    return fl >= 0 && fcntl(s, F_SETFL, fl | O_NONBLOCK) == 0;
}
struct NetInit {
    bool ok = true;
};
#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif
int SendSome(Sock s, const char* p, size_t n) { return int(send(s, p, n, kSendFlags)); }
#endif

struct SockGuard {
    Sock s = kBad;
    explicit SockGuard(Sock x) : s(x) {}
    ~SockGuard() {
        if (s != kBad)
            CloseSock(s);
    }
    SockGuard(const SockGuard&) = delete;
    SockGuard& operator=(const SockGuard&) = delete;
    bool Valid() const { return s != kBad; }
};

using Clock = std::chrono::steady_clock;

struct Deadline {
    Clock::time_point end;
    static Deadline In(int ms) { return {Clock::now() + std::chrono::milliseconds(std::max(ms, 0))}; }
    int LeftMs() const {
        const auto d = std::chrono::duration_cast<std::chrono::milliseconds>(end - Clock::now()).count();
        return d < 0 ? 0 : int(std::min<long long>(d, 1 << 30));
    }
    bool Over() const { return Clock::now() >= end; }
    Deadline Min(int ms) const {
        const Clock::time_point t = Clock::now() + std::chrono::milliseconds(std::max(ms, 0));
        return {std::min(end, t)};
    }
};

// >0 ready (or error pending), 0 timeout, <0 failure
int WaitSock(Sock s, bool for_write, int ms) {
    if (ms < 0)
        ms = 0;
#ifdef _WIN32
    fd_set rs, ws, es;
    FD_ZERO(&rs);
    FD_ZERO(&ws);
    FD_ZERO(&es);
    FD_SET(s, for_write ? &ws : &rs);
    FD_SET(s, &es);
    timeval tv;
    tv.tv_sec = ms / 1000;
    tv.tv_usec = (ms % 1000) * 1000;
    return select(0, &rs, &ws, &es, &tv);
#else
    pollfd p{};
    p.fd = s;
    p.events = short(for_write ? POLLOUT : POLLIN);
    return poll(&p, 1, ms);
#endif
}

sockaddr_in ToSin(const NetAddress& a0) {
    const NetAddress a = a0.Normalized();
    sockaddr_in s{};
    s.sin_family = AF_INET;
    s.sin_port = htons(a.port);
    std::memcpy(&s.sin_addr, a.ip.data(), 4);
    return s;
}

NetAddress FromSin(const sockaddr_in& s) {
    NetAddress a;
    std::memcpy(a.ip.data(), &s.sin_addr, 4);
    a.port = ntohs(s.sin_port);
    return a;
}

bool IsUsableV4(const NetAddress& a0) {
    const NetAddress a = a0.Normalized();
    return !a.v6 && !a.IsUnspecified();
}

bool SameIp(const NetAddress& a0, const NetAddress& b0) {
    NetAddress a = a0.Normalized(), b = b0.Normalized();
    a.port = b.port = 0;
    return a == b;
}

void BindLocal(Sock s, const NetAddress& local) {
    if (!IsUsableV4(local))
        return;
    NetAddress l = local.Normalized();
    l.port = 0;
    const sockaddr_in b = ToSin(l);
    (void)bind(s, reinterpret_cast<const sockaddr*>(&b), SockLen(sizeof(b))); // best effort
}

// The local IPv4 address the OS would use to reach `to` (no packet is sent).
NetAddress LocalFor(const NetAddress& to) {
    NetAddress none;
    if (!IsUsableV4(to))
        return none;
    SockGuard g(socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP));
    if (!g.Valid())
        return none;
    NetAddress t = to.Normalized();
    if (t.port == 0)
        t.port = 9;
    const sockaddr_in sa = ToSin(t);
    if (connect(g.s, reinterpret_cast<const sockaddr*>(&sa), SockLen(sizeof(sa))) != 0)
        return none;
    sockaddr_in me{};
    SockLen len = SockLen(sizeof(me));
    if (getsockname(g.s, reinterpret_cast<sockaddr*>(&me), &len) != 0)
        return none;
    NetAddress r = FromSin(me);
    r.port = 0;
    return r;
}

NetAddress LocalForReq(const MapRequest& req, const NetAddress& to) {
    const NetAddress l = req.local.Normalized();
    if (!l.IsUnspecified())
        return l;
    return LocalFor(to);
}

void Put16(uint8_t* p, uint16_t v) {
    p[0] = uint8_t(v >> 8);
    p[1] = uint8_t(v);
}
void Put32(uint8_t* p, uint32_t v) {
    p[0] = uint8_t(v >> 24);
    p[1] = uint8_t(v >> 16);
    p[2] = uint8_t(v >> 8);
    p[3] = uint8_t(v);
}
uint16_t Get16(const uint8_t* p) { return uint16_t((p[0] << 8) | p[1]); }
uint32_t Get32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

// 16-byte PCP address field: IPv4 as ::ffff:a.b.c.d (also the all-zero IPv4 address), IPv6 as is.
void PutAddr16(uint8_t* p, const NetAddress& a0) {
    const NetAddress a = a0.Normalized();
    std::memset(p, 0, 16);
    if (a.v6) {
        std::memcpy(p, a.ip.data(), 16);
        return;
    }
    p[10] = 0xFF;
    p[11] = 0xFF;
    std::memcpy(p + 12, a.ip.data(), 4);
}
NetAddress AddrFrom16(const uint8_t* p) {
    NetAddress a;
    a.v6 = true;
    std::memcpy(a.ip.data(), p, 16);
    return a.Normalized();
}

enum class UdpStatus { Got, NoAnswer, Refused, Error };

// Sends `msg` to `server` from a connected UDP socket and retransmits (250 ms, then doubling) until `accept` takes a reply
// or the deadline passes. The connected socket drops datagrams from any other source.
template <class F>
UdpStatus UdpAsk(const NetAddress& local, const NetAddress& server, const uint8_t* msg, size_t n, Deadline dl,
                 F&& accept) {
    SockGuard g(socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP));
    if (!g.Valid())
        return UdpStatus::Error;
    BindLocal(g.s, local);
    const sockaddr_in sa = ToSin(server);
    if (connect(g.s, reinterpret_cast<const sockaddr*>(&sa), SockLen(sizeof(sa))) != 0)
        return UdpStatus::Error;
    int wait_ms = 250;
    uint8_t buf[1100];
    while (!dl.Over()) {
        if (SendSome(g.s, reinterpret_cast<const char*>(msg), n) < 0)
            return IsRefused(LastErr()) ? UdpStatus::Refused : UdpStatus::Error;
        const Deadline step = dl.Min(wait_ms);
        while (!step.Over()) {
            const int w = WaitSock(g.s, false, step.LeftMs() + 1);
            if (w < 0)
                return UdpStatus::Error;
            if (w == 0)
                continue;
            const auto got = recv(g.s, reinterpret_cast<char*>(buf), int(sizeof(buf)), 0);
            if (got < 0) {
                const int e = LastErr();
                if (IsRefused(e))
                    return UdpStatus::Refused; // ICMP port unreachable: nothing listens there
                if (IsWouldBlock(e))
                    continue;
                return UdpStatus::Error;
            }
            if (accept(static_cast<const uint8_t*>(buf), size_t(got)))
                return UdpStatus::Got;
        }
        wait_ms *= 2;
    }
    return UdpStatus::NoAnswer;
}

// ---------------------------------------------------------------------------------------------------------------------
// PCP (RFC 6887) and NAT-PMP (RFC 6886)

enum class Got { Ok, NoAnswer, Unsupported, Refused, Error };

const char* Word(Got g) {
    switch (g) {
    case Got::Ok:
        return "ok";
    case Got::NoAnswer:
        return "no answer";
    case Got::Unsupported:
        return "unsupported";
    case Got::Refused:
        return "refused";
    case Got::Error:
        return "error";
    }
    return "error";
}

Got FromUdp(UdpStatus s) {
    return s == UdpStatus::Error ? Got::Error : Got::NoAnswer; // a closed port is "no answer" too
}

NetAddress PmpServer(const MapRequest& req) {
    NetAddress g = req.gateway.Normalized();
    g.port = req.pmp_port;
    return g;
}

bool HasGateway(const MapRequest& req) { return IsUsableV4(req.gateway) && req.pmp_port != 0; }

constexpr uint8_t kPcpVersion = 2;
constexpr uint8_t kPcpOpMap = 1;
constexpr uint8_t kUdp = 17;

struct PcpOut {
    Got got = Got::NoAnswer;
    NetAddress ext;
    uint32_t lifetime = 0;
};

PcpOut PcpCall(const MapRequest& req, const std::array<uint8_t, 12>& nonce, uint16_t ext_port,
               const NetAddress& ext_ip, uint32_t lifetime, Deadline dl) {
    const NetAddress server = PmpServer(req);
    const NetAddress client = LocalForReq(req, server);
    uint8_t m[60] = {};
    m[0] = kPcpVersion;
    m[1] = kPcpOpMap; // R = 0 (request)
    Put32(m + 4, lifetime);
    PutAddr16(m + 8, client);
    std::memcpy(m + 24, nonce.data(), 12);
    m[36] = kUdp;
    Put16(m + 40, req.internal_port);
    Put16(m + 42, ext_port);
    PutAddr16(m + 44, ext_ip);
    PcpOut out;
    const UdpStatus st = UdpAsk(client, server, m, sizeof(m), dl, [&](const uint8_t* b, size_t n) {
        if (n < 4)
            return false;
        if (b[0] == 0) { // a NAT-PMP server answering "unsupported version"
            out.got = Got::Unsupported;
            return true;
        }
        if (b[0] != kPcpVersion || b[1] != (0x80 | kPcpOpMap))
            return false;
        if (b[3] == 1) { // UNSUPP_VERSION
            out.got = Got::Unsupported;
            return true;
        }
        if (n < 60 || std::memcmp(b + 24, nonce.data(), 12) != 0 || b[36] != kUdp ||
            Get16(b + 40) != req.internal_port)
            return false;
        if (b[3] != 0) {
            out.got = Got::Refused;
            return true;
        }
        out.got = Got::Ok;
        out.lifetime = Get32(b + 4);
        out.ext = AddrFrom16(b + 44);
        out.ext.port = Get16(b + 42);
        return true;
    });
    if (st != UdpStatus::Got)
        out.got = FromUdp(st);
    return out;
}

Got PmpExternal(const MapRequest& req, Deadline dl, NetAddress& ext) {
    const NetAddress server = PmpServer(req);
    const uint8_t m[2] = {0, 0};
    Got got = Got::NoAnswer;
    const UdpStatus st = UdpAsk(req.local, server, m, sizeof(m), dl, [&](const uint8_t* b, size_t n) {
        if (n >= 4 && b[0] != 0) { // a PCP-only server answering with its own version
            got = Got::Unsupported;
            return true;
        }
        if (n < 4 || b[1] != 128)
            return false;
        const uint16_t rc = Get16(b + 2);
        if (rc == 1) {
            got = Got::Unsupported;
            return true;
        }
        if (rc != 0) {
            got = Got::Refused;
            return true;
        }
        if (n < 12)
            return false;
        ext = NetAddress::V4(b[8], b[9], b[10], b[11], 0);
        got = Got::Ok;
        return true;
    });
    return st == UdpStatus::Got ? got : FromUdp(st);
}

struct PmpOut {
    Got got = Got::NoAnswer;
    uint16_t port = 0;
    uint32_t lifetime = 0;
};

PmpOut PmpMap(const MapRequest& req, uint16_t ext_port, uint32_t lifetime, Deadline dl) {
    const NetAddress server = PmpServer(req);
    uint8_t m[12] = {};
    m[0] = 0;
    m[1] = 1; // map UDP
    Put16(m + 4, req.internal_port);
    Put16(m + 6, ext_port);
    Put32(m + 8, lifetime);
    PmpOut out;
    const UdpStatus st = UdpAsk(req.local, server, m, sizeof(m), dl, [&](const uint8_t* b, size_t n) {
        if (n >= 4 && b[0] != 0) {
            out.got = Got::Unsupported;
            return true;
        }
        if (n < 4 || b[1] != 129)
            return false;
        const uint16_t rc = Get16(b + 2);
        if (rc != 0) {
            out.got = rc == 1 ? Got::Unsupported : Got::Refused;
            return true;
        }
        if (n < 16 || Get16(b + 8) != req.internal_port)
            return false;
        out.got = Got::Ok;
        out.port = Get16(b + 10);
        out.lifetime = Get32(b + 12);
        return true;
    });
    if (st != UdpStatus::Got)
        out.got = FromUdp(st);
    return out;
}

// ---------------------------------------------------------------------------------------------------------------------
// text helpers

char Lower(char c) { return (c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : c; }
bool IsSpace(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

bool EqCi(std::string_view a, std::string_view b) {
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (Lower(a[i]) != Lower(b[i]))
            return false;
    return true;
}
bool StartsCi(std::string_view s, std::string_view p) { return s.size() >= p.size() && EqCi(s.substr(0, p.size()), p); }
bool ContainsCi(std::string_view s, std::string_view p) {
    if (p.empty())
        return true;
    for (size_t i = 0; i + p.size() <= s.size(); ++i)
        if (EqCi(s.substr(i, p.size()), p))
            return true;
    return false;
}
std::string_view Trim(std::string_view s) {
    while (!s.empty() && IsSpace(s.front()))
        s.remove_prefix(1);
    while (!s.empty() && IsSpace(s.back()))
        s.remove_suffix(1);
    return s;
}

bool ParseUint(std::string_view s, uint64_t max, uint64_t& v) {
    if (s.empty() || s.size() > 10)
        return false;
    v = 0;
    for (char c : s) {
        if (c < '0' || c > '9')
            return false;
        v = v * 10 + uint64_t(c - '0');
    }
    return v <= max;
}

std::string Dotted(const NetAddress& a0) {
    const NetAddress a = a0.Normalized();
    char b[32];
    std::snprintf(b, sizeof(b), "%u.%u.%u.%u", a.ip[0], a.ip[1], a.ip[2], a.ip[3]);
    return b;
}

bool ParseDotted(std::string_view s, NetAddress& out) {
    NetAddress a;
    for (int part = 0; part < 4; ++part) {
        const size_t dot = s.find('.');
        const std::string_view num = part < 3 ? s.substr(0, dot) : s;
        if (part < 3 && dot == std::string_view::npos)
            return false;
        uint64_t v = 0;
        if (num.size() > 3 || !ParseUint(num, 255, v))
            return false;
        a.ip[size_t(part)] = uint8_t(v);
        if (part < 3)
            s.remove_prefix(dot + 1);
    }
    out = a;
    return true;
}

// 10/8, 172.16/12, 192.168/16, 127/8, 169.254/16: where a home router's own web server lives.
bool IsLanHost(const NetAddress& a0) {
    const NetAddress a = a0.Normalized();
    if (a.v6)
        return false;
    const uint8_t b0 = a.ip[0], b1 = a.ip[1];
    return b0 == 10 || b0 == 127 || (b0 == 172 && (b1 & 0xF0) == 16) || (b0 == 192 && b1 == 168) ||
           (b0 == 169 && b1 == 254);
}

std::string XmlEscape(std::string_view s) {
    std::string o;
    for (char c : s) {
        switch (c) {
        case '&':
            o += "&amp;";
            break;
        case '<':
            o += "&lt;";
            break;
        case '>':
            o += "&gt;";
            break;
        case '"':
            o += "&quot;";
            break;
        case '\'':
            o += "&apos;";
            break;
        default:
            if (uint8_t(c) >= 0x20 || c == '\t')
                o.push_back(c);
        }
    }
    return o;
}

std::string XmlUnescape(std::string_view s) {
    std::string o;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '&') {
            o.push_back(s[i]);
            continue;
        }
        static const struct {
            const char* ent;
            char c;
        } kEnt[] = {{"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&apos;", '\''}};
        bool done = false;
        for (const auto& e : kEnt) {
            const size_t len = std::strlen(e.ent);
            if (s.substr(i, len) == e.ent) {
                o.push_back(e.c);
                i += len - 1;
                done = true;
                break;
            }
        }
        if (!done)
            o.push_back('&');
    }
    return o;
}

// ---------------------------------------------------------------------------------------------------------------------
// tolerant XML scanning: tags matched by local name (prefix stripped), case-insensitive; comments, PIs, CDATA skipped

struct Tag {
    size_t begin = 0, end_after = 0;
    std::string_view local;
    bool closing = false, self_closing = false;
};

bool NextTag(std::string_view x, size_t pos, Tag& t) {
    for (;;) {
        const size_t i = x.find('<', pos);
        if (i == std::string_view::npos)
            return false;
        if (x.compare(i, 4, "<!--") == 0) {
            const size_t e = x.find("-->", i + 4);
            if (e == std::string_view::npos)
                return false;
            pos = e + 3;
            continue;
        }
        if (x.compare(i, 9, "<![CDATA[") == 0) {
            const size_t e = x.find("]]>", i + 9);
            if (e == std::string_view::npos)
                return false;
            pos = e + 3;
            continue;
        }
        const size_t gt = x.find('>', i);
        if (gt == std::string_view::npos)
            return false;
        if (i + 1 < gt && (x[i + 1] == '?' || x[i + 1] == '!')) {
            pos = gt + 1;
            continue;
        }
        size_t j = i + 1;
        t.begin = i;
        t.end_after = gt + 1;
        t.closing = j < gt && x[j] == '/';
        if (t.closing)
            ++j;
        while (j < gt && IsSpace(x[j]))
            ++j;
        size_t k = j;
        while (k < gt && !IsSpace(x[k]) && x[k] != '/')
            ++k;
        std::string_view name = x.substr(j, k - j);
        const size_t colon = name.rfind(':');
        if (colon != std::string_view::npos)
            name.remove_prefix(colon + 1);
        t.local = name;
        t.self_closing = !t.closing && gt > i + 1 && x[gt - 1] == '/';
        return true;
    }
}

struct Elem {
    size_t inner_begin = 0, inner_end = 0, end_after = 0;
};

// The next element named `name` that starts in [pos, limit).
bool FindElem(std::string_view x, size_t pos, size_t limit, std::string_view name, Elem& e) {
    Tag t;
    while (NextTag(x, pos, t) && t.begin < limit) {
        pos = t.end_after;
        if (t.closing || !EqCi(t.local, name))
            continue;
        if (t.self_closing) {
            e.inner_begin = e.inner_end = e.end_after = t.end_after;
            return true;
        }
        int depth = 1;
        Tag u;
        size_t q = t.end_after;
        while (NextTag(x, q, u) && u.begin < limit) {
            q = u.end_after;
            if (!EqCi(u.local, name))
                continue;
            if (u.closing) {
                if (--depth == 0) {
                    e.inner_begin = t.end_after;
                    e.inner_end = u.begin;
                    e.end_after = u.end_after;
                    return true;
                }
            } else if (!u.self_closing) {
                ++depth;
            }
        }
        return false; // unterminated
    }
    return false;
}

std::string ElemText(std::string_view x, size_t pos, size_t limit, std::string_view name) {
    Elem e;
    if (!FindElem(x, pos, limit, name, e))
        return {};
    return XmlUnescape(Trim(x.substr(e.inner_begin, e.inner_end - e.inner_begin)));
}
std::string ElemText(std::string_view x, std::string_view name) { return ElemText(x, 0, x.size(), name); }

// ---------------------------------------------------------------------------------------------------------------------
// URLs and HTTP

struct Url {
    NetAddress ip; // with port
    std::string path;
};

bool ParseHttpUrl(std::string_view s, Url& u) {
    s = Trim(s);
    if (!StartsCi(s, "http://"))
        return false;
    s.remove_prefix(7);
    const size_t slash = s.find('/');
    const std::string_view hostport = s.substr(0, slash);
    std::string_view path = slash == std::string_view::npos ? std::string_view("/") : s.substr(slash);
    if (hostport.find('@') != std::string_view::npos)
        return false;
    const size_t colon = hostport.find(':');
    uint64_t port = 80;
    if (colon != std::string_view::npos && !ParseUint(hostport.substr(colon + 1), 65535, port))
        return false;
    if (port == 0 || !ParseDotted(hostport.substr(0, colon), u.ip))
        return false;
    u.ip.port = uint16_t(port);
    const size_t hash = path.find('#');
    if (hash != std::string_view::npos)
        path = path.substr(0, hash);
    for (char c : path)
        if (uint8_t(c) <= 0x20 || uint8_t(c) >= 0x7F)
            return false; // nothing that could break the request line
    u.path.assign(path);
    return true;
}

std::string UrlString(const Url& u) { return "http://" + Dotted(u.ip) + ":" + std::to_string(u.ip.port) + u.path; }

// `ref` relative to URLBase (when it names the same host) or else to the description's LOCATION. Only the LOCATION host.
bool ResolveUrl(const Url& location, const std::string& urlbase, std::string_view ref, Url& out) {
    ref = Trim(ref);
    if (ref.empty())
        return false;
    if (StartsCi(ref, "http://")) {
        if (!ParseHttpUrl(ref, out) || !SameIp(out.ip, location.ip))
            return false;
        return true;
    }
    if (ref.find("://") != std::string_view::npos)
        return false;
    Url base = location;
    Url ub;
    if (!urlbase.empty() && ParseHttpUrl(urlbase, ub) && SameIp(ub.ip, location.ip))
        base = ub;
    std::string path;
    if (ref.front() == '/') {
        path.assign(ref);
    } else {
        const size_t last = base.path.rfind('/');
        path = last == std::string::npos ? std::string("/") : base.path.substr(0, last + 1);
        path.append(ref);
    }
    std::string full = "http://" + Dotted(base.ip) + ":" + std::to_string(base.ip.port) + path;
    return ParseHttpUrl(full, out);
}

constexpr size_t kMaxBody = 64 * 1024;
constexpr size_t kMaxHead = 16 * 1024;

std::string Header(std::string_view head, std::string_view name) {
    size_t p = head.find('\n'); // skip the status line
    while (p != std::string_view::npos && p < head.size()) {
        const size_t start = p + 1;
        const size_t eol = head.find('\n', start);
        const std::string_view line = head.substr(start, eol == std::string_view::npos ? head.npos : eol - start);
        const size_t colon = line.find(':');
        if (colon != std::string_view::npos && EqCi(Trim(line.substr(0, colon)), name))
            return std::string(Trim(line.substr(colon + 1)));
        p = eol;
    }
    return {};
}

// 1 done, 0 need more, -1 bad
int DecodeChunked(std::string_view in, std::string& out) {
    out.clear();
    size_t p = 0;
    for (;;) {
        const size_t eol = in.find('\n', p);
        if (eol == std::string_view::npos)
            return in.size() - p > 256 ? -1 : 0;
        std::string_view line = in.substr(p, eol - p);
        const size_t semi = line.find(';');
        if (semi != std::string_view::npos)
            line = line.substr(0, semi);
        line = Trim(line);
        if (line.empty() || line.size() > 8)
            return -1;
        size_t size = 0;
        for (char c : line) {
            int d;
            if (c >= '0' && c <= '9')
                d = c - '0';
            else if (Lower(c) >= 'a' && Lower(c) <= 'f')
                d = Lower(c) - 'a' + 10;
            else
                return -1;
            size = size * 16 + size_t(d);
        }
        p = eol + 1;
        if (size == 0)
            return 1; // trailers ignored (the connection closes)
        if (out.size() + size > kMaxBody)
            return -1;
        if (in.size() < p + size + 1)
            return 0;
        out.append(in.substr(p, size));
        p += size;
        if (in[p] == '\r') {
            if (in.size() < p + 2)
                return 0;
            if (in[p + 1] != '\n')
                return -1;
            p += 2;
        } else if (in[p] == '\n') {
            p += 1;
        } else {
            return -1;
        }
    }
}

struct HttpResp {
    int status = 0;
    std::string body;
};

// 1 complete, 0 need more, -1 bad. `closed`: the server closed the connection.
int ParseHttp(const std::string& buf, bool closed, HttpResp& out) {
    size_t he = buf.find("\r\n\r\n"), skip = 4;
    if (he == std::string::npos) {
        he = buf.find("\n\n");
        skip = 2;
    }
    if (he == std::string::npos)
        return (closed || buf.size() > kMaxHead) ? -1 : 0;
    if (he > kMaxHead)
        return -1;
    const std::string_view head(buf.data(), he);
    if (!StartsCi(head, "HTTP/"))
        return -1;
    const size_t sp = head.find(' ');
    uint64_t status = 0;
    if (sp == std::string_view::npos || !ParseUint(head.substr(sp + 1, 3), 999, status))
        return -1;
    const std::string_view rest = std::string_view(buf).substr(he + skip);
    const std::string te = Header(head, "Transfer-Encoding");
    const std::string cl = Header(head, "Content-Length");
    if (ContainsCi(te, "chunked")) {
        std::string body;
        const int r = DecodeChunked(rest, body);
        if (r == 0)
            return closed ? -1 : 0;
        if (r < 0)
            return -1;
        out.status = int(status);
        out.body = std::move(body);
        return 1;
    }
    if (!cl.empty()) {
        uint64_t len = 0;
        if (!ParseUint(cl, kMaxBody, len))
            return -1;
        if (rest.size() < len)
            return closed ? -1 : 0;
        out.status = int(status);
        out.body.assign(rest.substr(0, size_t(len)));
        return 1;
    }
    if (rest.size() > kMaxBody)
        return -1;
    if (!closed)
        return 0;
    out.status = int(status);
    out.body.assign(rest);
    return 1;
}

Sock TcpConnect(const NetAddress& to, Deadline dl) {
    Sock s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == kBad)
        return kBad;
    if (!SetNonBlocking(s)) {
        CloseSock(s);
        return kBad;
    }
    const sockaddr_in sa = ToSin(to);
    if (connect(s, reinterpret_cast<const sockaddr*>(&sa), SockLen(sizeof(sa))) != 0) {
        if (!IsInProgress(LastErr()) || WaitSock(s, true, dl.LeftMs()) <= 0) {
            CloseSock(s);
            return kBad;
        }
        int err = 0;
        SockLen len = SockLen(sizeof(err));
        if (getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &len) != 0 || err != 0) {
            CloseSock(s);
            return kBad;
        }
    }
    return s;
}

bool HttpExchange(const Url& u, const std::string& request, Deadline dl, HttpResp& out) {
    SockGuard g(TcpConnect(u.ip, dl));
    if (!g.Valid())
        return false;
    size_t off = 0;
    while (off < request.size()) {
        if (dl.Over())
            return false;
        const int n = SendSome(g.s, request.data() + off, request.size() - off);
        if (n > 0) {
            off += size_t(n);
            continue;
        }
        if (n < 0 && !IsWouldBlock(LastErr()))
            return false;
        if (WaitSock(g.s, true, dl.LeftMs()) <= 0)
            return false;
    }
    std::string buf;
    char tmp[4096];
    for (;;) {
        const int st = ParseHttp(buf, false, out);
        if (st != 0)
            return st > 0;
        if (dl.Over())
            return false;
        const int w = WaitSock(g.s, false, dl.LeftMs() + 1);
        if (w < 0)
            return false;
        if (w == 0)
            continue;
        const auto n = recv(g.s, tmp, int(sizeof(tmp)), 0);
        if (n == 0)
            return ParseHttp(buf, true, out) > 0;
        if (n < 0) {
            if (IsWouldBlock(LastErr()))
                continue;
            return ParseHttp(buf, true, out) > 0; // reset after the data: judge what arrived
        }
        buf.append(tmp, size_t(n));
        if (buf.size() > kMaxHead + 2 * kMaxBody)
            return false;
    }
}

constexpr const char* kUserAgent = "User-Agent: JStars-VSplus/1.0 UPnP/1.1\r\n";

std::string HostHeader(const Url& u) { return "Host: " + Dotted(u.ip) + ":" + std::to_string(u.ip.port) + "\r\n"; }

bool HttpGet(const Url& u, Deadline dl, HttpResp& out) {
    std::string r = "GET " + u.path + " HTTP/1.1\r\n" + HostHeader(u) + kUserAgent + "Connection: close\r\n\r\n";
    return HttpExchange(u, r, dl, out);
}

// ---------------------------------------------------------------------------------------------------------------------
// UPnP-IGD

constexpr const char* kSvcIp2 = "urn:schemas-upnp-org:service:WANIPConnection:2";
constexpr const char* kSvcIp1 = "urn:schemas-upnp-org:service:WANIPConnection:1";
constexpr const char* kSvcPpp1 = "urn:schemas-upnp-org:service:WANPPPConnection:1";

struct Svc {
    std::string type; // our canonical constant, never the router's bytes
    std::string control;
    int rank = 0;
};

std::vector<Svc> FindServices(std::string_view x) {
    static const char* const kTypes[] = {kSvcIp2, kSvcIp1, kSvcPpp1};
    std::vector<Svc> out;
    size_t pos = 0;
    Elem e;
    while (out.size() < 16 && FindElem(x, pos, x.size(), "service", e)) {
        pos = e.end_after;
        const std::string type = ElemText(x, e.inner_begin, e.inner_end, "serviceType");
        const std::string control = ElemText(x, e.inner_begin, e.inner_end, "controlURL");
        for (int r = 0; r < 3; ++r)
            if (EqCi(type, kTypes[r]) && !control.empty())
                out.push_back({kTypes[r], control, r});
    }
    std::stable_sort(out.begin(), out.end(), [](const Svc& a, const Svc& b) { return a.rank < b.rank; });
    return out;
}

bool ParseSsdpReply(std::string_view msg, Url& u) {
    size_t he = msg.find("\r\n\r\n");
    if (he == std::string_view::npos)
        he = msg.find("\n\n");
    const std::string_view head = msg.substr(0, he);
    if (!StartsCi(head, "HTTP/"))
        return false;
    const size_t sp = head.find(' ');
    if (sp == std::string_view::npos || head.substr(sp + 1, 3) != "200")
        return false;
    return ParseHttpUrl(Header(head, "LOCATION"), u);
}

// M-SEARCH to req.ssdp_target; replies are taken only when LOCATION names the very host that answered and that host is
// on a private/loopback/link-local address. Stops at the window's end or shortly after the first good reply.
std::vector<Url> SsdpDiscover(const MapRequest& req, Deadline window) {
    std::vector<Url> found;
    const NetAddress target = req.ssdp_target.Normalized();
    if (target.v6 || target.port == 0 || target.IsUnspecified())
        return found;
    SockGuard g(socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP));
    if (!g.Valid())
        return found;
    BindLocal(g.s, req.local);
    if (target.ip[0] >= 224 && target.ip[0] <= 239) {
#ifdef _WIN32
        const DWORD ttl = 2;
#else
        const unsigned char ttl = 2;
#endif
        (void)setsockopt(g.s, IPPROTO_IP, IP_MULTICAST_TTL, reinterpret_cast<const char*>(&ttl), SockLen(sizeof(ttl)));
        if (IsUsableV4(req.local)) {
            in_addr ifa{};
            std::memcpy(&ifa, req.local.Normalized().ip.data(), 4);
            (void)setsockopt(g.s, IPPROTO_IP, IP_MULTICAST_IF, reinterpret_cast<const char*>(&ifa),
                             SockLen(sizeof(ifa)));
        }
    }
    const sockaddr_in to = ToSin(target);
    const std::string host = Dotted(target) + ":" + std::to_string(target.port);
    static const char* const kSt[] = {"urn:schemas-upnp-org:device:InternetGatewayDevice:1",
                                      "urn:schemas-upnp-org:device:InternetGatewayDevice:2", kSvcIp1};
    const auto send_all = [&] {
        for (const char* st : kSt) {
            const std::string m = "M-SEARCH * HTTP/1.1\r\nHOST: " + host +
                                  "\r\nMAN: \"ssdp:discover\"\r\nMX: 1\r\nST: " + st + "\r\n\r\n";
            (void)sendto(g.s, m.data(), int(m.size()), 0, reinterpret_cast<const sockaddr*>(&to),
                         SockLen(sizeof(to)));
        }
    };
    send_all();
    const Clock::time_point resend_at = Clock::now() + std::chrono::milliseconds(300);
    bool resent = false;
    Clock::time_point stop_at = window.end;
    char buf[2048];
    for (;;) {
        const Clock::time_point now = Clock::now();
        if (now >= stop_at)
            break;
        if (!resent && now >= resend_at) {
            if (found.empty())
                send_all();
            resent = true;
        }
        const Clock::time_point until = resent ? stop_at : std::min(stop_at, resend_at);
        const int ms = int(std::chrono::duration_cast<std::chrono::milliseconds>(until - now).count()) + 1;
        const int w = WaitSock(g.s, false, ms);
        if (w < 0)
            break;
        if (w == 0)
            continue;
        sockaddr_in from{};
        SockLen fl = SockLen(sizeof(from));
        const auto n = recvfrom(g.s, buf, int(sizeof(buf)), 0, reinterpret_cast<sockaddr*>(&from), &fl);
        if (n < 0) {
            if (IsRefused(LastErr()) || IsWouldBlock(LastErr()))
                continue; // ICMP from a closed target port; keep listening
            break;
        }
        if (from.sin_family != AF_INET)
            continue;
        Url u;
        if (!ParseSsdpReply(std::string_view(buf, size_t(n)), u))
            continue;
        if (!SameIp(FromSin(from), u.ip) || !IsLanHost(u.ip))
            continue; // anti-spoof: the description must live on the host that answered
        const std::string key = UrlString(u);
        bool dup = false;
        for (const Url& f : found)
            dup = dup || UrlString(f) == key;
        if (dup)
            continue;
        found.push_back(u);
        if (found.size() == 1)
            stop_at = std::min(stop_at, Clock::now() + std::chrono::milliseconds(200));
        if (found.size() >= 4)
            break;
    }
    return found;
}

struct SoapResult {
    bool answered = false;
    int status = 0;
    int error = 0; // UPnP errorCode of a fault
    std::string body;
};

std::string Arg(const char* name, std::string_view v) {
    return std::string("<") + name + ">" + XmlEscape(v) + "</" + name + ">";
}

SoapResult SoapCall(const Url& ctl, const std::string& svc, const char* action, const std::string& args, Deadline dl) {
    const std::string body = std::string("<?xml version=\"1.0\"?>\r\n<s:Envelope "
                                         "xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
                                         "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body><u:") +
                             action + " xmlns:u=\"" + svc + "\">" + args + "</u:" + action +
                             "></s:Body></s:Envelope>\r\n";
    const std::string r = "POST " + ctl.path + " HTTP/1.1\r\n" + HostHeader(ctl) + kUserAgent +
                          "Content-Type: text/xml; charset=\"utf-8\"\r\nSOAPAction: \"" + svc + "#" + action +
                          "\"\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" +
                          body;
    SoapResult out;
    HttpResp h;
    if (!HttpExchange(ctl, r, dl, h))
        return out;
    out.answered = true;
    out.status = h.status;
    if (h.status != 200) {
        uint64_t code = 0;
        if (ParseUint(ElemText(h.body, "errorCode"), 9999, code))
            out.error = int(code);
    }
    out.body = std::move(h.body);
    return out;
}

constexpr int kNoAnswer = -1, kHttpError = -2;

struct AddOut {
    int code = kNoAnswer; // 0 ok, UPnP error code, kNoAnswer, kHttpError
    uint16_t port = 0;
    uint32_t lease = 0;
};

AddOut UpnpAdd(const Url& ctl, const std::string& svc, uint16_t ext, uint16_t internal, const std::string& client,
               uint32_t lease, const std::string& desc, bool fixed_port, Deadline dl) {
    int conflicts = 0;
    bool tried_permanent = false, tried_same = false;
    for (int guard = 0; guard < 10 && !dl.Over(); ++guard) {
        const std::string args = Arg("NewRemoteHost", "") + Arg("NewExternalPort", std::to_string(ext)) +
                                 Arg("NewProtocol", "UDP") + Arg("NewInternalPort", std::to_string(internal)) +
                                 Arg("NewInternalClient", client) + Arg("NewEnabled", "1") +
                                 Arg("NewPortMappingDescription", desc) +
                                 Arg("NewLeaseDuration", std::to_string(lease));
        const SoapResult r = SoapCall(ctl, svc, "AddPortMapping", args, dl);
        if (!r.answered)
            return {kNoAnswer, 0, 0};
        if (r.status == 200)
            return {0, ext, lease};
        if (r.error == 725 && lease != 0 && !tried_permanent) { // OnlyPermanentLeasesSupported
            lease = 0;
            tried_permanent = true;
            continue;
        }
        if (r.error == 724 && !fixed_port && ext != internal && !tried_same) { // SamePortValuesRequired
            ext = internal;
            tried_same = true;
            continue;
        }
        if (r.error == 718 && !fixed_port && conflicts < 4) { // ConflictInMappingEntry: next port
            ++conflicts;
            ext = ext >= 65535 ? uint16_t(1024) : uint16_t(ext + 1);
            continue;
        }
        return {r.error != 0 ? r.error : kHttpError, 0, 0};
    }
    return {kNoAnswer, 0, 0};
}

SoapResult UpnpDelete(const Url& ctl, const std::string& svc, uint16_t ext, Deadline dl) {
    const std::string args =
        Arg("NewRemoteHost", "") + Arg("NewExternalPort", std::to_string(ext)) + Arg("NewProtocol", "UDP");
    return SoapCall(ctl, svc, "DeletePortMapping", args, dl);
}

const char* AddWord(int code) { return code == kNoAnswer ? "no answer" : code == 718 ? "conflict" : "refused"; }

const char* UpnpMap(const MapRequest& req, Deadline dl, MapResult& res) {
    const int left = dl.LeftMs();
    const std::vector<Url> locs = SsdpDiscover(req, dl.Min(std::min(1000, std::max(left / 2, 1))));
    if (locs.empty())
        return "no router";
    const char* word = "no description";
    const uint16_t wish = req.external_port ? req.external_port : req.internal_port;
    for (const Url& loc : locs) {
        if (dl.Over())
            break;
        HttpResp h;
        if (!HttpGet(loc, dl, h) || h.status != 200)
            continue;
        const std::vector<Svc> svcs = FindServices(h.body);
        if (svcs.empty()) {
            word = "no service";
            continue;
        }
        const std::string urlbase = ElemText(h.body, "URLBase");
        const NetAddress local = LocalForReq(req, loc.ip);
        if (!IsUsableV4(local)) {
            word = "no local address";
            continue;
        }
        const std::string client = Dotted(local);
        for (const Svc& svc : svcs) {
            if (dl.Over())
                break;
            Url ctl;
            if (!ResolveUrl(loc, urlbase, svc.control, ctl)) {
                word = "no service";
                continue;
            }
            const SoapResult ip = SoapCall(ctl, svc.type, "GetExternalIPAddress", "", dl);
            if (!ip.answered) {
                word = "no answer";
                continue;
            }
            NetAddress ext;
            if (ip.status != 200 || !ParseDotted(ElemText(ip.body, "NewExternalIPAddress"), ext) ||
                ext.IsUnspecified()) {
                word = "no address"; // e.g. the PPP service of a router that is connected over IP
                continue;
            }
            const AddOut a =
                UpnpAdd(ctl, svc.type, wish, req.internal_port, client, req.lease_s, req.description, false, dl);
            if (a.code != 0) {
                word = AddWord(a.code);
                continue;
            }
            res.external = ext;
            res.external.port = a.port;
            res.lease_s = a.lease;
            res.upnp_control_url = UrlString(ctl);
            res.upnp_service = svc.type;
            return "ok";
        }
    }
    return word;
}

bool UpnpControl(const MapResult& res, Url& ctl) {
    if (res.upnp_service != kSvcIp2 && res.upnp_service != kSvcIp1 && res.upnp_service != kSvcPpp1)
        return false;
    return ParseHttpUrl(res.upnp_control_url, ctl) && IsLanHost(ctl.ip);
}

std::array<uint8_t, 12> RandomNonce() {
    std::array<uint8_t, 12> n{};
    std::random_device rd;
    bool zero = true;
    while (zero) {
        for (uint8_t& b : n)
            b = uint8_t(rd());
        for (uint8_t b : n)
            zero = zero && b == 0;
    }
    return n;
}

} // namespace

// ---------------------------------------------------------------------------------------------------------------------

const char* MapMethodName(MapMethod m) {
    switch (m) {
    case MapMethod::None:
        return "none";
    case MapMethod::Pcp:
        return "pcp";
    case MapMethod::NatPmp:
        return "nat-pmp";
    case MapMethod::Upnp:
        return "upnp";
    }
    return "none";
}

MapResult MapUdpPort(const MapRequest& req) {
    MapResult res;
    const auto add = [&](const char* m, const char* w) {
        if (!res.detail.empty())
            res.detail += "; ";
        res.detail += m;
        res.detail += ": ";
        res.detail += w;
    };
    if (req.internal_port == 0) {
        res.detail = "no port";
        return res;
    }
    NetInit net;
    if (!net.ok) {
        res.detail = "no sockets";
        return res;
    }
    const Deadline all = Deadline::In(req.budget_ms);
    const uint16_t wish = req.external_port ? req.external_port : req.internal_port;
    bool pmp_known = false; // a NAT-PMP server answered the PCP request
    if (req.try_pcp) {
        if (!HasGateway(req)) {
            add("pcp", "no gateway");
        } else if (all.Over()) {
            add("pcp", "no time");
        } else {
            const int left = all.LeftMs();
            const int slice = (req.try_pmp && req.try_upnp) ? left * 3 / 10
                              : (req.try_pmp || req.try_upnp) ? left * 4 / 10
                                                               : left;
            res.pcp_nonce = RandomNonce();
            const PcpOut o = PcpCall(req, res.pcp_nonce, wish, NetAddress{}, req.lease_s, all.Min(slice));
            if (o.got == Got::Ok) {
                res.ok = true;
                res.method = MapMethod::Pcp;
                res.external = o.ext;
                res.lease_s = o.lifetime;
                add("pcp", "ok");
                return res;
            }
            pmp_known = o.got == Got::Unsupported;
            add("pcp", Word(o.got));
        }
    }
    if (req.try_pmp) {
        if (!HasGateway(req)) {
            add("nat-pmp", "no gateway");
        } else if (all.Over()) {
            add("nat-pmp", "no time");
        } else {
            const int left = all.LeftMs();
            const int slice = !req.try_upnp ? left : pmp_known ? left * 6 / 10 : left * 4 / 10;
            const Deadline dl = all.Min(slice);
            NetAddress ext;
            Got g = PmpExternal(req, dl, ext);
            if (g == Got::Ok) {
                const PmpOut o = PmpMap(req, wish, req.lease_s, dl);
                g = o.got;
                if (g == Got::Ok && o.port != 0) {
                    res.ok = true;
                    res.method = MapMethod::NatPmp;
                    res.external = ext;
                    res.external.port = o.port;
                    res.lease_s = o.lifetime;
                    add("nat-pmp", "ok");
                    return res;
                }
                if (g == Got::Ok)
                    g = Got::Refused;
            }
            add("nat-pmp", Word(g));
        }
    }
    if (req.try_upnp) {
        if (all.Over()) {
            add("upnp", "no time");
        } else {
            const char* w = UpnpMap(req, all, res);
            if (std::strcmp(w, "ok") == 0) {
                res.ok = true;
                res.method = MapMethod::Upnp;
            }
            add("upnp", w);
        }
    }
    if (!res.ok) {
        res.method = MapMethod::None;
        res.external = NetAddress{};
        res.lease_s = 0;
    }
    if (res.detail.empty())
        res.detail = "nothing tried";
    return res;
}

bool RefreshUdpPort(const MapRequest& req, MapResult& res) {
    if (!res.ok)
        return false;
    NetInit net;
    if (!net.ok)
        return false;
    const Deadline dl = Deadline::In(req.budget_ms);
    switch (res.method) {
    case MapMethod::Pcp: {
        if (!HasGateway(req))
            return false;
        const PcpOut o = PcpCall(req, res.pcp_nonce, res.external.port, res.external, req.lease_s, dl);
        if (o.got != Got::Ok)
            return false;
        res.external = o.ext;
        res.lease_s = o.lifetime;
        return true;
    }
    case MapMethod::NatPmp: {
        if (!HasGateway(req))
            return false;
        const PmpOut o = PmpMap(req, res.external.port, req.lease_s, dl);
        if (o.got != Got::Ok || o.port == 0)
            return false;
        res.external.port = o.port;
        res.lease_s = o.lifetime;
        return true;
    }
    case MapMethod::Upnp: {
        Url ctl;
        if (!UpnpControl(res, ctl))
            return false;
        const NetAddress local = LocalForReq(req, ctl.ip);
        if (!IsUsableV4(local))
            return false;
        const uint32_t lease = res.lease_s == 0 ? 0 : req.lease_s;
        AddOut a = UpnpAdd(ctl, res.upnp_service, res.external.port, req.internal_port, Dotted(local), lease,
                           req.description, true, dl);
        if (a.code == 718) { // some routers refuse to overwrite their own entry: remove and add again
            (void)UpnpDelete(ctl, res.upnp_service, res.external.port, dl);
            a = UpnpAdd(ctl, res.upnp_service, res.external.port, req.internal_port, Dotted(local), lease,
                        req.description, true, dl);
        }
        if (a.code != 0)
            return false;
        res.lease_s = a.lease;
        return true;
    }
    case MapMethod::None:
        break;
    }
    return false;
}

bool UnmapUdpPort(const MapRequest& req, const MapResult& res) {
    if (!res.ok)
        return false;
    NetInit net;
    if (!net.ok)
        return false;
    const Deadline dl = Deadline::In(req.budget_ms);
    switch (res.method) {
    case MapMethod::Pcp:
        return HasGateway(req) &&
               PcpCall(req, res.pcp_nonce, res.external.port, res.external, 0, dl).got == Got::Ok;
    case MapMethod::NatPmp:
        return HasGateway(req) && PmpMap(req, 0, 0, dl).got == Got::Ok; // RFC 6886: delete = lifetime 0, port 0
    case MapMethod::Upnp: {
        Url ctl;
        if (!UpnpControl(res, ctl))
            return false;
        const SoapResult r = UpnpDelete(ctl, res.upnp_service, res.external.port, dl);
        return r.answered && (r.status == 200 || r.error == 714); // 714: NoSuchEntryInArray (already gone)
    }
    case MapMethod::None:
        break;
    }
    return false;
}

bool IsNotInternetV4(const NetAddress& a0) {
    const NetAddress a = a0.Normalized();
    if (a.v6)
        return false;
    const uint8_t b0 = a.ip[0], b1 = a.ip[1];
    return b0 == 0 || b0 == 10 || b0 == 127 || (b0 == 100 && (b1 & 0xC0) == 64) || (b0 == 172 && (b1 & 0xF0) == 16) ||
           (b0 == 192 && b1 == 168) || (b0 == 169 && b1 == 254);
}

} // namespace JStars::Net::Traversal
