// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// signal.cpp -- the connection ladder's side of the meeting Worker (research/LOBBY_ROOMS_API.md, "Signalling" and
// "Relay credentials"). Nothing here logs: addresses, ids and credentials never leave this file except to the Worker.

#include "jstars/net/traversal/signal.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <optional>
#include <thread>

#include <nlohmann/json.hpp>

#include "jstars/net/traversal/crypto.h"
#include "jstars/net/traversal/stun.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winhttp.h>
#ifdef _MSC_VER
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "ws2_32.lib")
#endif
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

namespace JStars::Net::Traversal {

using json = nlohmann::json;

namespace {

struct KindWord {
    PathKind kind;
    const char* word;
};
constexpr KindWord kKindWords[] = {
    {PathKind::Lan, "lan"},       {PathKind::Vpn, "vpn"},          {PathKind::Ipv6, "ipv6"},
    {PathKind::Public, "public"}, {PathKind::Mapped, "router"},    {PathKind::Reflexive, "punch"},
    {PathKind::Relay, "relay"},
};

const char* KindToWord(PathKind k) {
    for (const auto& kw : kKindWords)
        if (kw.kind == k)
            return kw.word;
    return nullptr;
}

bool WordToKind(const std::string& w, PathKind* out) {
    for (const auto& kw : kKindWords)
        if (w == kw.word) {
            *out = kw.kind;
            return true;
        }
    return false;
}

std::string IpText(const NetAddress& a0) {
    const NetAddress a = a0.Normalized();
    char buf[64] = {};
    if (a.v6) {
        in6_addr in{};
        std::memcpy(&in, a.ip.data(), 16);
        if (!inet_ntop(AF_INET6, &in, buf, sizeof(buf)))
            return {};
    } else {
        in_addr in{};
        std::memcpy(&in, a.ip.data(), 4);
        if (!inet_ntop(AF_INET, &in, buf, sizeof(buf)))
            return {};
    }
    return buf;
}

bool ParseIp(const std::string& s, NetAddress* out) {
    if (s.empty() || s.size() > 45)
        return false;
    NetAddress a;
    in_addr in4{};
    in6_addr in6{};
    if (s.find(':') == std::string::npos) {
        if (inet_pton(AF_INET, s.c_str(), &in4) != 1)
            return false;
        std::memcpy(a.ip.data(), &in4, 4);
    } else {
        if (inet_pton(AF_INET6, s.c_str(), &in6) != 1)
            return false;
        a.v6 = true;
        std::memcpy(a.ip.data(), &in6, 16);
    }
    *out = a.Normalized();
    return true;
}

bool SameList(const std::vector<Candidate>& a, const std::vector<Candidate>& b) {
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (a[i].kind != b[i].kind || !(a[i].addr == b[i].addr))
            return false;
    return true;
}

[[maybe_unused]] bool IsLoopbackHost(const std::string& h) {
    return h == "127.0.0.1" || h == "localhost" || h == "::1" || h == "[::1]";
}

// Lower-case ASCII copy.
std::string Lower(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z')
            c = char(c - 'A' + 'a');
    return s;
}

} // namespace

// ------------------------------------------------------------------------------------------------ session id / JSON

std::string SessionId(uint64_t nonce) {
    static constexpr char kKey[] = "jstars-session-v1";
    uint8_t msg[8];
    for (int i = 0; i < 8; ++i)
        msg[i] = uint8_t(nonce >> (56 - 8 * i));
    const auto d = Crypto::HmacSha1(reinterpret_cast<const uint8_t*>(kKey), sizeof(kKey) - 1, msg, sizeof(msg));
    static constexpr char kHex[] = "0123456789abcdef";
    std::string s;
    s.reserve(32);
    for (size_t i = 0; i < 16; ++i) {
        s += kHex[d[i] >> 4];
        s += kHex[d[i] & 15];
    }
    return s;
}

std::string CandidatesJson(const std::vector<Candidate>& cands) {
    json arr = json::array();
    for (const auto& c : cands) {
        if (arr.size() >= kMaxCandidates)
            break;
        const char* w = KindToWord(c.kind);
        if (!w || c.addr.port == 0)
            continue;
        std::string ip = IpText(c.addr);
        if (ip.empty())
            continue;
        arr.push_back(json{{"k", w}, {"ip", std::move(ip)}, {"port", c.addr.port}});
    }
    return json{{"cands", std::move(arr)}}.dump();
}

namespace {

bool ParseCands(const json& obj, std::vector<Candidate>* out) {
    if (!obj.is_object())
        return false;
    const auto it = obj.find("cands");
    if (it == obj.end() || !it->is_array() || it->size() > kMaxCandidates)
        return false;
    std::vector<Candidate> v;
    for (const auto& e : *it) {
        if (!e.is_object())
            return false;
        const auto k = e.find("k"), ip = e.find("ip"), port = e.find("port");
        if (k == e.end() || ip == e.end() || port == e.end() || !k->is_string() || !ip->is_string() ||
            !port->is_number_integer())
            return false;
        Candidate c;
        if (!WordToKind(k->get<std::string>(), &c.kind))
            return false;
        const int64_t p = port->get<int64_t>();
        if (p < 1 || p > 65535)
            return false;
        if (!ParseIp(ip->get<std::string>(), &c.addr))
            return false;
        c.addr.port = uint16_t(p);
        v.push_back(c);
    }
    *out = std::move(v);
    return true;
}

int RetryAfterS(const std::string& body) {
    const json j = json::parse(body, nullptr, false);
    int s = 0;
    if (j.is_object()) {
        const auto it = j.find("retry_after_s");
        if (it != j.end() && it->is_number())
            s = int(std::clamp(it->get<double>(), 0.0, 3600.0));
    }
    return std::max(s, 1);
}

} // namespace

namespace {

// {peer: {bye?, cands, age_s?} | null, linked?}. cands may be missing only when bye is true.
bool ParsePeerAnswer(const std::string& body, bool* has_peer, std::vector<Candidate>* cands,
                     SignalPort::PeerInfo* info) {
    const json j = json::parse(body, nullptr, false);
    if (!j.is_object())
        return false;
    const auto it = j.find("peer");
    if (it == j.end())
        return false;
    SignalPort::PeerInfo pi;
    const auto linked = j.find("linked");
    if (linked != j.end() && linked->is_boolean())
        pi.linked = linked->get<bool>();
    if (it->is_null()) {
        *has_peer = false;
        cands->clear();
        *info = pi;
        return true;
    }
    if (!it->is_object())
        return false;
    pi.known = true;
    const auto bye = it->find("bye");
    if (bye != it->end() && bye->is_boolean())
        pi.bye = bye->get<bool>();
    const auto pl = it->find("linked");
    if (pl != it->end() && pl->is_boolean() && pl->get<bool>())
        pi.linked = true;
    const auto age = it->find("age_s");
    if (age != it->end() && age->is_number() && age->get<double>() >= 0)
        pi.age_s = int(std::min(age->get<double>(), 1e6));
    std::vector<Candidate> v;
    if (it->find("cands") == it->end() && pi.bye) {
        // a bye without a list
    } else if (!ParseCands(*it, &v)) {
        return false;
    }
    *has_peer = true;
    *cands = std::move(v);
    *info = pi;
    return true;
}

} // namespace

bool ParsePeerJson(const std::string& body, bool* has_peer, std::vector<Candidate>* cands) {
    SignalPort::PeerInfo info;
    return ParsePeerAnswer(body, has_peer, cands, &info);
}

bool ParseTurnJson(const std::string& body, std::string* username, std::string* credential,
                   std::vector<std::string>* udp_urls) {
    const json j = json::parse(body, nullptr, false);
    if (!j.is_object())
        return false;
    const auto u = j.find("username"), c = j.find("credential"), urls = j.find("urls");
    if (u == j.end() || c == j.end() || urls == j.end() || !u->is_string() || !c->is_string() || !urls->is_array())
        return false;
    std::vector<std::string> out;
    for (const auto& e : *urls) {
        if (!e.is_string())
            continue;
        const std::string s = e.get<std::string>();
        const std::string l = Lower(s);
        if (l.rfind("turn:", 0) != 0) // turns: (TLS), stun: and anything else are not UDP relays
            continue;
        const size_t q = l.find('?');
        if (q != std::string::npos) {
            const std::string query = l.substr(q + 1);
            if (query.find("transport=udp") == std::string::npos)
                continue; // transport=tcp
        }
        // no ?transport: RFC 7065 default is UDP
        std::string host;
        uint16_t port = 0;
        if (!SplitHostPort(s, &host, &port, 3478))
            continue;
        out.push_back(s);
    }
    if (u->get<std::string>().empty() || c->get<std::string>().empty())
        return false;
    *username = u->get<std::string>();
    *credential = c->get<std::string>();
    *udp_urls = std::move(out);
    return true;
}

bool SplitHostPort(const std::string& text0, std::string* host, uint16_t* port, uint16_t default_port) {
    std::string t = text0;
    // Scheme (turn:, turns:, stun:, stuns:) and query.
    for (const char* scheme : {"turn:", "turns:", "stun:", "stuns:"}) {
        if (Lower(t).rfind(scheme, 0) == 0) {
            t = t.substr(std::strlen(scheme));
            break;
        }
    }
    if (const size_t q = t.find('?'); q != std::string::npos)
        t.resize(q);
    std::string h, p;
    if (!t.empty() && t[0] == '[') {
        const size_t close = t.find(']');
        if (close == std::string::npos)
            return false;
        h = t.substr(1, close - 1);
        const std::string rest = t.substr(close + 1);
        if (!rest.empty()) {
            if (rest[0] != ':')
                return false;
            p = rest.substr(1);
            if (p.empty())
                return false;
        }
    } else {
        const size_t first = t.find(':');
        if (first != std::string::npos && t.find(':', first + 1) == std::string::npos) {
            h = t.substr(0, first);
            p = t.substr(first + 1);
            if (p.empty())
                return false;
        } else {
            h = t; // no port, or a bare IPv6 address
        }
    }
    if (h.empty() || h.size() > 253)
        return false;
    for (char c : h)
        if (c <= ' ' || c == '/' || c == '@' || c == '[' || c == ']')
            return false;
    uint16_t pv = default_port;
    if (!p.empty()) {
        if (p.size() > 5)
            return false;
        uint32_t v = 0;
        for (char c : p) {
            if (c < '0' || c > '9')
                return false;
            v = v * 10 + uint32_t(c - '0');
        }
        if (v < 1 || v > 65535)
            return false;
        pv = uint16_t(v);
    }
    if (pv == 0)
        return false;
    *host = std::move(h);
    *port = pv;
    return true;
}

bool ParseSignalUrl(const std::string& url, std::string* host_out, uint16_t* port_out, bool* https_out,
                    std::string* path_out) {
    if (url.empty() || url.size() > 512)
        return false;
    for (unsigned char c : url)
        if (c <= 0x20 || c >= 0x7f || c == '?' || c == '#' || c == '@' || c == '\\' || c == '%')
            return false;
    const std::string lower = Lower(url);
    bool https = false;
    size_t at = 0;
    if (lower.rfind("https://", 0) == 0) {
        https = true;
        at = 8;
    } else if (lower.rfind("http://", 0) == 0) {
        at = 7;
    } else {
        return false;
    }
    const size_t slash = url.find('/', at);
    const std::string authority = url.substr(at, slash == std::string::npos ? std::string::npos : slash - at);
    std::string path = slash == std::string::npos ? std::string() : url.substr(slash);
    std::string host, port_text;
    bool v6 = false;
    if (!authority.empty() && authority[0] == '[') {
        const size_t close = authority.find(']');
        if (close == std::string::npos)
            return false;
        host = authority.substr(1, close - 1);
        const std::string rest = authority.substr(close + 1);
        if (!rest.empty()) {
            if (rest[0] != ':')
                return false;
            port_text = rest.substr(1);
            if (port_text.empty())
                return false;
        }
        NetAddress a;
        if (host.find(':') == std::string::npos || !ParseIp(host, &a) || !a.v6)
            return false;
        v6 = true;
    } else {
        const size_t colon = authority.find(':');
        host = authority.substr(0, colon);
        if (colon != std::string::npos) {
            port_text = authority.substr(colon + 1);
            if (port_text.empty())
                return false;
        }
        if (host.empty() || host.size() > 253 || host.front() == '.' || host.back() == '.' ||
            host.find("..") != std::string::npos)
            return false;
        for (char c : host)
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-'))
                return false;
    }
    host = Lower(host);
    uint32_t port = https ? 443 : 80;
    if (!port_text.empty()) {
        if (port_text.size() > 5)
            return false;
        port = 0;
        for (char c : port_text) {
            if (c < '0' || c > '9')
                return false;
            port = port * 10 + uint32_t(c - '0');
        }
        if (port < 1 || port > 65535)
            return false;
    }
    if (!https && !(host == "127.0.0.1" || host == "localhost" || (v6 && host == "::1")))
        return false;
    // Path prefix: [A-Za-z0-9._~-] segments, no "." / ".." segments, trailing slashes dropped.
    while (!path.empty() && path.back() == '/')
        path.pop_back();
    if (!path.empty()) {
        size_t i = 1;
        while (i <= path.size()) {
            const size_t next = std::min(path.find('/', i), path.size());
            const std::string seg = path.substr(i, next - i);
            if (seg.empty() || seg == "." || seg == "..")
                return false;
            for (char c : seg)
                if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
                      c == '-' || c == '_' || c == '~'))
                    return false;
            i = next + 1;
        }
    }
    *host_out = host;
    *port_out = uint16_t(port);
    *https_out = https;
    *path_out = path;
    return true;
}

