// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// stun.cpp -- STUN Binding (RFC 8489) and a TURN UDP client (RFC 8656). Own code written from the RFCs.
//
// Notes on choices the RFCs leave open:
//  - Requests carry FINGERPRINT; authenticated requests carry USERNAME, REALM, NONCE and MESSAGE-INTEGRITY (HMAC-SHA1,
//    long-term key MD5(username ":" realm ":" password)). Username and password are used as given (no SASLprep):
//    the Worker hands out ASCII credentials. If the 401 offers RFC 8489 PASSWORD-ALGORITHMS (nonce starting with the
//    "obMatJos2" cookie), the list is echoed back and MD5 is chosen.
//  - A success response to an authenticated request must carry a valid MESSAGE-INTEGRITY, else it is dropped (so a
//    spoofed answer cannot plant a relay address). Error responses are accepted without one (401/438 cannot carry one;
//    others only end a transaction), but one with a wrong MESSAGE-INTEGRITY is dropped. A wrong FINGERPRINT is dropped.
//  - Retransmission: RTO 500 ms doubling, 7 sends, then 16 x RTO (8 s) of waiting: 39.5 s until the server is declared
//    gone. Any request timing out fails the client (the relay is unreachable).
//  - SendTo before the permission is installed sends the Send indication anyway (the server drops it); nothing is
//    queued -- netplay traffic is repeated by the layers above. ChannelData is sent padded to 4 bytes; both padded and
//    unpadded ChannelData is accepted.
//  - A peer whose CreatePermission is refused (e.g. 403) makes SendTo return false for it; a refused ChannelBind only
//    keeps that peer on Send indications. Permit() again retries refused ones.
//  - Refresh timers: allocation at lifetime-60 s (lifetime/2 for lifetimes under 2 min), permissions every 4 min,
//    channel bindings every 8 min.
//  - SendFn must not call back into the client synchronously (queue datagrams instead); real sockets never do.
#include "jstars/net/traversal/stun.h"

#include <cstring>
#include <limits>
#include <random>
#include <string_view>

#include "jstars/net/traversal/crypto.h"

namespace JStars::Net::Traversal {

namespace {

// ---- wire constants -------------------------------------------------------------------------------------------------
constexpr uint16_t kBinding = 0x001, kAllocate = 0x003, kRefresh = 0x004, kSend = 0x006, kData = 0x007,
                   kCreatePermission = 0x008, kChannelBind = 0x009;
constexpr int kRequest = 0, kIndication = 1, kSuccess = 2, kError = 3;

constexpr uint16_t kAttrMappedAddress = 0x0001, kAttrUsername = 0x0006, kAttrIntegrity = 0x0008,
                   kAttrErrorCode = 0x0009, kAttrChannelNumber = 0x000C, kAttrLifetime = 0x000D,
                   kAttrXorPeerAddress = 0x0012, kAttrData = 0x0013, kAttrRealm = 0x0014, kAttrNonce = 0x0015,
                   kAttrXorRelayedAddress = 0x0016, kAttrRequestedTransport = 0x0019,
                   kAttrPasswordAlgorithm = 0x001D, kAttrXorMappedAddress = 0x0020,
                   kAttrPasswordAlgorithms = 0x8002, kAttrFingerprint = 0x8028;
constexpr uint32_t kFingerprintXor = 0x5354554E;
constexpr std::string_view kNonceCookie = "obMatJos2";

constexpr int64_t kRtoUs = 500'000;
constexpr int kMaxSends = 7;
constexpr int64_t kLastWaitUs = 16 * kRtoUs;
constexpr int64_t kPermissionRefreshUs = 240'000'000; // permissions last 5 min
constexpr int64_t kChannelRefreshUs = 480'000'000;    // channel bindings last 10 min
constexpr int kMaxAuthRetries = 3;
constexpr uint16_t kFirstChannel = 0x4000, kLastChannel = 0x4FFF;
constexpr int64_t kNever = std::numeric_limits<int64_t>::max();

constexpr uint16_t MsgType(uint16_t method, int cls) {
    return uint16_t((method & 0x000F) | ((method & 0x0070) << 1) | ((method & 0x0F80) << 2) | ((cls & 1) << 4) |
                    ((cls & 2) << 7));
}
uint16_t MethodOf(uint16_t t) {
    return uint16_t((t & 0x000F) | ((t >> 1) & 0x0070) | ((t >> 2) & 0x0F80));
}
int ClassOf(uint16_t t) {
    return ((t >> 4) & 1) | ((t >> 7) & 2);
}

uint16_t Rd16(const uint8_t* p) {
    return uint16_t((p[0] << 8) | p[1]);
}
uint32_t Rd32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}
void Put16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(uint8_t(v >> 8));
    b.push_back(uint8_t(v));
}
void Put32(std::vector<uint8_t>& b, uint32_t v) {
    Put16(b, uint16_t(v >> 16));
    Put16(b, uint16_t(v));
}
size_t Pad4(size_t n) {
    return (n + 3) & ~size_t(3);
}

