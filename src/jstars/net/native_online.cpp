// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// native_online.cpp -- see native_online.h. Ported in part from the owner's earlier project (jsp_net_native_fight).

#include "jstars/net/native_online.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>

#include "jstars/net/native_addresses.h"

namespace JStars::Net::NativeOnline {

namespace {

constexpr float kDeadzone = 0.25f;  // [pad obj+0x84], constructor 0x34ef49
constexpr float kDirection = 0.5f;  // [pad obj+0x8c], set again by the fight controller at 0x84939

struct Bit {
    uint16_t ps4;
    uint32_t game;
};
// 0x34f5e0: PS4 buttons -> game bits (research/PAD_FIELDS_USED.md). The touch pad click (0x100000 -> 0x1000000) is
// not part of Input8 (kept local by the glue).
constexpr Bit kBits[] = {
    {0x0010, 0x1},      {0x0040, 0x2},      {0x0080, 0x4},      {0x0020, 0x8},       // d-pad up down left right
    {0x1000, 0x10},     {0x2000, 0x20},     {0x4000, 0x40},     {0x8000, 0x80},      // triangle circle cross square
    {0x0400, 0x100},    {0x0800, 0x200},    {0x0100, 0x400},    {0x0200, 0x800},     // L1 R1 L2 R2
    {0x0002, 0x100000}, {0x0004, 0x200000}, {0x0008, 0x400000},                      // L3 R3 OPTIONS
};

uint32_t DirBits(float x, float y, uint32_t up) {
    uint32_t b = 0;
    if (y < -kDirection)
        b |= up;        // up (stick byte 0 = up)
    if (y > kDirection)
        b |= up << 1;   // down
    if (x < -kDirection)
        b |= up << 2;   // left
    if (x > kDirection)
        b |= up << 3;   // right
    return b;
}

void Put32(uint8_t* p, uint32_t v) {
    std::memcpy(p, &v, 4); // little-endian guest
}
uint32_t Get32(const uint8_t* p) {
    uint32_t v = 0;
    std::memcpy(&v, p, 4);
    return v;
}

} // namespace

bool SettingOn(const char* v) {
    return v != nullptr && v[0] == '1';
}

bool Enabled() {
    static const bool on = SettingOn(std::getenv(kEnvVar));
    return on;
}

std::string ConfigWord(const char* setting_value) {
    return SettingOn(setting_value) ? std::to_string(NativeAddr::kTableVersion) : std::string();
}

void StickAxes(uint8_t bx, uint8_t by, float* x, float* y) {
    const float vx = float(bx) / 255.0f * 2.0f - 1.0f;
    const float vy = float(by) / 255.0f * 2.0f - 1.0f;
    const float m = std::sqrt(vx * vx + vy * vy);
    const float mm = std::min(m, 1.0f);
    if (mm <= kDeadzone || m <= 0.0f) {
        *x = 0.0f;
        *y = 0.0f;
        return;
    }
    const float k = ((mm - kDeadzone) / (1.0f - kDeadzone)) / m;
    *x = vx * k;
    *y = vy * k;
}

uint8_t QuantiseAxis(float f) {
    f = std::clamp(f, -1.0f, 1.0f);
    const float q = (f + 1.0f) / (2.0f / 255.0f);
    if (!(q > 0.0f))
        return 0;
    if (q >= 255.0f)
        return 255;
    return uint8_t(q); // trunc
}

uint32_t GameButtons(const Netcore::Input8& in) {
    uint32_t g = 0;
    for (const Bit& b : kBits)
        if (in.buttons & b.ps4)
            g |= b.game;
    float x = 0, y = 0;
    StickAxes(in.lx, in.ly, &x, &y);
    g |= DirBits(x, y, 0x1000);
    StickAxes(in.rx, in.ry, &x, &y);
    g |= DirBits(x, y, 0x10000);
    return g;
}

CommandTable DefaultCommandTable() {
    CommandTable t;
    t.known = true;
    for (int i = 0; i < kActions; ++i)
        t.mask[size_t(i)] = NativeAddr::kDefaultCommandMasks[i];
    return t;
}

RecordLayout DefaultLayout() {
    RecordLayout l;
    l.stride = NativeAddr::kSlotStride;
    l.buttons = NativeAddr::kRecButtons;
    l.sticks = NativeAddr::kRecSticks;
    l.flags = NativeAddr::kRecFlagsKnown ? NativeAddr::kRecFlags : -1;
    l.flags_value = NativeAddr::kRecFlagsValue;
    l.prev = NativeAddr::kRecPrev;
    l.pressed = NativeAddr::kRecPressed;
    return l;
}

uint32_t Command(const CommandTable& t, uint32_t game_bits) {
    uint32_t c = 0;
    for (int i = 0; i < kActions; ++i) {
        const uint32_t m = t.mask[size_t(i)];
        if (m == 0)
            continue;
        if ((game_bits & m) == m)
            c |= 1u << i;
    }
    if (game_bits & 0xf000u)
        c |= 0x100000u;
    return c;
}

bool EncodeRecord(const RecordLayout& l, const CommandTable& t, const Netcore::Input8& in, uint8_t* rec) {
    if (!t.known)
        return false;
    const uint32_t cur = Command(t, GameButtons(in));
    const uint32_t old_prev = l.prev >= 0 ? Get32(rec + l.prev) : 0;
    if (l.buttons >= 0)
        Put32(rec + l.buttons, cur);
    if (l.sticks >= 0) {
        float x = 0, y = 0;
        StickAxes(in.lx, in.ly, &x, &y);
        rec[l.sticks + 0] = QuantiseAxis(x);
        rec[l.sticks + 1] = QuantiseAxis(-y);
        StickAxes(in.rx, in.ry, &x, &y);
        if (t.invert_rx)
            x = -x;
        if (t.invert_ry)
            y = -y;
        rec[l.sticks + 2] = QuantiseAxis(x);
        rec[l.sticks + 3] = QuantiseAxis(-y);
    }
    if (l.flags >= 0)
        Put32(rec + l.flags, l.flags_value);
    // The game's pad take after a successful pop: [rec+0xC] = cur; [rec+0x10] = cur & ~old [rec+0xC].
    if (l.pressed >= 0)
        Put32(rec + l.pressed, cur & ~old_prev);
    if (l.prev >= 0)
        Put32(rec + l.prev, cur);
    return true;
}

SlotMap MapSlots(const PlayerTable& t, int me, int local_player, int num_players) {
    SlotMap m;
    if (num_players != 2) {
        m.why = "only 2-player online battles are mapped (" + std::to_string(num_players) + " players)";
        return m;
    }
    if (local_player < 0 || local_player >= num_players) {
        m.why = "no local session player";
        return m;
    }
    if (me < 0 || me >= kPlayers) {
        m.why = "me unknown (" + std::to_string(me) + ")";
        return m;
    }
    uint32_t used = 0;
    for (int i = 0; i < kPlayers; ++i) {
        const int32_t s = t.net[size_t(i)];
        if (s < 0)
            continue;
        if (s >= kSlots) {
            m.why = "battle player " + std::to_string(i) + " has net slot " + std::to_string(s) + " (records: 4)";
            return m;
        }
        if (used & (1u << s)) {
            m.why = "net slot " + std::to_string(s) + " used twice";
            return m;
        }
        used |= 1u << s;
    }
    const int32_t mine = t.net[size_t(me)];
    if (mine < 0) {
        m.why = "me (battle player " + std::to_string(me) + ") has no net slot";
        return m;
    }
    int other = -1, others = 0;
    for (int i = 0; i < kPlayers; ++i) {
        if (i != me && t.net[size_t(i)] >= 0) {
            other = t.net[size_t(i)];
            ++others;
        }
    }
    if (others != 1) {
        m.why = std::to_string(others) + " other human fighters (want 1)";
        return m;
    }
    m.my_net = mine;
    m.slot_of_player[size_t(local_player)] = int8_t(mine);
    m.slot_of_player[size_t(1 - local_player)] = int8_t(other);
    m.ok = true;
    return m;
}

bool TwoPadSink::PadRead(int read_player, const Netcore::InputFrame& in, Netcore::Input8* out) const {
    if (read_player != 0 && read_player != 1)
        return false;
    *out = in[size_t(read_player)];
    return true;
}

SlotBufferSink::SlotBufferSink(SlotBufferConfig cfg, GuestMem mem, int local_player, int num_players,
                               const SlotMap& map)
    : cfg_(cfg), mem_(std::move(mem)), local_player_(local_player), num_players_(num_players), map_(map) {}

bool Active(const Netcore::Input8& in) {
    if (in.buttons != 0)
        return true;
    float x = 0, y = 0;
    StickAxes(in.lx, in.ly, &x, &y);
    if (x != 0 || y != 0)
        return true;
    StickAxes(in.rx, in.ry, &x, &y);
    return x != 0 || y != 0;
}

void SlotBufferSink::OnFrame(Netcore::Frame, const Netcore::InputFrame& in) {
    ++stats_.frames;
    if (cfg_.base == 0 || !map_.ok || !mem_.read || !mem_.write)
        return;
    const uint32_t stride = cfg_.layout.stride;
    uint8_t rec[64];
    if (stride == 0 || stride > sizeof rec)
        return;
    const bool local_active = local_player_ >= 0 && local_player_ < Netcore::kMaxPlayers &&
                              Active(in[size_t(local_player_)]);
    if (local_active)
        ++stats_.local_active;
    for (int p = 0; p < num_players_ && p < Netcore::kMaxPlayers; ++p) {
        const int s = map_.slot_of_player[size_t(p)];
        if (s < 0 || s >= kSlots || uint32_t(s) >= cfg_.count)
            continue;
        const uint64_t a = cfg_.base + uint64_t(s) * stride;
        if (!mem_.read(a, rec, stride)) {
            ++stats_.failed;
            continue;
        }
        if (!EncodeRecord(cfg_.layout, cfg_.tables[size_t(s)], in[size_t(p)], rec)) {
            ++stats_.no_table;
            continue;
        }
        if (!mem_.write(a, rec, stride)) {
            ++stats_.failed;
            continue;
        }
        ++stats_.writes;
        if (p == local_player_ && local_active && s < kSlots)
            ++stats_.local_to_slot[size_t(s)];
    }
}

bool SlotBufferSink::PadRead(int read_player, const Netcore::InputFrame& in, Netcore::Input8* out) const {
    if (read_player == 0 && local_player_ >= 0 && local_player_ < Netcore::kMaxPlayers) {
        *out = in[size_t(local_player_)];
        return true;
    }
    *out = Netcore::Input8::Neutral(); // flags 0: disconnected (a second local pad drives nothing)
    return true;
}

const char* ToString(Own o) {
    switch (o) {
    case Own::Ok:
        return "ok";
    case Own::Swapped:
        return "SWAPPED";
    case Own::Unknown:
        return "unknown";
    }
    return "?";
}

OwnVerdict CheckOwnership(const OwnFacts& f) {
    OwnVerdict v;
    std::string why;
    const bool lp_ok = f.local_player >= 0 && f.local_player < Netcore::kMaxPlayers;
    v.slot = lp_ok && f.map.ok ? f.map.slot_of_player[size_t(f.local_player)] : -1;
    int holders = 0;
    for (int i = 0; i < kPlayers; ++i) {
        if (v.slot >= 0 && f.table.net[size_t(i)] == v.slot) {
            v.fighter = i;
            ++holders;
        }
    }
    const bool view_known = f.view >= 0;
    const int drawn = view_known ? f.view : f.me;
    uint64_t elsewhere = 0;
    for (int s = 0; s < kSlots; ++s)
        if (s != v.slot)
            elsewhere += f.local_to_slot[size_t(s)];
    if (!lp_ok || !f.map.ok) {
        v.own = Own::Unknown;
        why = f.map.ok ? "no local player" : "no slot map: " + f.map.why;
    } else if (f.me < 0) {
        v.own = Own::Unknown;
        why = "me unknown";
    } else if (holders != 1) {
        v.own = Own::Unknown;
        why = std::to_string(holders) + " fighters on slot " + std::to_string(v.slot);
    } else if (v.fighter != f.me) {
        v.own = Own::Swapped;
        why = "the pad's slot drives fighter " + std::to_string(v.fighter) + ", not me";
    } else if (drawn != f.me) {
        v.own = Own::Swapped;
        why = "the drawn view is fighter " + std::to_string(drawn) + ", not me";
    } else if (elsewhere != 0) {
        v.own = Own::Swapped;
        why = std::to_string(elsewhere) + " local inputs went to another slot";
    } else {
        v.own = Own::Ok;
        why = f.local_active == 0 ? "no local input yet" : std::to_string(f.local_active) + " local inputs, all there";
    }
    v.line = "ownership: pad 1 -> player " + std::to_string(f.local_player + 1) + " -> slot " +
             std::to_string(v.slot) + " -> fighter " + std::to_string(v.fighter) + " (me " + std::to_string(f.me) +
             ", view " + (view_known ? std::to_string(f.view) : std::string("= me, view address not found yet")) +
             "): " + ToString(v.own) + " (" + why + ")";
    return v;
}

bool SceneGate::Update(uint32_t battle_kind, uint64_t scene_key) {
    if (scene_key != 0) {
        seen_scene_ = true;
        in_ = false;
        return in_;
    }
    in_ = seen_scene_ && battle_kind == NativeAddr::kBattleKindOnline;
    return in_;
}

} // namespace JStars::Net::NativeOnline