std::vector<NetAddress> Resolve(const std::string& host, uint16_t port) {
    std::vector<NetAddress> v4, v6;
    if (host.empty())
        return {};
#ifdef _WIN32
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
        return {};
#endif
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_protocol = IPPROTO_UDP;
    addrinfo* res = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &res) == 0) {
        for (addrinfo* ai = res; ai; ai = ai->ai_next) {
            NetAddress a;
            if (ai->ai_family == AF_INET && ai->ai_addrlen >= sizeof(sockaddr_in)) {
                sockaddr_in sin{};
                std::memcpy(&sin, ai->ai_addr, sizeof(sin));
                std::memcpy(a.ip.data(), &sin.sin_addr, 4);
            } else if (ai->ai_family == AF_INET6 && ai->ai_addrlen >= sizeof(sockaddr_in6)) {
                sockaddr_in6 sin6{};
                std::memcpy(&sin6, ai->ai_addr, sizeof(sin6));
                a.v6 = true;
                std::memcpy(a.ip.data(), &sin6.sin6_addr, 16);
            } else {
                continue;
            }
            a = a.Normalized();
            a.port = port;
            auto& list = a.v6 ? v6 : v4;
            if (std::find(list.begin(), list.end(), a) == list.end())
                list.push_back(a);
        }
        freeaddrinfo(res);
    }
