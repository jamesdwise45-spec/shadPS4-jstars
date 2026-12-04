// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// crypto.h -- the small hashes STUN/TURN and the signalling id need: SHA-1 and HMAC-SHA1 (MESSAGE-INTEGRITY, RFC 2104 /
// FIPS 180-4), MD5 (the TURN long-term key, RFC 1321) and CRC-32 (FINGERPRINT, ISO 3309 polynomial). Own code from the
// specifications. Not for secrets at rest: these only authenticate datagrams the way the protocols define.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace JStars::Net::Traversal::Crypto {

using Sha1Digest = std::array<uint8_t, 20>;
using Md5Digest = std::array<uint8_t, 16>;

Sha1Digest Sha1(const uint8_t* p, size_t n);
Sha1Digest HmacSha1(const uint8_t* key, size_t key_len, const uint8_t* p, size_t n);
Md5Digest Md5(const uint8_t* p, size_t n);
uint32_t Crc32(const uint8_t* p, size_t n);

inline Md5Digest Md5(std::string_view s) {
    return Md5(reinterpret_cast<const uint8_t*>(s.data()), s.size());
}
inline Sha1Digest Sha1(std::string_view s) {
    return Sha1(reinterpret_cast<const uint8_t*>(s.data()), s.size());
}

} // namespace JStars::Net::Traversal::Crypto
