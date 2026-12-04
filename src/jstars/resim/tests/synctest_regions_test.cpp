// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// synctest_regions_test.cpp -- the synctest's run-time region kinds (jstars/resim/synctest_regions.h) and the region
// list loader's resolver hooks (RegionSet::ParseJson): kind strings, pointer chains over a fake guest memory (zero
// pointer = not resolved, trailing adjustment, module bases), range subtraction, overlap removal with exclusions
// carried over, the first differing word; ParseJson passes the entry's size to the resolver, adds nothing for a
// resolved size of 0 (the resolver may add regions itself), resolves top-level excludes by kind; the research region
// lists (D:\jstars-ps4\research\synctest_regions_v102*.json) load through a fake resolver when present.

#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "jstars/netcore/tests/check.h"
#include "jstars/resim/synctest_regions.h"


namespace SR = JStars::Resim::SynctestRegions;
using JStars::Snapshot::RegionSet;
using JStars::Snapshot::Status;
using u64 = std::uint64_t;
using u8 = std::uint8_t;

namespace {

// ------------------------------------------------------------------------------------------------ fake guest

struct FakeGuest {
    std::map<u64, u64> words; // address -> u64
    std::map<std::string, u64> modules;
};
FakeGuest* g_guest = nullptr;

bool FakeModule(std::string_view m, u64* out) {
    auto it = g_guest->modules.find(std::string(m));
    if (it == g_guest->modules.end()) {
        return false;
    }
    *out = it->second;
    return true;
}

bool FakeRead(u64 addr, u64* out) {
    auto it = g_guest->words.find(addr);
    *out = it == g_guest->words.end() ? 0 : it->second;
    return true;
}

// ------------------------------------------------------------------------------------------------ chains / kinds

void TestChains() {
    SR::Chain c;
    std::string err;
    CHECK(SR::ParseChain("eboot+0x7e5bb8->0xd0", &c, &err), "%s", err.c_str());
    CHECK(c.module == "eboot" && c.base == 0x7e5bb8 && c.hops.size() == 1 && c.hops[0] == 0xd0 && c.adjust == 0,
          "module chain");
    CHECK(SR::ParseChain("eboot+0x7f1bd0->0xf0->0x10->0x10->0x188->0x80->0x30", &c, &err), "%s", err.c_str());
    CHECK(c.hops.size() == 6 && c.hops[5] == 0x30, "six hops");
    CHECK(SR::ParseChain("eboot+0x7e5bb8->0x0-0x3850", &c, &err), "%s", err.c_str());
    CHECK(c.hops.size() == 1 && c.hops[0] == 0 && c.adjust == -0x3850, "negative adjustment");
    CHECK(SR::ParseChain("0x1000->0x8+0x10", &c, &err), "%s", err.c_str());
    CHECK(c.module.empty() && c.base == 0x1000 && c.hops[0] == 8 && c.adjust == 0x10, "absolute base");
    CHECK(SR::ParseChain("eboot.bin+0x734000", &c, &err) && c.module == "eboot.bin" && c.hops.empty(),
          "module offset only");
    CHECK(!SR::ParseChain("eboot+zz", &c, &err), "bad offset");
    CHECK(!SR::ParseChain("eboot+0x10->0xq", &c, &err), "bad hop");
    CHECK(!SR::ParseChain("eboot+0x10->", &c, &err), "empty hop");
    CHECK(!SR::ParseChain("+0x10", &c, &err), "empty module");

    FakeGuest g;
    g_guest = &g;
    g.modules["eboot"] = 0xb640000;
    g.words[0xb640000 + 0x7e5bb8] = 0x20f530850; // battle object
    g.words[0x20f530850 + 0xd0] = 0x211390100;    // roots[0]
    g.words[0x211390100 + 0x60] = 0x2113a0000;    // transform
    u64 at = 0;
    std::string why;
    CHECK(SR::ParseChain("eboot+0x7e5bb8->0x0", &c, &err) && SR::Resolve(c, FakeModule, FakeRead, &at, &why) &&
              at == 0x20f530850,
          "battle %llx", (unsigned long long)at);
    CHECK(SR::ParseChain("eboot+0x7e5bb8->0xd0->0x60->0x0", &c, &err) &&
              SR::Resolve(c, FakeModule, FakeRead, &at, &why) && at == 0x2113a0000,
          "transform %llx", (unsigned long long)at);
    CHECK(SR::ParseChain("eboot+0x7e5bb8->0x0-0x3850", &c, &err) &&
              SR::Resolve(c, FakeModule, FakeRead, &at, &why) && at == 0x20f530850 - 0x3850,
          "adjusted %llx", (unsigned long long)at);
    // roots[1] is empty: not resolved, with the hop named.
    CHECK(SR::ParseChain("eboot+0x7e5bb8->0xd8->0x0", &c, &err) && !SR::Resolve(c, FakeModule, FakeRead, &at, &why) &&
              why.find("hop 2") != std::string::npos,
          "zero pointer: %s", why.c_str());
    CHECK(SR::ParseChain("libc+0x10->0x0", &c, &err) && !SR::Resolve(c, FakeModule, FakeRead, &at, &why) &&
              why.find("libc") != std::string::npos,
          "unknown module: %s", why.c_str());

    SR::Kind k;
    CHECK(SR::ParseKind("main_stack", &k, &err) && k.type == SR::KindType::MainStack, "main_stack");
    CHECK(SR::ParseKind("eboot_data", &k, &err) && k.type == SR::KindType::EbootData, "eboot_data");
    CHECK(SR::ParseKind("all_cpu_writable", &k, &err) && k.type == SR::KindType::AllCpuWritable, "all");
    CHECK(SR::ParseKind("chain:eboot+0x10->0x8", &k, &err) && k.type == SR::KindType::Chain && k.chain.hops.size() == 1,
          "chain");
    CHECK(SR::ParseKind("chain?:eboot+0x10->0x8", &k, &err) && k.type == SR::KindType::OptionalChain, "chain?");
    CHECK(SR::ParseKind("require:eboot+0x10->0x0", &k, &err) && k.type == SR::KindType::Require, "require");
    CHECK(SR::ParseKind("require_nonzero:eboot+0x10->0x30", &k, &err) && k.type == SR::KindType::RequireNonzero,
          "require_nonzero");
    CHECK(!SR::ParseKind("heap_block", &k, &err) && err.find("unknown kind") != std::string::npos, "unknown kind");
    CHECK(!SR::ParseKind("chain:", &k, &err), "empty chain");
}

// ------------------------------------------------------------------------------------------------ ranges

// Chunks another thread wrote -> whole 4 KiB pages to leave out of the snapshot.
void TestPages() {
    auto p = SR::ToPages({{0x5400, 0x5800}, {0x1000, 0x1400}, {0x1c00, 0x2000}, {0x2000, 0x2400}, {0x9000, 0x9000}},
                         0x1000);
    CHECK(p.size() == 2, "pages %zu", p.size());
    if (p.size() == 2) {
        CHECK(p[0].start == 0x1000 && p[0].end == 0x3000, "adjacent chunks merge into pages 1-2");
        CHECK(p[1].start == 0x5000 && p[1].end == 0x6000, "single chunk -> its page");
    }
    CHECK(SR::ToPages({}, 0x1000).empty(), "nothing in, nothing out");
    p = SR::ToPages({{0x1ff8, 0x2008}}, 0x1000); // a chunk straddling a page boundary
    CHECK(p.size() == 1 && p[0].start == 0x1000 && p[0].end == 0x3000, "straddling chunk -> both pages");
}

void TestRanges() {
    auto pieces = SR::Subtract({0x1000, 0x9000}, {{0x3000, 0x4000}, {0x0, 0x1800}, {0x8000, 0xa000}});
    CHECK(pieces.size() == 2, "pieces %zu", pieces.size());
    if (pieces.size() == 2) {
        CHECK(pieces[0].start == 0x1800 && pieces[0].end == 0x3000, "first piece");
        CHECK(pieces[1].start == 0x4000 && pieces[1].end == 0x8000, "second piece");
    }
    CHECK(SR::Subtract({0x1000, 0x2000}, {{0x0, 0x3000}}).empty(), "fully covered");
    CHECK(SR::Subtract({0x1000, 0x2000}, {}).size() == 1, "no holes");
    CHECK(SR::Subtract({0x1000, 0x2000}, {{0x1000, 0x1000}}).size() == 1, "empty hole ignored");
    // Overlapping holes.
    pieces = SR::Subtract({0, 100}, {{10, 30}, {20, 40}, {60, 70}});
    CHECK(pieces.size() == 3 && pieces[1].start == 40 && pieces[1].end == 60, "overlapping holes");

    // Overlap removal: earlier entries keep the bytes; exclusions follow their piece.
    static u8 mem[0x10000];
    RegionSet in;
    const int obj = in.Add("obj", mem + 0x2000, 0x100);
    const int block = in.Add("block", mem + 0x1000, 0x4000);
    in.Exclude(block, 0x0, 0x10);    // in piece #0
    in.Exclude(block, 0x0ff0, 0x20); // straddles obj start: 0x10 bytes before obj survive
    in.Exclude(block, 0x3000, 0x8);  // in piece #1
    const int other = in.Add("other", mem + 0x8000, 0x100);
    const int inside = in.Add("inside", mem + 0x1100, 0x10); // fully inside block: dropped
    (void)obj;
    (void)other;
    (void)inside;
    std::vector<std::string> notes;
    RegionSet out = SR::RemoveOverlaps(in, &notes);
    const auto& r = out.Regions();
    CHECK(r.size() == 4, "regions %zu", r.size());
    if (r.size() == 4) {
        CHECK(r[0].name == "obj" && r[0].size == 0x100, "obj kept");
        CHECK(r[1].name == "block#0" && r[1].base == mem + 0x1000 && r[1].size == 0x1000, "block#0");
        CHECK(r[2].name == "block#1" && r[2].base == mem + 0x2100 && r[2].size == 0x2f00, "block#1");
        CHECK(r[3].name == "other", "other kept");
        CHECK(r[1].exclude.size() == 2 && r[1].exclude[1].offset == 0xff0 && r[1].exclude[1].size == 0x10,
              "straddling exclusion clipped");
        CHECK(r[2].exclude.size() == 1 && r[2].exclude[0].offset == 0x3000 - 0x1100 && r[2].exclude[0].size == 8,
              "exclusion moved to piece #1");
    }
    CHECK(notes.size() == 2, "notes %zu", notes.size());
    CHECK(out.Finalize() == Status::Ok, "finalize after overlap removal");
    RegionSet raw = in;
    CHECK(raw.Finalize() == Status::BadRegion, "the raw list overlaps");

    u8 a[24] = {}, b[24] = {};
    CHECK(SR::FirstDiff8(a, b, 24) == 24, "equal");
    b[13] = 1;
    CHECK(SR::FirstDiff8(a, b, 24) == 8, "word 1");
    CHECK(SR::Word(b, 24, 8) == (u64{1} << 40), "word value");
    CHECK(SR::Word(b, 12, 8) == 0, "word clipped at len");
}

// ------------------------------------------------------------------------------------------------ ParseJson hooks

struct Ctx {
    std::vector<std::string> seen;
    std::vector<u64> size_hints;
    RegionSet* set = nullptr;
    u8* arena = nullptr;
    bool pending = false;
};

bool FakeResolver(void* p, std::string_view name, std::string_view kind, u64* addr, u64* size) {
    auto* c = static_cast<Ctx*>(p);
    c->seen.emplace_back(name);
    c->size_hints.push_back(*size);
    SR::Kind k;
    std::string err;
    if (!SR::ParseKind(kind, &k, &err)) {
        return false;
    }
    switch (k.type) {
    case SR::KindType::MainStack:
        *addr = reinterpret_cast<u64>(c->arena + 0xf000);
        *size = 0x1000;
        return true;
    case SR::KindType::EbootData:
        *addr = reinterpret_cast<u64>(c->arena);
        *size = 0x2000;
        return true;
    case SR::KindType::AllCpuWritable:
        // Two "mappings"; the first overlaps eboot_data.
        c->set->Add("map@0", c->arena, 0x4000);
        c->set->Add("map@8000", c->arena + 0x8000, 0x1000);
        *size = 0;
        return true;
    case SR::KindType::Chain:
    case SR::KindType::OptionalChain: {
        if (*size == 0) {
            return false;
        }
        if (SR::Resolve(k.chain, FakeModule, FakeRead, addr, &err)) {
            return true;
        }
        if (k.type == SR::KindType::OptionalChain) {
            *size = 0;
            return true;
        }
        c->pending = true;
        return false;
    }
    case SR::KindType::Require:
    case SR::KindType::RequireNonzero: {
        u64 at = 0;
        if (!SR::Resolve(k.chain, FakeModule, FakeRead, &at, &err)) {
            c->pending = true;
            return false;
        }
        *size = 0;
        return true;
    }
    }
    return false;
}

void TestParseJsonHooks() {
    static u8 arena[0x10000];
    FakeGuest g;
    g_guest = &g;
    g.modules["eboot"] = reinterpret_cast<u64>(arena); // eboot+off = arena+off
    const char* json = R"({
      "regions": [
        { "name": "gate", "kind": "require:eboot+0x100->0x0" },
        { "name": "stack", "kind": "main_stack" },
        { "name": "edata", "kind": "eboot_data", "size": "0x1234", "exclude": [ { "offset": 16, "size": 8 } ] },
        { "name": "obj", "kind": "chain:eboot+0x100->0x40", "size": "0x20" },
        { "name": "gone", "kind": "chain?:eboot+0x108->0x0", "size": 16 },
        { "name": "map", "kind": "all_cpu_writable" }
      ],
      "exclude": [ { "name": "clock", "kind": "chain:eboot+0x8010", "size": 8 },
                   { "addr": "0", "size": 0 } ]
    })";
    // Before the "fight": the gate's pointer is zero -> not resolved, pending.
    {
        Ctx c;
        RegionSet set;
        c.set = &set;
        c.arena = arena;
        std::string err;
        CHECK(!set.ParseJson(json, &err, &FakeResolver, &c) && c.pending, "gate holds the list back");
        CHECK(err.find("regions[0]") != std::string::npos, "error names the gate: %s", err.c_str());
    }
    // The pointer appears.
    g.words[reinterpret_cast<u64>(arena) + 0x100] = reinterpret_cast<u64>(arena) + 0x3000;
    Ctx c;
    RegionSet set;
    c.set = &set;
    c.arena = arena;
    std::string err;
    CHECK(set.ParseJson(json, &err, &FakeResolver, &c), "parse: %s", err.c_str());
    CHECK(!c.pending, "nothing pending");
    // Size hints reach the resolver.
    for (size_t i = 0; i < c.seen.size(); ++i) {
        if (c.seen[i] == "edata") {
            CHECK(c.size_hints[i] == 0x1234, "eboot_data size hint");
        } else if (c.seen[i] == "obj") {
            CHECK(c.size_hints[i] == 0x20, "chain size hint");
        } else if (c.seen[i] == "gate" || c.seen[i] == "stack" || c.seen[i] == "map") {
            CHECK(c.size_hints[i] == 0, "no size hint for %s", c.seen[i].c_str());
        } else if (c.seen[i] == "clock") {
            CHECK(c.size_hints[i] == 8, "exclude size hint");
        }
    }
    // gate (0) and gone (optional, unresolved) add nothing; map adds two regions itself.
    const auto& r = set.Regions();
    CHECK(r.size() == 5, "regions %zu", r.size());
    if (r.size() == 5) {
        CHECK(r[0].name == "stack" && r[1].name == "edata" && r[2].name == "obj" && r[3].name == "map@0" &&
                  r[4].name == "map@8000",
              "order");
        CHECK(r[1].size == 0x2000, "resolver overrides the size hint");
        CHECK(reinterpret_cast<u64>(r[2].base) == reinterpret_cast<u64>(arena) + 0x3040 && r[2].size == 0x20,
              "chain region");
        CHECK(r[1].exclude.size() == 1, "per-entry exclude kept");
        // The resolved top-level exclude (arena+0x8010, 8 bytes) lands in map@8000.
        CHECK(r[4].exclude.size() == 1 && r[4].exclude[0].offset == 0x10 && r[4].exclude[0].size == 8,
              "resolved top-level exclude");
    }
    CHECK(set.Finalize() == Status::BadRegion, "map@0 overlaps edata and obj before overlap removal");
    RegionSet clean = SR::RemoveOverlaps(set, nullptr);
    CHECK(clean.Finalize() == Status::Ok, "overlap removal makes it valid");
    // edata 0x0000-0x2000, obj 0x3040-0x3060, map@0 0x0000-0x4000 -> map@0 keeps 0x2000-0x3040, 0x3060-0x4000.
    u64 map0 = 0;
    for (const auto& reg : clean.Regions()) {
        if (reg.name.rfind("map@0", 0) == 0) {
            map0 += reg.size;
        }
    }
    CHECK(map0 == 0x2000 - 0x20, "map@0 bytes %llx", (unsigned long long)map0);

    // An unresolved exclude fails with its index.
    RegionSet e;
    Ctx ce;
    ce.set = &e;
    ce.arena = arena;
    CHECK(!e.ParseJson(R"({"regions":[{"name":"s","kind":"main_stack"}],
                          "exclude":[{"kind":"chain:eboot+0x200->0x0","size":8}]})",
                       &err, &FakeResolver, &ce),
          "unresolved exclude");
    CHECK(err.find("exclude[0]") != std::string::npos, "%s", err.c_str());
    // A chain without size is refused; without a resolver kinds stay unresolved (old behaviour).
    RegionSet ns;
    Ctx cn;
    cn.set = &ns;
    cn.arena = arena;
    CHECK(!ns.ParseJson(R"({"regions":[{"name":"x","kind":"chain:eboot+0x100->0x0"}]})", &err, &FakeResolver, &cn),
          "chain needs size");
    RegionSet nr;
    CHECK(!nr.ParseJson(R"({"regions":[{"name":"x","kind":"main_stack"}]})", &err), "no resolver");
}