// ---- message builder ------------------------------------------------------------------------------------------------
class Builder {
public:
    Builder(uint16_t type, const StunTxid& txid) : txid_(txid) {
        Put16(b_, type);
        Put16(b_, 0);
        Put32(b_, kStunCookie);
        b_.insert(b_.end(), txid.begin(), txid.end());
    }
    void Attr(uint16_t type, const uint8_t* v, size_t n) {
        Put16(b_, type);
        Put16(b_, uint16_t(n));
        if (n)
            b_.insert(b_.end(), v, v + n);
        while (b_.size() % 4)
            b_.push_back(0);
    }
    void AttrStr(uint16_t type, std::string_view s) {
        Attr(type, reinterpret_cast<const uint8_t*>(s.data()), s.size());
    }
    void AttrU32(uint16_t type, uint32_t v) {
        const uint8_t x[4] = {uint8_t(v >> 24), uint8_t(v >> 16), uint8_t(v >> 8), uint8_t(v)};
        Attr(type, x, 4);
    }
    void AttrXorAddress(uint16_t type, const NetAddress& a0) {
        const NetAddress a = a0.Normalized();
        uint8_t v[20] = {};
        v[1] = a.v6 ? 0x02 : 0x01;
        const uint16_t xport = uint16_t(a.port ^ (kStunCookie >> 16));
        v[2] = uint8_t(xport >> 8);
        v[3] = uint8_t(xport);
        uint8_t mask[16];
        mask[0] = uint8_t(kStunCookie >> 24);
        mask[1] = uint8_t(kStunCookie >> 16);
        mask[2] = uint8_t(kStunCookie >> 8);
        mask[3] = uint8_t(kStunCookie);
        std::memcpy(mask + 4, txid_.data(), 12);
        const size_t len = a.v6 ? 16 : 4;
        for (size_t i = 0; i < len; ++i)
            v[4 + i] = uint8_t(a.ip[i] ^ mask[i]);
        Attr(type, v, 4 + len);
    }
    void Integrity(const uint8_t* key, size_t key_len) {
        SetLength(b_.size() - 20 + 24);
        const Crypto::Sha1Digest h = Crypto::HmacSha1(key, key_len, b_.data(), b_.size());
        Attr(kAttrIntegrity, h.data(), h.size());
    }
    void Fingerprint() {
        SetLength(b_.size() - 20 + 8);
        AttrU32(kAttrFingerprint, Crypto::Crc32(b_.data(), b_.size()) ^ kFingerprintXor);
    }
    std::vector<uint8_t> Finish() {
        SetLength(b_.size() - 20);
        return std::move(b_);
    }

private:
    void SetLength(size_t len) {
        b_[2] = uint8_t(len >> 8);
        b_[3] = uint8_t(len);
    }
    std::vector<uint8_t> b_;
    StunTxid txid_;
};

// ---- message parser -------------------------------------------------------------------------------------------------
struct AttrRef {
    uint16_t type;
    const uint8_t* v;
    uint16_t len;
};

struct Msg {
    uint16_t type = 0;
    StunTxid txid{};
    const uint8_t* p = nullptr;
    size_t size = 0;                // header + attributes
    size_t integrity_off = SIZE_MAX; // offset of the MESSAGE-INTEGRITY attribute header
    std::vector<AttrRef> attrs;      // attributes before MESSAGE-INTEGRITY (the ones it protects)

    const AttrRef* Find(uint16_t t) const {
        for (const AttrRef& a : attrs)
            if (a.type == t)
                return &a;
        return nullptr;
    }
    std::string Str(uint16_t t) const {
        const AttrRef* a = Find(t);
        return a ? std::string(reinterpret_cast<const char*>(a->v), a->len) : std::string();
    }
};

