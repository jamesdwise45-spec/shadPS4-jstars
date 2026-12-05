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
    CHECK(!SettingOn("10") && !SettingOn("1 "), "only exactly 1");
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
    CHECK(!EncodeRecord(l, none, Pad(0x4000), 0, rec), "unknown table: refused");
    CHECK(rec[0] == 0xAB && rec[19] == 0xAB, "refused: untouched");
    std::memset(rec, 0, sizeof rec);
    CHECK(EncodeRecord(l, t, Pad(0x4000), 0, rec), "write");
    CHECK(Get32(rec) == 0x40 && Get32(rec + 0xC) == 0x40 && Get32(rec + 0x10) == 0x40, "first press");
    CHECK(rec[4] == 127 && rec[5] == 127 && rec[6] == 127 && rec[7] == 127, "neutral sticks");
    EncodeRecord(l, t, Pad(0x4000 | 0x2000), 0x40, rec);
    CHECK(Get32(rec) == 0x60 && Get32(rec + 0x10) == 0x20, "held cross: only circle newly pressed");
    EncodeRecord(l, t, Pad(0x2000), 0x60, rec);
    CHECK(Get32(rec) == 0x20 && Get32(rec + 0x10) == 0, "held circle: nothing new");
    std::memset(rec, 0xEE, sizeof rec); // the guest record's old contents never matter
    EncodeRecord(l, t, Pad(0x2000), 0x60, rec);
    CHECK(Get32(rec) == 0x20 && Get32(rec + 0xC) == 0x20 && Get32(rec + 0x10) == 0 && Get32(rec + 8) == 0,
          "edges from the given previous command only");
    EncodeRecord(l, t, Pad(0), 0x20, rec);
    CHECK(Get32(rec) == 0 && Get32(rec + 0xC) == 0 && Get32(rec + 0x10) == 0, "released");
    // sticks: ly is negated (up = 254), rx / ry negated by the owner's camera invert options
    EncodeRecord(l, t, Pad(0, 128, 0), 0, rec);
    CHECK(rec[5] >= 254, "ly negated: up -> %u", rec[5]);
    // the camera invert is the sender's: rx / ry bytes mirrored before sending, then encoded like any input
    const Input8 raw = Pad(0, 128, 128, 255, 0);
    CHECK(SenderInput(raw, 0) == raw, "no options: unchanged");
    const Input8 inv = SenderInput(raw, 3);
    CHECK(inv.rx == 0 && inv.ry == 255 && inv.lx == 128 && inv.ly == 128 && inv.buttons == raw.buttons, "rx ry mirrored");
    CHECK(SenderInput(raw, 1).ry == 0 && SenderInput(raw, 2).rx == 255, "one bit each");
    EncodeRecord(l, t, raw, 0, rec);
    const uint8_t rx = rec[6], ry = rec[7];
    EncodeRecord(l, t, inv, 0, rec);
    CHECK(rx > 200 && ry > 200 && rec[6] < 60 && rec[7] < 60, "inverted sticks encode opposite (%u %u -> %u %u)", rx,
          ry, rec[6], rec[7]);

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

    // Resim: frames 31..35 first run with a wrong guess for the joiner, then a rewind to 31 re-runs them with the right
    // input. The records are NOT restored here (the worst case: the mode object outside the snapshot): every re-run
    // record and edge must still equal a straight run with the right inputs from the start.
    auto inputs = [&](int f, bool wrong) {
        InputFrame k{};
        k[0] = Pad(uint16_t(f % 3 == 0 ? 0x4000 : 0), 128, uint8_t(f % 5 == 0 ? 0 : 128));
        k[1] = wrong ? Pad(0) : Pad(uint16_t(f % 2 ? 0x2000 | 0x8000 : 0x8000));
        return k;
    };
    Mem straight_mem;
    SlotBufferSink straight(Cfg(straight_mem.base + 0x100), straight_mem.Fn(), 0, 2, MapSlots(t, 0, 0, 2));
    Mem resim_mem;
    SlotBufferSink resim(Cfg(resim_mem.base + 0x100), resim_mem.Fn(), 0, 2, MapSlots(t, 0, 0, 2));
    std::vector<std::vector<uint8_t>> want;
    for (int f = 30; f <= 40; ++f) {
        straight.OnFrame(f, inputs(f, false));
        want.push_back(straight_mem.b);
    }
    resim.OnFrame(30, inputs(30, false));
    for (int f = 31; f <= 35; ++f)
        resim.OnFrame(f, inputs(f, true)); // predicted: the joiner neutral
    CHECK(resim_mem.b != want[5], "the wrong guess did write other records");
    for (int f = 31; f <= 40; ++f) {
        resim.OnFrame(f, inputs(f, false)); // the rewind's re-runs, then first runs
        CHECK(resim_mem.b == want[size_t(f - 30)], "frame %d: re-run record and edges equal the straight run", f);
    }
    CHECK(resim.GetStats().first_runs == 11 && straight.GetStats().first_runs == 11, "first runs counted once");

    // A stale mode object (vptr changed: freed / another mode): nothing written.
    Mem mm;
    SlotBufferConfig mc = Cfg(mm.base + 0x100);
    mc.mode_obj = mm.base + 0x80;
    mc.mode_vptr = 0x1122334455667788ull;
    std::memcpy(mm.b.data() + 0x80, &mc.mode_vptr, 8);
    SlotBufferSink ms(mc, mm.Fn(), 0, 2, MapSlots(Table2(0, 1), 0, 0, 2));
    ms.OnFrame(0, in);
    CHECK(ms.GetStats().writes == 2 && ms.GetStats().stale_mode == 0, "live mode object: written");
    mm.b[0x80] ^= 1;
    ms.OnFrame(1, in);
    CHECK(ms.GetStats().writes == 2 && ms.GetStats().stale_mode == 1, "stale mode object: refused");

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
    f.me_source = 2;
    f.me_net_now = 0;
    f.view = 1;
    OwnVerdict v = CheckOwnership(f);
    CHECK(v.own == Own::Ok && v.slot == 0 && v.fighter == 1, "ok: %s", v.line.c_str());
    std::printf("  %s\n", v.line.c_str());

    OwnFacts noview = f;
    noview.view = -1;
    v = CheckOwnership(noview);
    CHECK(v.own == Own::Unknown && v.line.find("drawn-view address") != std::string::npos, "view unknown: never ok: %s",
          v.line.c_str());

    OwnFacts sw = f; // map built from a wrong `me` (the PS3 0.7.0-test1 bug class: both PCs think they are the other)
    sw.map.slot_of_player[1] = 1;
    sw.map.slot_of_player[0] = 0;
    sw.view = -1;
    v = CheckOwnership(sw);
    CHECK(v.own == Own::Swapped, "slot drives another fighter (caught even with the view unknown): %s", v.line.c_str());

    OwnFacts moved = f;
    moved.me_net_now = 1;
    CHECK(CheckOwnership(moved).own == Own::Swapped, "me's net slot changed since the map");

    OwnFacts view = f;
    view.view = 0;
    v = CheckOwnership(view);
    CHECK(v.own == Own::Swapped, "drawn view is not me: %s", v.line.c_str());

    OwnFacts pad = f;
    pad.me_source = 1;
    v = CheckOwnership(pad);
    CHECK(v.own == Own::Swapped && v.line.find("source type 1") != std::string::npos, "me on its pad: %s",
          v.line.c_str());
    OwnFacts noctrl = f;
    noctrl.me_source = -1;
    CHECK(CheckOwnership(noctrl).own == Own::Unknown, "me's controller not found");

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

    // Per-PC difference: the same session seen from both PCs (host me 0 on net slot 1, joiner me 1 on net slot 0)
    // passes on both; the joiner with the host's me (both PCs think they are fighter 0) is caught.
    OwnFacts h;
    h.local_player = 0;
    h.me = 0;
    h.table = Table2(1, 0);
    h.map = MapSlots(h.table, 0, 0, 2);
    h.me_source = 2;
    h.me_net_now = 1;
    h.view = 0;
    OwnFacts j = f;
    CHECK(CheckOwnership(h).own == Own::Ok && CheckOwnership(j).own == Own::Ok, "both PCs ok");
    OwnFacts jw = j;
    jw.me = 0;
    jw.map = MapSlots(jw.table, 0, 1, 2); // the joiner maps itself to the host's fighter
    jw.view = 0;
    jw.me_net_now = 1;
    CHECK(jw.map.ok && jw.map.slot_of_player[1] == 1 && h.map.slot_of_player[0] == 1,
          "both PCs put their own pad on slot 1: the hashes would still match");
    // Alone, the joiner cannot see that from slot / controller / view (all consistent with the wrong me): its own
    // member id can. Table2 gives fighter 0 member 1 (host), fighter 1 member 2 (joiner).
    h.my_member = 1;
    j.my_member = 2;
    jw.my_member = 2;
    CHECK(CheckOwnership(h).own == Own::Ok && CheckOwnership(j).own == Own::Ok, "both PCs ok with member ids");
    v = CheckOwnership(jw);
    CHECK(v.own == Own::Swapped && v.line.find("member 1, this PC is member 2") != std::string::npos,
          "joiner on the host's fighter caught by its member id: %s", v.line.c_str());
}