// ------------------------------------------------------------------------------------------------ research lists

void TestResearchLists() {
    const char* files[] = {"D:\\jstars-ps4\\research\\synctest_regions_v102.json",
                           "D:\\jstars-ps4\\research\\synctest_regions_v102_narrow.json"};
    static u8 arena[0x10000];
    for (const char* path : files) {
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            std::printf("  (skipped: %s not found)\n", path);
            continue;
        }
        std::stringstream buf;
        buf << in.rdbuf();
        // Every chain and kind must parse; fake guest where every pointer is zero -> the gate pends.
        FakeGuest g;
        g_guest = &g;
        g.modules["eboot"] = 0x10000000;
        Ctx c;
        RegionSet set;
        c.set = &set;
        c.arena = arena;
        std::string err;
        const bool ok = set.ParseJson(buf.str(), &err, &FakeResolver, &c);
        CHECK(!ok && c.pending && err.find("regions[0]") != std::string::npos, "%s: gate pends (%s)", path,
              err.c_str());
        // Kind strings of every entry parse.
        const std::string text = buf.str();
        size_t pos = 0, kinds = 0;
        while ((pos = text.find("\"kind\": \"", pos)) != std::string::npos) {
            pos += 9;
            const size_t end = text.find('"', pos);
            SR::Kind k;
            const std::string ks = text.substr(pos, end - pos);
            CHECK(SR::ParseKind(ks, &k, &err), "%s: kind %s: %s", path, ks.c_str(), err.c_str());
            ++kinds;
        }
        CHECK(kinds >= 5, "%s: %zu kinds", path, kinds);
    }
}

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    TestChains();
    TestRanges();
    TestPages();
    TestParseJsonHooks();
    TestResearchLists();
    return Check::Finish("synctest_regions_test");
}
