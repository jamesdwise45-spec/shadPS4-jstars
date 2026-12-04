// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// protocol.h -- the netplay wire format (version kProtocolVersion). Compact little-endian binary, one datagram per packet,
// at most kMaxPacket bytes. Decoding is bounded: fixed-capacity structs, no allocation, every count checked against its
// capacity, unknown section tags skipped. Layout is documented in research/NETCORE_DESIGN.md section "Protocol".
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "types.h"
#include "wire.h"

namespace JStars::Netcore::Proto {

inline constexpr uint16_t kMagic = 0x4E4A; // bytes 'J','N'
// 1200: below the 1280-byte MTU of WireGuard tunnels (Tailscale) with the IP/UDP headers, so no datagram is
// fragmented on the VPN route the tester notes recommend. Encoders fit everything into this (EncodeGame cuts the
// input blocks first).
inline constexpr size_t kMaxPacket = 1200;
inline constexpr size_t kHeaderSize = 9;
inline constexpr int kMaxBlockFrames = 64;
inline constexpr int kMaxBlocks = 8;
inline constexpr int kMaxChecks = 4;
inline constexpr int kMaxQueries = 4;
inline constexpr int kMaxAnswers = 4;
inline constexpr size_t kBlockByteBudget = 240; // an input block is cut when its encoding would exceed this

enum class Type : uint8_t { Hello = 1, Reject = 2, Game = 3, SpecFeed = 4, SpecAck = 5 };

enum class Section : uint8_t {
    Inputs = 1,
    Check = 2,
    Query = 3,
    Answer = 4,
    Delay = 5,
    Stats = 6,
    Vote = 7,
    Leave = 8,
    Bye = 9,
    Suggest = 10, // provisional local input (Session::SuggestLocalInput); appended by AppendSuggests
};

enum class RejectReason : uint8_t { Version = 1, Manifest = 2, Config = 3, Determinism = 4, Full = 5 };

enum class ParseError : uint8_t { Ok, TooShort, BadMagic, BadVersion, BadType, Truncated, BadValue, TooMany };
const char* ToString(ParseError e);

struct Header {
    uint8_t version = kProtocolVersion;
    Type type = Type::Game;
    uint32_t session_tag = 0;
    uint8_t sender = 0; // peer index; 0xF0 + i for spectator i
};

struct Hello {
    uint64_t manifest = 0;     // Manifest::Hash()
    uint64_t float_digest = 0;
    uint32_t mxcsr = 0;
    uint64_t config_hash = 0;
    uint64_t nonce = 0;
    uint8_t have_yours = 0;    // 1 = the sender has the receiver's Hello
    uint32_t ts = 0;
};

struct Reject {
    RejectReason reason = RejectReason::Version;
    uint8_t version = kProtocolVersion;
    uint64_t manifest = 0;
    uint64_t float_digest = 0;
    uint32_t mxcsr = 0;
};

struct InputBlock {
    uint8_t player = 0;
    uint8_t count = 0;
    Frame start = 0;
    std::array<Input8, kMaxBlockFrames> inputs;
};

// A PC's newest pad state for a player it owns, not yet stamped into a frame: it will apply from `from` on. The receiver
// may predict with it; it is never confirmed from it.
struct Suggest {
    uint8_t player = 0;
    Frame from = 0;
    Input8 in{};
};
inline constexpr size_t kSuggestBytes = 3 + 1 + 5 + 8; // tag, length, player, from (varint), input

struct CheckPoint {
    Frame frame = kNoFrame;
    uint64_t chain = 0;
};

struct Answer {
    Frame frame = kNoFrame;
    uint8_t missing = 0; // the answering PC no longer retains this frame
    uint8_t num_regions = 0;
    uint64_t checksum = 0;
    uint64_t chain = 0;
    std::array<uint64_t, kMaxRegions> regions{};
};

struct DelayChange {
    uint8_t seq = 0;
    uint8_t delay = 0;
    Frame frame = 0;
};

struct Vote {
    uint8_t player = 0;
    Frame last = kNoFrame; // last confirmed input frame of that player the voter holds
};

struct LeaveAgreed {
    uint8_t player = 0;
    Frame frame = 0; // neutral input from this frame on
};

struct Game {
    // timing / ping-pong
    uint32_t ts = 0;          // sender clock (us, wraps)
    uint32_t echo_ts = 0;     // last ts the sender received from the receiver
    uint16_t echo_hold = 0;   // how long the sender held echo_ts before this send (units of 64 us)
    uint8_t flags = 0;        // kFlagEcho, kFlagAdv
    Frame frame = 0;          // sender's current frame
    uint8_t phase = 0;        // fraction of the sender's current tick elapsed (1/256)
    int16_t adv = 0;          // sender's smoothed frame advantage over the receiver (1/64 frame)
    // per-player contiguous confirmed frontier the sender holds (acks)
    uint8_t num_acks = 0;
    std::array<Frame, kMaxPlayers> acks{};
    // sections
    uint8_t num_blocks = 0;
    std::array<InputBlock, kMaxBlocks> blocks;
    uint8_t num_checks = 0;
    std::array<CheckPoint, kMaxChecks> checks{};
    uint8_t num_queries = 0;
    std::array<Frame, kMaxQueries> queries{};
    uint8_t num_answers = 0;
    std::array<Answer, kMaxAnswers> answers{};
    bool has_delay = false;
    DelayChange delay{};
    bool has_stats = false;
    uint16_t stat_rtt_p90_ms = 0;
    uint8_t stat_depth_x16 = 0;
    uint8_t num_votes = 0;
    std::array<Vote, kMaxPlayers> votes{};
    uint8_t num_leaves = 0;
    std::array<LeaveAgreed, kMaxPlayers> leaves{};
    bool bye = false;
    uint8_t num_suggests = 0; // decoded only; the sender appends them with AppendSuggests
    std::array<Suggest, kMaxPlayers> suggests{};
    Frame bye_frame = 0;