void TestControllers() {
    // fake guest: qword map
    std::map<uint64_t, uint64_t> q;
    std::map<uint64_t, uint32_t> d;
    const uint64_t eboot = 0x800000000ull;
    GuestMem g;
    g.read = [&](uint64_t a, void* dst, size_t n) {
        if (n == 8) {
            const auto it = q.find(a);
            if (it == q.end())
                return false;
            std::memcpy(dst, &it->second, 8);
            return true;
        }
        const auto it = d.find(a);
        if (it == d.end())
            return false;
        std::memcpy(dst, &it->second, 4);
        return true;
    };
    const uint64_t battle = 0x1000000;
    q[eboot + NativeAddr::kBattle] = battle;
    // root 0: component at +0x78 (vptr A), root 2: component at +0x118 (vptr B), root 1: no component
    auto comp = [&](int k, uint32_t off, uint64_t vt, uint64_t c, int32_t player, int32_t source, uint32_t cam) {
        const uint64_t root = 0x2000000 + uint64_t(k) * 0x1000;
        q[battle + NativeAddr::kFighterRoots + 8ull * uint64_t(k)] = root;
        q[root + off] = c;
        q[c] = eboot + vt;
        d[c + 0x200 + 0x10] = uint32_t(player);
        d[c + 0x200 + 0x14] = uint32_t(source);
        d[c + 0x200 + 0x37c] = cam;
    };
    comp(0, 0x78, NativeAddr::kInputVptrA, 0x3000000, 0, 2, 0);
    comp(2, 0x118, NativeAddr::kInputVptrB, 0x3100000, 1, 2, 3);
    q[battle + NativeAddr::kFighterRoots + 8] = 0x2001000; // root 1 with an unrelated pointer
    q[0x2001000 + 0x60] = 0x3200000;
    q[0x3200000] = eboot + 0x1234;
    const auto cs = FindControllers(g, eboot);
    CHECK(cs.size() == 2, "two controllers (%zu)", cs.size());
    CHECK(cs.size() == 2 && cs[0].ctrl == 0x3000200 && cs[0].player == 0 && cs[1].player == 1 && cs[1].camera == 3,
          "fields");
    CHECK(MyCamera(cs, 1) == 3 && MyCamera(cs, 0) == 0 && MyCamera(cs, 5) == 0, "my camera");
    const PlayerTable t = Table2(0, 1);
    std::string why;
    CHECK(SourcesOk(t, cs, &why), "both online: %s", why.c_str());
    auto pad = cs;
    pad[1].source = 1;
    CHECK(!SourcesOk(t, pad, &why) && why.find("source type 1") != std::string::npos, "pad source refused: %s",
          why.c_str());
    auto missing = cs;
    missing.pop_back();
    CHECK(!SourcesOk(t, missing, &why), "missing controller refused");
    PlayerTable com = t;
    com.net[1] = -1;
    CHECK(SourcesOk(com, missing, &why), "a COM needs no online controller");
    CHECK(FindControllers(g, 0).empty() && FindControllers(GuestMem{}, eboot).empty(), "nothing without access");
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

void TestSolo() {
    // the fight gate for any battle kind
    SceneGate g;
    CHECK(!g.UpdateFight(true, 0), "boot reads 0: not a fight");
    CHECK(!g.UpdateFight(true, 0x500000123ull), "menu");
    CHECK(g.UpdateFight(true, 0) && g.In(), "free battle fight");
    CHECK(!g.UpdateFight(false, 0), "no controllers: not a fight");
    CHECK(!g.UpdateFight(true, 0x700000456ull) && !g.In(), "left");

    // the per-PC ranges (G = 0x5000): no G+0x3f8, no battle camera, no ctrl+0x37c (equal on both PCs, compared)
    const auto r = SoloRanges(0x5018, 0x5000 + 0x48144, 0x5000 + 0x48150);
    CHECK(r.size() == 3, "flag, view list copy, view words + me (%zu)", r.size());
    CHECK(r[0].addr == 0x5018 && r[0].size == 4, "the two-views flag");
    CHECK(r[1].addr == 0x5000 + 0x48144 && r[1].size == 8, "view list copy 0x48144..0x4814b");
    CHECK(r[2].addr == 0x5000 + 0x48150 && r[2].size == 12, "view words + me");
    CHECK(r[1].addr + r[1].size == 0x5000 + 0x4814c && r[2].addr == 0x5000 + 0x48150, "0x4814c..0x4814f stay hashed");
    bool no3f8 = true;
    for (const auto& x : r)
        no3f8 = no3f8 && !(x.addr <= 0x5000 + 0x3f8 && 0x5000 + 0x3f8 < x.addr + x.size);
    CHECK(no3f8, "the two-views copy G+0x3f8 stays compared");
    CHECK(SoloRanges(0, 0, 0).empty(), "nothing resolved: no ranges");
    CHECK(SoloRanges(0x5018, 0, 0).size() == 1, "unresolved ones left out");

    // ME setting
    CHECK(MeSetting(nullptr, 0) == 0 && MeSetting("", 1) == 1 && MeSetting("1", 0) == 1 && MeSetting("0", 1) == 0,
          "ME values");
    CHECK(MeSetting("alt", 1) == 1 && MeSetting("2", 0) == 0 && MeSetting("10", 1) == 1, "anything else: default");

    // ownership: everything proven (joiner: session player 1, team 1's human is battle player 3)
    SoloFacts f;
    f.local_player = 1;
    f.reader = 1;
    f.me_setting = 1;
    f.fighter = 3;
    f.fighter_source = 1;
    f.fighter_port = 1;
    f.port_fighter = 3;
    f.two_views = 0;
    f.view0 = 3;
    f.me = 0;
    OwnVerdict v = CheckSolo(f);
    CHECK(v.own == Own::Ok && v.line.find(": ok") != std::string::npos, "ok: %s", v.line.c_str());
    CHECK(v.line.find("session player 1 (ME 1) -> pad read 1 -> team 1 fighter 3 (source 1, port 1) -> port 1 drives "
                      "3 -> drawn 3") != std::string::npos,
          "line: %s", v.line.c_str());
    // swaps
    SoloFacts s = f;
    s.reader = 0;
    CHECK(CheckSolo(s).own == Own::Swapped, "injected as the other pad");
    s = f;
    s.me_setting = 0;
    v = CheckSolo(s);
    CHECK(v.own == Own::Swapped && v.line.find("NATIVE_ME") != std::string::npos, "ME the other player: %s",
          v.line.c_str());
    s = f;
    s.fighter_source = 3;
    CHECK(CheckSolo(s).own == Own::Swapped, "my fighter on the CPU");
    s = f;
    s.view0 = 0;
    v = CheckSolo(s);
    CHECK(v.own == Own::Swapped && v.line.find("SWAPPED") != std::string::npos, "drawn the other: %s", v.line.c_str());
    s.fighter_source = -2; // a swap still shows while another fact is missing
    CHECK(CheckSolo(s).own == Own::Swapped, "swap before unknown");
    // review H1: the team pick and the drawn view agree, but the pads are swapped
    s = f;
    s.fighter_port = 0;
    s.port_fighter = 0;
    v = CheckSolo(s);
    CHECK(v.own == Own::Swapped && v.line.find("reads pad port 0") != std::string::npos, "team fighter on the other "
          "port: %s", v.line.c_str());
    s = f;
    s.port_fighter = 0; // port 1 drives fighter 0 (the team-0 human), the drawn team-1 fighter is on another pad
    v = CheckSolo(s);
    CHECK(v.own == Own::Swapped && v.line.find("pad port 1 drives fighter 0") != std::string::npos, "%s",
          v.line.c_str());
    s = f;
    s.fighter_port = -1;
    s.port_fighter = -2;
    v = CheckSolo(s);
    CHECK(v.own == Own::Unknown && v.line.find("port not read") != std::string::npos, "port unread: %s",
          v.line.c_str());
    s = f;
    s.port_fighter = -1;
    v = CheckSolo(s);
    CHECK(v.own == Own::Unknown && v.line.find("no pad controller on port 1") != std::string::npos, "%s",
          v.line.c_str());
    s = f;
    s.port_fighter = -2;
    CHECK(CheckSolo(s).own == Own::Unknown, "pad ports not read");
    // unknowns: every one a failure
    s = f;
    s.two_views = 1;
    v = CheckSolo(s);
    CHECK(v.own == Own::Unknown && v.line.find("FAILED unknown (two views drawn") != std::string::npos,
          "two views: %s", v.line.c_str());
    s = f;
    s.two_views = -1;
    CHECK(CheckSolo(s).own == Own::Unknown, "flag not read");
    s = f;
    s.view0 = -1;
    CHECK(CheckSolo(s).own == Own::Unknown, "view not read");
    s = f;
    s.fighter_source = -2;
    v = CheckSolo(s);
    CHECK(v.own == Own::Unknown && v.line.find("no fighter controller") != std::string::npos, "%s", v.line.c_str());
    s = f;
    s.fighter = -1;
    CHECK(CheckSolo(s).own == Own::Unknown, "no human on my team");
    s = f;
    s.me_setting = -1;
    v = CheckSolo(s);
    CHECK(v.own == Own::Unknown && v.line.find("player is unknown") != std::string::npos, "ME unknown: %s",
          v.line.c_str());
    s = f;
    s.local_player = -1;
    CHECK(CheckSolo(s).own == Own::Unknown, "no local player");
    CHECK(CheckSolo(SoloFacts{}).own == Own::Unknown, "nothing known");
    // `me` (G+0x48158) is logged only (Free Battle leaves it as it was)
    s = f;
    s.me = 7;
    CHECK(CheckSolo(s).own == Own::Ok, "me not part of the verdict");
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
    TestControllers();
    TestScene();
    TestSolo();
    return Check::Finish("native_online_test");
}