// Parses and checks framing; a FINGERPRINT, if present, must be last and correct.
bool ParseMsg(const uint8_t* p, size_t n, Msg* m) {
    if (!IsStun(p, n))
        return false;
    const size_t len = Rd16(p + 2);
    if (len % 4 || 20 + len > n)
        return false;
    m->type = Rd16(p);
    std::memcpy(m->txid.data(), p + 8, 12);
    m->p = p;
    m->size = 20 + len;
    size_t off = 20;
    while (off < m->size) {
        if (off + 4 > m->size)
            return false;
        const uint16_t t = Rd16(p + off), l = Rd16(p + off + 2);
        if (off + 4 + l > m->size)
            return false;
        if (t == kAttrFingerprint) {
            if (l != 4 || off + 8 != m->size)
                return false;
            if ((Crypto::Crc32(p, off) ^ kFingerprintXor) != Rd32(p + off + 4))
                return false;
            break;
        }
        if (t == kAttrIntegrity && m->integrity_off == SIZE_MAX) {
            if (l != 20)
                return false;
            m->integrity_off = off;
        } else if (m->integrity_off == SIZE_MAX) {
            m->attrs.push_back(AttrRef{t, p + off + 4, l});
        }
        off += 4 + Pad4(l);
    }
    return true;
}

bool IntegrityOk(const Msg& m, const uint8_t* key, size_t key_len) {
    if (m.integrity_off == SIZE_MAX)
        return false;
    std::vector<uint8_t> c(m.p, m.p + m.integrity_off);
    const size_t len = m.integrity_off - 20 + 24;
    c[2] = uint8_t(len >> 8);
    c[3] = uint8_t(len);
    const Crypto::Sha1Digest h = Crypto::HmacSha1(key, key_len, c.data(), c.size());
    uint8_t diff = 0;
    for (size_t i = 0; i < 20; ++i)
        diff |= uint8_t(h[i] ^ m.p[m.integrity_off + 4 + i]);
    return diff == 0;
}

bool DecodeXorAddress(const AttrRef* a, const StunTxid& txid, NetAddress* out) {
    if (!a || a->len < 8)
        return false;
    const uint8_t fam = a->v[1];
    const size_t alen = fam == 0x01 ? 4 : fam == 0x02 ? 16 : 0;
    if (!alen || a->len < 4 + alen)
        return false;
    uint8_t mask[16];
    mask[0] = uint8_t(kStunCookie >> 24);
    mask[1] = uint8_t(kStunCookie >> 16);
    mask[2] = uint8_t(kStunCookie >> 8);
    mask[3] = uint8_t(kStunCookie);
    std::memcpy(mask + 4, txid.data(), 12);
    NetAddress r;
    r.v6 = fam == 0x02;
    r.port = uint16_t(Rd16(a->v + 2) ^ (kStunCookie >> 16));
    for (size_t i = 0; i < alen; ++i)
        r.ip[i] = uint8_t(a->v[4 + i] ^ mask[i]);
    *out = r.Normalized();
    return true;
}

bool DecodePlainAddress(const AttrRef* a, NetAddress* out) {
    if (!a || a->len < 8)
        return false;
    const uint8_t fam = a->v[1];
    const size_t alen = fam == 0x01 ? 4 : fam == 0x02 ? 16 : 0;
    if (!alen || a->len < 4 + alen)
        return false;
    NetAddress r;
    r.v6 = fam == 0x02;
    r.port = Rd16(a->v + 2);
    std::memcpy(r.ip.data(), a->v + 4, alen);
    *out = r.Normalized();
    return true;
}

int ErrorCode(const Msg& m) {
    const AttrRef* a = m.Find(kAttrErrorCode);
    if (!a || a->len < 4)
        return 0;
    return (a->v[2] & 0x07) * 100 + a->v[3];
}

bool SameIp(const NetAddress& a0, const NetAddress& b0) {
    NetAddress a = a0.Normalized(), b = b0.Normalized();
    a.port = b.port = 0;
    return a == b;
}

Crypto::Md5Digest LongTermKeyOf(std::string_view user, std::string_view realm, std::string_view pass) {
    std::string s;
    s.reserve(user.size() + realm.size() + pass.size() + 2);
    s.append(user).append(":").append(realm).append(":").append(pass);
    return Crypto::Md5(s);
}

} // namespace

// Test hooks (declared by the host test, not part of the public header).
namespace StunDetail {
bool VerifyIntegrity(const uint8_t* p, size_t n, const uint8_t* key, size_t key_len) {
    Msg m;
    return ParseMsg(p, n, &m) && IntegrityOk(m, key, key_len);
}
// True when the message parses and carries a correct FINGERPRINT.
bool VerifyFingerprint(const uint8_t* p, size_t n) {
    Msg m;
    if (!ParseMsg(p, n, &m) || m.size < 28)
        return false;
    return Rd16(p + m.size - 8) == kAttrFingerprint;
}
Crypto::Md5Digest LongTermKey(std::string_view user, std::string_view realm, std::string_view pass) {
    return LongTermKeyOf(user, realm, pass);
}
} // namespace StunDetail