#ifdef _WIN32
    WSACleanup();
#endif
    v4.insert(v4.end(), v6.begin(), v6.end());
    return v4;
}

// ------------------------------------------------------------------------------------------------ HTTP client

namespace {

// A client whose in-flight request can be aborted from another thread (the WinHTTP one). Internal.
class CancellableHttp {
public:
    virtual ~CancellableHttp() = default;
    virtual void Cancel() = 0;       // abort the in-flight request and refuse all later ones
    virtual void AbortCurrent() = 0; // abort only the in-flight request (if any)
};

#ifdef _WIN32

constexpr size_t kMaxAnswer = 64 * 1024;

std::wstring Widen(const std::string& s) {
    if (s.empty())
        return {};
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), int(s.size()), nullptr, 0);
    if (n <= 0)
        return {};
    std::wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), int(s.size()), w.data(), n);
    return w;
}

std::string Narrow(const std::wstring& w) {
    std::string s;
    for (wchar_t c : w)
        s += (c < 128) ? char(c) : '?';
    return s;
}

std::string WinHttpErrorWord(DWORD e) {
    switch (e) {
    case ERROR_WINHTTP_TIMEOUT:
        return "timed out";
    case ERROR_WINHTTP_NAME_NOT_RESOLVED:
        return "name not found";
    case ERROR_WINHTTP_CANNOT_CONNECT:
    case ERROR_WINHTTP_CONNECTION_ERROR:
        return "cannot connect";
    case ERROR_WINHTTP_SECURE_FAILURE:
        return "secure connection failed";
    case ERROR_WINHTTP_OPERATION_CANCELLED:
    case ERROR_INVALID_HANDLE:
        return "cancelled";
    default:
        return "no answer";
    }
}

class WinHttpClient final : public HttpClient, public CancellableHttp {
public:
    ~WinHttpClient() override { Cancel(); }

    void AbortCurrent() override {
        std::lock_guard lk(mu_);
        if (active_) {
            WinHttpCloseHandle(active_);
            active_ = nullptr;
        }
    }

    void Cancel() override {
        std::lock_guard lk(mu_);
        cancelled_ = true;
        if (active_) {
            WinHttpCloseHandle(active_);
            active_ = nullptr;
        }
    }

