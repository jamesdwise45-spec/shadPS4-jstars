// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// menu_probe_test.cpp -- the menu-state probe's config parser and its reading over a fake guest memory: screen order,
// ready conds (global and per screen), cursors, unresolved specs, malformed entries, the built-in config.

#include <cstdio>
#include <map>
#include <string>

#include "jstars/net/menu_probe.h"
#include "jstars/netcore/tests/check.h"

using namespace JStars::Net::MenuProbe;

namespace {

struct FakeMem {
    std::map<std::string, double> v; // spec -> value; missing = does not resolve
    ReadFn Fn() {
        return [this](const std::string& spec, const std::string&) -> std::optional<double> {
            const auto it = v.find(spec);
            if (it == v.end()) {
                return std::nullopt;
            }
            return it->second;
        };
    }
};

void TestNames() {
    CHECK(std::string(ScreenName(Screen::Charsel)) == "charsel", "name");
    CHECK(std::string(ScreenName(Screen::Unknown)) == "unknown", "unknown name");
    for (int i = 0; i < static_cast<int>(Screen::Count); ++i) {
        const auto s = ScreenFromName(ScreenName(static_cast<Screen>(i)));
        CHECK(s && *s == static_cast<Screen>(i), "round trip %d", i);
    }
    CHECK(!ScreenFromName("victory_road"), "unknown screen name");
}

void TestCond() {
    Cond c;
    CHECK(ParseCond("eboot+0x7e5bc0->0x48:u32:==:5", &c), "cond");
    CHECK(c.set && c.spec == "eboot+0x7e5bc0->0x48" && c.type == "u32" && c.op == "==" && c.value == 5, "fields");
    CHECK(ParseCond(" eboot+0x10:u8:>=:0x10 ", &c) && c.value == 16, "hex value, blanks");
    CHECK(!ParseCond("eboot+0x10:u64:==:1", &c), "bad type");
    CHECK(!ParseCond("eboot+0x10:u32:=:1", &c), "bad op");
    CHECK(!ParseCond("eboot+0x10:u32:==", &c), "missing value");
    CHECK(!ParseCond(":u32:==:1", &c), "missing spec");
    CHECK(!ParseCond("eboot+0x10:u32:==:5x", &c), "trailing junk");
}

void TestConfig() {
    Config cfg;
    std::string err;
    CHECK(!cfg.Configured(), "empty config");
    CHECK(ParseConfig("", &cfg, &err) && !cfg.Configured(), "empty text");
    CHECK(ParseConfig(std::string(kDefaultConfig), &cfg, &err), "built-in config parses: %s", err.c_str());
    const std::string text =
        "title=S:u32:==:1; press=S:u32:==:2; save=S:u32:==:3; menu=S:u32:==:4; fb=S:u32:==:5; charsel=S:u32:==:6;"
        " ready=R:u8:==:1; ready.charsel=RC:u8:!=:0; cursor.menu=CM:s32; cursor.fb=CF:u8; target.menu=3; target.fb=1;";
    Config c2;
    CHECK(ParseConfig(text, &c2, &err), "full config: %s", err.c_str());
    CHECK(c2.Configured(), "configured");
    CHECK(c2.ready.set() && c2.ready_for[static_cast<size_t>(Screen::Charsel)].set(), "ready conds");
    CHECK(c2.cursor[static_cast<size_t>(Screen::Menu)].set && c2.cursor[static_cast<size_t>(Screen::Fb)].type == "u8",
          "cursors");
    Config c3;
    CHECK(!ParseConfig("menu=S:u32:==:4; story=S:u32:==:9", &c3, &err), "unknown screen refused");
    CHECK(err.find("story") != std::string::npos, "error names the entry: %s", err.c_str());
    CHECK(c3.screen[static_cast<size_t>(Screen::Menu)].set(), "entries before the bad one kept");
    CHECK(!ParseConfig("nonsense", &c3, &err), "no '='");
    CHECK(!ParseConfig("cursor.menu=CM", &c3, &err), "cursor without type");
    CHECK(!ParseConfig("ready.menu=R:u8", &c3, &err), "short ready cond");
    CHECK(!ParseConfig("target.menu=x", &c3, &err), "bad target");
    CHECK(!ParseConfig("hint.menu=1", &c3, &err), "unknown key");
}

void TestRead() {
    Config cfg;
    std::string err;
    CHECK(ParseConfig("title=S:u32:==:1; menu=S:u32:==:4; fb=F:u32:!=:0; charsel=S:u32:==:6; ready=R:u8:==:1;"
                      " ready.charsel=RC:u8:==:2; cursor.menu=CM:s32",
                      &cfg, &err),
          "config: %s", err.c_str());
    FakeMem m;
    auto r = Read(cfg, m.Fn());
    CHECK(r.screen == Screen::Unknown && !r.ready && !r.cursor, "nothing resolves -> unknown");
    m.v["S"] = 4;
    r = Read(cfg, m.Fn());
    CHECK(r.screen == Screen::Menu, "menu");
    CHECK(!r.ready, "ready spec unresolved -> not ready");
    CHECK(!r.cursor, "cursor unresolved");
    m.v["R"] = 1;
    m.v["CM"] = 2;
    r = Read(cfg, m.Fn());
    CHECK(r.ready && r.cursor && *r.cursor == 2, "ready + cursor");
    m.v["R"] = 0;
    CHECK(!Read(cfg, m.Fn()).ready, "fading in");
    // The first screen in order wins: fb's cond (F != 0) holds too, but menu comes first.
    m.v["F"] = 7;
    CHECK(Read(cfg, m.Fn()).screen == Screen::Menu, "screen order");
    m.v["S"] = 9;
    CHECK(Read(cfg, m.Fn()).screen == Screen::Fb, "fb by its own cond");
    m.v["F"] = 0;
    CHECK(Read(cfg, m.Fn()).screen == Screen::Unknown, "off the map");
    // Character select has its own ready cond.
    m.v["S"] = 6;
    m.v["R"] = 1;
    m.v["RC"] = 1;
    CHECK(!Read(cfg, m.Fn()).ready, "charsel ready cond replaces the global one");
    m.v["RC"] = 2;
    m.v["R"] = 0;
    CHECK(Read(cfg, m.Fn()).ready, "charsel ready by its own cond");
    // No ready cond at all: always ready.
    Config c2;
    CHECK(ParseConfig("title=S:u32:==:1", &c2, &err), "minimal");
    m.v["S"] = 1;
    r = Read(c2, m.Fn());
    CHECK(r.screen == Screen::Title && r.ready, "no ready cond -> ready");
    // Every comparison op.
    Cond c;
    const char* ops[] = {"==", "!=", "<", ">", "<=", ">="};
    const bool want[] = {false, true, true, false, true, false}; // 3 op 5
    m.v["X"] = 3;
    for (int i = 0; i < 6; ++i) {
        CHECK(ParseCond(std::string("X:u32:") + ops[i] + ":5", &c), "op %s", ops[i]);
        CHECK(Holds(c, m.Fn()) == want[i], "3 %s 5", ops[i]);
    }
    CHECK(!Holds(Cond{}, m.Fn()), "unset cond never holds");
}

void TestConjunctionRevJoined() {
    Config cfg;
    std::string err;
    CHECK(ParseConfig("menu=V:eoff:==:0x10&D:u32:==:0; fb=V:eoff:==:0x10&D:u32:==:3; cursor.fb=C:u32:rev1;"
                      " charsel=V:eoff:==:0x20; joined=J:u32:==:1",
                      &cfg, &err),
          "conj config: %s", err.c_str());
    CHECK(cfg.screen[static_cast<size_t>(Screen::Menu)].all.size() == 2, "two conds");
    FakeMem m;
    m.v["V"] = 0x10;
    m.v["D"] = 0;
    CHECK(Read(cfg, m.Fn()).screen == Screen::Menu, "menu: both hold");
    m.v["D"] = 2;
    CHECK(Read(cfg, m.Fn()).screen == Screen::Unknown, "dialog opening: neither");
    m.v["D"] = 3;
    m.v["C"] = 1;
    auto r = Read(cfg, m.Fn());
    CHECK(r.screen == Screen::Fb && r.cursor && *r.cursor == 0, "fb, rev cursor 1 -> 0");
    m.v["C"] = 0;
    r = Read(cfg, m.Fn());
    CHECK(r.cursor && *r.cursor == 1, "rev cursor 0 -> 1");
    CHECK(!r.joined, "joined only on character select");
    m.v["V"] = 0x20;
    m.v["J"] = 0;
    r = Read(cfg, m.Fn());
    CHECK(r.screen == Screen::Charsel && r.joined && !*r.joined, "not joined");
    m.v["J"] = 1;
    CHECK(*Read(cfg, m.Fn()).joined, "joined");
    m.v.erase("J");
    CHECK(!*Read(cfg, m.Fn()).joined, "joined spec unresolved -> false");
    Config bad;
    CHECK(!ParseConfig("cursor.fb=C:u32:rev", &bad, &err), "rev without k");
    CHECK(!ParseConfig("cursor.fb=C:u32:flip1", &bad, &err), "unknown cursor option");
    CHECK(!ParseConfig("menu=V:eoff:==:0x10&", &bad, &err), "dangling &");
}

// The built-in map read over the values of the real dumps (runs 20261204-113732 / -114025, both identical): each row
// is one MARK dump, the values its chains resolved to (tools/jstest/memscan.py ptrchain / the lane's table).
void TestBuiltinOverDumps() {
    Config cfg;
    std::string err;
    CHECK(ParseConfig(kDefaultConfig, &cfg, &err), "built-in parses: %s", err.c_str());
    CHECK(cfg.Configured(), "built-in configured");
    const std::string B = "eboot+0x7e7060->0x218->";
    struct Row {
        const char* dump;
        long long vt, x60, a14, x5f4, x64, xb4, xac; // -1 = chain unresolved
        Screen want;
        bool ready;
        int cursor; // -1 = none
        int joined; // -1 = none
    };
    const Row rows[] = {
        {"d00_boot_logos", -1, -1, -1, -1, -1, -1, -1, Screen::Unknown, false, -1, -1},
        {"d01_title", 0x7c6a00, 5, 0, 0, 0, 0, 0, Screen::Title, true, -1, -1},
        {"d02_press_any", 0x7ca750, 3, 0, 0, 0, 0, 720, Screen::Press, true, -1, -1},
        {"d03_save_loading", 0x7ca750, 6, 0, 0, 0, 0, 720, Screen::Save, true, -1, -1},
        {"d04_save_dialog", 0x7ca750, 6, 0, 0, 0, 0, 720, Screen::Save, true, -1, -1},
        {"d06_menu_fadein", 0x7c1490, 9, 0, 3, 0, 1, 0, Screen::Menu, true, 0, -1},
        {"d07_menu_item1", 0x7c1490, 9, 0, 3, 1, 1, 0, Screen::Menu, true, 1, -1},
        {"d07_menu_item3_free_battle", 0x7c1490, 9, 0, 3, 3, 1, 0, Screen::Menu, true, 3, -1},
        {"d08_menu_leaving", 0x7c1490, 9, 2, 5, 3, 1, 0, Screen::Unknown, false, -1, -1},
        {"d09_fb_dialog_fadein", 0x7c1490, 9, 3, 0, 3, 1, 0, Screen::Fb, true, 0, -1},
        {"d10_fb_dialog_1p", 0x7c1490, 9, 3, 0, 3, 1, 0, Screen::Fb, true, 0, -1},
        {"d10_fb_dialog_2p", 0x7c1490, 9, 3, 0, 3, 0, 0, Screen::Fb, true, 1, -1},
        {"d11_fb_leaving", 0x7da4f0, 9, 0, 0, 3, 0, 0, Screen::Unknown, false, -1, -1},
        {"d12_charsel_fadein", 0x7be340, 255220912, 0, 2, 2, 0, 0, Screen::Charsel, true, -1, 0},
        {"d13_charsel_p2_joined", 0x7be340, 255220912, 0, 2, 2, 0, 1, Screen::Charsel, true, -1, 1},
    };
    for (const Row& row : rows) {
        FakeMem m;
        if (row.vt >= 0) {
            m.v[B + "0x0"] = static_cast<double>(row.vt);
            m.v[B + "0x60"] = static_cast<double>(row.x60);
            m.v[B + "0xa14"] = static_cast<double>(row.a14);
            m.v[B + "0x5f4"] = static_cast<double>(row.x5f4);
            m.v[B + "0x64"] = static_cast<double>(row.x64);
            m.v[B + "0xb4"] = static_cast<double>(row.xb4);
            m.v[B + "0xac"] = static_cast<double>(row.xac);
        }
        const Reading r = Read(cfg, m.Fn());
        CHECK(r.screen == row.want, "%s: screen %s, want %s", row.dump, ScreenName(r.screen), ScreenName(row.want));
        CHECK(r.ready == row.ready, "%s: ready %d", row.dump, r.ready);
        CHECK((row.cursor < 0 && !r.cursor) || (r.cursor && *r.cursor == row.cursor), "%s: cursor %d want %d",
              row.dump, r.cursor ? *r.cursor : -1, row.cursor);
        CHECK((row.joined < 0 && !r.joined) || (r.joined && *r.joined == (row.joined == 1)), "%s: joined",
              row.dump);
    }
    // The menu list is not ready while it is leaving or a dialog is up (only rows above with a14 == 0 are "menu").
    FakeMem m;
    m.v[B + "0x0"] = 0x7c1490;
    m.v[B + "0xa14"] = 0;
    m.v[B + "0x5f4"] = 5;
    CHECK(Read(cfg, m.Fn()).screen == Screen::Menu && !Read(cfg, m.Fn()).ready, "menu leaving: not ready");
}

} // namespace