// ---- free functions -------------------------------------------------------------------------------------------------
bool IsStun(const uint8_t* p, size_t n) {
    return p && n >= 20 && (p[0] & 0xC0) == 0 && Rd32(p + 4) == kStunCookie;
}

bool IsChannelData(const uint8_t* p, size_t n) {
    return p && n >= 4 && p[0] >= 0x40 && p[0] <= 0x7F;
}

std::vector<uint8_t> BuildBindingRequest(const StunTxid& txid) {
    Builder b(MsgType(kBinding, kRequest), txid);
    b.Fingerprint();
    return b.Finish();
}

bool ParseBindingResponse(const uint8_t* p, size_t n, const StunTxid& txid, NetAddress* mapped) {
    Msg m;
    if (!ParseMsg(p, n, &m) || m.type != MsgType(kBinding, kSuccess) || m.txid != txid)
        return false;
    NetAddress a;
    if (!DecodeXorAddress(m.Find(kAttrXorMappedAddress), m.txid, &a) &&
        !DecodePlainAddress(m.Find(kAttrMappedAddress), &a))
        return false;
    if (mapped)
        *mapped = a;
    return true;
}

// ---- TURN client ----------------------------------------------------------------------------------------------------
struct TurnClient::Impl {
    enum class State { Idle, Allocating, Allocated, Failed, Closed };
    enum class Kind { Allocate, Refresh, Permission, Channel };

    struct Txn {
        Kind kind = Kind::Allocate;
        StunTxid id{};
        std::vector<uint8_t> bytes;
        int sends = 0;
        int64_t next_us = 0;
        int auth_retries = 0;
        uint32_t lifetime = 0;
        NetAddress peer;
        uint16_t channel = 0;
        bool closing = false;
    };
    struct Perm {
        NetAddress ip; // port 0
        bool installed = false, pending = false, refused = false;
        int64_t refresh_at = kNever;
    };
    struct Chan {
        NetAddress peer;
        uint16_t number = 0;
        bool bound = false, pending = false, refused = false;
        int64_t refresh_at = kNever;
    };

    Config cfg;
    uint64_t dropped_foreign = 0; // OnDatagramFrom: datagrams from anyone but the server
    SendFn send;
    State state = State::Idle;
    std::string error;
    std::string realm, nonce, password_algorithms;
    bool have_auth = false;
    std::string prev_user, prev_pass; // SetCredentials: the ones before, while the new ones are on trial
    bool trial = false, renew_refused = false;
    Crypto::Md5Digest key{};
    NetAddress relayed, mapped;
    int64_t alloc_refresh_at = kNever;
    bool refresh_in_flight = false;
    std::vector<Txn> txns;
    std::vector<Perm> perms;
    std::vector<Chan> chans;
    std::vector<NetAddress> waiting_peers; // Permit() before the allocation exists
    uint16_t next_channel = kFirstChannel;
    std::mt19937_64 rng;

    Impl(Config c, SendFn s) : cfg(std::move(c)), send(std::move(s)) {
        std::random_device rd;
        rng.seed((uint64_t(rd()) << 32) ^ rd());
    }

    StunTxid NewTxid() {
        StunTxid t;
        for (size_t i = 0; i < t.size(); i += 4) {
            const uint64_t r = rng();
            for (size_t j = 0; j < 4; ++j)
                t[i + j] = uint8_t(r >> (8 * j));
        }
        return t;
    }

    void Fail(const char* why) {
        if (state == State::Failed || state == State::Closed)
            return;
        state = State::Failed;
        error = why;
        txns.clear();
    }

    std::vector<uint8_t> BuildRequest(const Txn& t) const {
        uint16_t method = kAllocate;
        switch (t.kind) {
        case Kind::Allocate: method = kAllocate; break;
        case Kind::Refresh: method = kRefresh; break;
        case Kind::Permission: method = kCreatePermission; break;
        case Kind::Channel: method = kChannelBind; break;
        }
        Builder b(MsgType(method, kRequest), t.id);
        switch (t.kind) {
        case Kind::Allocate:
            b.AttrU32(kAttrRequestedTransport, 17u << 24);
            b.AttrU32(kAttrLifetime, t.lifetime);
            break;
        case Kind::Refresh: b.AttrU32(kAttrLifetime, t.lifetime); break;
        case Kind::Permission: b.AttrXorAddress(kAttrXorPeerAddress, t.peer); break;
        case Kind::Channel:
            b.AttrU32(kAttrChannelNumber, uint32_t(t.channel) << 16);
            b.AttrXorAddress(kAttrXorPeerAddress, t.peer);
            break;
        }
        if (have_auth) {
            b.AttrStr(kAttrUsername, cfg.username);
            b.AttrStr(kAttrRealm, realm);
            b.AttrStr(kAttrNonce, nonce);
            if (!password_algorithms.empty()) {
                b.AttrStr(kAttrPasswordAlgorithms, password_algorithms);
                const uint8_t md5[4] = {0x00, 0x01, 0x00, 0x00};
                b.Attr(kAttrPasswordAlgorithm, md5, 4);
            }
            b.Integrity(key.data(), key.size());
        }
        b.Fingerprint();
        return b.Finish();
    }