    HttpResponse Request(const std::string& url, const std::string& body, int timeout_ms,
                         const std::string& proof) override {
        HttpResponse r;
        if (proof.size() > 64 || proof.find_first_not_of("0123456789abcdef") != std::string::npos) {
            r.error = "bad proof"; // 32 hex in practice: never a header injection
            return r;
        }
        {
            std::lock_guard lk(mu_);
            if (cancelled_) {
                r.error = "cancelled";
                return r;
            }
        }
        if (body.size() > 4096) {
            r.error = "request too big";
            return r;
        }
        std::wstring wurl = Widen(url);
        if (wurl.empty()) {
            r.error = "bad address";
            return r;
        }
        URL_COMPONENTS uc{};
        uc.dwStructSize = sizeof(uc);
        wchar_t whost[256] = {};
        wchar_t wpath[2048] = {};
        uc.lpszHostName = whost;
        uc.dwHostNameLength = DWORD(std::size(whost));
        uc.lpszUrlPath = wpath;
        uc.dwUrlPathLength = DWORD(std::size(wpath));
        wchar_t wextra[1024] = {};
        uc.lpszExtraInfo = wextra;
        uc.dwExtraInfoLength = DWORD(std::size(wextra));
        if (!WinHttpCrackUrl(wurl.c_str(), DWORD(wurl.size()), 0, &uc)) {
            r.error = "bad address";
            return r;
        }
        const std::string host = Lower(Narrow(whost));
        const bool loopback = IsLoopbackHost(host);
        if (uc.nScheme == INTERNET_SCHEME_HTTPS) {
            // fine
        } else if (uc.nScheme == INTERNET_SCHEME_HTTP && loopback) {
            // plain http only for a local test server
        } else {
            r.error = "not https";
            return r;
        }
        const int t = std::max(timeout_ms, 1);

        HINTERNET session = nullptr;
        if (loopback) {
            session = WinHttpOpen(L"JStarsVSPlus/1", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME,
                                  WINHTTP_NO_PROXY_BYPASS, 0);
        } else {
#ifdef WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY
            session = WinHttpOpen(L"JStarsVSPlus/1", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                  WINHTTP_NO_PROXY_BYPASS, 0);
#endif
            if (!session)
                session = WinHttpOpen(L"JStarsVSPlus/1", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                                      WINHTTP_NO_PROXY_BYPASS, 0);
        }
        if (!session) {
            r.error = "no answer";
            return r;
        }
        DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
#ifdef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3
        protocols |= WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
#endif
        if (!WinHttpSetOption(session, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols))) {
            protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
            WinHttpSetOption(session, WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols));
        }
        WinHttpSetTimeouts(session, t, t, t, t);

        HINTERNET connect = WinHttpConnect(session, whost, uc.nPort, 0);
        if (!connect) {
            r.error = WinHttpErrorWord(GetLastError());
            WinHttpCloseHandle(session);
            return r;
        }
        std::wstring object = std::wstring(wpath) + wextra;
        if (object.empty())
            object = L"/";
        HINTERNET req = WinHttpOpenRequest(connect, body.empty() ? L"GET" : L"POST", object.c_str(), nullptr,
                                           WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                           uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0);
        if (!req) {
            r.error = WinHttpErrorWord(GetLastError());
            WinHttpCloseHandle(connect);
            WinHttpCloseHandle(session);
            return r;
        }
        {
            std::lock_guard lk(mu_);
            if (cancelled_) {
                WinHttpCloseHandle(req);
                WinHttpCloseHandle(connect);
                WinHttpCloseHandle(session);
                r.error = "cancelled";
                return r;
            }
            active_ = req;
            timed_out_ = false;
            done_ = false;
        }
        // WinHTTP's own timeouts are per phase and coarse; a watchdog closes the request at the overall deadline
        // (closing the handle from another thread is WinHTTP's documented way to abort a synchronous call).
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(t);
        std::thread watchdog([this, req, deadline] {
            std::unique_lock lk(mu_);
            if (!cv_.wait_until(lk, deadline, [this] { return done_; }) && active_ == req) {
                WinHttpCloseHandle(req);
                active_ = nullptr;
                timed_out_ = true;
            }
        });
        WinHttpSetTimeouts(req, t, t, t, t);
        DWORD redirect = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        WinHttpSetOption(req, WINHTTP_OPTION_REDIRECT_POLICY, &redirect, sizeof(redirect));

        std::wstring hdr;
        if (!body.empty())
            hdr += L"Content-Type: application/json\r\n";
        if (!proof.empty())
            hdr += L"x-jstars-proof: " + std::wstring(proof.begin(), proof.end()) + L"\r\n";
        const wchar_t* headers = hdr.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : hdr.c_str();
        const DWORD headers_len = hdr.empty() ? 0 : DWORD(-1L);
        bool ok = WinHttpSendRequest(req, headers, headers_len,
                                     body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<char*>(body.data()),
                                     DWORD(body.size()), DWORD(body.size()), 0) &&
                  WinHttpReceiveResponse(req, nullptr);
        if (ok) {
            DWORD status = 0, len = sizeof(status);
            ok = WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                     WINHTTP_HEADER_NAME_BY_INDEX, &status, &len, WINHTTP_NO_HEADER_INDEX);
            if (ok) {
                std::string data;
                for (;;) {
                    DWORD avail = 0;
                    if (!WinHttpQueryDataAvailable(req, &avail)) {
                        ok = false;
                        break;
                    }
                    if (avail == 0)
                        break;
                    if (data.size() + avail > kMaxAnswer) {
                        r.error = "answer too big";
                        ok = false;
                        break;
                    }
                    const size_t at = data.size();
                    data.resize(at + avail);
                    DWORD got = 0;
                    if (!WinHttpReadData(req, data.data() + at, avail, &got)) {
                        ok = false;
                        break;
                    }
                    data.resize(at + got);
                }
                if (ok) {
                    r.status = int(status);
                    r.body = std::move(data);
                }
            }
        }
        if (!ok && r.error.empty())
            r.error = WinHttpErrorWord(GetLastError());
        {
            std::lock_guard lk(mu_);
            done_ = true;
            if (active_ == req) {
                WinHttpCloseHandle(req);
                active_ = nullptr;
            } else if (r.status == 0 || !ok) {
                // closed under us: the watchdog or Cancel
                r.status = 0;
                r.body.clear();
                r.error = timed_out_ ? "timed out" : "cancelled";
            }
            if (cancelled_ && r.status == 0)
                r.error = "cancelled";
        }
        cv_.notify_all();
        watchdog.join();
        WinHttpCloseHandle(connect);
        WinHttpCloseHandle(session);
        return r;
    }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    HINTERNET active_ = nullptr;
    bool cancelled_ = false, timed_out_ = false, done_ = false;
};

