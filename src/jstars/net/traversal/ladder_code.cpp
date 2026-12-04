// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "jstars/net/traversal/ladder_code.h"

namespace JStars::Net::Traversal {

namespace {

constexpr size_t kMaxSymbols = 320; // 8 IPv6 candidates with their own ports: 265

// Same CRC-10 as join_code.cpp (format 1): every single wrong symbol and every swap of two neighbours is caught.
uint16_t Crc10(const uint8_t* sym, size_t n) {
    uint16_t crc = 0x155;
    for (size_t i = 0; i < n; ++i) {
        for (int b = 4; b >= 0; --b) {
            const int fb = ((crc >> 9) & 1) ^ ((sym[i] >> b) & 1);
            crc = uint16_t((crc << 1) & 0x3FF);
            if (fb) {
                crc ^= 0x233;
            }
        }
    }
    return crc;
}

int SymbolValue(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'z') {
        c = char(c - 'a' + 'A');
    }
    switch (c) {
    case 'O': return 0;
    case 'I':
    case 'L': return 1;
    case 'U': return -1;
    default: break;
    }
    for (int i = 10; i < 32; ++i) {
        if (kCrockfordAlphabet[i] == c) {
            return i;
        }
    }
    return -1;
}

PathKind GuessKind(const NetAddress& a) {
    if (a.v6) {
        return (a.ip[0] & 0xFE) == 0xFC ? PathKind::Lan : PathKind::Ipv6;
    }
    if (a.ip[0] == 100 && (a.ip[1] & 0xC0) == 64) {
        return PathKind::Vpn;
    }
    if (a.ip[0] == 10 || (a.ip[0] == 172 && (a.ip[1] & 0xF0) == 16) || (a.ip[0] == 192 && a.ip[1] == 168) ||
        a.ip[0] == 127) {
        return PathKind::Lan;
    }
    return PathKind::Public;
}

} // namespace

std::string EncodeLadderCode(const LadderCode& code) {
    std::vector<Candidate> cands;
    for (const Candidate& c : code.cands) {
        const NetAddress a = c.addr.Normalized();
        if (a.port != 0 && !a.IsUnspecified() && cands.size() < kLadderCodeMaxCandidates &&
            c.kind != PathKind::Relay && c.kind != PathKind::Peer) {
            cands.push_back(Candidate{c.kind, a});
        }
    }
    if (cands.empty()) {
        return {};
    }
    const uint16_t base = cands[0].addr.port;
    std::vector<uint8_t> bytes;
    bytes.push_back(kLadderCodeVersion);
    for (int i = 7; i >= 0; --i) {
        bytes.push_back(uint8_t(code.nonce >> (8 * i)));
    }
    bytes.push_back(uint8_t(base >> 8));
    bytes.push_back(uint8_t(base));
    bytes.push_back(uint8_t(cands.size()));
    for (const Candidate& c : cands) {
        const bool own = c.addr.port != base;
        bytes.push_back(uint8_t((uint8_t(c.kind) & 0x0F) | (c.addr.v6 ? 0x20 : 0) | (own ? 0x40 : 0)));
        bytes.insert(bytes.end(), c.addr.ip.begin(), c.addr.ip.begin() + (c.addr.v6 ? 16 : 4));
        if (own) {
            bytes.push_back(uint8_t(c.addr.port >> 8));
            bytes.push_back(uint8_t(c.addr.port));
        }
    }
    const size_t nsym = (bytes.size() * 8 + 4) / 5;
    std::vector<uint8_t> sym(nsym, 0);
    for (size_t s = 0; s < nsym; ++s) {
        int v = 0;
        for (int b = 0; b < 5; ++b) {
            const size_t bit = s * 5 + size_t(b);
            const size_t byte = bit / 8;
            const int bitv = byte < bytes.size() ? (bytes[byte] >> (7 - bit % 8)) & 1 : 0;
            v = (v << 1) | bitv;
        }
        sym[s] = uint8_t(v);
    }
    const uint16_t crc = Crc10(sym.data(), sym.size());
    sym.push_back(uint8_t(crc >> 5));
    sym.push_back(uint8_t(crc & 31));
    std::string out;
    for (size_t i = 0; i < sym.size(); ++i) {
        if (i && i % 4 == 0) {
            out.push_back('-');
        }
        out.push_back(kCrockfordAlphabet[sym[i]]);
    }
    return out;
}

