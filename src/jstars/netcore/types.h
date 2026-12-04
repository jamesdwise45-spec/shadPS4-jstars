// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// types.h -- shared value types of the netplay session core (JStars::Netcore). Engine-agnostic, standard library only.
//
// Frame numbering: frame f is the f-th simulated fight tick (0-based). "State f" is the game state at the START of frame f
// (after frames 0..f-1 were simulated). "Checksum of frame f" is the hash of the state right AFTER frame f was simulated.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>

namespace JStars::Netcore {

using Frame = int32_t;
inline constexpr Frame kNoFrame = -1;
inline constexpr Frame kFrameMax = std::numeric_limits<Frame>::max() / 4; // "never" / "infinitely far"

inline constexpr int kMaxPlayers = 4;     // fighters (2v2 = 4)
inline constexpr int kMaxPeers = 4;       // player PCs in one session
inline constexpr int kMaxSpectators = 8;
inline constexpr int kMaxRegions = 8;     // per-region checksums the host may report
inline constexpr int64_t kTickUs = 33333; // fixed 30 Hz fight tick
inline constexpr double kTickMs = 33.3333;
inline constexpr uint8_t kProtocolVersion = 1;
inline constexpr int kMaxPredictionLimit = 24;
inline constexpr int kMaxDelayLimit = 15;

// Input flags byte. The glue sets kInputFlagConnected for a live pad; the core produces kInputFlagLeft for a player whose PC
// left (neutral input from the agreed frame on). The glue must still report such a pad as connected to the game.
inline constexpr uint8_t kInputFlagConnected = 0x01;
inline constexpr uint8_t kInputFlagLeft = 0x80;

// 8 bytes per player per frame: 16-bit buttons, 4 stick bytes (already snapped to the game's deadzone by the glue), flags.
struct Input8 {
    uint16_t buttons = 0;
    uint8_t lx = 128, ly = 128, rx = 128, ry = 128;
    uint8_t flags = 0;
    uint8_t aux = 0; // reserved (analog trigger if the game reads one); part of the compared input

    static constexpr Input8 Neutral() { return Input8{}; }
    static constexpr Input8 Left() {
        Input8 i{};
        i.flags = kInputFlagLeft;
        return i;
    }
    friend bool operator==(const Input8&, const Input8&) = default;

    void ToBytes(uint8_t out[8]) const {
        out[0] = uint8_t(buttons);
        out[1] = uint8_t(buttons >> 8);
        out[2] = lx;
        out[3] = ly;
        out[4] = rx;
        out[5] = ry;
        out[6] = flags;
        out[7] = aux;
    }
    static Input8 FromBytes(const uint8_t in[8]) {
        Input8 i;
        i.buttons = uint16_t(in[0] | (in[1] << 8));
        i.lx = in[2];
        i.ly = in[3];
        i.rx = in[4];
        i.ry = in[5];
        i.flags = in[6];
        i.aux = in[7];
        return i;
    }
};
static_assert(sizeof(Input8) == 8);

using InputFrame = std::array<Input8, kMaxPlayers>;

// What must match between the PCs before a session may start (handshake). The host fills it.
struct Manifest {
    uint32_t game_version = 0;      // e.g. 102 for v1.02
    uint64_t build_id = 0;          // fork build word (settings that change determinism folded in)
    uint64_t region_list_hash = 0;  // hash of the fight-state region list file
    uint64_t settings_hash = 0;     // match settings (stage, characters, rules, seed ...)
    // Floating-point determinism self-test, computed by the host at session start: a hash of rcpps/rsqrtps (and any other
    // approximate instruction the game uses) over a fixed input vector set, and the MXCSR value the gameplay thread runs with.
    // Compared separately so a mismatch can be reported as "this PC computes floats differently", not as a version problem.
    uint64_t float_digest = 0;
    uint32_t mxcsr = 0;
    uint64_t Hash() const;          // everything except float_digest / mxcsr
};

// ---- Requests: the host executes them in order, then returns. ----
enum class RequestKind : uint8_t {
    Save,     // copy the current state (= state at the start of `frame`) into `slot`
    Load,     // restore `slot`; the current state becomes the state at the start of `frame`
    Advance,  // simulate frame `frame` with `inputs` (resim = re-run: skip GPU submits, presents and audio starts)
    Checksum, // hash the current state (= after frame `frame`) and call SetChecksum(frame, value, regions)
};

struct Request {
    RequestKind kind = RequestKind::Advance;
    bool resim = false;
    uint8_t num_players = 0;
    int slot = -1;
    Frame frame = kNoFrame;
    InputFrame inputs{};
};

// ---- Events the host should show or log. ----
enum class EventKind : uint8_t {
    Synchronized,    // handshake done, frame 0 may run
    PeerInterrupted, // no packet from `peer` for interrupt_ms
    PeerResumed,
    PlayerLeft,      // `player`'s input is neutral from `frame` on (agreed by all remaining PCs)
    SessionEnded,    // `reason`
    DelayChanged,    // input delay is `value` frames from `frame` on
    Desync,          // first diverging checksum frame `frame` vs `peer`; local/remote values; `region` = first region that differs
    SyncTestMismatch,// synctest: re-run of `frame` gave a different checksum than the first pass (or the reference)
};

enum class EndReason : uint8_t {
    None,
    VersionMismatch,
    ManifestMismatch,
    ConfigMismatch,
    DeterminismMismatch, // float self-test digest or MXCSR differ between the PCs
    HandshakeTimeout,
    AllPeersLeft,
    LocalLeave,
    Internal,
};

struct Event {
    EventKind kind = EventKind::Synchronized;
    EndReason reason = EndReason::None;
    int peer = -1;
    int player = -1;
    Frame frame = kNoFrame;
    int value = 0;
    bool exact = true;          // Desync: frame is exactly the first diverging checksum frame
    uint64_t local_value = 0;
    uint64_t remote_value = 0;
    int region = -1;            // first differing region index, -1 if no region data / all equal
    int region_count = 0;
    std::array<uint64_t, kMaxRegions> local_regions{};
    std::array<uint64_t, kMaxRegions> remote_regions{};
};

const char* ToString(EventKind k);
const char* ToString(EndReason r);

} // namespace JStars::Netcore
