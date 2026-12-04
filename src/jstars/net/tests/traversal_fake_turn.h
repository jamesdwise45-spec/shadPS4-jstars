// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// traversal_fake_turn.h -- a fake TURN server for the host tests, with its own small STUN codec (independent of
// stun.cpp): 401 challenge, stale nonce, Allocate, CreatePermission, ChannelBind, Send/Data indications, ChannelData,
// Refresh. Used by traversal_stun_test (directly) and traversal_ladder_test (behind a simulated NAT).
#pragma once

#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "jstars/net/traversal/crypto.h"
#include "jstars/net/traversal/stun.h"

using namespace JStars::Net;
using namespace JStars::Net::Traversal;

using Bytes = std::vector<uint8_t>;

inline Bytes FromHex(const char* h) {
    Bytes b;
    int hi = -1;
    for (; *h; ++h) {
        int v;
        if (*h >= '0' && *h <= '9')
            v = *h - '0';
        else if (*h >= 'a' && *h <= 'f')
            v = *h - 'a' + 10;
        else
            continue;
        if (hi < 0) {
            hi = v;
        } else {
            b.push_back(uint8_t(hi * 16 + v));
            hi = -1;
        }
    }
    return b;
}

// ---- the test's own STUN codec (independent of stun.cpp) ------------------------------------------------------------
namespace T {
constexpr uint32_t kCookie = 0x2112A442;
inline uint16_t R16(const uint8_t* p) {
    return uint16_t(p[0] << 8 | p[1]);
}
inline uint32_t R32(const uint8_t* p) {
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}

struct Msg {
    uint16_t type = 0;
    StunTxid tx{};
    std::map<uint16_t, Bytes> a; // first of each type
    size_t mi_off = 0;           // 0 = none
    size_t fp_off = 0;
    Bytes raw;
};

inline bool Parse(const uint8_t* p, size_t n, Msg* m) {
    if (n < 20 || (p[0] & 0xC0) || R32(p + 4) != kCookie)
        return false;
    const size_t len = R16(p + 2);
    if (20 + len > n)
        return false;
    m->type = R16(p);
    std::memcpy(m->tx.data(), p + 8, 12);
    m->raw.assign(p, p + 20 + len);
    size_t off = 20;
    while (off + 4 <= 20 + len) {
        const uint16_t t = R16(p + off), l = R16(p + off + 2);
        if (off + 4 + l > 20 + len)
            return false;
        if (t == 0x0008 && !m->mi_off)
            m->mi_off = off;
        if (t == 0x8028)
            m->fp_off = off;
        if (!m->a.count(t) && !m->mi_off)
            m->a[t] = Bytes(p + off + 4, p + off + 4 + l);
        off += 4 + ((l + 3u) & ~3u);
    }
    return true;
}

inline bool MiOk(const Msg& m, const uint8_t* key, size_t kl) {
    if (!m.mi_off)
        return false;
    Bytes c(m.raw.begin(), m.raw.begin() + std::ptrdiff_t(m.mi_off));
    const size_t len = m.mi_off - 20 + 24;
    c[2] = uint8_t(len >> 8);
    c[3] = uint8_t(len);
    const auto h = Crypto::HmacSha1(key, kl, c.data(), c.size());
    return std::memcmp(h.data(), &m.raw[m.mi_off + 4], 20) == 0;
}

inline bool FpOk(const Msg& m) {
    if (!m.fp_off)
        return false;
    return (Crypto::Crc32(m.raw.data(), m.fp_off) ^ 0x5354554Eu) == R32(&m.raw[m.fp_off + 4]);
}

struct Build {
    Bytes b;
    StunTxid tx;
    Build(uint16_t type, const StunTxid& t) : tx(t) {
        b = {uint8_t(type >> 8), uint8_t(type), 0, 0, 0x21, 0x12, 0xA4, 0x42};
        b.insert(b.end(), t.begin(), t.end());
    }
    void Len(size_t l) {
        b[2] = uint8_t(l >> 8);
        b[3] = uint8_t(l);
    }
    Build& A(uint16_t t, const Bytes& v) {
        b.push_back(uint8_t(t >> 8));
        b.push_back(uint8_t(t));
        b.push_back(uint8_t(v.size() >> 8));
        b.push_back(uint8_t(v.size()));
        b.insert(b.end(), v.begin(), v.end());
        while (b.size() % 4)
            b.push_back(0);
        Len(b.size() - 20);
        return *this;
    }
    Build& S(uint16_t t, const std::string& s) { return A(t, Bytes(s.begin(), s.end())); }
    Build& U32(uint16_t t, uint32_t v) {
        return A(t, Bytes{uint8_t(v >> 24), uint8_t(v >> 16), uint8_t(v >> 8), uint8_t(v)});
    }
    Build& X(uint16_t t, const NetAddress& a) {
        Bytes v{0, uint8_t(a.v6 ? 2 : 1)};
        const uint16_t xp = uint16_t(a.port ^ 0x2112);
        v.push_back(uint8_t(xp >> 8));
        v.push_back(uint8_t(xp));
        uint8_t mask[16] = {0x21, 0x12, 0xA4, 0x42};
        std::memcpy(mask + 4, tx.data(), 12);
        for (size_t i = 0; i < (a.v6 ? 16u : 4u); ++i)
            v.push_back(uint8_t(a.ip[i] ^ mask[i]));
        return A(t, v);
    }
    Build& Error(int code, const std::string& reason) {
        Bytes v{0, 0, uint8_t(code / 100), uint8_t(code % 100)};
        v.insert(v.end(), reason.begin(), reason.end());
        return A(0x0009, v);
    }
    Build& Mi(const uint8_t* key, size_t kl) {
        Len(b.size() - 20 + 24);
        const auto h = Crypto::HmacSha1(key, kl, b.data(), b.size());
        return A(0x0008, Bytes(h.begin(), h.end()));
    }
    Build& Fp() {
        Len(b.size() - 20 + 8);
        return U32(0x8028, Crypto::Crc32(b.data(), b.size()) ^ 0x5354554Eu);
    }
};

inline bool XorAddr(const Msg& m, uint16_t t, NetAddress* out) {
    auto it = m.a.find(t);
    if (it == m.a.end() || it->second.size() < 8)
        return false;
    const Bytes& v = it->second;
    NetAddress r;
    r.v6 = v[1] == 2;
    r.port = uint16_t(R16(&v[2]) ^ 0x2112);
    uint8_t mask[16] = {0x21, 0x12, 0xA4, 0x42};
    std::memcpy(mask + 4, m.tx.data(), 12);
    for (size_t i = 0; i < (r.v6 ? 16u : 4u); ++i)
        r.ip[i] = uint8_t(v[4 + i] ^ mask[i]);
    *out = r;
    return true;
}
} // namespace T

