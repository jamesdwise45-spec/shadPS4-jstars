// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// traversal_code_test.cpp -- the ladder join code (format 2): round trips with several candidates (IPv4, IPv6, own
// ports), format 1 codes still read, every single typo and neighbour swap caught, random garbage refused.

#include <cstdio>
#include <string>

#include "jstars/net/join_code.h"
#include "jstars/net/traversal/ladder_code.h"
#include "jstars/netcore/rng.h"
#include "jstars/netcore/tests/check.h"

using namespace JStars::Net;
using namespace JStars::Net::Traversal;
using JStars::Netcore::Rng;

static Candidate C(PathKind k, NetAddress a) {
    Candidate c;
    c.kind = k;
    c.addr = a;
    return c;
}

static NetAddress V6(uint8_t last, uint16_t port) {
    NetAddress a;
    a.v6 = true;
    a.ip[0] = 0x24;
    a.ip[1] = 0x01;
    a.ip[15] = last;
    a.port = port;
    return a;
}

static bool Same(const LadderCode& a, const LadderCode& b) {
    if (a.nonce != b.nonce || a.cands.size() != b.cands.size())
        return false;
    for (size_t i = 0; i < a.cands.size(); ++i)
        if (a.cands[i].kind != b.cands[i].kind || !(a.cands[i].addr == b.cands[i].addr))
            return false;
    return true;
}