JoinCodeError DecodeLadderCode(std::string_view text, LadderCode& out) {
    std::vector<uint8_t> sym;
    bool any = false;
    for (char c : text) {
        if (c == '-' || c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            continue;
        }
        any = true;
        const int v = SymbolValue(c);
        if (v < 0) {
            return JoinCodeError::BadChar;
        }
        if (sym.size() >= kMaxSymbols) {
            return JoinCodeError::BadLength;
        }
        sym.push_back(uint8_t(v));
    }
    if (!any) {
        return JoinCodeError::Empty;
    }
    if (sym.size() < 4) {
        return JoinCodeError::BadLength;
    }
    const size_t body = sym.size() - 2;
    if (uint16_t((sym[body] << 5) | sym[body + 1]) != Crc10(sym.data(), body)) {
        // maybe format 1 (its own length rules give the better message)
        JoinInfo ji;
        const JoinCodeError e1 = DecodeJoinCode(text, ji);
        return e1 == JoinCodeError::Ok ? JoinCodeError::BadCheck : e1;
    }
    const size_t nbytes = body * 5 / 8;
    std::vector<uint8_t> bytes(nbytes, 0);
    for (size_t s = 0; s < body; ++s) {
        for (int b = 0; b < 5; ++b) {
            const size_t bit = s * 5 + size_t(b);
            const int bitv = (sym[s] >> (4 - b)) & 1;
            const size_t byte = bit / 8;
            if (byte < nbytes) {
                bytes[byte] = uint8_t(bytes[byte] | (bitv << (7 - bit % 8)));
            } else if (bitv) {
                return JoinCodeError::BadCheck;
            }
        }
    }
    if (nbytes == 0) {
        return JoinCodeError::BadLength;
    }
    if ((bytes[0] & 0x7F) == kJoinCodeVersion) {
        JoinInfo ji;
        const JoinCodeError e1 = DecodeJoinCode(text, ji);
        if (e1 != JoinCodeError::Ok) {
            return e1;
        }
        out = LadderCode{};
        out.version = kJoinCodeVersion;
        out.nonce = ji.nonce;
        const NetAddress a = ji.host.Normalized();
        out.cands.push_back(Candidate{GuessKind(a), a});
        return JoinCodeError::Ok;
    }
    if (bytes[0] != kLadderCodeVersion) {
        return JoinCodeError::NewerFormat;
    }
    size_t p = 1;
    auto need = [&](size_t k) { return nbytes - p >= k; };
    if (!need(11)) {
        return JoinCodeError::BadLength;
    }
    LadderCode code;
    for (int i = 0; i < 8; ++i) {
        code.nonce = (code.nonce << 8) | bytes[p++];
    }
    const uint16_t base = uint16_t(bytes[p] << 8 | bytes[p + 1]);
    p += 2;
    const size_t count = bytes[p++];
    if (count == 0 || count > kLadderCodeMaxCandidates) {
        return JoinCodeError::BadAddress;
    }
    for (size_t i = 0; i < count; ++i) {
        if (!need(1)) {
            return JoinCodeError::BadLength;
        }
        const uint8_t f = bytes[p++];
        if (!ValidPathKind(f & 0x0F) || (f & 0x90) != 0) {
            return JoinCodeError::BadAddress;
        }
        Candidate c;
        c.kind = PathKind(f & 0x0F);
        c.addr.v6 = (f & 0x20) != 0;
        const size_t len = c.addr.v6 ? 16 : 4;
        if (!need(len)) {
            return JoinCodeError::BadLength;
        }
        for (size_t k = 0; k < len; ++k) {
            c.addr.ip[k] = bytes[p++];
        }
        c.addr.port = base;
        if (f & 0x40) {
            if (!need(2)) {
                return JoinCodeError::BadLength;
            }
            c.addr.port = uint16_t(bytes[p] << 8 | bytes[p + 1]);
            p += 2;
        }
        if (c.addr.port == 0 || c.addr.IsUnspecified()) {
            return JoinCodeError::BadAddress;
        }
        c.addr = c.addr.Normalized();
        code.cands.push_back(c);
    }
    if (p != nbytes) {
        return JoinCodeError::BadLength;
    }
    out = code;
    return JoinCodeError::Ok;
}

} // namespace JStars::Net::Traversal
