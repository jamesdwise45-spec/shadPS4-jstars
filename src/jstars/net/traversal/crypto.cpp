// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "jstars/net/traversal/crypto.h"

#include <cstring>
#include <vector>

namespace JStars::Net::Traversal::Crypto {

namespace {

uint32_t Rol(uint32_t x, int s) {
    return (x << s) | (x >> (32 - s));
}

// Pads a message the Merkle-Damgard way: 0x80, zeros, 64-bit length (big- or little-endian).
std::vector<uint8_t> Pad(const uint8_t* p, size_t n, bool big_endian_len) {
    std::vector<uint8_t> m(p, p + n);
    m.push_back(0x80);
    while (m.size() % 64 != 56) {
        m.push_back(0);
    }
    const uint64_t bits = uint64_t(n) * 8;
    for (int i = 0; i < 8; ++i) {
        const int shift = big_endian_len ? 8 * (7 - i) : 8 * i;
        m.push_back(uint8_t(bits >> shift));
    }
    return m;
}

} // namespace

Sha1Digest Sha1(const uint8_t* p, size_t n) {
    uint32_t h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};
    const std::vector<uint8_t> m = Pad(p, n, true);
    for (size_t off = 0; off < m.size(); off += 64) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i) {
            const uint8_t* b = &m[off + size_t(i) * 4];
            w[i] = uint32_t(b[0]) << 24 | uint32_t(b[1]) << 16 | uint32_t(b[2]) << 8 | uint32_t(b[3]);
        }
        for (int i = 16; i < 80; ++i) {
            w[i] = Rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; ++i) {
            uint32_t f, k;
            if (i < 20) {
                f = (b & c) | (~b & d);
                k = 0x5A827999u;
            } else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ED9EBA1u;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8F1BBCDCu;
            } else {
                f = b ^ c ^ d;
                k = 0xCA62C1D6u;
            }
            const uint32_t t = Rol(a, 5) + f + e + k + w[i];
            e = d;
            d = c;
            c = Rol(b, 30);
            b = a;
            a = t;
        }
        h[0] += a;
        h[1] += b;
        h[2] += c;
        h[3] += d;
        h[4] += e;
    }
    Sha1Digest out{};
    for (int i = 0; i < 5; ++i) {
        out[size_t(i) * 4 + 0] = uint8_t(h[i] >> 24);
        out[size_t(i) * 4 + 1] = uint8_t(h[i] >> 16);
        out[size_t(i) * 4 + 2] = uint8_t(h[i] >> 8);
        out[size_t(i) * 4 + 3] = uint8_t(h[i]);
    }
    return out;
}

Sha1Digest HmacSha1(const uint8_t* key, size_t key_len, const uint8_t* p, size_t n) {
    uint8_t k[64] = {};
    if (key_len > 64) {
        const Sha1Digest kh = Sha1(key, key_len);
        std::memcpy(k, kh.data(), kh.size());
    } else if (key_len > 0) {
        std::memcpy(k, key, key_len);
    }
    std::vector<uint8_t> inner(64 + n);
    for (int i = 0; i < 64; ++i) {
        inner[size_t(i)] = uint8_t(k[i] ^ 0x36);
    }
    if (n > 0) {
        std::memcpy(inner.data() + 64, p, n);
    }
    const Sha1Digest ih = Sha1(inner.data(), inner.size());
    uint8_t outer[64 + 20];
    for (int i = 0; i < 64; ++i) {
        outer[i] = uint8_t(k[i] ^ 0x5C);
    }
    std::memcpy(outer + 64, ih.data(), 20);
    return Sha1(outer, sizeof(outer));
}

Md5Digest Md5(const uint8_t* p, size_t n) {
    static constexpr uint32_t kK[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
        0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
        0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
        0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
    static constexpr int kS[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
                                   5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 5, 9,  14, 20,
                                   4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                                   6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
    uint32_t h[4] = {0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u};
    const std::vector<uint8_t> m = Pad(p, n, false);
    for (size_t off = 0; off < m.size(); off += 64) {
        uint32_t w[16];
        for (int i = 0; i < 16; ++i) {
            const uint8_t* b = &m[off + size_t(i) * 4];
            w[i] = uint32_t(b[0]) | uint32_t(b[1]) << 8 | uint32_t(b[2]) << 16 | uint32_t(b[3]) << 24;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        for (int i = 0; i < 64; ++i) {
            uint32_t f;
            int g;
            if (i < 16) {
                f = (b & c) | (~b & d);
                g = i;
            } else if (i < 32) {
                f = (d & b) | (~d & c);
                g = (5 * i + 1) % 16;
            } else if (i < 48) {
                f = b ^ c ^ d;
                g = (3 * i + 5) % 16;
            } else {
                f = c ^ (b | ~d);
                g = (7 * i) % 16;
            }
            const uint32_t t = d;
            d = c;
            c = b;
            b = b + Rol(a + f + kK[i] + w[g], kS[i]);
            a = t;
        }
        h[0] += a;
        h[1] += b;
        h[2] += c;
        h[3] += d;
    }
    Md5Digest out{};
    for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 4; ++j) {
            out[size_t(i) * 4 + size_t(j)] = uint8_t(h[i] >> (8 * j));
        }
    }
    return out;
}

uint32_t Crc32(const uint8_t* p, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) {
        c ^= p[i];
        for (int k = 0; k < 8; ++k) {
            c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
        }
    }
    return c ^ 0xFFFFFFFFu;
}

} // namespace JStars::Net::Traversal::Crypto
