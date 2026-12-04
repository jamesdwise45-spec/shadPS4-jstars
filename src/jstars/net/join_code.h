// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// join_code.h -- the code the host reads out to the joiner: the host's address + port, a 64-bit session nonce and a format
// version, in Crockford base32 (digits and capitals without I, L, O, U), grouped by 4 with dashes, plus two check
// characters (a 10-bit CRC over the 5-bit symbols: catches every single wrong character and every swap of two neighbours).
// Reading is forgiving: lower case, spaces and dashes are fine, O reads as 0, I and L read as 1.
//
//   payload = version byte (bit 7 = IPv6) | IPv4 (4) or IPv6 (16) | port (2, big endian) | nonce (8, big endian)
//   IPv4 code: 24 + 2 characters, IPv6 code: 44 + 2 characters.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "address.h"

namespace JStars::Net {

inline constexpr uint8_t kJoinCodeVersion = 1;

struct JoinInfo {
    NetAddress host;
    uint64_t nonce = 0; // session nonce = netplay session id
    uint8_t version = kJoinCodeVersion;
};

enum class JoinCodeError : uint8_t {
    Ok,
    Empty,       // nothing typed
    BadChar,     // a character that is not in the code alphabet
    BadLength,   // too short / too long
    BadCheck,    // check characters do not match: a typo
    NewerFormat, // made by a different release
    BadAddress,  // port 0 or no address
};

// Plain-language text for the join box.
const char* JoinCodeErrorText(JoinCodeError e);

// Dash-grouped code, upper case. Returns an empty string if the address is unusable (port 0).
std::string EncodeJoinCode(const JoinInfo& info);
JoinCodeError DecodeJoinCode(std::string_view text, JoinInfo& out);

// The alphabet (for tests and UI input filters).
inline constexpr const char* kCrockfordAlphabet = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";

} // namespace JStars::Net