    void Transmit(Txn& t, int64_t now_us) {
        ++t.sends;
        t.next_us = now_us + (t.sends < kMaxSends ? (kRtoUs << (t.sends - 1)) : kLastWaitUs);
        send(cfg.server, t.bytes.data(), t.bytes.size());
    }

    // (Re)starts a transaction with a fresh txid and the current credentials.
    void Launch(Txn& t, int64_t now_us) {
        t.id = NewTxid();
        t.bytes = BuildRequest(t);
        t.sends = 0;
        Transmit(t, now_us);
    }

    void Begin(Txn t, int64_t now_us) {
        txns.push_back(std::move(t));
        Launch(txns.back(), now_us);
    }

    Perm* FindPerm(const NetAddress& peer) {
        for (Perm& p : perms)
            if (SameIp(p.ip, peer))
                return &p;
        return nullptr;
    }
    Chan* FindChan(const NetAddress& peer) {
        for (Chan& c : chans)
            if (c.peer == peer)
                return &c;
        return nullptr;
    }
    Chan* FindChanNumber(uint16_t number) {
        for (Chan& c : chans)
            if (c.number == number)
                return &c;
        return nullptr;
    }

    void RequestPermission(Perm& p, int64_t now_us) {
        p.pending = true;
        Txn t;
        t.kind = Kind::Permission;
        t.peer = p.ip;
        Begin(std::move(t), now_us);
    }
    void RequestChannel(Chan& c, int64_t now_us) {
        c.pending = true;
        Txn t;
        t.kind = Kind::Channel;
        t.peer = c.peer;
        t.channel = c.number;
        Begin(std::move(t), now_us);
    }
    void RequestRefresh(uint32_t lifetime, bool closing, int64_t now_us) {
        Txn t;
        t.kind = Kind::Refresh;
        t.lifetime = lifetime;
        t.closing = closing;
        refresh_in_flight = !closing;
        Begin(std::move(t), now_us);
    }

    void DoPermit(const NetAddress& peer0, int64_t now_us) {
        const NetAddress peer = peer0.Normalized();
        Perm* p = FindPerm(peer);
        if (!p) {
            Perm np;
            np.ip = peer;
            np.ip.port = 0;
            perms.push_back(np);
            p = &perms.back();
        }
        if (!p->pending && (!p->installed || p->refused)) {
            p->refused = false;
            RequestPermission(*p, now_us);
        }
        Chan* c = FindChan(peer);
        if (!c) {
            if (next_channel > kLastChannel)
                return; // out of channels: this peer stays on Send indications
            Chan nc;
            nc.peer = peer;
            nc.number = next_channel++;
            chans.push_back(nc);
            c = &chans.back();
        }
        if (!c->pending && (!c->bound || c->refused)) {
            c->refused = false;
            RequestChannel(*c, now_us);
        }
    }

    static int64_t AllocRefreshDelayUs(uint32_t lifetime_s) {
        const int64_t s = lifetime_s >= 120 ? int64_t(lifetime_s) - 60 : int64_t(lifetime_s) / 2;
        return (s < 1 ? 1 : s) * 1'000'000;
    }

    static const char* AllocateError(int code) {
        switch (code) {
        case 437: return "relay still has an old session for this connection";
        case 486:
        case 508: return "relay is full";
        case 300: return "relay sent us to another server";
        case 420: return "relay did not understand the request";
        default: return "relay refused the request";
        }
    }

