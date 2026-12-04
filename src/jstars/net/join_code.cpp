// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "join_code.h"

#include <array>
#include <vector>

namespace JStars::Net {
namespace {

constexpr int kV4Bytes = 1 + 4 + 2 + 8;
constexpr int kV6Bytes = 1 + 16 + 2 + 8;
constexpr int kCheckSymbols = 2;

constexpr int SymbolsFor(int bytes) { return (bytes * 8 + 4) / 5; }

// CRC-10 (generator x^10+x^9+x^5+x^4+x+1, non-zero constant term: every burst of <= 10 bits is detected, which covers a
// single wrong symbol (5 bits) and two swapped neighbours (10 bits)). Fed 5 bits per symbol, MSB first.
uint16_t Crc10(const uint8_t* sym, size_t n) {
    uint16_t crc = 0x155;
    for (size_t i = 0; i < n; ++i)
        for (int b = 4; b >= 0; --b) {
            const int fb = ((crc >> 9) & 1) ^ ((sym[i] >> b) & 1);
            crc = uint16_t((crc << 1) & 0x3FF);
            if (fb)
                crc ^= 0x233;
        }
    return crc;
}

int SymbolValue(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'z')
        c = char(c - 'a' + 'A');
    switch (c) {
    case 'O': return 0;
    case 'I':
    case 'L': return 1;
    case 'U': return -1;
    default: break;
    }
    for (int i = 10; i < 32; ++i)
        if (kCrockfordAlphabet[i] == c)
            return i;
    return -1;
}

} // namespace

const char* JoinCodeErrorText(JoinCodeError e) {
    switch (e) {
    case JoinCodeError::Ok: return "OK";
    case JoinCodeError::Empty: return "Type or paste the host's join code.";
    case JoinCodeError::BadChar: return "That code has a character codes never use. Check it against the host's code.";
    case JoinCodeError::BadLength: return "That code is too short or too long. Check that all of it was copied.";
    case JoinCodeError::BadCheck: return "That code has a typo. Check it against the host's code.";
    case JoinCodeError::NewerFormat: return "That code was made by a different release. Both players need the same release.";
    case JoinCodeError::BadAddress: return "That code does not hold a usable address. Ask the host for a new code.";
    }
    return "That code is not valid.";
}

std::string EncodeJoinCode(const JoinInfo& info) {
    if (info.host.port == 0 || info.host.IsUnspecified())
        return {};
    const NetAddress host = info.host.Normalized();
    std::vector<uint8_t> bytes;
    bytes.push_back(uint8_t((info.version & 0x7F) | (host.v6 ? 0x80 : 0)));
    const int iplen = host.v6 ? 16 : 4;
    for (int i = 0; i < iplen; ++i)
        bytes.push_back(host.ip[size_t(i)]);
    bytes.push_back(uint8_t(host.port >> 8));
    bytes.push_back(uint8_t(host.port));
    for (int i = 7; i >= 0; --i)
        bytes.push_back(uint8_t(info.nonce >> (8 * i)));

    const int nsym = SymbolsFor(int(bytes.size()));
    std::vector<uint8_t> sym(size_t(nsym), 0);
    for (int s = 0; s < nsym; ++s) {
        int v = 0;
        for (int b = 0; b < 5; ++b) {
            const int bit = s * 5 + b;
            const int byte = bit / 8;
            const int bitv = byte < int(bytes.size()) ? (bytes[size_t(byte)] >> (7 - bit % 8)) & 1 : 0;
            v = (v << 1) | bitv;
        }
        sym[size_t(s)] = uint8_t(v);
    }
    const uint16_t crc = Crc10(sym.data(), sym.size());
    sym.push_back(uint8_t(crc >> 5));
    sym.push_back(uint8_t(crc & 31));

    std::string out;
    for (size_t i = 0; i < sym.size(); ++i) {
        if (i && i % 4 == 0)
            out.push_back('-');
        out.push_back(kCrockfordAlphabet[sym[i]]);
    }
    return out;
}

JoinCodeError DecodeJoinCode(std::string_view text, JoinInfo& out) {
    std::vector<uint8_t> sym;
    bool any = false;
    for (char c : text) {
        if (c == '-' || c == ' ' || c == '\t' || c == '\r' || c == '\n')
            continue;
        any = true;
        const int v = SymbolValue(c);
        if (v < 0)
            return JoinCodeError::BadChar;
        if (sym.size() > 64)
            return JoinCodeError::BadLength;
        sym.push_back(uint8_t(v));
    }
    if (!any)
        return JoinCodeError::Empty;
    const int v4n = SymbolsFor(kV4Bytes) + kCheckSymbols, v6n = SymbolsFor(kV6Bytes) + kCheckSymbols;
    if (int(sym.size()) != v4n && int(sym.size()) != v6n)
        return JoinCodeError::BadLength;
    const size_t body = sym.size() - kCheckSymbols;
    const uint16_t crc = Crc10(sym.data(), body);
    if (uint16_t((sym[body] << 5) | sym[body + 1]) != crc)
        return JoinCodeError::BadCheck;

    const int nbytes = int(sym.size()) == v4n ? kV4Bytes : kV6Bytes;
    std::vector<uint8_t> bytes(size_t(nbytes), 0);
    for (size_t s = 0; s < body; ++s)
        for (int b = 0; b < 5; ++b) {
            const int bit = int(s) * 5 + b;
            const int bitv = (sym[s] >> (4 - b)) & 1;
            const int byte = bit / 8;
            if (byte < nbytes) {
                bytes[size_t(byte)] = uint8_t(bytes[size_t(byte)] | (bitv << (7 - bit % 8)));
            } else if (bitv) {
                return JoinCodeError::BadCheck; // padding bits must be zero
            }
        }
    const uint8_t vb = bytes[0];
    const bool v6 = (vb & 0x80) != 0;
    if ((vb & 0x7F) != kJoinCodeVersion)
        return JoinCodeError::NewerFormat;
    if (v6 != (nbytes == kV6Bytes))
        return JoinCodeError::BadLength;
    JoinInfo info;
    info.version = uint8_t(vb & 0x7F);
    info.host.v6 = v6;
    const int iplen = v6 ? 16 : 4;
    size_t p = 1;
    for (int i = 0; i < iplen; ++i)
        info.host.ip[size_t(i)] = bytes[p++];
    info.host.port = uint16_t((bytes[p] << 8) | bytes[p + 1]);
    p += 2;
    for (int i = 0; i < 8; ++i)
        info.nonce = (info.nonce << 8) | bytes[p++];
    if (info.host.port == 0 || info.host.IsUnspecified())
        return JoinCodeError::BadAddress;
    out = info;
    return JoinCodeError::Ok;
}

} // namespace JStars::Net
