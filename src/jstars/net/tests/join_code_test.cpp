// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// join_code_test.cpp -- round trips (IPv4 and IPv6), forgiving input, every single typo and neighbour swap caught,
// random-garbage fuzz.

#include <cstdio>
#include <string>

#include "jstars/net/join_code.h"
#include "jstars/netcore/rng.h"
#include "jstars/netcore/tests/check.h"

using namespace JStars::Net;
using JStars::Netcore::Rng;

static JoinInfo RandomInfo(Rng& rng, bool v6) {
    JoinInfo j;
    j.host.v6 = v6;
    for (int i = 0; i < (v6 ? 16 : 4); ++i)
        j.host.ip[size_t(i)] = uint8_t(rng.Next());
    if (v6 && j.host.IsV4Mapped())
        j.host.ip[0] = 0x20;
    j.host.ip[0] |= 1; // never all zero
    j.host.port = uint16_t(1 + rng.Below(65535));
    j.nonce = rng.Next();
    return j;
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
    Rng rng(42);

    { // a known code
        JoinInfo j;
        j.host = NetAddress::V4(100, 64, 12, 34, 31415);
        j.nonce = 0x0123456789ABCDEFULL;
        const std::string code = EncodeJoinCode(j);
        std::printf("  example code: %s\n", code.c_str());
        CHECK(Strip(code).size() == 26, "v4 code length %zu", Strip(code).size());
        JoinInfo back;
        CHECK(DecodeJoinCode(code, back) == JoinCodeError::Ok, "decode example");
        CHECK(back.host == j.host && back.nonce == j.nonce && back.version == kJoinCodeVersion, "example round trip");
        for (char c : code)
            CHECK(c == '-' || std::string(kCrockfordAlphabet).find(c) != std::string::npos, "char %c", c);
        for (char c : std::string("ILOU"))
            CHECK(code.find(c) == std::string::npos, "ambiguous char %c in code", c);
        // forgiving input
        std::string lower;
        for (char c : code)
            lower.push_back(char((c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c));
        CHECK(DecodeJoinCode(lower, back) == JoinCodeError::Ok, "lower case");
        std::string spaced = " " + Strip(code).substr(0, 10) + "  " + Strip(code).substr(10) + "\n";
        CHECK(DecodeJoinCode(spaced, back) == JoinCodeError::Ok && back.nonce == j.nonce, "spaces");
        std::string o0 = code, i1 = code;
        for (auto& c : o0)
            if (c == '0')
                c = 'O';
        for (auto& c : i1)
            if (c == '1')
                c = 'l';
        CHECK(DecodeJoinCode(o0, back) == JoinCodeError::Ok && back.nonce == j.nonce, "O for 0");
        CHECK(DecodeJoinCode(i1, back) == JoinCodeError::Ok && back.nonce == j.nonce, "l for 1");
    }

    // round trips
    for (int k = 0; k < 20000; ++k) {
        const bool v6 = (k % 3) == 0;
        const JoinInfo j = RandomInfo(rng, v6);
        const std::string code = EncodeJoinCode(j);
        JoinInfo back;
        const JoinCodeError e = DecodeJoinCode(code, back);
        if (e != JoinCodeError::Ok || !(back.host == j.host) || back.nonce != j.nonce) {
            CHECK(false, "round trip %d (%s) failed: %s", k, v6 ? "v6" : "v4", JoinCodeErrorText(e));
            break;
        }
        if (k == 0 || k == 1)
            CHECK(Strip(code).size() == (v6 ? 46u : 26u), "length %zu", Strip(code).size());
    }
    CHECK(true, "round trips");

    // every single substitution and every neighbour swap is caught
    uint64_t subs = 0, subs_caught = 0, swaps = 0, swaps_caught = 0;
    for (int k = 0; k < 300; ++k) {
        const JoinInfo j = RandomInfo(rng, k % 4 == 0);
        const std::string code = Strip(EncodeJoinCode(j));
        for (size_t p = 0; p < code.size(); ++p) {
            for (int a = 0; a < 32; ++a) {
                const char c = kCrockfordAlphabet[a];
                if (c == code[p])
                    continue;
                std::string t = code;
                t[p] = c;
                JoinInfo back;
                ++subs;
                if (DecodeJoinCode(t, back) != JoinCodeError::Ok)
                    ++subs_caught;
            }
            if (p + 1 < code.size() && code[p] != code[p + 1]) {
                std::string t = code;
                std::swap(t[p], t[p + 1]);
                JoinInfo back;
                ++swaps;
                if (DecodeJoinCode(t, back) != JoinCodeError::Ok)
                    ++swaps_caught;
            }
        }
    }
    CHECK(subs > 100000 && subs == subs_caught, "substitutions caught %llu / %llu", (unsigned long long)subs_caught,
          (unsigned long long)subs);
    CHECK(swaps > 5000 && swaps == swaps_caught, "swaps caught %llu / %llu", (unsigned long long)swaps_caught,
          (unsigned long long)swaps);
    RESULT("joincode_single_typos_caught", "%llu/%llu", (unsigned long long)subs_caught, (unsigned long long)subs);
    RESULT("joincode_swaps_caught", "%llu/%llu", (unsigned long long)swaps_caught, (unsigned long long)swaps);

    { // dropped / doubled characters
        const std::string code = Strip(EncodeJoinCode(RandomInfo(rng, false)));
        JoinInfo back;
        CHECK(DecodeJoinCode(code.substr(1), back) == JoinCodeError::BadLength, "dropped char");
        CHECK(DecodeJoinCode(code + "7", back) == JoinCodeError::BadLength, "extra char");
        CHECK(DecodeJoinCode("", back) == JoinCodeError::Empty, "empty");
        CHECK(DecodeJoinCode(" - - ", back) == JoinCodeError::Empty, "only dashes");
        CHECK(DecodeJoinCode(code.substr(0, 5) + "U" + code.substr(6), back) == JoinCodeError::BadChar, "U");
        CHECK(DecodeJoinCode(code.substr(0, 5) + "*" + code.substr(6), back) == JoinCodeError::BadChar, "*");
        JoinInfo z;
        z.host = NetAddress::V4(10, 0, 0, 1, 0);
        CHECK(EncodeJoinCode(z).empty(), "port 0 has no code");
        z.host = NetAddress::V4(0, 0, 0, 0, 31415);
        CHECK(EncodeJoinCode(z).empty(), "0.0.0.0 has no code");
        JoinInfo nv = RandomInfo(rng, false);
        nv.version = 9;
        CHECK(DecodeJoinCode(EncodeJoinCode(nv), back) == JoinCodeError::NewerFormat, "other format version");
        JoinInfo m;
        m.host.v6 = true;
        m.host.ip[10] = m.host.ip[11] = 0xFF;
        m.host.ip[12] = 192;
        m.host.ip[15] = 7;
        m.host.port = 5;
        const std::string mc = EncodeJoinCode(m);
        CHECK(Strip(mc).size() == 26 && DecodeJoinCode(mc, back) == JoinCodeError::Ok && !back.host.v6 &&
                  back.host == m.host,
              "v4-mapped IPv6 becomes a short IPv4 code");
    }

    { // fuzz: random strings never crash, are rarely accepted, and anything accepted re-encodes to itself
        uint64_t accepted = 0, tried = 0;
        for (int k = 0; k < 200000; ++k) {
            std::string s;
            const int len = k % 2 ? 26 : int(rng.Below(60));
            for (int i = 0; i < len; ++i)
                s.push_back(k % 5 == 0 ? char(rng.Below(256)) : kCrockfordAlphabet[rng.Below(32)]);
            JoinInfo back;
            ++tried;
            if (DecodeJoinCode(s, back) == JoinCodeError::Ok) {
                ++accepted;
                const std::string again = Strip(EncodeJoinCode(back));
                std::string norm;
                for (char c : s)
                    norm.push_back(c);
                CHECK(again == norm, "accepted '%s' re-encodes to '%s'", s.c_str(), again.c_str());
            }
        }
        const double rate = double(accepted) / double(tried);
        CHECK(rate < 0.002, "random acceptance %.5f", rate);
        RESULT("joincode_random_acceptance", "%.5f", rate);
    }
    for (int e = 0; e <= int(JoinCodeError::BadAddress); ++e) {
        const std::string t = JoinCodeErrorText(JoinCodeError(e));
        CHECK(!t.empty(), "text %d", e);
    }
    return Check::Finish("join_code_test");
}