    // Answers to a request of ours. Returns nothing; drops what does not verify.
    void OnResponse(const Msg& m, int64_t now_us) {
        size_t idx = txns.size();
        for (size_t i = 0; i < txns.size(); ++i)
            if (txns[i].id == m.txid)
                idx = i;
        if (idx == txns.size())
            return;
        static constexpr uint16_t kMethods[] = {kAllocate, kRefresh, kCreatePermission, kChannelBind};
        if (MethodOf(m.type) != kMethods[int(txns[idx].kind)])
            return;
        const int cls = ClassOf(m.type);
        const bool has_mi = m.integrity_off != SIZE_MAX;
        if (has_mi && (!have_auth || !IntegrityOk(m, key.data(), key.size())))
            return; // forged or not for us
        if (cls == kSuccess) {
            if (have_auth && !has_mi)
                return;
            if (has_mi)
                trial = false; // the renewed credentials were accepted
            Txn t = std::move(txns[idx]);
            txns.erase(txns.begin() + std::ptrdiff_t(idx));
            OnSuccess(t, m, now_us);
        } else if (cls == kError) {
            OnError(idx, m, now_us);
        }
    }

    void OnSuccess(const Txn& t, const Msg& m, int64_t now_us) {
        switch (t.kind) {
        case Kind::Allocate: {
            if (state != State::Allocating)
                return;
            NetAddress r;
            if (!DecodeXorAddress(m.Find(kAttrXorRelayedAddress), m.txid, &r)) {
                Fail("relay sent a broken answer");
                return;
            }
            relayed = r;
            NetAddress mp;
            if (DecodeXorAddress(m.Find(kAttrXorMappedAddress), m.txid, &mp))
                mapped = mp;
            uint32_t life = t.lifetime;
            if (const AttrRef* a = m.Find(kAttrLifetime); a && a->len == 4)
                life = Rd32(a->v);
            state = State::Allocated;
            alloc_refresh_at = now_us + AllocRefreshDelayUs(life);
            std::vector<NetAddress> w;
            w.swap(waiting_peers);
            for (const NetAddress& peer : w)
                DoPermit(peer, now_us);
            break;
        }
        case Kind::Refresh: {
            if (t.closing)
                return;
            refresh_in_flight = false;
            uint32_t life = t.lifetime;
            if (const AttrRef* a = m.Find(kAttrLifetime); a && a->len == 4)
                life = Rd32(a->v);
            if (life == 0) {
                Fail("relay session ended");
                return;
            }
            alloc_refresh_at = now_us + AllocRefreshDelayUs(life);
            break;
        }
        case Kind::Permission:
            if (Perm* p = FindPerm(t.peer)) {
                p->installed = true;
                p->pending = false;
                p->refused = false;
                p->refresh_at = now_us + kPermissionRefreshUs;
            }
            break;
        case Kind::Channel:
            if (Chan* c = FindChan(t.peer)) {
                c->bound = true;
                c->pending = false;
                c->refused = false;
                c->refresh_at = now_us + kChannelRefreshUs;
            }
            break;
        }
    }

    void OnError(size_t idx, const Msg& m, int64_t now_us) {
        Txn& t = txns[idx];
        const int code = ErrorCode(m);
        if (trial && !t.closing) {
            const std::string nn = m.Str(kAttrNonce), nr = m.Str(kAttrRealm);
            const bool fresh_nonce = !nn.empty() && (nn != nonce || (!nr.empty() && nr != realm));
            if (code == 441 || (code == 401 && !fresh_nonce)) {
                // The server keeps the allocation's own username: back to the previous credentials.
                cfg.username = prev_user;
                cfg.password = prev_pass;
                key = LongTermKeyOf(cfg.username, realm, cfg.password);
                trial = false;
                renew_refused = true;
                for (Txn& x : txns)
                    if (!x.closing)
                        Launch(x, now_us);
                return;
            }
        }
        if (code == 401 || code == 438) {
            const std::string new_realm = m.Str(kAttrRealm), new_nonce = m.Str(kAttrNonce);
            const bool changed = !new_nonce.empty() && (new_nonce != nonce || (!new_realm.empty() && new_realm != realm));
            const bool can_retry = (code == 438 || !have_auth) ? !new_nonce.empty() : changed;
            if (!can_retry || t.auth_retries >= kMaxAuthRetries || (code == 401 && new_realm.empty() && !have_auth)) {
                if (t.closing) {
                    txns.erase(txns.begin() + std::ptrdiff_t(idx));
                    return;
                }
                Fail(code == 401 ? "relay refused the credentials" : "relay refused the request");
                return;
            }
            if (!new_realm.empty())
                realm = new_realm;
            nonce = new_nonce;
            password_algorithms.clear();
            if (nonce.compare(0, kNonceCookie.size(), kNonceCookie) == 0) {
                if (const AttrRef* a = m.Find(kAttrPasswordAlgorithms)) {
                    bool md5 = false;
                    for (size_t off = 0; off + 4 <= a->len;) {
                        const uint16_t alg = Rd16(a->v + off), plen = Rd16(a->v + off + 2);
                        md5 |= alg == 0x0001;
                        off += 4 + Pad4(plen);
                    }
                    if (!md5) {
                        Fail("relay asks for a password type we do not support");
                        return;
                    }
                    password_algorithms.assign(reinterpret_cast<const char*>(a->v), a->len);
                }
            }
            key = LongTermKeyOf(cfg.username, realm, cfg.password);
            have_auth = true;
            ++t.auth_retries;
            Launch(t, now_us);
            return;
        }
        Txn done = std::move(t);
        txns.erase(txns.begin() + std::ptrdiff_t(idx));
        if (done.closing)
            return;
        switch (done.kind) {
        case Kind::Allocate: Fail(AllocateError(code)); break;
        case Kind::Refresh:
            Fail(code == 437 ? "relay session expired" : "relay refused to keep the session");
            break;
        case Kind::Permission:
            if (code == 437) {
                Fail("relay session expired");
            } else if (Perm* p = FindPerm(done.peer)) {
                p->pending = false;
                p->installed = false;
                p->refused = true;
                p->refresh_at = kNever;
            }
            break;
        case Kind::Channel:
            if (code == 437) {
                Fail("relay session expired");
            } else if (Chan* c = FindChan(done.peer)) {
                c->pending = false;
                c->bound = false;
                c->refused = true;
                c->refresh_at = kNever;
            }
            break;
        }
    }
};