inline uint16_t Type(uint16_t method, int cls) {
    return uint16_t((method & 0xF) | ((method & 0x70) << 1) | ((method & 0xF80) << 2) | ((cls & 1) << 4) |
                    ((cls & 2) << 7));
}

inline const NetAddress kServer = NetAddress::V4(203, 0, 113, 1, 3478);
inline const NetAddress kRelay = NetAddress::V4(203, 0, 113, 1, 49152);
inline const NetAddress kClientPublic = NetAddress::V4(198, 51, 100, 7, 50000);

inline bool SameIp(NetAddress a, NetAddress b) {
    a.port = b.port = 0;
    return a == b;
}

struct FakeTurn {
    NetAddress relay = kRelay, mapped = kClientPublic; // what Allocate answers
    std::string realm = "cloudflare.example", user = "u-123", pass = "secret-pass";
    std::string nonce = "nonce-1";
    int nonce_gen = 1;
    bool stale_once = true;    // answer the first authenticated request with 438
    bool silent = false;       // never answer
    int drop_first = 0;        // drop this many client packets
    bool refuse_channel_port7 = false; // ChannelBind to a peer on port 7 -> 403
    int64_t rotate_nonce_at = -1;
    int alloc_error = 0;          // answer authenticated Allocate with this (protected) error
    int refuse_perm_ip_last = -1; // CreatePermission/ChannelBind for x.x.x.<this> -> 403