// The Online Battle entry (hub_bridge.cpp): Cross opens the online lobby only on the main menu's list, ready, with the
// cursor on Online Battle (item 4 of the v1.02 menu). Never on another item, a dialog, a leaving menu or another screen.
void TestOnlineBattleItem() {
    Config cfg;
    std::string err;
    CHECK(ParseConfig(kDefaultConfig, &cfg, &err), "built-in parses");
    CHECK(cfg.target_online == 4, "Online Battle is item 4 by default");
    Config c2;
    CHECK(ParseConfig("target.online=6", &c2, &err) && c2.target_online == 6, "target.online parses");
    CHECK(!ParseConfig("target.online=-1", &c2, &err), "bad target.online");
    const std::string B = "eboot+0x7e7060->0x218->";
    FakeMem m;
    const auto set = [&](long long vt, long long a14, long long x5f4, long long x64) {
        m.v[B + "0x0"] = static_cast<double>(vt);
        m.v[B + "0x60"] = 9;
        m.v[B + "0xa14"] = static_cast<double>(a14);
        m.v[B + "0x5f4"] = static_cast<double>(x5f4);
        m.v[B + "0x64"] = static_cast<double>(x64);
        m.v[B + "0xb4"] = 1;
        m.v[B + "0xac"] = 0;
    };
    set(0x7c1490, 0, 3, 4);
    CHECK(OnMenuItem(Read(cfg, m.Fn()), cfg.target_online), "menu, ready, cursor on Online Battle");
    set(0x7c1490, 0, 3, 3);
    CHECK(!OnMenuItem(Read(cfg, m.Fn()), cfg.target_online), "cursor on Free Battle");
    set(0x7c1490, 0, 5, 4);
    CHECK(!OnMenuItem(Read(cfg, m.Fn()), cfg.target_online), "menu leaving (list not ready)");
    set(0x7c1490, 0, 0, 4);
    CHECK(!OnMenuItem(Read(cfg, m.Fn()), cfg.target_online), "a dialog over the list");
    set(0x7c1490, 2, 3, 4);
    CHECK(!OnMenuItem(Read(cfg, m.Fn()), cfg.target_online), "a dialog opening");
    set(0x7be340, 0, 3, 4);
    CHECK(!OnMenuItem(Read(cfg, m.Fn()), cfg.target_online), "character select");
    FakeMem none;
    CHECK(!OnMenuItem(Read(cfg, none.Fn()), cfg.target_online), "nothing resolves");
}

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    TestNames();
    TestCond();
    TestConfig();
    TestRead();
    TestConjunctionRevJoined();
    TestBuiltinOverDumps();
    TestOnlineBattleItem();
    return Check::Finish("menu_probe_test");
}