    void Clear() {
        flags = 0;
        num_acks = num_blocks = num_checks = num_queries = num_answers = num_votes = num_leaves = 0;
        num_suggests = 0;
        has_delay = has_stats = bye = false;
    }
};
inline constexpr uint8_t kFlagEcho = 0x01;
inline constexpr uint8_t kFlagAdv = 0x02;

struct SpecFeed {
    Frame start = 0;
    uint8_t count = 0;
    uint8_t num_players = 0;
    std::array<InputFrame, kMaxBlockFrames> inputs;
    bool has_check = false;
    CheckPoint check{};
    bool ended = false;
    Frame end_frame = 0;
};

struct SpecAck {
    uint64_t manifest = 0;
    Frame ack = kNoFrame; // last frame the spectator holds
};

struct Packet {
    Header header;
    Hello hello;
    Reject reject;
    Game game;
    SpecFeed feed;
    SpecAck spec_ack;
};

// Input run coding: delta against the previous frame of the same player (the first frame against Neutral).
//   0x00..0x7F : repeat the previous input (n + 1) times
//   0x80 m b.. : one literal frame; m = mask of changed bytes (bit i = byte i), then the changed bytes
// Encodes as many of `count` frames as fit in max_bytes; returns the number of frames encoded (>= 1 unless nothing fits).
int EncodeInputs(Writer& w, const Input8* in, int count, size_t max_bytes);
// Strided form (spectator feed / replay): in[i * stride] is frame i.
int EncodeInputsStrided(Writer& w, const Input8* in, size_t stride, int count, size_t max_bytes);
bool DecodeInputs(Reader& r, Input8* out, size_t stride, int count);

// Encoders return the byte count written into buf (0 if it did not fit).
size_t EncodeHello(const Header& h, const Hello& m, uint8_t* buf, size_t cap);
size_t EncodeReject(const Header& h, const Reject& m, uint8_t* buf, size_t cap);
size_t EncodeGame(const Header& h, const Game& m, uint8_t* buf, size_t cap);
size_t EncodeSpecFeed(const Header& h, const SpecFeed& m, uint8_t* buf, size_t cap);
size_t EncodeSpecAck(const Header& h, const SpecAck& m, uint8_t* buf, size_t cap);

// Appends m.suggests as Suggest sections to an encoded Game packet of n bytes in buf; returns the new size (n if they
// do not fit: suggestions are optional). Encode the packet with cap - num_suggests * kSuggestBytes to leave room.
size_t AppendSuggests(const Game& m, uint8_t* buf, size_t n, size_t cap);

// Decode one datagram. On BadVersion the header is filled (so a Reject can name the versions).
ParseError Decode(std::span<const uint8_t> data, Packet& out);

} // namespace JStars::Netcore::Proto