    // state
    bool allocated = false;
    int64_t alloc_expiry = 0;
    std::vector<std::pair<NetAddress, int64_t>> perms;      // ip -> expiry
    std::map<uint16_t, std::pair<NetAddress, int64_t>> chans; // number -> peer, expiry
    // records
    int unauth_requests = 0, challenges = 0, stale_sent = 0, allocs = 0, refreshes = 0, perm_reqs = 0,
        chan_reqs = 0, send_inds = 0, chan_data = 0, close_seen = 0, lapses = 0, padded_chan_data = 0;
    std::vector<int64_t> refresh_times, perm_times, chan_times;
    std::vector<std::pair<NetAddress, Bytes>> to_peer;
    std::deque<Bytes>* to_client = nullptr;
    Bytes last_response;

    Crypto::Md5Digest Key() const { return Crypto::Md5(user + ":" + realm + ":" + pass); }
    bool PermOk(const NetAddress& peer, int64_t now) const {
        for (auto& p : perms)
            if (SameIp(p.first, peer) && p.second > now)
                return true;
        return false;
    }
    void AddPerm(const NetAddress& peer, int64_t now) {
        for (auto& p : perms)
            if (SameIp(p.first, peer)) {
                if (p.second <= now)
                    ++lapses;
                p.second = now + 300'000'000;
                return;
            }
        perms.push_back({peer, now + 300'000'000});
    }
    void Reply(T::Build& b, bool mi) {
        if (mi) {
            const auto k = Key();
            b.Mi(k.data(), k.size());
        }
        b.Fp();
        last_response = b.b;
        to_client->push_back(b.b);
    }
    void ErrorReply(const T::Msg& m, int code, bool with_challenge) {
        const uint16_t method = uint16_t((m.type & 0xF) | ((m.type >> 1) & 0x70) | ((m.type >> 2) & 0xF80));
        T::Build b(Type(method, 3), m.tx);
        b.Error(code, "err");
        if (with_challenge)
            b.S(0x0014, realm).S(0x0015, nonce);
        Reply(b, false);
    }
    void NewNonce() { nonce = "nonce-" + std::to_string(++nonce_gen); }

