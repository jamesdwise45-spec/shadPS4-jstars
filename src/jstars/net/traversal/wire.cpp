// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "jstars/net/traversal/wire.h"

#include <cstring>

namespace JStars::Net::Traversal {

namespace {

void Put16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(uint8_t(v >> 8));
    b.push_back(uint8_t(v));
}
void Put32(std::vector<uint8_t>& b, uint32_t v) {
    Put16(b, uint16_t(v >> 16));
    Put16(b, uint16_t(v));
}
void Put64(std::vector<uint8_t>& b, uint64_t v) {
    Put32(b, uint32_t(v >> 32));
    Put32(b, uint32_t(v));
}
void PutAddr(std::vector<uint8_t>& b, const NetAddress& a0) {
    const NetAddress a = a0.Normalized();
    b.push_back(a.v6 ? 6 : 4);
    Put16(b, a.port);
    b.insert(b.end(), a.ip.begin(), a.ip.begin() + (a.v6 ? 16 : 4));
}
void PutCands(std::vector<uint8_t>& b, const std::vector<Candidate>& c) {
    const size_t n = c.size() < kMaxCandidates ? c.size() : kMaxCandidates;
    b.push_back(uint8_t(n));
    for (size_t i = 0; i < n; ++i) {
        b.push_back(uint8_t(c[i].kind));
        PutAddr(b, c[i].addr);
    }
}

struct Reader {
    const uint8_t* p;
    size_t n, off = 0;
    bool ok = true;
    bool Need(size_t k) {
        if (!ok || n - off < k) {
            ok = false;
        }
        return ok;
    }
    uint8_t U8() {
        return Need(1) ? p[off++] : 0;
    }
    uint16_t U16() {
        const uint16_t hi = U8();
        return uint16_t(hi << 8 | U8());
    }
    uint32_t U32() {
        const uint32_t hi = U16();
        return hi << 16 | U16();
    }
    uint64_t U64() {
        const uint64_t hi = U32();
        return hi << 32 | U32();
    }
    bool Addr(NetAddress& a) {
        const uint8_t fam = U8();
        if (fam != 4 && fam != 6) {
            ok = false;
            return false;
        }
        a = NetAddress{};
        a.v6 = fam == 6;
        a.port = U16();
        const size_t len = a.v6 ? 16 : 4;
        if (!Need(len)) {
            return false;
        }
        std::memcpy(a.ip.data(), p + off, len);
        off += len;
        a = a.Normalized();
        return ok;
    }
    bool Cands(std::vector<Candidate>& out) {
        const uint8_t count = U8();
        if (!ok || count > kMaxCandidates) {
            ok = false;
            return false;
        }
        out.clear();
        for (uint8_t i = 0; i < count; ++i) {
            Candidate c;
            const uint8_t k = U8();
            if (!ValidPathKind(k)) {
                ok = false;
                return false;
            }
            c.kind = PathKind(k);
            if (!Addr(c.addr)) {
                return false;
            }
            out.push_back(c);
        }
        return ok;
    }
};

void Pad(std::vector<uint8_t>& b, size_t min) {
    if (b.size() < min) {
        b.resize(min, 0);
    }
}

} // namespace

const char* PathKindName(PathKind k) {
    switch (k) {
    case PathKind::Lan: return "lan";
    case PathKind::Vpn: return "vpn";
    case PathKind::Ipv6: return "ipv6";
    case PathKind::Public: return "public";
    case PathKind::Mapped: return "router";
    case PathKind::Reflexive: return "punch";
    case PathKind::Peer: return "peer";
    case PathKind::Relay: return "relay";
    }
    return "?";
}

bool ValidPathKind(uint8_t k) {
    return k >= uint8_t(PathKind::Lan) && k <= uint8_t(PathKind::Relay);
}

bool IsLadderPacket(const uint8_t* p, size_t n) {
    return n >= kHeaderSize && std::memcmp(p, kMagic, 4) == 0;
}

std::vector<uint8_t> Encode(const Message& m) {
    std::vector<uint8_t> b(kMagic, kMagic + 4);
    b.push_back(uint8_t(m.h.type));
    b.push_back(m.h.joiner ? 1 : 0);
    Put16(b, 0);
    Put64(b, m.h.session);
    Put32(b, m.h.txid);
    switch (m.h.type) {
    case MsgType::Echo:
    case MsgType::RelayBind:
        Pad(b, kEchoMinSize);
        break;
    case MsgType::EchoReply:
        PutAddr(b, m.addr);
        break;
    case MsgType::Register:
        PutCands(b, m.cands);
        Pad(b, kRegisterMinSize);
        break;
    case MsgType::RegisterReply:
        PutAddr(b, m.addr);
        b.push_back(m.peer ? 1 : 0);
        if (m.peer) {
            PutAddr(b, m.peer_addr);
            PutCands(b, m.cands);
        }
        break;
    case MsgType::RelayBindReply:
        PutAddr(b, m.addr);
        b.push_back(m.peer ? 1 : 0);
        break;
    case MsgType::Probe:
        Put64(b, m.t_us);
        PutCands(b, m.cands);
        break;
    case MsgType::ProbeReply:
        Put64(b, m.t_us);
        PutAddr(b, m.addr);
        break;
    case MsgType::Nominate:
    case MsgType::NominateReply:
        Put64(b, m.t_us);
        break;
    }
    return b;
}

bool Decode(const uint8_t* p, size_t n, Message& out) {
    if (!IsLadderPacket(p, n) || n > kMaxWire + 400) {
        return false;
    }
    Reader r{p, n, 4};
    out = Message{};
    const uint8_t type = r.U8();
    const uint8_t flags = r.U8();
    if (r.U16() != 0) {
        return false;
    }
    out.h.joiner = (flags & 1) != 0;
    out.h.session = r.U64();
    out.h.txid = r.U32();
    out.h.type = MsgType(type);
    switch (out.h.type) {
    case MsgType::Echo:
    case MsgType::RelayBind:
        return n >= kEchoMinSize;
    case MsgType::EchoReply:
        return r.Addr(out.addr);
    case MsgType::Register:
        return n >= kRegisterMinSize && r.Cands(out.cands);
    case MsgType::RegisterReply:
        if (!r.Addr(out.addr)) {
            return false;
        }
        out.peer = r.U8() != 0;
        if (out.peer) {
            return r.Addr(out.peer_addr) && r.Cands(out.cands);
        }
        return r.ok;
    case MsgType::RelayBindReply:
        if (!r.Addr(out.addr)) {
            return false;
        }
        out.peer = r.U8() != 0;
        return r.ok;
    case MsgType::Probe:
        out.t_us = r.U64();
        return r.Cands(out.cands);
    case MsgType::ProbeReply:
        out.t_us = r.U64();
        return r.Addr(out.addr);
    case MsgType::Nominate:
    case MsgType::NominateReply:
        out.t_us = r.U64();
        return r.ok;
    }
    return false;
}

} // namespace JStars::Net::Traversal