#endif // _WIN32

} // namespace

std::unique_ptr<HttpClient> MakeSystemHttpClient() {
#ifdef _WIN32
    return std::make_unique<WinHttpClient>();
#else
    return nullptr;
#endif
}

// ------------------------------------------------------------------------------------------------ worker signal

namespace Internal {
// The API's GET cadence: 1 s for the first minute, 3 s up to 10 minutes, then 10 s.
int PollIntervalMs(int64_t elapsed_ms) {
    if (elapsed_ms < 60'000)
        return 1000;
    if (elapsed_ms < 600'000)
        return 3000;
    return 10'000;
}
std::unique_ptr<SignalPort> MakeWorkerSignalScaled(const WorkerSignalConfig& cfg, std::unique_ptr<HttpClient> http,
                                                   int ms_per_second);
} // namespace Internal

namespace {

using Clock = std::chrono::steady_clock;

constexpr int kSignalTimeoutMs = 4000;
constexpr int kTurnTimeoutMs = 8000;
constexpr int kByeTimeoutMs = 1500;
constexpr int kFinalWaitMs = 2000;      // the destructor waits this long for a pending bye / linked to go out
constexpr int kTurnMaxRetryAfterS = 30;
constexpr int kHeartbeatS = 10;         // re-POST of this PC's list, so the peer's age_s stays fresh
constexpr int kUnavailableBackoffS = 60;

// Refused = the Worker's own JSON refusal (retrying the same request will not help). Odd = any other 4xx: an HTML
// page from the edge (a Cloudflare 403 challenge, a 408), or an error word this client does not know.
enum class Answer {
    Ok, RateLimited, ClosedToday, Unavailable, Busy, NoRelay, Expired, Refused, Odd, NoAnswer, ServerError
};

// The Worker's JSON refusal words (worker.js STATUS, the 4xx ones that are not 404 / 410 / 429).
bool IsWorkerRefusal(const std::string& err) {
    static const char* const kWords[] = {"bad_request", "bad_token",  "room_full", "incompatible",
                                         "wrong_state", "save_differs", "too_large"};
    for (const char* w : kWords)
        if (err == w)
            return true;
    return false;
}

// What an HTTP answer from the Worker means. retry_after_s is set for RateLimited / Busy.
Answer Classify(const HttpResponse& r, int* retry_after_s) {
    *retry_after_s = 0;
    if (r.status == 0)
        return Answer::NoAnswer;
    if (r.status >= 1000 && r.status < 2000) // Cloudflare's own 1xxx errors
        return Answer::Unavailable;
    if (r.status >= 200 && r.status < 300)
        return Answer::Ok;
    const json j = json::parse(r.body, nullptr, false);
    if (!j.is_object()) {
        // A non-JSON page (Cloudflare's HTML error page: the free quota is used up, the Worker is down).
        if (r.status == 429 || r.status >= 500)
            return Answer::Unavailable;
        return r.status == 404 || r.status == 410 ? Answer::Expired
                                                  : (r.status < 500 ? Answer::Odd : Answer::ServerError);
    }
    std::string err;
    if (const auto e = j.find("error"); e != j.end() && e->is_string())
        err = e->get<std::string>();
    if (r.status == 503 && err == "closed_today")
        return Answer::ClosedToday;
    if (r.status == 503 && err == "turn_unavailable")
        return Answer::NoRelay; // relay credentials only: not a server-wide state
    if (r.status == 429) {
        *retry_after_s = RetryAfterS(r.body);
        return Answer::RateLimited;
    }
    if (r.status == 503) {
        *retry_after_s = RetryAfterS(r.body);
        return Answer::Busy;
    }
    if (r.status == 404 || r.status == 410)
        return Answer::Expired;
    if (r.status >= 400 && r.status < 500)
        return IsWorkerRefusal(err) ? Answer::Refused : Answer::Odd;
    if (r.status < 400)
        return Answer::Odd; // 1xx / 3xx: not the Worker
    return Answer::ServerError;
}

class WorkerSignal final : public SignalPort {
public:
    WorkerSignal(const WorkerSignalConfig& cfg, std::unique_ptr<HttpClient> http, int ms_per_second)
        : cfg_(cfg), http_(std::move(http)), unit_ms_(std::max(ms_per_second, 1)) {
        sid_ = SessionId(cfg_.nonce);
        role_ = cfg_.joiner ? "join" : "host";
        bool bad = false;
        if (!cfg_.base_url.empty()) {
            std::string host, path;
            uint16_t port = 0;
            bool https = false;
            if (ParseSignalUrl(cfg_.base_url, &host, &port, &https, &path)) {
                base_ = std::string(https ? "https://" : "http://") +
                        (host.find(':') != std::string::npos ? "[" + host + "]" : host);
                if (port != (https ? 443 : 80))
                    base_ += ":" + std::to_string(port);
                base_ += path;
            } else {
                bad = true;
            }
        }
        if (base_.empty() || !http_) {
            state_ = bad ? "bad address" : "not set";
            stun_result_ = -1;
            return;
        }
        cancellable_ = dynamic_cast<CancellableHttp*>(http_.get());
        state_ = "starting";
        thread_ = std::thread([this] { Run(); });
    }

    ~WorkerSignal() override {
        {
            std::unique_lock lk(mu_);
            if (final_kind_ != Final::None && !final_done_)
                cv_.wait_for(lk, std::chrono::milliseconds(kFinalWaitMs), [this] { return final_done_; });
            stop_ = true;
        }
        cv_.notify_all();
        if (cancellable_)
            cancellable_->Cancel();
        if (thread_.joinable())
            thread_.join();
    }

    void Publish(const std::vector<Candidate>& cands) override {
        if (!thread_.joinable())
            return;
        {
            std::lock_guard lk(mu_);
            if (final_kind_ != Final::None || closed_)
                return;
            pending_pub_ = cands;
        }
        cv_.notify_all();
    }

    bool TakePeer(std::vector<Candidate>* cands) override {
        std::lock_guard lk(mu_);
        if (!peer_new_)
            return false;
        peer_new_ = false;
        *cands = peer_;
        return true;
    }

    void RequestTurn() override {
        {
            std::lock_guard lk(mu_);
            if (turn_requested_)
                return;
            turn_requested_ = true;
            // API v1.3: relay credentials are for lobby sessions only (a join-code session gets 503 turn_unavailable)
            if (!thread_.joinable() || final_kind_ != Final::None || closed_ || !cfg_.lobby)
                turn_result_ = -1;
        }
        cv_.notify_all();
    }

    void RenewTurn() override {
        {
            std::lock_guard lk(mu_);
            turn_requested_ = true;
            const bool can = thread_.joinable() && cfg_.lobby && !closed_ && final_kind_ != Final::Bye;
            if (can && turn_result_ == 0)
                return; // an ask is already on its way
            turn_result_ = can ? 0 : -1;
        }
        cv_.notify_all();
    }

    int TakeTurn(TurnCreds* out) override {
        std::lock_guard lk(mu_);
        if (!turn_requested_)
            return -1;
        if (turn_result_ == 1)
            *out = turn_;
        return turn_result_;
    }

    int TakeStun(std::vector<NetAddress>* out) override {
        std::lock_guard lk(mu_);
        if (stun_result_ == 1)
            *out = stun_;
        return stun_result_;
    }

    std::string State() const override {
        std::lock_guard lk(mu_);
        return state_;
    }

    bool ServerWaiting() const override {
        std::lock_guard lk(mu_);
        return Clock::now() < server_wait_until_;
    }

    void Bye() override { Finish(Final::Bye); }
    void Linked() override { Finish(Final::Linked); }

    PeerInfo Peer() const override {
        std::lock_guard lk(mu_);
        PeerInfo p = peer_info_;
        if (p.age_s >= 0) {
            const int64_t ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - peer_info_at_).count();
            p.age_s = int(std::min<int64_t>(int64_t(p.age_s) + ms / unit_ms_, 1'000'000));
        }
        return p;
    }

private:
    enum class Final { None, Linked, Bye };

    void Finish(Final kind) {
        if (!thread_.joinable())
            return;
        {
            std::lock_guard lk(mu_);
            if (final_kind_ != Final::None)
                return;
            final_kind_ = kind;
            pending_pub_.reset();
            if (turn_requested_ && turn_result_ == 0)
                turn_result_ = -1;
            // Do not let a slow poll hold the bye back. (A request that is between our unlock and the client's own
            // bookkeeping is not caught; it then ends by its timeout.)
            if (in_flight_ && cancellable_)
                cancellable_->AbortCurrent();
        }
        cv_.notify_all();
    }

    Clock::duration Units(int64_t seconds) const { return std::chrono::milliseconds(seconds * unit_ms_); }

    Clock::duration Interval(Clock::time_point now) const {
        const int64_t real_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - start_).count();
        const int64_t scaled_ms = real_ms * 1000 / unit_ms_;
        return std::chrono::milliseconds(int64_t(Internal::PollIntervalMs(scaled_ms)) * unit_ms_ / 1000);
    }

    std::string SignalUrl() const { return base_ + "/v1/s/" + sid_ + "/" + role_; }

    std::string PostBody(const std::vector<Candidate>& cands) const {
        json j = json::parse(CandidatesJson(cands), nullptr, false);
        AddProof(j);
        return j.dump();
    }

    // The proof for list POSTs, /v1/turn and the GET header (API v1.3): the member token, else the role key; never the
    // session nonce (the Worker refuses it there). "" for join-code sessions.
    std::string Proof() const {
        if (!cfg_.token.empty())
            return cfg_.token;
        return cfg_.lobby ? cfg_.key : std::string();
    }

    void AddProof(json& j) const {
        if (!cfg_.token.empty())
            j["token"] = cfg_.token;
        else if (cfg_.lobby && !cfg_.key.empty())
            j["key"] = cfg_.key;
    }

    // bye and linked: the token, else the key, else the session nonce (still accepted there, so a launcher that has
    // only the nonce can say bye).
    std::string FinalBody() const {
        json j = json::object();
        AddProof(j);
        if (cfg_.lobby && j.empty()) {
            char hex[17];
            std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(cfg_.nonce));
            j["nonce"] = hex;
        }
        return j.dump();
    }

