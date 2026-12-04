// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// session_header.h -- the minimal header of a match's settings-handshake datagram, as match_flow.h needs it: the message type and the session
// id the datagram belongs to. Written for this fork (not ported): only what match_flow.h reads (decode_header, Header::session, kHeaderSize,
// put_header, Msg::KeepAlive, Reason::None). If the netcore handshake carries its own header, the glue can decode that one instead and pass
// match_flow.h the same three facts (valid header, session id, header-only datagram).
//
// Wire (kHeaderSize = 14 bytes, then the payload): [0..1] magic 'J' 'S' [2] kVersion 1 [3] message type (Msg) [4..11] session id (u64 LE)
// [12..13] payload length (u16 LE, = the bytes after the header). decode_header refuses a short datagram, a wrong magic / version / type, or a
// payload length that does not match the datagram.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace JStars::Netplay::SessionHeader {

inline constexpr size_t kHeaderSize = 14;
inline constexpr uint8_t kMagic0 = 'J', kMagic1 = 'S', kVersion = 1;

enum class Msg : uint8_t { Hello = 1, Start = 2, Ack = 3, Cancel = 4, KeepAlive = 5 };
enum class Reason : uint8_t { None = 0, Short, Magic, Version, Type, Length };

struct Header {
    Msg msg = Msg::KeepAlive;
    uint64_t session = 0;
    uint16_t payload = 0;
};

inline void put_header(std::vector<uint8_t>& b, Msg m, uint64_t session, uint16_t payload)
{
    b.push_back(kMagic0); b.push_back(kMagic1); b.push_back(kVersion); b.push_back((uint8_t)m);
    for (int i = 0; i < 8; i++) b.push_back((uint8_t)(session >> (8 * i)));
    b.push_back((uint8_t)payload); b.push_back((uint8_t)(payload >> 8));
}

inline Reason decode_header(const uint8_t* d, size_t n, Header* h)
{
    if (!d || n < kHeaderSize) return Reason::Short;
    if (d[0] != kMagic0 || d[1] != kMagic1) return Reason::Magic;
    if (d[2] != kVersion) return Reason::Version;
    if (d[3] < (uint8_t)Msg::Hello || d[3] > (uint8_t)Msg::KeepAlive) return Reason::Type;
    const uint16_t len = (uint16_t)(d[12] | d[13] << 8);
    if ((size_t)len != n - kHeaderSize) return Reason::Length;
    Header r;
    r.msg = (Msg)d[3];
    for (int i = 0; i < 8; i++) r.session |= (uint64_t)d[4 + i] << (8 * i);
    r.payload = len;
    if (h) *h = r;
    return Reason::None;
}

} // namespace JStars::Netplay::SessionHeader