TurnClient::TurnClient(Config cfg, SendFn send) : impl_(new Impl(std::move(cfg), std::move(send))) {}

TurnClient::~TurnClient() {
    delete impl_;
}

void TurnClient::Start(int64_t now_us) {
    Impl& d = *impl_;
    if (d.state != Impl::State::Idle)
        return;
    d.state = Impl::State::Allocating;
    Impl::Txn t;
    t.kind = Impl::Kind::Allocate;
    t.lifetime = d.cfg.lifetime_s;
    d.Begin(std::move(t), now_us);
}

bool TurnClient::OnDatagram(const uint8_t* p, size_t n, int64_t now_us, NetAddress* from_peer,
                            std::vector<uint8_t>* payload, bool* has_data) {
    Impl& d = *impl_;
    if (has_data)
        *has_data = false;
    if (IsChannelData(p, n)) {
        const uint16_t number = Rd16(p), len = Rd16(p + 2);
        if (size_t(4) + len > n || d.state != Impl::State::Allocated)
            return true;
        Impl::Chan* c = d.FindChanNumber(number);
        if (!c || !(c->bound || c->pending))
            return true;
        if (from_peer)
            *from_peer = c->peer;
        if (payload)
            payload->assign(p + 4, p + 4 + len);
        if (has_data)
            *has_data = true;
        return true;
    }
    Msg m;
    if (!IsStun(p, n))
        return false;
    if (!ParseMsg(p, n, &m) || d.state == Impl::State::Failed)
        return true;
    const int cls = ClassOf(m.type);
    if (cls == kIndication) {
        if (MethodOf(m.type) != kData || d.state != Impl::State::Allocated)
            return true;
        NetAddress peer;
        const AttrRef* data = m.Find(kAttrData);
        if (!data || !DecodeXorAddress(m.Find(kAttrXorPeerAddress), m.txid, &peer))
            return true;
        if (from_peer)
            *from_peer = peer;
        if (payload)
            payload->assign(data->v, data->v + data->len);
        if (has_data)
            *has_data = true;
        return true;
    }
    if (cls == kSuccess || cls == kError)
        d.OnResponse(m, now_us);
    return true;
}

void TurnClient::Tick(int64_t now_us) {
    Impl& d = *impl_;
    if (d.state == Impl::State::Failed || d.state == Impl::State::Idle)
        return;
    for (size_t i = 0; i < d.txns.size(); ++i) {
        Impl::Txn& t = d.txns[i];
        if (now_us < t.next_us)
            continue;
        if (t.sends >= kMaxSends) {
            if (t.closing) {
                d.txns.erase(d.txns.begin() + std::ptrdiff_t(i));
                --i;
                continue;
            }
            d.Fail(t.kind == Impl::Kind::Allocate ? "relay server did not answer" : "relay server stopped answering");
            return;
        }
        d.Transmit(t, now_us);
    }
    if (d.state != Impl::State::Allocated)
        return;
    if (!d.refresh_in_flight && now_us >= d.alloc_refresh_at)
        d.RequestRefresh(d.cfg.lifetime_s, false, now_us);
    for (Impl::Perm& p : d.perms)
        if (p.installed && !p.pending && now_us >= p.refresh_at)
            d.RequestPermission(p, now_us);
    for (Impl::Chan& c : d.chans)
        if (c.bound && !c.pending && now_us >= c.refresh_at)
            d.RequestChannel(c, now_us);
}