    // Called without the lock.
    void ResolveStun() {
        std::vector<NetAddress> addrs;
        std::string host;
        uint16_t port = 0;
        if (!cfg_.stun_server.empty() && SplitHostPort(cfg_.stun_server, &host, &port, 3478))
            addrs = Resolve(host, port);
        std::lock_guard lk(mu_);
        stun_ = std::move(addrs);
        stun_result_ = stun_.empty() ? -1 : 1;
    }

    // Lock held. Every Worker request stops for good.
    void CloseToday() {
        closed_ = true;
        state_ = "closed today";
        pending_pub_.reset();
        if (turn_result_ == 0)
            turn_result_ = -1;
    }

    // Handles a signalling answer (POST or GET). Lock held.
    void OnSignalAnswer(const HttpResponse& r, Clock::time_point now, const std::vector<Candidate>* posted) {
        int retry_s = 0;
        const Answer a = Classify(r, &retry_s);
        if (a == Answer::Ok) {
            bool has = false;
            std::vector<Candidate> c;
            PeerInfo pi;
            if (ParsePeerAnswer(r.body, &has, &c, &pi)) {
                state_ = "ok";
                peer_info_ = pi;
                peer_info_at_ = now;
                const bool list_given = has && !(pi.bye && c.empty());
                if (list_given && (!peer_seen_ || !SameList(c, peer_))) {
                    peer_ = std::move(c);
                    peer_seen_ = true;
                    peer_new_ = true;
                }
            } else {
                state_ = "bad answer";
            }
            if (posted) {
                last_pub_ = *posted;
                published_ = true;
            }
            return;
        }
        bool requeue = posted != nullptr;
        switch (a) {
        case Answer::NoAnswer:
            state_ = "no answer";
            backoff_until_ = now + Interval(now);
            break;
        case Answer::RateLimited:
            state_ = "busy";
            backoff_until_ = now + Units(retry_s);
            server_wait_until_ = backoff_until_; // honoured: the ladder does not give up while it runs
            break;
        case Answer::ClosedToday:
            CloseToday();
            requeue = false;
            break;
        case Answer::Unavailable:
            state_ = "unavailable";
            backoff_until_ = now + Units(kUnavailableBackoffS);
            break;
        case Answer::Busy:
            state_ = "busy";
            backoff_until_ = now + std::max(Units(retry_s), Interval(now));
            server_wait_until_ = now + Units(retry_s);
            break;
        case Answer::Odd:
            // Not the Worker's own refusal: count it as the service being unavailable (the ladder's busy rule), but
            // ask again at the normal pace, since one stray edge page should not cost a minute.
            state_ = "unavailable";
            backoff_until_ = now + Interval(now);
            break;
        case Answer::Expired:
            // The session's lists expired on the Worker: publish ours again (a POST should not 404: no loop).
            state_ = "expired";
            if (!posted && published_ && !pending_pub_)
                pending_pub_ = last_pub_;
            backoff_until_ = now + Interval(now);
            requeue = false;
            break;
        case Answer::Refused:
        case Answer::NoRelay:
            state_ = "refused"; // 400 bad_request, 403: retrying the same list will not help
            requeue = false;
            break;
        case Answer::ServerError:
        case Answer::Ok:
            state_ = "server error";
            backoff_until_ = now + Interval(now);
            break;
        }
        if (requeue && !pending_pub_ && final_kind_ == Final::None)
            pending_pub_ = *posted; // a newer Publish wins
    }

