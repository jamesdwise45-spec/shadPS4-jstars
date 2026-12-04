// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// pad_script_core.h -- the pure part of the pad script (jstars/pad_script.h): times, FRAMEZERO segments and their
// gates. Standard library only, so host tests drive it (jstars/tests/pad_script_core_test.cpp).
//
// Segments. Every non-comment "<t> FRAMEZERO [gate]" line opens a segment. A frame time (f<N>) counts gameplay frames
// since the zero of the segment opened by the last FRAMEZERO line above it (lines above the first FRAMEZERO belong to
// segment 0, as before). A FRAMEZERO line's own time belongs to the segment above it, so
//     0 FRAMEZERO now                  segment 0: frame 0 = first pad read
//     f40 1 1 CROSS                    40 frames after that
//     f60 FRAMEZERO quiet 30           armed 60 frames into segment 0 ...
//     f15 6 1 DOWN                     ... 15 frames after segment 1's gate fired
// A frame-timed step of a segment is dropped once a later segment has fired (its screen is gone), so a gate that
// fires early never lets old presses land on the next screen. Marks always fire. Seconds times stay wall-clock and
// belong to no segment. A script with one FRAMEZERO behaves exactly as before.
//
// Gates (words after FRAMEZERO; the line's time arms the gate, the gate sets the zero):
//   (none)                      zero when the line's time is reached; JSTARS_ZERO_WATCH turns it into a watch (old rule)
//   now                         zero when the line's time is reached, even with JSTARS_ZERO_WATCH set
//   quiet <Q>                   a load finished: at least one guest file read since arming, then Q boundaries with none;
//                               zero = that boundary
//   when <spec> <type> <op> <v> a guest value (M0 spec, e.g. eboot+0x7f1bd0->0xf0; type u8|u16|u32|s32|f32;
//                               op == != < > <= >=) matches at a boundary; zero = the next boundary (as ZERO_WATCH)
//   fight                       "when" on the fight timer's elapsed-frame counter >= 1 (FIGHT_STATE_MAP.md section 6):
//                               zero = fight frame 0, a game event identical on both netplay copies
//   screen <name>               the menu probe (net/menu_probe.h: title press save menu fb charsel) reads that screen
//                               and it takes input; zero = the next boundary. (A "when" whose spec starts "screen:".)
// Types: u8 u16 u32 s32 f32, and eoff (a u64 pointer as an offset into eboot.bin, e.g. a vtable).
// Any gate may end with "max <N>": after N boundaries armed it fires anyway and logs a timeout (the run goes on and the
// MARK shots show where it went wrong, instead of a silent stall to the runner's timeout).
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace JStars::PadScript::Core {

// A time is seconds since the first pad read ("12.5"), or gameplay frames since a segment's zero ("f120").
struct Time {
    double value = 0;
    bool frames = false;
};
bool ParseTime(const std::string& text, Time* out);

enum class GateKind : std::uint8_t { Plain, Now, Quiet, When };

// The fight timer's elapsed-frame counter (status of the battle timer object), v1.02.
inline constexpr const char* kFightSpec = "eboot+0x7f1bd0->0xf0->0x10->0x10->0x188->0x80->0x30";
// "screen <name>" gates: When on the pseudo spec "screen:<name>" (the glue asks the menu probe).
inline constexpr const char* kScreenSpecPrefix = "screen:";

struct Gate {
    GateKind kind = GateKind::Plain;
    int quiet = 0;                 // Quiet: boundaries without a file read
    std::string spec, type, op;    // When
    double value = 0;              // When
    std::int64_t max_wait = -1;    // boundaries armed before firing anyway; -1 = wait forever
    std::string Describe() const;
};
// `words`: everything after "FRAMEZERO" on the line. False (and *error) on a malformed gate.
bool ParseGate(const std::vector<std::string>& words, Gate* out, std::string* error);
bool Compare(double v, const std::string& op, double value);

struct Segment {
    Gate gate;
    bool armed = false;
    bool fired = false;
    bool timed_out = false;
    std::uint64_t armed_frame = 0;
    std::uint64_t zero = 0;
    // Quiet tracking
    std::uint64_t last_reads = 0;
    std::uint64_t last_read_frame = 0;
    bool read_seen = false;
};

enum class GateResult { Wait, Fired, TimedOut };

// The FRAMEZERO line's time was reached at boundary `frame`; `reads` = guest file reads so far. Now gates (and Plain,
// which the glue routes to the old watch when JSTARS_ZERO_WATCH is set) fire here.
GateResult Arm(Segment& s, std::uint64_t frame, std::uint64_t reads);
// One boundary while armed and not fired. `watched`: the When value, if its spec resolved this boundary.
GateResult Poll(Segment& s, std::uint64_t frame, std::uint64_t reads, std::optional<double> watched);

// Frames since segment `index` fired, or nullopt (not fired yet, or the clock is before its zero).
std::optional<std::uint64_t> FramesSince(const std::vector<Segment>& segs, int index, std::uint64_t frame);
// True once a segment after `index` has fired.
bool Superseded(const std::vector<Segment>& segs, int index);

// Load-time binding of frame times to segments.
struct Binder {
    int current = -1;
    int Bind() const { return current < 0 ? 0 : current; } // segment of a frame time on this line
    int Open() { return ++current; }                        // a FRAMEZERO line opens the next segment
};

} // namespace JStars::PadScript::Core