void TurnClient::SetCredentials(const std::string& username, const std::string& password, int64_t now_us) {
    Impl& d = *impl_;
    if (d.state == Impl::State::Failed || d.state == Impl::State::Closed)
        return;
    if (username == d.cfg.username && password == d.cfg.password)
        return;
    if (!d.trial) {
        d.prev_user = d.cfg.username;
        d.prev_pass = d.cfg.password;
    }
    d.cfg.username = username;
    d.cfg.password = password;
    if (!d.have_auth)
        return; // no challenge yet: the next request uses them anyway
    d.key = LongTermKeyOf(d.cfg.username, d.realm, d.cfg.password);
    d.trial = true;
    for (Impl::Txn& t : d.txns)
        if (!t.closing)
            d.Launch(t, now_us); // an answer to the old bytes would not verify with the new key
    if (d.state == Impl::State::Allocated && !d.refresh_in_flight)
        d.RequestRefresh(d.cfg.lifetime_s, false, now_us);
}

bool TurnClient::RenewRefused() const {
    return impl_->renew_refused;
}

bool TurnClient::Allocated() const {
    return impl_->state == Impl::State::Allocated;
}
bool TurnClient::Failed() const {
    return impl_->state == Impl::State::Failed;
}
const std::string& TurnClient::Error() const {
    return impl_->error;
}
NetAddress TurnClient::Relayed() const {
    return impl_->relayed;
}
bool TurnClient::OnDatagramFrom(const NetAddress& from, const uint8_t* p, size_t n, int64_t now_us,
                                NetAddress* from_peer, std::vector<uint8_t>* payload, bool* has_data) {
    if (has_data)
        *has_data = false;
    if (!(from == impl_->cfg.server)) { // NetAddress == compares v4-mapped and plain IPv4 as the same host
        ++impl_->dropped_foreign;
        return false;
    }
    return OnDatagram(p, n, now_us, from_peer, payload, has_data);
}

uint64_t TurnClient::DroppedForeign() const {
    return impl_->dropped_foreign;
}

NetAddress TurnClient::Server() const {
    return impl_->cfg.server;
}

NetAddress TurnClient::Mapped() const {
    return impl_->mapped;
}

void TurnClient::Permit(const NetAddress& peer, int64_t now_us) {
    Impl& d = *impl_;
    if (d.state == Impl::State::Allocated) {
        d.DoPermit(peer, now_us);
    } else if (d.state == Impl::State::Idle || d.state == Impl::State::Allocating) {
        const NetAddress n = peer.Normalized();
        for (const NetAddress& w : d.waiting_peers)
            if (w == n)
                return;
        d.waiting_peers.push_back(n);
    }
}

bool TurnClient::SendTo(const NetAddress& peer0, const uint8_t* p, size_t n, int64_t now_us) {
    (void)now_us;
    Impl& d = *impl_;
    if (d.state != Impl::State::Allocated || n > 0xFFFF || (!p && n))
        return false;
    const NetAddress peer = peer0.Normalized();
    if (const Impl::Perm* pm = d.FindPerm(peer); pm && pm->refused)
        return false;
    if (const Impl::Chan* c = d.FindChan(peer); c && c->bound) {
        std::vector<uint8_t> b;
        b.reserve(4 + Pad4(n));
        Put16(b, c->number);
        Put16(b, uint16_t(n));
        if (n)
            b.insert(b.end(), p, p + n);
        while (b.size() % 4)
            b.push_back(0);
        d.send(d.cfg.server, b.data(), b.size());
        return true;
    }
    Builder b(MsgType(kSend, kIndication), d.NewTxid());
    b.AttrXorAddress(kAttrXorPeerAddress, peer);
    b.Attr(kAttrData, p, n);
    const std::vector<uint8_t> out = b.Finish();
    d.send(d.cfg.server, out.data(), out.size());
    return true;
}

void TurnClient::Close(int64_t now_us) {
    Impl& d = *impl_;
    const bool had_allocation = d.state == Impl::State::Allocated;
    if (d.state == Impl::State::Closed || d.state == Impl::State::Failed)
        return;
    d.txns.clear();
    d.perms.clear();
    d.chans.clear();
    d.waiting_peers.clear();
    d.state = Impl::State::Closed;
    if (had_allocation)
        d.RequestRefresh(0, true, now_us);
}

} // namespace JStars::Net::Traversal
