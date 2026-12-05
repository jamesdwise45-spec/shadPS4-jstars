// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// native_online_test.cpp -- native Online Battle support (native_online.h): the setting and its handshake word (per-PC
// values never in the config text), the game-bit translation, deadzone and quantisation, the command conversion, the
// record writer (edges as the game's pad take makes them), the slot map, both input sinks over fake guest memory (two
// PCs with different `me` write identical records), the ownership check (ok, swapped slot, swapped view, inputs to
// another slot, unknown) and the online battle scene gate.

#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#include "jstars/net/native_addresses.h"
#include "jstars/net/native_online.h"
#include "jstars/net/netplay_profile.h"
#include "jstars/netcore/tests/check.h"

using namespace JStars::Net;
using namespace JStars::Net::NativeOnline;
using JStars::Netcore::Input8;
using JStars::Netcore::InputFrame;

namespace {

uint32_t Get32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

Input8 Pad(uint16_t buttons, uint8_t lx = 128, uint8_t ly = 128, uint8_t rx = 128, uint8_t ry = 128) {
    Input8 i;
    i.buttons = buttons;
    i.lx = lx;
    i.ly = ly;
    i.rx = rx;
    i.ry = ry;
    i.flags = JStars::Netcore::kInputFlagConnected;
    return i;
}

// A table where action i is game bit i (so the command shows the game bits 0..11 directly), plus a combo and a
// left-stick "any direction" entry.
CommandTable Identity() {
    CommandTable t;
    t.known = true;
    for (int i = 0; i < 12; ++i)
        t.mask[size_t(i)] = 1u << i;
    t.mask[14] = 0x80 | 0x200; // square + R1
    t.mask[20] = 0xf000;       // left stick any direction
    return t;
}

void TestSetting() {
    CHECK(!SettingOn(nullptr), "unset is off");
    CHECK(!SettingOn(""), "empty is off");
    CHECK(!SettingOn("0"), "0 is off");
    CHECK(SettingOn("1"), "1 is on");
    CHECK(ConfigWord("0").empty() && ConfigWord(nullptr).empty(), "no word when off");
    CHECK(ConfigWord("1") == std::to_string(NativeAddr::kTableVersion), "the word is the table version");

    // The config text: "native=<version>" only when on; host and joiner (whose me / slots differ) get the same text.
    std::map<std::string, std::string> env{{"JSTARS_NETPLAY", "host"}, {"JSTARS_NETPLAY_WINDOW", "8"}};
    auto text = [&](const std::map<std::string, std::string>& e) {
        return Profile::ConfigText(
            [&](const char* k) -> const char* {
                const auto it = e.find(k);
                return it == e.end() ? nullptr : it->second.c_str();
            },
            "base", "tb1-test", "builtin-v102-00000000");
    };
    const std::string off = text(env);
    CHECK(off.find("native=") == std::string::npos, "off: no native word (%s)", off.c_str());
    env[kEnvVar] = "1";
    const std::string host = text(env);
    CHECK(host.find("native=" + std::to_string(NativeAddr::kTableVersion)) != std::string::npos, "on: %s",
          host.c_str());
    CHECK(host != off, "the setting changes the digest");
    auto join = env;
    join["JSTARS_NETPLAY"] = "join:ABCD";
    CHECK(text(join) == host, "joiner text equals host text (no per-PC value)");
    CHECK(Profile::Fnv64(text(join)) == Profile::Fnv64(host), "same digest");
}

void TestTranslation() {
    CHECK(GameButtons(Pad(0)) == 0, "neutral");
    struct {
        uint16_t ps4;
        uint32_t game;
    } m[] = {{0x10, 0x1},    {0x40, 0x2},    {0x80, 0x4},     {0x20, 0x8},      {0x1000, 0x10},
             {0x2000, 0x20}, {0x4000, 0x40}, {0x8000, 0x80},  {0x400, 0x100},   {0x800, 0x200},
             {0x100, 0x400}, {0x200, 0x800}, {0x2, 0x100000}, {0x4, 0x200000},  {0x8, 0x400000}};
    for (const auto& x : m)
        CHECK(GameButtons(Pad(x.ps4)) == x.game, "ps4 %#x -> %#x (got %#x)", x.ps4, x.game, GameButtons(Pad(x.ps4)));
    CHECK(GameButtons(Pad(0x10 | 0x4000)) == (0x1 | 0x40), "two buttons");
    // left stick: up 0x1000 down 0x2000 left 0x4000 right 0x8000; right stick << 4
    CHECK(GameButtons(Pad(0, 128, 0)) == 0x1000, "LS up");
    CHECK(GameButtons(Pad(0, 128, 255)) == 0x2000, "LS down");
    CHECK(GameButtons(Pad(0, 0, 128)) == 0x4000, "LS left");
    CHECK(GameButtons(Pad(0, 255, 128)) == 0x8000, "LS right");
    CHECK(GameButtons(Pad(0, 128, 128, 255, 0)) == (0x80000 | 0x10000), "RS up-right");
    CHECK(GameButtons(Pad(0, 150, 110)) == 0, "inside the deadzone: no direction");

    float x = 1, y = 1;
    StickAxes(128, 128, &x, &y);
    CHECK(x == 0 && y == 0, "centre is zero");
    StickAxes(150, 110, &x, &y);
    CHECK(x == 0 && y == 0, "small deflection is zero");
    StickAxes(255, 128, &x, &y);
    CHECK(x > 0.99f && x <= 1.0f && y > -0.01f && y < 0.01f, "full right %f %f", double(x), double(y));
    StickAxes(0, 0, &x, &y);
    CHECK(x < -0.70f && y < -0.70f && x * x + y * y <= 1.0001f, "corner clamped to the unit circle");
    CHECK(QuantiseAxis(0.0f) == 127, "zero -> 127 (trunc(127.5))");
    // float: (1 + 1) / (2 / 255) truncates to 254 (as 0x34350 computes it in single precision)
    CHECK(QuantiseAxis(1.0f) >= 254 && QuantiseAxis(-1.0f) == 0, "ends");
    CHECK(QuantiseAxis(2.0f) == QuantiseAxis(1.0f) && QuantiseAxis(-2.0f) == 0, "clamped to [-1, 1]");
}

void TestCommand() {
    const CommandTable t = Identity();
    CHECK(Command(t, 0) == 0, "none");
    CHECK(Command(t, 0x40) == 0x40, "cross");
    CHECK(Command(t, 0x80) == 0x80, "square alone: no combo");
    CHECK(Command(t, 0x80 | 0x200) == (0x80 | 0x200 | (1u << 14)), "square + R1 combo");
    CHECK(Command(t, 0x4000) == 0x100000, "LS left: only the stick-held bit (mask 0xf000 needs all four)");
    CommandTable none;
    CHECK(Command(none, 0x4000) == 0x100000, "empty table: only the stick-held bit");

    const RecordLayout l = DefaultLayout();
    CHECK(l.stride == 20 && l.buttons == 0 && l.sticks == 4 && l.prev == 0xC && l.pressed == 0x10, "layout");
    CHECK(l.flags == (NativeAddr::kRecFlagsKnown ? 8 : -1), "flags written only when known");
    uint8_t rec[20];
    std::memset(rec, 0xAB, sizeof rec);
    CHECK(!EncodeRecord(l, none, Pad(0x4000), rec), "unknown table: refused");
    CHECK(rec[0] == 0xAB && rec[19] == 0xAB, "refused: untouched");
    std::memset(rec, 0, sizeof rec);
    CHECK(EncodeRecord(l, t, Pad(0x4000), rec), "write");
    CHECK(Get32(rec) == 0x40 && Get32(rec + 0xC) == 0x40 && Get32(rec + 0x10) == 0x40, "first press");
    CHECK(rec[4] == 127 && rec[5] == 127 && rec[6] == 127 && rec[7] == 127, "neutral sticks");
    EncodeRecord(l, t, Pad(0x4000 | 0x2000), rec);
    CHECK(Get32(rec) == 0x60 && Get32(rec + 0x10) == 0x20, "held cross: only circle newly pressed");
    EncodeRecord(l, t, Pad(0x2000), rec);
    CHECK(Get32(rec) == 0x20 && Get32(rec + 0x10) == 0, "held circle: nothing new");
    EncodeRecord(l, t, Pad(0), rec);
    CHECK(Get32(rec) == 0 && Get32(rec + 0xC) == 0 && Get32(rec + 0x10) == 0, "released");
    // sticks: ly is negated (up = 254), rx / ry negated by the owner's camera invert options
    EncodeRecord(l, t, Pad(0, 128, 0), rec);
    CHECK(rec[5] >= 254, "ly negated: up -> %u", rec[5]);
    EncodeRecord(l, t, Pad(0, 128, 128, 255, 0), rec);
    const uint8_t rx = rec[6], ry = rec[7];
    CommandTable inv = t;
    inv.invert_rx = true;
    inv.invert_ry = true;
    EncodeRecord(l, inv, Pad(0, 128, 128, 255, 0), rec);
    CHECK(rx > 200 && ry > 200 && rec[6] < 60 && rec[7] < 60 && rx + rec[6] == 254 && ry + rec[7] == 254, "rx / ry inverted (%u %u -> %u %u)", rx, ry, rec[6],
          rec[7]);

    // the game's default masks (static read of 0x84a40..0x84b58)
    const CommandTable d = DefaultCommandTable();
    CHECK(d.known && d.mask[20] == 0xF000 && d.mask[14] == 0x280, "defaults");
    CHECK(Command(d, 0x40) == (1u << 7), "cross -> action 7 (%#x)", Command(d, 0x40));
    CHECK(Command(d, 0x80) == ((1u << 4) | (1u << 13)), "square -> actions 4, 13");
    CHECK(Command(d, 0x80 | 0x200) == ((1u << 4) | (1u << 8) | (1u << 13) | (1u << 14)), "square + R1 (%#x)",
          Command(d, 0x80 | 0x200));
    CHECK(Command(d, 0x1000) == ((1u << 0) | 0x100000), "LS up -> action 0 and the stick-held bit");
    CHECK(Command(d, GameButtons(Pad(0x8))) == (1u << 21), "OPTIONS -> action 21");
}

PlayerTable Table2(int32_t net0, int32_t net1) {
    PlayerTable t;
    t.net[0] = net0;
    t.member[0] = 1;
    t.net[1] = net1;
    t.member[1] = 2;
    return t;
}

void TestMapSlots() {
    const PlayerTable t = Table2(0, 1);
    SlotMap h = MapSlots(t, 0, 0, 2);
    CHECK(h.ok && h.slot_of_player[0] == 0 && h.slot_of_player[1] == 1 && h.my_net == 0, "host");
    SlotMap j = MapSlots(t, 1, 1, 2);
    CHECK(j.ok && j.slot_of_player[0] == 0 && j.slot_of_player[1] == 1 && j.my_net == 1, "joiner: same map");
    // net slots in placement order (the joiner's fighter on team 0 gets net slot 0): the map follows me, not the role
    const PlayerTable sw = Table2(1, 0);
    h = MapSlots(sw, 0, 0, 2);
    j = MapSlots(sw, 1, 1, 2);
    CHECK(h.ok && j.ok && h.slot_of_player[0] == 1 && j.slot_of_player[0] == 1 && h.slot_of_player[1] == 0 &&
              j.slot_of_player[1] == 0,
          "placement order: both PCs map host -> 1, joiner -> 0");
    CHECK(!MapSlots(t, -1, 0, 2).ok, "no me");
    CHECK(!MapSlots(t, 3, 0, 2).ok, "me is not a net player");
    CHECK(!MapSlots(t, 0, 0, 4).ok, "4 players not mapped yet");
    CHECK(!MapSlots(Table2(0, 0), 0, 0, 2).ok, "duplicate net slot");
    CHECK(!MapSlots(Table2(0, 5), 0, 0, 2).ok, "net slot outside the records");
    PlayerTable three = t;
    three.net[2] = 2;
    CHECK(!MapSlots(three, 0, 0, 2).ok, "two other humans");
    CHECK(!MapSlots(Table2(0, -1), 0, 0, 2).ok, "no other human");
    CHECK(!MapSlots(t, 0, 2, 2).ok, "local player outside the session");
}

// Fake guest memory: one byte map.
struct Mem {
    std::vector<uint8_t> b = std::vector<uint8_t>(0x1000, 0);
    uint64_t base = 0x10000;
    bool fail_write = false;
    GuestMem Fn() {
        GuestMem g;
        g.read = [this](uint64_t a, void* d, size_t n) {
            if (a < base || a + n > base + b.size())
                return false;
            std::memcpy(d, b.data() + (a - base), n);
            return true;
        };
        g.write = [this](uint64_t a, const void* s, size_t n) {
            if (fail_write || a < base || a + n > base + b.size())
                return false;
            std::memcpy(b.data() + (a - base), s, n);
            return true;
        };
        return g;
    }
};

SlotBufferConfig Cfg(uint64_t base) {
    SlotBufferConfig c;
    c.base = base;
    c.layout = DefaultLayout();
    for (auto& t : c.tables)
        t = Identity();
    return c;
}

void TestSinks() {
    InputFrame in{};
    in[0] = Pad(0x4000); // host: cross
    in[1] = Pad(0x2000, 255, 128); // joiner: circle + LS right
    Input8 out;
    const TwoPadSink two;
    CHECK(two.PadRead(0, in, &out) && out == in[0], "two pads: read 0 = player 1");
    CHECK(two.PadRead(1, in, &out) && out == in[1], "two pads: read 1 = player 2");
    CHECK(!two.PadRead(2, in, &out), "two pads: read 3 untouched");

    // Two PCs, placement order swapped (host fighter on net slot 1): each writes the same records.
    const PlayerTable t = Table2(1, 0);
    Mem host_mem, join_mem;
    SlotBufferSink host(Cfg(host_mem.base + 0x100), host_mem.Fn(), 0, 2, MapSlots(t, 0, 0, 2));
    SlotBufferSink join(Cfg(join_mem.base + 0x100), join_mem.Fn(), 1, 2, MapSlots(t, 1, 1, 2));
    CHECK(host.LocalSlot() == 1 && join.LocalSlot() == 0, "local slots %d %d", host.LocalSlot(), join.LocalSlot());
    for (int f = 0; f < 30; ++f) {
        InputFrame k = in;
        if (f % 7 == 3)
            k[0] = Pad(0);
        host.OnFrame(f, k);
        join.OnFrame(f, k);
        CHECK(host_mem.b == join_mem.b, "frame %d: records equal on both PCs", f);
    }
    const uint8_t* r1 = host_mem.b.data() + 0x100 + 1 * 20; // host's fighter
    const uint8_t* r0 = host_mem.b.data() + 0x100 + 0 * 20; // joiner's fighter
    CHECK(Get32(r1) == 0x40, "host's cross on slot 1 (%#x)", Get32(r1));
    CHECK((Get32(r0) & 0x20) && (Get32(r0) & 0x100000), "joiner's circle + stick on slot 0 (%#x)", Get32(r0));
    CHECK(host.GetStats().writes == 60 && host.GetStats().failed == 0, "writes");
    CHECK(host.GetStats().local_to_slot[1] > 0 && host.GetStats().local_to_slot[0] == 0, "host's inputs only to slot 1");
    CHECK(join.GetStats().local_to_slot[0] == 30 && join.GetStats().local_to_slot[1] == 0, "joiner's only to slot 0");
    CHECK(host.PadRead(0, in, &out) && out == in[0], "host pad 1 = own input");
    CHECK(join.PadRead(0, in, &out) && out == in[1], "joiner pad 1 = own input");
    CHECK(join.PadRead(1, in, &out) && out == Input8::Neutral() && out.flags == 0, "pad 2 neutral, disconnected");

    // A rewind restores the records (guest memory); re-running the same frame gives the same edges.
    const std::vector<uint8_t> saved = host_mem.b;
    host.OnFrame(30, in);
    const std::vector<uint8_t> first = host_mem.b;
    host_mem.b = saved;
    host.OnFrame(30, in);
    CHECK(host_mem.b == first, "re-run after a restore: same record");

    // No table / no base / failed write: nothing written, counted.
    SlotBufferConfig nt = Cfg(host_mem.base + 0x200);
    nt.tables[1].known = false;
    Mem m3;
    SlotBufferSink s3(nt, m3.Fn(), 0, 2, MapSlots(Table2(0, 1), 0, 0, 2));
    s3.OnFrame(0, in);
    CHECK(s3.GetStats().no_table == 1 && s3.GetStats().writes == 1, "slot 1 has no table");
    SlotBufferSink s4(Cfg(0), m3.Fn(), 0, 2, MapSlots(Table2(0, 1), 0, 0, 2));
    s4.OnFrame(0, in);
    CHECK(s4.GetStats().writes == 0 && s4.PadRead(0, in, &out) && out == in[0], "no base: pad read still served");
    Mem m5;
    m5.fail_write = true;
    SlotBufferSink s5(Cfg(m5.base), m5.Fn(), 0, 2, MapSlots(Table2(0, 1), 0, 0, 2));
    s5.OnFrame(0, in);
    CHECK(s5.GetStats().failed == 2, "failed writes counted");
    SlotBufferSink s6(Cfg(m5.base), m5.Fn(), 0, 2, MapSlots(Table2(0, 1), -1, 0, 2));
    s6.OnFrame(0, in);
    CHECK(s6.GetStats().writes == 0 && s6.GetStats().failed == 0, "no map: nothing written");
    CHECK(Active(Pad(0, 255, 128)) && !Active(Pad(0, 140, 120)) && Active(Pad(1)), "active");
}

void TestOwnership() {
    OwnFacts f;
    f.local_player = 1;
    f.me = 1;
    f.table = Table2(1, 0);
    f.map = MapSlots(f.table, f.me, f.local_player, 2);
    f.local_to_slot[0] = 12;
    f.local_active = 12;
    OwnVerdict v = CheckOwnership(f);
    CHECK(v.own == Own::Ok && v.slot == 0 && v.fighter == 1, "ok: %s", v.line.c_str());
    CHECK(v.line.find("view address not found") != std::string::npos, "says the view is assumed: %s", v.line.c_str());
    std::printf("  %s\n", v.line.c_str());

    OwnFacts sw = f; // map built from a wrong `me` (the PS3 0.7.0-test1 bug class: both PCs think they are the other)
    sw.map.slot_of_player[1] = 1;
    sw.map.slot_of_player[0] = 0;
    v = CheckOwnership(sw);
    CHECK(v.own == Own::Swapped, "slot drives another fighter: %s", v.line.c_str());

    OwnFacts view = f;
    view.view = 0;
    v = CheckOwnership(view);
    CHECK(v.own == Own::Swapped, "drawn view is not me: %s", v.line.c_str());
    view.view = 1;
    CHECK(CheckOwnership(view).own == Own::Ok, "drawn view is me");

    OwnFacts stray = f;
    stray.local_to_slot[1] = 2;
    v = CheckOwnership(stray);
    CHECK(v.own == Own::Swapped, "local inputs written to another slot: %s", v.line.c_str());

    OwnFacts none = f;
    none.local_to_slot = {};
    none.local_active = 0;
    v = CheckOwnership(none);
    CHECK(v.own == Own::Ok && v.line.find("no local input yet") != std::string::npos, "%s", v.line.c_str());

    OwnFacts unk = f;
    unk.map = SlotMap{};
    CHECK(CheckOwnership(unk).own == Own::Unknown, "no map");
    unk = f;
    unk.me = -1;
    CHECK(CheckOwnership(unk).own == Own::Unknown, "no me");
    CHECK(std::string(ToString(Own::Swapped)) == "SWAPPED", "text");
}

void TestScene() {
    SceneGate g;
    CHECK(!g.Update(2, 0), "boot reads 0: not a battle");
    CHECK(!g.Update(2, 0x500000123ull), "menu");
    CHECK(g.Update(2, 0) && g.In(), "online battle");
    CHECK(!g.Update(1, 0), "free battle");
    CHECK(g.Update(2, 0), "online again");
    CHECK(!g.Update(2, 0x700000456ull) && !g.In(), "left");
}

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    TestSetting();
    TestTranslation();
    TestCommand();
    TestMapSlots();
    TestSinks();
    TestOwnership();
    TestScene();
    return Check::Finish("native_online_test");
}
