// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// ladder_code.h -- the join code of the connection ladder (format 2): the session nonce plus every candidate address
// of the host (home network, VPN, IPv6, router mapping, public address), in the same Crockford base32 with dashes and
// two CRC-10 check characters as format 1 (join_code.h), so typing stays as forgiving. Format 1 codes are still read
// (one address), so a joiner on this build can join a host on an older one.
//
//   payload = 0x02 | nonce (8, big endian) | port (2) | count (1) | count x [ flags (1) | 4 or 16 address bytes |
//             port (2) only when flags bit 6 says it differs ]
//   flags: bits 0-3 = PathKind, bit 5 = IPv6, bit 6 = own port.
// A host with a home network address, a VPN address and one IPv6 address gives about 70 characters.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "jstars/net/join_code.h"
#include "jstars/net/traversal/wire.h"

namespace JStars::Net::Traversal {

inline constexpr uint8_t kLadderCodeVersion = 2;
inline constexpr size_t kLadderCodeMaxCandidates = 8;

struct LadderCode {
    uint64_t nonce = 0;
    std::vector<Candidate> cands; // best first
    uint8_t version = kLadderCodeVersion;
};

// "" when there is no usable candidate.
std::string EncodeLadderCode(const LadderCode& code);
// Reads format 2, and format 1 (as one candidate: Vpn for 100.64/10, Ipv6, Lan for private ranges, else Public).
JoinCodeError DecodeLadderCode(std::string_view text, LadderCode& out);

} // namespace JStars::Net::Traversal