    void FromClient(const Bytes& p, int64_t now) {
        if (silent)
            return;
        if (drop_first > 0) {
            --drop_first;
            return;
        }
        if (rotate_nonce_at >= 0 && now >= rotate_nonce_at) {
            rotate_nonce_at = -1;
            NewNonce();
        }
        if (p.size() >= 4 && p[0] >= 0x40 && p[0] <= 0x7F) {
            const uint16_t num = T::R16(&p[0]), len = T::R16(&p[2]);
            if (p.size() != 4u + len)
                ++padded_chan_data;
            auto it = chans.find(num);
            if (it != chans.end() && it->second.second > now && 4u + len <= p.size() && PermOk(it->second.first, now)) {
                ++chan_data;
                to_peer.push_back({it->second.first, Bytes(p.begin() + 4, p.begin() + 4 + len)});
            }
            return;
        }
        T::Msg m;
        if (!T::Parse(p.data(), p.size(), &m))
            return;
        if (m.type == 0x0016) { // Send indication
            NetAddress peer;
            if (allocated && T::XorAddr(m, 0x0012, &peer) && m.a.count(0x0013) && PermOk(peer, now)) {
                ++send_inds;
                to_peer.push_back({peer, m.a[0x0013]});
            }
            return;
        }
        if (!T::FpOk(m))
            return; // the client always sends FINGERPRINT on requests
        if (!m.mi_off) {
            ++unauth_requests;
            ++challenges;
            ErrorReply(m, 401, true);
            return;
        }
        auto str = [&](uint16_t t) {
            auto it = m.a.find(t);
            return it == m.a.end() ? std::string() : std::string(it->second.begin(), it->second.end());
        };
        if (str(0x0006) != user || str(0x0014) != realm) {
            ++challenges;
            ErrorReply(m, 401, true);
            return;
        }
        const auto k = Key();
        if (!T::MiOk(m, k.data(), k.size())) {
            ++challenges;
            ErrorReply(m, 401, true);
            return;
        }
        if (str(0x0015) != nonce || stale_once) {
            if (stale_once) {
                stale_once = false;
                NewNonce();
            }
            ++stale_sent;
            ErrorReply(m, 438, true);
            return;
        }
        auto lifetime = [&](uint32_t def) {
            auto it = m.a.find(0x000D);
            return it == m.a.end() || it->second.size() != 4 ? def : T::R32(it->second.data());
        };
        switch (m.type) {
        case 0x0003: { // Allocate
            if (!m.a.count(0x0019) || m.a[0x0019][0] != 17) {
                ErrorReply(m, 400, false);
                return;
            }
            if (alloc_error) {
                T::Build b(0x0113, m.tx);
                b.Error(alloc_error, "no");
                Reply(b, true);
                return;
            }
            ++allocs;
            allocated = true;
            const uint32_t life = lifetime(600) > 3600 ? 3600 : lifetime(600);
            alloc_expiry = now + int64_t(life) * 1'000'000;
            T::Build b(0x0103, m.tx);
            b.X(0x0016, relay).X(0x0020, mapped).U32(0x000D, life);
            Reply(b, true);
            return;
        }
        case 0x0004: { // Refresh
            if (!allocated) {
                ErrorReply(m, 437, false);
                return;
            }
            const uint32_t life = lifetime(600);
            if (alloc_expiry <= now)
                ++lapses;
            if (life == 0) {
                ++close_seen;
                allocated = false;
            } else {
                ++refreshes;
                refresh_times.push_back(now);
                alloc_expiry = now + int64_t(life) * 1'000'000;
            }
            T::Build b(0x0104, m.tx);
            b.U32(0x000D, life);
            Reply(b, true);
            return;
        }
        case 0x0008: { // CreatePermission
            NetAddress peer;
            if (!allocated || !T::XorAddr(m, 0x0012, &peer)) {
                ErrorReply(m, 400, false);
                return;
            }
            if (!peer.v6 && peer.ip[3] == refuse_perm_ip_last) {
                T::Build b(0x0118, m.tx);
                b.Error(403, "Forbidden");
                Reply(b, true);
                return;
            }
            ++perm_reqs;
            perm_times.push_back(now);
            AddPerm(peer, now);
            T::Build b(0x0108, m.tx);
            Reply(b, true);
            return;
        }
        case 0x0009: { // ChannelBind
            NetAddress peer;
            if (!allocated || !T::XorAddr(m, 0x0012, &peer) || !m.a.count(0x000C)) {
                ErrorReply(m, 400, false);
                return;
            }
            if ((refuse_channel_port7 && peer.port == 7) || (!peer.v6 && peer.ip[3] == refuse_perm_ip_last)) {
                T::Build b(0x0119, m.tx);
                b.Error(403, "Forbidden");
                Reply(b, true);
                return;
            }
            const uint16_t num = T::R16(m.a[0x000C].data());
            auto it = chans.find(num);
            if (it != chans.end()) {
                if (!(it->second.first == peer)) {
                    ErrorReply(m, 400, false);
                    return;
                }
                if (it->second.second <= now)
                    ++lapses;
            }
            ++chan_reqs;
            chan_times.push_back(now);
            chans[num] = {peer, now + 600'000'000};
            AddPerm(peer, now);
            T::Build b(0x0109, m.tx);
            Reply(b, true);
            return;
        }
        default: ErrorReply(m, 400, false);
        }
    }

    // A peer on the Internet sends to our relayed address.
    void FromPeer(const NetAddress& peer, const Bytes& data, int64_t now) {
        if (!allocated || !PermOk(peer, now))
            return;
        for (auto& c : chans)
            if (c.second.first == peer && c.second.second > now) {
                Bytes b{uint8_t(c.first >> 8), uint8_t(c.first), uint8_t(data.size() >> 8), uint8_t(data.size())};
                b.insert(b.end(), data.begin(), data.end()); // unpadded (the client must accept it)
                to_client->push_back(b);
                return;
            }
        StunTxid tx{};
        for (size_t i = 0; i < 12; ++i)
            tx[i] = uint8_t(0x50 + i);
        T::Build b(0x0017, tx);
        b.X(0x0012, peer).A(0x0013, data);
        to_client->push_back(b.b);
    }
};
