// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// traversal_crypto_test.cpp -- SHA-1, HMAC-SHA1, MD5 and CRC-32 against the published test vectors (FIPS 180, RFC 2202,
// RFC 1321, the CRC-32 check value).

#include <cstdio>
#include <string>

#include "jstars/net/traversal/crypto.h"
#include "jstars/netcore/tests/check.h"

using namespace JStars::Net::Traversal;

template <size_t N>
static std::string Hex(const std::array<uint8_t, N>& d) {
    std::string s;
    char b[3];
    for (uint8_t c : d) {
        std::snprintf(b, sizeof(b), "%02x", c);
        s += b;
    }
    return s;
}

static const uint8_t* U(const char* s) {
    return reinterpret_cast<const uint8_t*>(s);
}

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    CHECK(Hex(Crypto::Sha1("abc")) == "a9993e364706816aba3e25717850c26c9cd0d89d", "sha1 abc");
    CHECK(Hex(Crypto::Sha1("")) == "da39a3ee5e6b4b0d3255bfef95601890afd80709", "sha1 empty");
    CHECK(Hex(Crypto::Sha1("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq")) ==
              "84983e441c3bd26ebaae4aa1f95129e5e54670f1",
          "sha1 two blocks");
    {
        const std::string a(1000000, 'a');
        CHECK(Hex(Crypto::Sha1(a)) == "34aa973cd4c4daa4f61eeb2bdbad27316534016f", "sha1 million a");
    }
    { // RFC 2202 test cases 1, 2, 6 (key longer than a block)
        uint8_t k1[20];
        for (auto& b : k1)
            b = 0x0b;
        CHECK(Hex(Crypto::HmacSha1(k1, 20, U("Hi There"), 8)) == "b617318655057264e28bc0b6fb378c8ef146be00", "hmac 1");
        CHECK(Hex(Crypto::HmacSha1(U("Jefe"), 4, U("what do ya want for nothing?"), 28)) ==
                  "effcdf6ae5eb2fa2d27416d5f184df9c259a7c79",
              "hmac 2");
        uint8_t k6[80];
        for (auto& b : k6)
            b = 0xaa;
        const char* m6 = "Test Using Larger Than Block-Size Key - Hash Key First";
        CHECK(Hex(Crypto::HmacSha1(k6, 80, U(m6), std::string(m6).size())) ==
                  "aa4ae5e15272d00e95705637ce8a3b55ed402112",
              "hmac 6");
    }
    CHECK(Hex(Crypto::Md5("")) == "d41d8cd98f00b204e9800998ecf8427e", "md5 empty");
    CHECK(Hex(Crypto::Md5("abc")) == "900150983cd24fb0d6963f7d28e17f72", "md5 abc");
    CHECK(Hex(Crypto::Md5("12345678901234567890123456789012345678901234567890123456789012345678901234567890")) ==
              "57edf4a22be3c955ac49da2e2107b67a",
          "md5 80 digits");
    CHECK(Crypto::Crc32(U("123456789"), 9) == 0xCBF43926u, "crc32 check value");
    return Check::Finish("traversal_crypto_test");
}