static std::string Strip(const std::string& s) {
    std::string o;
    for (char c : s)
        if (c != '-')
            o.push_back(c);
    return o;
}

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    LadderCode code;
    code.nonce = 0x0123456789ABCDEFull;
    code.cands = {C(PathKind::Lan, NetAddress::V4(192, 168, 1, 23, 31415)),
                  C(PathKind::Vpn, NetAddress::V4(100, 101, 102, 103, 31415)),
                  C(PathKind::Ipv6, V6(9, 31415)),
                  C(PathKind::Mapped, NetAddress::V4(198, 51, 100, 4, 40001))};
    const std::string text = EncodeLadderCode(code);
    std::printf("  example code (%zu characters): %s\n", Strip(text).size(), text.c_str());
    RESULT("ladder_code_chars_lan_vpn_v6_router", "%zu", Strip(text).size());
    LadderCode back;
    CHECK(DecodeLadderCode(text, back) == JoinCodeError::Ok && Same(back, code), "round trip");
    CHECK(Strip(text).size() < 100, "short enough to paste (%zu)", Strip(text).size());
    { // forgiving: lower case, spaces
        std::string t = text;
        for (char& c : t)
            if (c >= 'A' && c <= 'Z')
                c = char(c - 'A' + 'a');
        LadderCode b2;
        CHECK(DecodeLadderCode(" " + t + " ", b2) == JoinCodeError::Ok && Same(b2, code), "lower case + spaces");
    }
    { // every single wrong symbol and every neighbour swap
        const std::string s = Strip(text);
        int caught = 0, total = 0;
        for (size_t i = 0; i < s.size(); ++i)
            for (const char* p = kCrockfordAlphabet; *p; ++p) {
                if (*p == s[i])
                    continue;
                std::string t = s;
                t[i] = *p;
                LadderCode x;
                ++total;
                if (DecodeLadderCode(t, x) != JoinCodeError::Ok)
                    ++caught;
            }
        CHECK(caught == total, "single typos caught %d / %d", caught, total);
        int swaps = 0, swaps_caught = 0;
        for (size_t i = 0; i + 1 < s.size(); ++i) {
            if (s[i] == s[i + 1])
                continue;
            std::string t = s;
            std::swap(t[i], t[i + 1]);
            LadderCode x;
            ++swaps;
            if (DecodeLadderCode(t, x) != JoinCodeError::Ok)
                ++swaps_caught;
        }
        CHECK(swaps_caught == swaps, "swaps caught %d / %d", swaps_caught, swaps);
        LadderCode x;
        CHECK(DecodeLadderCode(s.substr(0, s.size() - 3), x) != JoinCodeError::Ok, "cut short refused");
    }
    { // format 1 still reads, as one candidate
        JoinInfo ji;
        ji.host = NetAddress::V4(100, 64, 12, 34, 31415);
        ji.nonce = 77;
        LadderCode b1;
        CHECK(DecodeLadderCode(EncodeJoinCode(ji), b1) == JoinCodeError::Ok && b1.nonce == 77 && b1.cands.size() == 1 &&
                  b1.cands[0].kind == PathKind::Vpn && b1.cands[0].addr == ji.host && b1.version == 1,
              "format 1 tailscale");
        ji.host = NetAddress::V4(192, 168, 0, 5, 31416);
        CHECK(DecodeLadderCode(EncodeJoinCode(ji), b1) == JoinCodeError::Ok && b1.cands[0].kind == PathKind::Lan,
              "format 1 lan");
        ji.host = V6(1, 31415);
        CHECK(DecodeLadderCode(EncodeJoinCode(ji), b1) == JoinCodeError::Ok && b1.cands[0].kind == PathKind::Ipv6,
              "format 1 ipv6");
        // a format 1 reader refuses format 2 instead of misreading it
        JoinInfo old;
        CHECK(DecodeJoinCode(text, old) != JoinCodeError::Ok, "old reader refuses the new code");
    }
    { // edge cases
        LadderCode empty;
        empty.nonce = 1;
        CHECK(EncodeLadderCode(empty).empty(), "no candidates: no code");
        LadderCode relay_only;
        relay_only.cands = {C(PathKind::Relay, NetAddress::V4(203, 0, 113, 1, 3478))};
        CHECK(EncodeLadderCode(relay_only).empty(), "relay and peer kinds never go in a code");
        LadderCode many;
        many.nonce = 2;
        for (int i = 0; i < 12; ++i)
            many.cands.push_back(C(PathKind::Ipv6, V6(uint8_t(i + 1), uint16_t(1000 + i))));
        LadderCode mb;
        const std::string mt = EncodeLadderCode(many);
        CHECK(DecodeLadderCode(mt, mb) == JoinCodeError::Ok && mb.cands.size() == kLadderCodeMaxCandidates &&
                  mb.cands[7].addr.port == 1007,
              "at most 8 candidates, own ports kept (%zu characters)", Strip(mt).size());
        LadderCode e;
        CHECK(DecodeLadderCode("", e) == JoinCodeError::Empty, "empty");
        CHECK(DecodeLadderCode("ABCD-U", e) == JoinCodeError::BadChar, "bad char");
    }
    { // random round trips and garbage
        Rng rng(7);
        int ok = 0, garbage_ok = 0;
        for (int n = 0; n < 2000; ++n) {
            LadderCode c;
            c.nonce = rng.Next();
            const int k = 1 + int(rng.Below(8));
            for (int i = 0; i < k; ++i) {
                NetAddress a;
                a.v6 = rng.Below(2) == 1;
                for (int b = 0; b < (a.v6 ? 16 : 4); ++b)
                    a.ip[size_t(b)] = uint8_t(rng.Next());
                if (a.v6 && a.IsV4Mapped())
                    a.ip[0] = 0x20;
                a.ip[0] |= 1;
                a.port = uint16_t(1 + rng.Below(65535));
                c.cands.push_back(C(PathKind(1 + rng.Below(6)), a));
            }
            LadderCode b;
            if (DecodeLadderCode(EncodeLadderCode(c), b) == JoinCodeError::Ok && Same(b, c))
                ++ok;
            std::string g;
            const int len = 10 + int(rng.Below(120));
            for (int i = 0; i < len; ++i)
                g.push_back(kCrockfordAlphabet[rng.Below(32)]);
            LadderCode gb;
            if (DecodeLadderCode(g, gb) == JoinCodeError::Ok)
                ++garbage_ok;
        }
        CHECK(ok == 2000, "random round trips %d / 2000", ok);
        CHECK(garbage_ok <= 4, "random garbage accepted %d / 2000 (CRC-10 lets about 1 in 1024 through)", garbage_ok);
    }
    return Check::Finish("traversal_code_test");
}