    void DoTurn() {
        json tj = json{{"sid", sid_}, {"role", role_}};
        AddProof(tj);
        const std::string body = tj.dump();
        const HttpResponse r = http_->Request(base_ + "/v1/turn", body, kTurnTimeoutMs, {});
        const auto now = Clock::now();
        int retry_s = 0;
        const Answer a = Classify(r, &retry_s);
        if (a == Answer::Ok) {
            std::string user, cred;
            std::vector<std::string> urls;
            TurnCreds creds;
            {
                const json tj2 = json::parse(r.body, nullptr, false);
                if (tj2.is_object())
                    if (const auto t = tj2.find("ttl_s"); t != tj2.end() && t->is_number_integer())
                        creds.ttl_s = int(std::clamp<int64_t>(t->get<int64_t>(), 0, 86'400));
            }
            if (ParseTurnJson(r.body, &user, &cred, &urls)) {
                std::vector<NetAddress> v4, v6;
                for (const auto& u : urls) {
                    std::string host;
                    uint16_t port = 0;
                    if (!SplitHostPort(u, &host, &port, 3478))
                        continue;
                    {
                        std::lock_guard lk(mu_);
                        if (stop_)
                            return;
                    }
                    for (const auto& addr : Resolve(host, port)) {
                        auto& list = addr.v6 ? v6 : v4;
                        if (std::find(list.begin(), list.end(), addr) == list.end())
                            list.push_back(addr);
                    }
                }
                creds.username = std::move(user);
                creds.credential = std::move(cred);
                creds.servers = std::move(v4);
                creds.servers.insert(creds.servers.end(), v6.begin(), v6.end());
            }
            std::lock_guard lk(mu_);
            if (turn_result_ != 0)
                return; // Bye / Linked meanwhile
            if (!creds.servers.empty()) {
                turn_ = std::move(creds);
                turn_result_ = 1;
            } else {
                turn_result_ = -1;
            }
            return;
        }
        std::lock_guard lk(mu_);
        if (a == Answer::ClosedToday) {
            CloseToday();
            return;
        }
        if (a == Answer::RateLimited || (a == Answer::Busy && retry_s > 0)) {
            // 429, or 503 busy with its retry_after_s (5 s, API v1.3): wait, then ask again
            if (retry_s <= kTurnMaxRetryAfterS) {
                backoff_until_ = now + Units(retry_s);
                return;
            }
        } else if (a == Answer::Unavailable) {
            state_ = "unavailable";
            backoff_until_ = now + Units(kUnavailableBackoffS);
        }
        if (turn_result_ == 0)
            turn_result_ = -1;
    }

    // Lock held on entry and exit.
    void SendFinal(std::unique_lock<std::mutex>& lk) {
        const Final kind = final_kind_;
        if (closed_) {
            final_done_ = true;
            cv_.notify_all();
            return;
        }
        in_flight_ = true;
        lk.unlock();
        const HttpResponse r = http_->Request(SignalUrl() + (kind == Final::Bye ? "/bye" : "/linked"), FinalBody(),
                                              kind == Final::Bye ? kByeTimeoutMs : kSignalTimeoutMs, {});
        lk.lock();
        in_flight_ = false;
        final_done_ = true;
        int retry_s = 0;
        const Answer a = Classify(r, &retry_s);
        if (a == Answer::Ok)
            state_ = kind == Final::Bye ? "bye" : "linked";
        else if (a == Answer::ClosedToday)
            CloseToday();
        else if (r.status == 0)
            state_ = "no answer";
        cv_.notify_all();
    }

    void Run() {
        start_ = Clock::now();
        ResolveStun();
        std::unique_lock lk(mu_);
        Clock::time_point next_poll = Clock::time_point::max();
        Clock::time_point last_post{};
        while (!stop_) {
            if (final_kind_ != Final::None && !final_done_) {
                SendFinal(lk); // ignores a 429 wait: best effort, once
                continue;
            }
            if (closed_ || final_done_) {
                // Linked on the relay: renewals of the relay credentials still go out (RenewTurn); nothing else.
                auto renew = [this] { return !closed_ && final_kind_ == Final::Linked && turn_requested_ && turn_result_ == 0; };
                if (renew()) {
                    if (Clock::now() < backoff_until_) {
                        cv_.wait_until(lk, backoff_until_, [this] { return stop_; });
                        continue;
                    }
                    in_flight_ = true;
                    lk.unlock();
                    DoTurn();
                    lk.lock();
                    in_flight_ = false;
                    continue;
                }
                cv_.wait(lk, [this, renew] { return stop_ || renew(); });
                continue;
            }
            const auto now = Clock::now();
            if (now < backoff_until_) {
                cv_.wait_until(lk, backoff_until_, [this] { return stop_ || final_kind_ != Final::None; });
                continue;
            }
            if (published_ && !pending_pub_ && now >= last_post + Units(kHeartbeatS))
                pending_pub_ = last_pub_; // heartbeat
            if (pending_pub_) {
                const std::vector<Candidate> cands = std::move(*pending_pub_);
                pending_pub_.reset();
                in_flight_ = true;
                last_post = now;
                lk.unlock();
                const HttpResponse r = http_->Request(SignalUrl(), PostBody(cands), kSignalTimeoutMs, {});
                lk.lock();
                in_flight_ = false;
                const auto t = Clock::now();
                OnSignalAnswer(r, t, &cands);
                next_poll = t + Interval(t); // the POST answer counts as a poll
                continue;
            }
            if (turn_requested_ && turn_result_ == 0) {
                in_flight_ = true;
                lk.unlock();
                DoTurn();
                lk.lock();
                in_flight_ = false;
                continue;
            }
            if (published_ && now >= next_poll) {
                in_flight_ = true;
                lk.unlock();
                const HttpResponse r = http_->Request(SignalUrl(), {}, kSignalTimeoutMs, Proof());
                lk.lock();
                in_flight_ = false;
                const auto t = Clock::now();
                OnSignalAnswer(r, t, nullptr);
                next_poll = t + Interval(t);
                continue;
            }
            auto ready = [this] {
                return stop_ || pending_pub_.has_value() || (turn_requested_ && turn_result_ == 0) ||
                       final_kind_ != Final::None;
            };
            if (!published_)
                cv_.wait(lk, ready);
            else
                cv_.wait_until(lk, std::min(next_poll, last_post + Units(kHeartbeatS)), ready);
        }
    }

    WorkerSignalConfig cfg_;
    std::unique_ptr<HttpClient> http_;
    CancellableHttp* cancellable_ = nullptr;
    const int64_t unit_ms_;
    std::string base_, sid_, role_;
    Clock::time_point start_{};

    mutable std::mutex mu_;
    std::condition_variable cv_;
    bool stop_ = false;
    std::string state_;
    std::optional<std::vector<Candidate>> pending_pub_;
    std::vector<Candidate> last_pub_;
    bool published_ = false;
    bool in_flight_ = false;
    std::vector<Candidate> peer_;
    bool peer_seen_ = false, peer_new_ = false;
    PeerInfo peer_info_;
    Clock::time_point peer_info_at_{};
    bool turn_requested_ = false;
    int turn_result_ = 0;
    TurnCreds turn_;
    int stun_result_ = 0;
    std::vector<NetAddress> stun_;
    Clock::time_point backoff_until_{};
    Clock::time_point server_wait_until_{}; // a 429 / 503 busy retry_after_s still running
    Final final_kind_ = Final::None;
    bool final_done_ = false;
    bool closed_ = false;

    std::thread thread_; // last: started after every member above exists
};

} // namespace

std::unique_ptr<SignalPort> Internal::MakeWorkerSignalScaled(const WorkerSignalConfig& cfg,
                                                             std::unique_ptr<HttpClient> http, int ms_per_second) {
    return std::make_unique<WorkerSignal>(cfg, std::move(http), ms_per_second);
}

std::unique_ptr<SignalPort> MakeWorkerSignal(const WorkerSignalConfig& cfg, std::unique_ptr<HttpClient> http) {
    return Internal::MakeWorkerSignalScaled(cfg, std::move(http), 1000);
}

// ------------------------------------------------------------------------------------------------ relay renewal

namespace {
constexpr int kDefaultTurnTtlS = 1200;          // API v1.3
constexpr int64_t kRenewRetryUs = 60'000'000;   // a failed ask: again a minute later
constexpr int kRenewMaxFailsInRow = 5;
} // namespace

int64_t RelayRenewer::DelayUs(int ttl_s) {
    const int64_t t = ttl_s > 0 ? ttl_s : kDefaultTurnTtlS;
    return std::max<int64_t>(t - 120, t / 2) * 1'000'000;
}

RelayRenewer::RelayRenewer(SignalPort* sig, int64_t got_us, int ttl_s)
    : sig_(sig), next_us_(sig != nullptr ? got_us + DelayUs(ttl_s) : INT64_MAX) {}

void RelayRenewer::Tick(int64_t now_us, TurnClient* turn) {
    if (sig_ == nullptr || turn == nullptr || turn->Failed() || next_us_ == INT64_MAX || now_us < next_us_)
        return;
    if (!asking_) {
        sig_->RenewTurn();
        asking_ = true;
    }
    TurnCreds c;
    const int r = sig_->TakeTurn(&c);
    if (r == 0)
        return;
    asking_ = false;
    if (r > 0 && !c.username.empty()) {
        turn->SetCredentials(c.username, c.credential, now_us);
        ++renewed_;
        failed_in_row_ = 0;
        next_us_ = now_us + DelayUs(c.ttl_s);
        return;
    }
    ++failed_;
    next_us_ = ++failed_in_row_ >= kRenewMaxFailsInRow ? INT64_MAX : now_us + kRenewRetryUs;
}

} // namespace JStars::Net::Traversal
