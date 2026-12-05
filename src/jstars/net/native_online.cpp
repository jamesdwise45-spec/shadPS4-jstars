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

} // namespace

bool SettingOn(const char* v) {
    return v != nullptr && v[0] == '1' && v[1] == '\0';
}

bool Enabled() {
    static const bool on = SettingOn(std::getenv(kEnvVar));
    return on;
}

int MeSetting(const char* v, int dflt) {
    if (v == nullptr || v[0] == '\0') {
        return dflt;
    }
    if ((v[0] == '0' || v[0] == '1') && v[1] == '\0') {
        return v[0] - '0';
    }
    return dflt; // anything else (old "alt"): the default, as the solo screen does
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

Netcore::Input8 SenderInput(Netcore::Input8 in, uint32_t camera_options) {
    if (camera_options & 1u)
        in.rx = uint8_t(255 - in.rx);
    if (camera_options & 2u)
        in.ry = uint8_t(255 - in.ry);
    return in;
}

std::vector<Controller> FindControllers(const GuestMem& mem, uint64_t eboot) {
    std::vector<Controller> out;
    if (!mem.read || eboot == 0)
        return out;
    const auto q = [&](uint64_t a) {
        uint64_t v = 0;
        return a != 0 && mem.read(a, &v, sizeof v) ? v : 0;
    };
    const uint64_t battle = q(eboot + NativeAddr::kBattle);
    if (battle == 0)
        return out;
    for (uint32_t k = 0; k < NativeAddr::kFighterRootCount; ++k) {
        const uint64_t root = q(battle + NativeAddr::kFighterRoots + 8ull * k);
        if (root == 0)
            continue;
        for (uint32_t off = NativeAddr::kRootScanLo; off <= NativeAddr::kRootScanHi; off += 8) {
            const uint64_t comp = q(root + off);
            if (comp == 0)
                continue;
            const uint64_t vt = q(comp);
            if (vt != eboot + NativeAddr::kInputVptrA && vt != eboot + NativeAddr::kInputVptrB)
                continue;
            Controller c;
            c.ctrl = comp + NativeAddr::kCtrl;
            mem.read(c.ctrl + NativeAddr::kCtrlPlayer, &c.player, 4);
            mem.read(c.ctrl + NativeAddr::kCtrlSource, &c.source, 4);
            mem.read(c.ctrl + NativeAddr::kCtrlCamera, &c.camera, 4);
            if (!mem.read(c.ctrl + NativeAddr::kCtrlPort, &c.port, 4)) {
                c.port = -1;
            }
            bool dup = false;
            for (const auto& o : out)
                dup = dup || o.ctrl == c.ctrl;
            if (!dup)
                out.push_back(c);
            break;
        }
    }
    return out;
}

bool SourcesOk(const PlayerTable& t, const std::vector<Controller>& cs, std::string* why) {
    for (int i = 0; i < kPlayers; ++i) {
        if (t.net[size_t(i)] < 0)
            continue;
        const Controller* c = nullptr;
        for (const auto& x : cs)
            if (x.player == i)
                c = &x;
        if (c == nullptr) {
            *why = "human fighter " + std::to_string(i) + " has no controller found";
            return false;
        }
        if (c->source != NativeAddr::kSourceOnline) {
            *why = "human fighter " + std::to_string(i) + " is on source type " + std::to_string(c->source) +
                   " (want 2, online records)";
            return false;
        }
    }
    return true;
}

uint32_t MyCamera(const std::vector<Controller>& cs, int me) {
    for (const auto& c : cs)
        if (c.player == me)
            return c.camera;
    return 0;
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

bool EncodeRecord(const RecordLayout& l, const CommandTable& t, const Netcore::Input8& in, uint32_t old_prev,
                  uint8_t* rec) {
    if (!t.known)
        return false;
    const uint32_t cur = Command(t, GameButtons(in));
    if (l.buttons >= 0)
        Put32(rec + l.buttons, cur);
    if (l.sticks >= 0) {
        float x = 0, y = 0;
        StickAxes(in.lx, in.ly, &x, &y);
        rec[l.sticks + 0] = QuantiseAxis(x);
        rec[l.sticks + 1] = QuantiseAxis(-y);
        StickAxes(in.rx, in.ry, &x, &y);
        rec[l.sticks + 2] = QuantiseAxis(x);
        rec[l.sticks + 3] = QuantiseAxis(-y);
    }
    if (l.flags >= 0)
        Put32(rec + l.flags, l.flags_value);
    // The game's pad take after a successful pop: [rec+0xC] = cur; [rec+0x10] = cur & ~(the previous take's cur).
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

void SlotBufferSink::OnFrame(Netcore::Frame frame, const Netcore::InputFrame& in) {
    ++stats_.frames;
    const bool first_run = newest_ == Netcore::kNoFrame || frame > newest_;
    if (first_run) {
        ++stats_.first_runs;
        newest_ = frame;
    }
    // the edge base: this player's input of frame - 1 as it last ran (a re-run after a rewind replays frame - 1 first,
    // so a corrected input replaces the mispredicted one); none known (the first frame) = no button held
    const size_t prev_k = size_t(uint32_t(frame - 1) % kRing);
    const bool have_prev = frame >= 1 && ring_frame_[prev_k] == frame - 1;
    const Netcore::InputFrame prev_in = have_prev ? ring_in_[prev_k] : Netcore::InputFrame{};
    const size_t k = size_t(uint32_t(frame) % kRing);
    ring_frame_[k] = frame;
    ring_in_[k] = in;
    if (cfg_.base == 0 || !map_.ok || !mem_.read || !mem_.write)
        return;
    if (cfg_.mode_obj != 0) {
        uint64_t vt = 0;
        if (!mem_.read(cfg_.mode_obj, &vt, sizeof vt) || vt != cfg_.mode_vptr) {
            ++stats_.stale_mode;
            return;
        }
    }
    const uint32_t stride = cfg_.layout.stride;
    uint8_t rec[64];
    if (stride == 0 || stride > sizeof rec)
        return;
    const bool local_active = first_run && local_player_ >= 0 && local_player_ < Netcore::kMaxPlayers &&
                              Active(in[size_t(local_player_)]);
    if (local_active)
        ++stats_.local_active;
    for (int p = 0; p < num_players_ && p < Netcore::kMaxPlayers; ++p) {
        const int s = map_.slot_of_player[size_t(p)];
        if (s < 0 || s >= kSlots || uint32_t(s) >= cfg_.count)
            continue;
        const CommandTable& t = cfg_.tables[size_t(s)];
        const uint64_t a = cfg_.base + uint64_t(s) * stride;
        if (!mem_.read(a, rec, stride)) {
            ++stats_.failed;
            continue;
        }
        const uint32_t prev = have_prev && t.known ? Command(t, GameButtons(prev_in[size_t(p)])) : 0;
        if (!EncodeRecord(cfg_.layout, t, in[size_t(p)], prev, rec)) {
            ++stats_.no_table;
            continue;
        }
        if (!mem_.write(a, rec, stride)) {
            ++stats_.failed;
            continue;
        }
        ++stats_.writes;
        if (p == local_player_ && local_active)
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
    uint64_t elsewhere = 0;
    for (int s = 0; s < kSlots; ++s)
        if (s != v.slot)
            elsewhere += f.local_to_slot[size_t(s)];
    // Swaps are checked before unknowns: a proven swap is reported even while another fact is still missing.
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
    } else if (f.my_member >= 0 && f.table.member[size_t(f.me)] != f.my_member) {
        v.own = Own::Swapped;
        why = "me (fighter " + std::to_string(f.me) + ") is member " + std::to_string(f.table.member[size_t(f.me)]) +
              ", this PC is member " + std::to_string(f.my_member);
    } else if (f.me_net_now >= 0 && f.me_net_now != v.slot) {
        v.own = Own::Swapped;
        why = "me's controller now reads slot " + std::to_string(f.me_net_now);
    } else if (f.view >= 0 && f.view != f.me) {
        v.own = Own::Swapped;
        why = "the drawn view is fighter " + std::to_string(f.view) + ", not me";
    } else if (elsewhere != 0) {
        v.own = Own::Swapped;
        why = std::to_string(elsewhere) + " local inputs went to another slot";
    } else if (f.me_source >= 0 && f.me_source != 2) {
        v.own = Own::Swapped;
        why = "me's controller is on source type " + std::to_string(f.me_source) + ", not the online records";
    } else if (f.me_source < 0) {
        v.own = Own::Unknown;
        why = "me's controller not found";
    } else if (f.view < 0) {
        v.own = Own::Unknown;
        why = "slot and controller ok; the drawn-view address is not known yet";
    } else {
        v.own = Own::Ok;
        why = f.local_active == 0 ? "no local input yet" : std::to_string(f.local_active) + " local inputs, all there";
    }
    v.line = "ownership: pad 1 -> player " + std::to_string(f.local_player + 1) + " -> slot " +
             std::to_string(v.slot) + " -> fighter " + std::to_string(v.fighter) + " (me " + std::to_string(f.me) +
             ", me's controller source " + std::to_string(f.me_source) + ", view " +
             (f.view >= 0 ? std::to_string(f.view) : std::string("unknown")) + "): " + ToString(v.own) + " (" + why +
             ")";
    return v;
}

bool SceneGate::Update(uint32_t battle_kind, uint64_t scene_key) {
    return UpdateFight(battle_kind == NativeAddr::kBattleKindOnline, scene_key);
}

bool SceneGate::UpdateFight(bool fight, uint64_t scene_key) {
    if (scene_key != 0) {
        seen_scene_ = true;
        in_ = false;
        return in_;
    }
    in_ = seen_scene_ && fight;
    return in_;
}

// ---- single view ---------------------------------------------------------------------------------------------------

std::vector<SoloRange> SoloRanges(uint64_t two_views, uint64_t view_word_a, uint64_t view_words) {
    std::vector<SoloRange> out;
    if (two_views != 0) {
        out.push_back({"two-views flag", two_views, NativeAddr::kTwoViewsSize});
    }
    if (view_word_a != 0) {
        out.push_back({"view list copy", view_word_a, NativeAddr::kViewWordASize});
    }
    if (view_words != 0) {
        out.push_back({"view words+me", view_words, NativeAddr::kViewWordsSize});
    }
    std::sort(out.begin(), out.end(), [](const SoloRange& a, const SoloRange& b) { return a.addr < b.addr; });
    return out;
}

OwnVerdict CheckSolo(const SoloFacts& f) {
    OwnVerdict v;
    std::string why;
    const bool lp_ok = f.local_player >= 0 && f.local_player < Netcore::kMaxPlayers;
    v.fighter = f.fighter;
    const auto s = [](int x) { return std::to_string(x); };
    // Swaps are checked before unknowns: a proven swap is reported even while another fact is still missing.
    if (lp_ok && f.reader >= 0 && f.reader != f.local_player) {
        v.own = Own::Swapped;
        why = "this PC's input is injected as pad read " + s(f.reader) + ", not " + s(f.local_player);
    } else if (lp_ok && f.me_setting >= 0 && f.me_setting != f.local_player) {
        v.own = Own::Swapped;
        why = "the solo screen draws player " + s(f.me_setting) + " (NATIVE_ME), this PC is session player " +
              s(f.local_player);
    } else if (f.fighter_source >= 0 && f.fighter_source != NativeAddr::kSourcePad) {
        v.own = Own::Swapped;
        why = "fighter " + s(f.fighter) + " is on source type " + s(f.fighter_source) + ", not the pad";
    } else if (f.reader >= 0 && f.fighter_port >= 0 && f.fighter_port != f.reader) {
        v.own = Own::Swapped;
        why = "team " + s(f.reader) + " fighter " + s(f.fighter) + " reads pad port " + s(f.fighter_port) +
              ", this PC's input is on port " + s(f.reader);
    } else if (f.port_fighter >= 0 && f.fighter >= 0 && f.port_fighter != f.fighter) {
        v.own = Own::Swapped;
        why = "pad port " + s(f.reader) + " drives fighter " + s(f.port_fighter) + ", not " + s(f.fighter);
    } else if (f.two_views == 0 && f.view0 >= 0 && f.port_fighter >= 0 && f.view0 != f.port_fighter) {
        v.own = Own::Swapped;
        why = "the drawn view is fighter " + s(f.view0) + ", pad port " + s(f.reader) + " drives " +
              s(f.port_fighter);
    } else if (f.two_views == 0 && f.view0 >= 0 && f.fighter >= 0 && f.view0 != f.fighter) {
        v.own = Own::Swapped;
        why = "the drawn view is fighter " + s(f.view0) + ", not " + s(f.fighter);
    } else if (!lp_ok || f.reader < 0) {
        v.own = Own::Unknown;
        why = !lp_ok ? "no local player" : "pad read unknown";
    } else if (f.me_setting < 0) {
        v.own = Own::Unknown;
        why = "the solo screen's player is unknown";
    } else if (f.fighter < 0) {
        v.own = Own::Unknown;
        why = "no human fighter on team " + s(f.reader);
    } else if (f.fighter_source < 0) {
        v.own = Own::Unknown;
        why = "no fighter controller for player " + s(f.fighter);
    } else if (f.fighter_port < 0) {
        v.own = Own::Unknown;
        why = "fighter " + s(f.fighter) + "'s pad port not read";
    } else if (f.port_fighter < 0) {
        v.own = Own::Unknown;
        why = f.port_fighter == -1 ? "no pad controller on port " + s(f.reader) : "pad ports not read";
    } else if (f.two_views < 0) {
        v.own = Own::Unknown;
        why = "two-views flag not read";
    } else if (f.two_views != 0) {
        v.own = Own::Unknown;
        why = "two views drawn (solo screen not on)";
    } else if (f.view0 < 0) {
        v.own = Own::Unknown;
        why = "drawn view not read";
    } else {
        v.own = Own::Ok;
    }
    const auto n = [](int x) { return x < 0 ? std::string("?") : std::to_string(x); };
    v.line = "ownership: pad 1 -> session player " + n(f.local_player) + " (ME " + n(f.me_setting) + ") -> pad read " +
             n(f.reader) + " -> team " + n(f.reader) + " fighter " + n(f.fighter) + " (source " +
             n(f.fighter_source) + ", port " + n(f.fighter_port) + ") -> port " + n(f.reader) + " drives " +
             n(f.port_fighter) + " -> drawn " + (f.two_views == 0 ? n(f.view0) : std::string("?")) +
             " (two views " + n(f.two_views) + ", me " + n(f.me) + "): ";
    v.line += v.own == Own::Ok        ? std::string("ok")
              : v.own == Own::Swapped ? "SWAPPED (" + why + ")"
                                      : "FAILED unknown (" + why + ")";
    return v;
}

} // namespace JStars::Net::NativeOnline
