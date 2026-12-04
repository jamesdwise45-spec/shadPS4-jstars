// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// state_sync_test.cpp -- start-state sync and sync check (state_sync.h): chains and item lists, packet round trips and
// corruption, seed ordering vs. frame gating (unit level and through two HostLoops on netcore's simulated network),
// lost / duplicated / reordered seeds, the joiner's seed timeout, a frame mismatch, another item list, and the sync
// check naming the first mismatching frame and part.
//
// The game here is a small stand-in for the real one: guest memory is a byte array; "eboot+0x100" points to a scene
// object that appears on a load frame, the scene points to an RNG object whose 16-byte xorshift128 state is seeded per
// boot (differently on each PC), and a check-only "pos" value moves by RNG draws and inputs.

#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "jstars/net/host_loop.h"
#include "jstars/net/state_sync.h"
#include "jstars/netcore/hash.h"
#include "jstars/netcore/sim_network.h"
#include "jstars/netcore/tests/check.h"
#include "jstars/netcore/tests/toy_game.h"
#include "pair.h"

using namespace JStars;
using Netcore::Frame;

namespace {

// ------------------------------------------------------------------------------------------------ guest stand-in
constexpr uint64_t kMemBase = 0x10000;
constexpr uint64_t kMemSize = 0x10000;
constexpr uint64_t kEboot = kMemBase;

struct FakeMem {
    std::vector<uint8_t> m = std::vector<uint8_t>(kMemSize, 0);
    uint64_t readonly_from = UINT64_MAX; // writes at or above fail (unwritable page)
    bool In(uint64_t a, size_t n) const { return a >= kMemBase && n <= kMemSize && a - kMemBase <= kMemSize - n; }
    bool Read(uint64_t a, void* d, size_t n) const {
        if (!In(a, n))
            return false;
        std::memcpy(d, m.data() + (a - kMemBase), n);
        return true;
    }
    bool Write(uint64_t a, const void* s, size_t n) {
        if (!In(a, n) || a + n > readonly_from)
            return false;
        std::memcpy(m.data() + (a - kMemBase), s, n);
        return true;
    }
    uint64_t U64(uint64_t a) const {
        uint64_t v = 0;
        Read(a, &v, 8);
        return v;
    }
    void SetU64(uint64_t a, uint64_t v) { Write(a, &v, 8); }
    Net::GuestAccess Access() {
        Net::GuestAccess g;
        g.module_base = [](const std::string& mod, uint64_t& b) {
            if (mod != "eboot")
                return false;
            b = kEboot;
            return true;
        };
        g.read = [this](uint64_t a, void* d, size_t n) { return Read(a, d, n); };
        g.write = [this](uint64_t a, const void* s, size_t n) { return Write(a, s, n); };
        return g;
    }
};

constexpr const char* kItems = "# test list\n"
                               "grng  eboot+0x100->0x28->0x78 0x10 seed\n"
                               "pos   eboot+0x200 0x8 check\n"
                               "scene eboot+0x100->0x0 0x30 check\n";

uint32_t Xorshift128(uint32_t s[4]) {
    uint32_t t = s[3];
    const uint32_t x = s[0];
    s[3] = s[2];
    s[2] = s[1];
    s[1] = x;
    t ^= t << 11;
    t ^= t >> 8;
    s[0] = t ^ x ^ (x >> 19);
    return s[0];
}

struct MiniGame {
    FakeMem mem;
    uint64_t boot_seed = 1;
    Frame load_at[2] = {300, 1500};
    Frame shift = 0;        // this copy loads `shift` frames late
    Frame inject = -1;      // flip a bit of "pos" in this frame
    uint32_t draws = 0;
    void Load(int k) {
        const uint64_t scene = kMemBase + 0x1000 + uint64_t(k) * 0x400; // second load: another address
        const uint64_t rng = scene + 0x100;
        mem.SetU64(kEboot + 0x100, scene);
        mem.SetU64(scene + 0x28, rng);
        uint32_t s[4];
        for (int i = 0; i < 4; ++i)
            s[i] = uint32_t(Netcore::Mix64(boot_seed * 4 + uint64_t(i) + uint64_t(k) * 977) | 1);
        mem.Write(rng + 0x78, s, 16);
    }
    void Advance(const Netcore::InputFrame& in, Frame f) {
        bool loaded = false;
        for (int k = 0; k < 2; ++k)
            if (f == load_at[k] + shift) {
                Load(k);
                loaded = true;
            }
        uint64_t pos = mem.U64(kEboot + 0x200);
        const uint64_t scene = mem.U64(kEboot + 0x100);
        // objects created this frame are used from the next frame on
        if (scene && !loaded && ((in[0].buttons ^ in[1].buttons ^ uint32_t(f)) & 3) == 0) {
            const uint64_t rng = mem.U64(scene + 0x28) + 0x78;
            uint32_t s[4];
            mem.Read(rng, s, 16);
            pos += Xorshift128(s) % 7;
            mem.Write(rng, s, 16);
            ++draws;
        }
        pos += uint64_t(in[0].lx) * 3 + uint64_t(in[1].lx);
        if (f == inject)
            pos ^= 0x100;
        mem.SetU64(kEboot + 0x200, pos);
    }
    uint64_t Checksum() const { return Netcore::HashCombine(mem.U64(kEboot + 0x200), draws); }
    std::vector<uint8_t> Rng() const {
        std::vector<uint8_t> b(16, 0);
        const uint64_t scene = mem.U64(kEboot + 0x100);
        if (scene)
            mem.Read(mem.U64(scene + 0x28) + 0x78, b.data(), 16);
        return b;
    }
};

// Drops the first `drop` seed packets (-1: all) going out of one PC.
class DropSeeds final : public Netcore::Transport {
public:
    DropSeeds(Netcore::Transport& in, int drop) : in_(in), left_(drop) {}
    void Send(int to, std::span<const uint8_t> d) override {
        if (Net::IsSyncPacket(d.data(), d.size()) && d.size() > 3 && d[3] == uint8_t(Net::SyncPacket::Seed) &&
            left_ != 0) {
            if (left_ > 0)
                --left_;
            ++dropped;
            return;
        }
        in_.Send(to, d);
    }
    int Receive(int& from, uint8_t* buf, size_t cap) override { return in_.Receive(from, buf, cap); }
    int dropped = 0;

private:
    Netcore::Transport& in_;
    int left_;
};

// Captures what a PC sends (unit tests: the test delivers by hand, in any order).
class Capture final : public Netcore::Transport {
public:
    void Send(int, std::span<const uint8_t> d) override { out.emplace_back(d.begin(), d.end()); }
    int Receive(int&, uint8_t*, size_t) override { return -1; }
    std::vector<std::vector<uint8_t>> out;
};

bool HasLog(const std::vector<std::string>& logs, const char* needle) {
    for (const auto& l : logs)
        if (l.find(needle) != std::string::npos)
            return true;
    return false;
}

std::vector<Net::SyncItem> Items(const char* text = kItems) {
    std::vector<Net::SyncItem> v;
    std::string err;
    Net::ParseItemList(text, v, err);
    return v;
}

// ------------------------------------------------------------------------------------------------ two PCs, sim net
struct SyncRun {
    Netcore::LinkParams link{};
    uint64_t seed = 1;
    Frame frames = 2400;
    bool sync = true;
    bool checksum = true;     // session checksum (a mismatch ends the match)
    Frame shift1 = 0;         // joiner loads late
    int drop_seeds = 0;       // host drops its first N seed packets (-1: all)
    int seed_wait_ms = 5000;
    Frame inject1 = -1;       // joiner's "pos" differs from this frame on
    const char* list1 = kItems;
    int64_t start1_us = 137'000;
};

struct SSide {
    int index = 0;
    MiniGame game;
    std::unique_ptr<DropSeeds> drop;
    std::unique_ptr<Net::StateSync> sync;
    std::unique_ptr<Net::HostLoop> loop;
    ToyGame::InputGen pad{1};
    Netcore::Input8 cur{};
    bool have_cur = false;
    int64_t now = 0;
    Frame reached = 0;
    uint64_t waits = 0;
    std::vector<uint64_t> cs;
    std::map<Frame, std::vector<uint8_t>> rng_at; // RNG bytes the frame ran with, for the frames right after a load
    std::vector<std::string> logs;
    std::vector<std::string> failures;
};

struct SyncResult {
    std::unique_ptr<SSide> s[2];
    bool finished = false;
};

SyncResult RunSync(const SyncRun& cfg) {
    SyncResult res;
    Netcore::SimNetwork net(cfg.seed);
    const int e0 = net.AddEndpoint(), e1 = net.AddEndpoint();
    net.SetAllLinks(cfg.link);
    const uint64_t nonce = 0x55AA0000ULL + cfg.seed;
    for (int i = 0; i < 2; ++i) {
        res.s[i] = std::make_unique<SSide>();
        SSide& s = *res.s[i];
        s.index = i;
        s.game.boot_seed = 1000 + uint64_t(i) * 7 + cfg.seed; // seeded per boot: differs between the PCs
        s.pad = ToyGame::InputGen(cfg.seed * 31 + uint64_t(i) + 1);
        if (i == 1) {
            s.game.shift = cfg.shift1;
            s.game.inject = cfg.inject1;
        }
        Netcore::Transport* tr = &net.Endpoint(i == 0 ? e0 : e1);
        if (i == 0 && cfg.drop_seeds != 0) {
            s.drop = std::make_unique<DropSeeds>(*tr, cfg.drop_seeds);
            tr = s.drop.get();
        }
        Net::HostLoopConfig hc;
        hc.info = Pair::BaseInfo(i == 0 ? Net::Role::Host : Net::Role::Join, nonce);
        hc.peer_address = i == 0 ? e1 : e0;
        hc.process_nonce = 0xABCD0000ULL + uint64_t(i);
        Net::HostLoopHooks h;
        SSide* sp = &s;
        h.now_us = [sp] { return sp->now; };
        if (cfg.checksum)
            h.checksum = [sp](Frame f, Net::ChecksumResult& out) {
                if (f < 0 || size_t(f) >= sp->cs.size())
                    return false;
                out.value = sp->cs[size_t(f)];
                out.region_count = 1;
                out.regions[0] = out.value;
                return true;
            };
        if (cfg.sync) {
            Net::StateSyncConfig sc;
            sc.host = i == 0;
            sc.nonce = nonce;
            sc.peer_address = hc.peer_address;
            sc.items = Items(i == 1 ? cfg.list1 : kItems);
            sc.seed_wait_ms = cfg.seed_wait_ms;
            s.sync = std::make_unique<Net::StateSync>(
                std::move(sc), *tr, s.game.mem.Access(),
                [sp](Net::StateSync::Level, const std::string& m) { sp->logs.push_back(m); });
            h.sync = s.sync.get();
        }
        s.loop = std::make_unique<Net::HostLoop>(hc, *tr, std::move(h));
    }
    const int64_t step = 250;
    const int64_t limit = int64_t(cfg.frames) * Netcore::kTickUs * 3 + 60'000'000;
    int64_t next[2] = {0, 0};
    const int64_t start[2] = {0, cfg.start1_us};
    for (int64_t t = 0; t <= limit; t += step) {
        net.SetNow(t);
        for (int i = 0; i < 2; ++i) {
            SSide& s = *res.s[i];
            if (t < start[i])
                continue;
            s.now = t;
            if (s.loop->Ended() || s.reached >= cfg.frames) {
                if ((t / step) % 20 == 0)
                    s.loop->Poll();
                continue;
            }
            if (s.now < next[i])
                continue;
            if (!s.have_cur) {
                s.cur = s.pad.Next();
                s.have_cur = true;
            }
            const Net::TickResult r = s.loop->Tick(s.cur);
            if (r.kind == Net::TickKind::Run) {
                if (r.frame != Frame(s.cs.size()))
                    s.failures.push_back("frame " + std::to_string(r.frame) + " handed out, expected " +
                                         std::to_string(s.cs.size()));
                for (int k = 0; k < 2; ++k)
                    if (r.frame == s.game.load_at[k] + 1 || r.frame == s.game.load_at[k] + 2)
                        s.rng_at[r.frame] = s.game.Rng();
                s.game.Advance(r.inputs, r.frame);
                s.cs.push_back(s.game.Checksum());
                s.have_cur = false;
                s.reached = r.frame + 1;
                next[i] = std::max(next[i] + Netcore::kTickUs, s.now - Netcore::kTickUs);
            } else if (r.kind == Net::TickKind::Wait) {
                ++s.waits;
            } else if (r.kind == Net::TickKind::Handshaking) {
                next[i] = s.now + 1000;
            }
        }
        const bool d0 = res.s[0]->reached >= cfg.frames || res.s[0]->loop->Ended();
        const bool d1 = res.s[1]->reached >= cfg.frames || res.s[1]->loop->Ended();
        if (d0 && d1) {
            res.finished = res.s[0]->reached >= cfg.frames && res.s[1]->reached >= cfg.frames;
            for (int64_t u = t; u < t + 2'000'000; u += 5000) { // let late check reports arrive
                net.SetNow(u);
                for (int i = 0; i < 2; ++i) {
                    res.s[i]->now = u;
                    res.s[i]->loop->Poll();
                }
            }
            break;
        }
    }
    return res;
}

Frame FirstDiff(const SSide& a, const SSide& b) {
    const size_t n = std::min(a.cs.size(), b.cs.size());
    for (size_t f = 0; f < n; ++f)
        if (a.cs[f] != b.cs[f])
            return Frame(f);
    return -1;
}

Netcore::LinkParams Link(double d, double j, double loss, double dup = 0, double reorder = 0) {
    Netcore::LinkParams p;
    p.delay_ms = d;
    p.jitter_ms = j;
    p.loss = loss;
    p.dup = dup;
    p.reorder = reorder;
    p.reorder_ms = 40;
    return p;
}

// ------------------------------------------------------------------------------------------------ unit tests

void TestChains() {
    Net::Chain c;
    CHECK(Net::ParseChain("eboot+0x7f1bd0->0xf0->0x10->0x10->0x188->0x28->0x78", c), "v1.02 RNG chain parses");
    CHECK(c.module == "eboot" && c.base == 0x7f1bd0 && c.offsets.size() == 6 && c.offsets[5] == 0x78,
          "chain fields: %s %llx %zu", c.module.c_str(), (unsigned long long)c.base, c.offsets.size());
    CHECK(Net::ParseChain("0x20f52d268", c) && c.module.empty() && c.base == 0x20f52d268 && c.offsets.empty(),
          "absolute address");
    CHECK(Net::ParseChain("eboot+16->8", c) && c.base == 16 && c.offsets[0] == 8, "decimal offsets");
    for (const char* bad : {"", "eboot+", "+0x10", "eboot+0x10->", "eboot+0x10->zz", "0xg1", "eboot+0x10-->0x8",
                            "eboot+-5"})
        CHECK(!Net::ParseChain(bad, c), "chain '%s' must not parse", bad);

    FakeMem mem;
    const auto g = mem.Access();
    uint64_t a = 0;
    CHECK(Net::ParseChain("eboot+0x100->0x28->0x78", c), "test chain");
    CHECK(!Net::ResolveChain(c, g, a), "null first hop fails");
    mem.SetU64(kEboot + 0x100, kMemBase + 0x2000);
    CHECK(!Net::ResolveChain(c, g, a), "null second hop fails");
    mem.SetU64(kMemBase + 0x2000 + 0x28, kMemBase + 0x3000);
    CHECK(Net::ResolveChain(c, g, a) && a == kMemBase + 0x3078, "resolves to %llx", (unsigned long long)a);
    mem.SetU64(kEboot + 0x100, 0x999999999ULL); // points outside: read fails
    CHECK(!Net::ResolveChain(c, g, a), "unreadable hop fails");
    CHECK(Net::ParseChain("other+0x10", c) && !Net::ResolveChain(c, g, a), "unknown module fails");
}

void TestLists() {
    const auto def = Net::DefaultItemsV102();
    CHECK(def.size() == 20, "default v1.02 list has %zu items", def.size());
    int seeds = 0;
    for (const auto& i : def)
        seeds += i.seed ? 1 : 0;
    CHECK(seeds == 1 && def[0].name == "grng" && def[0].size == 16 && def[0].seed, "grng is the one seed item");
    CHECK(def[0].chain == "eboot+0x7f1bd0->0xf0->0x10->0x10->0x188->0x28->0x78", "grng chain %s",
          def[0].chain.c_str());

    std::vector<Net::SyncItem> v;
    std::string err;
    // the M0 hash-list format (3 words) is a valid check-only list
    CHECK(Net::ParseItemList("# m0\ntf0 eboot+0x7e5bb8->0xd0->0x60->0x58 0x78\nebootdata eboot+0x734000 0xfc000\n",
                             v, err) &&
              v.size() == 2 && !v[0].seed && v[1].size == 0xfc000,
          "M0 list parses: %s", err.c_str());
    struct Bad {
        const char* text;
        const char* phrase;
    } bads[] = {
        {"a eboot+0x10\n", "expected"},
        {"a eboot+0x10 0\n", "size"},
        {"a eboot+0x10 0x10 maybe\n", "seed or check"},
        {"a eboot+0x10 0x10\na 0x20 0x10\n", "twice"},
        {"a eboot+0x10 0x201 seed\n", "512"},
        {"a 0x10 0x200 seed\nb 0x10 0x200 seed\nc 0x10 0x10 seed\n", "1024"},
        {"a eboot+0x10->x 0x10\n", "chain"},
        {"# nothing\n\n", "no items"},
        {"abcdefghijabcdefghijabcdefghijXY 0x10 0x10\n", "31"},
    };
    for (const auto& b : bads) {
        const bool ok = Net::ParseItemList(b.text, v, err);
        CHECK(!ok && err.find(b.phrase) != std::string::npos, "list '%s': ok=%d err '%s'", b.text, ok, err.c_str());
    }
    CHECK(!Net::ParseItemList("x 0x1 0x1\n x 0x1 0x1", v, err) && err.find("line 2") == 0, "error names the line: %s",
          err.c_str());

    auto items = Items();
    const auto more = Items("pos eboot+0x200 0x8\nextra eboot+0x300 0x10 seed\n");
    CHECK(Net::AppendCheckItems(items, more) == 1 && items.size() == 4 && !items[3].seed,
          "append skips duplicates and makes check-only");
    CHECK(Net::ItemListHash(Items()) != Net::ItemListHash(items), "list hash changes with the list");
    CHECK(Net::ItemListHash(Items()) == Net::ItemListHash(Items()), "list hash is stable");
}

void TestPackets() {
    uint8_t buf[Net::kSyncPacketCap];
    Net::SeedMsg m;
    m.seq = 7;
    m.frame = 4232;
    m.list_hash = 0x1234;
    m.entries.push_back({0, {0x30, 0x3e, 0x57, 0x3c, 0xdd, 0x7e, 0x68, 0x41, 0x5c, 0x7e, 0xc4, 0xef, 0x77, 0x0d, 0xec,
                             0x4a}});
    m.entries.push_back({3, std::vector<uint8_t>(500, 0xAB)});
    const size_t n = Net::EncodeSeed(0xFEED, m, buf, sizeof buf);
    CHECK(n > 0 && n <= Net::kSyncPacketCap && Net::IsSyncPacket(buf, n), "seed encodes (%zu bytes)", n);
    Net::SeedMsg d;
    uint64_t nonce = 0;
    CHECK(Net::DecodeSeed({buf, n}, nonce, d) && nonce == 0xFEED && d.seq == 7 && d.frame == 4232 &&
              d.list_hash == 0x1234 && d.entries.size() == 2 && d.entries[0].bytes == m.entries[0].bytes &&
              d.entries[1].item == 3 && d.entries[1].bytes.size() == 500,
          "seed round trip");
    CHECK(Net::StateSync::Hex(d.entries[0].bytes.data(), 16) == "3c573e30 41687edd efc47e5c 4aec0d77",
          "hex shows u32 words: %s", Net::StateSync::Hex(d.entries[0].bytes.data(), 16).c_str());
    int caught = 0;
    for (size_t i = 12; i < n; i += 37) { // every flipped byte past the header is caught (hash or structure)
        buf[i] ^= 0x40;
        caught += Net::DecodeSeed({buf, n}, nonce, d) ? 0 : 1;
        buf[i] ^= 0x40;
    }
    CHECK(caught == int((n - 12 + 36) / 37), "corrupted seeds rejected: %d", caught);
    for (size_t cut : {size_t(0), size_t(5), size_t(20), n - 1})
        CHECK(!Net::DecodeSeed({buf, cut}, nonce, d), "truncated seed (%zu) rejected", cut);
    Net::SeedMsg big;
    for (int k = 0; k < 17; ++k)
        big.entries.push_back({uint8_t(k), {1}});
    CHECK(Net::EncodeSeed(1, big, buf, sizeof buf) == 0, "more than 16 entries refused");

    uint32_t seq = 0;
    const size_t a = Net::EncodeSeedAck(0xFEED, 9, buf, sizeof buf);
    CHECK(a > 0 && Net::DecodeSeedAck({buf, a}, nonce, seq) && seq == 9 && nonce == 0xFEED, "ack round trip");
    CHECK(!Net::DecodeSeed({buf, a}, nonce, d), "an ack is not a seed");

    std::vector<Net::CheckReport> reps(3);
    for (int k = 0; k < 3; ++k) {
        reps[size_t(k)].frame = 60 * (k + 1);
        reps[size_t(k)].resolved = 0b101;
        reps[size_t(k)].hashes = {uint64_t(k) + 1, 0, uint64_t(k) * 99};
    }
    uint64_t lh = 0;
    std::vector<Net::CheckReport> got;
    const size_t c = Net::EncodeCheck(0xFEED, 0x77, reps, buf, sizeof buf);
    CHECK(c > 0 && Net::DecodeCheck({buf, c}, nonce, lh, got) && lh == 0x77 && got.size() == 3, "check round trip");
    CHECK(got.size() == 3 && got[0].frame == 180 && got[2].frame == 60 && got[0].hashes[2] == 198 &&
              got[1].resolved == 0b101,
          "check reports newest first");
    std::vector<Net::CheckReport> wide(3);
    for (auto& w : wide)
        w.hashes.assign(64, 5);
    const size_t cw = Net::EncodeCheck(0xFEED, 0x77, wide, buf, sizeof buf);
    CHECK(cw > 0 && cw <= Net::kSyncPacketCap && Net::DecodeCheck({buf, cw}, nonce, lh, got) && got.size() == 2,
          "64-item reports: as many as fit (%zu)", got.size());
    CHECK(!Net::DecodeCheck({buf, cw - 3}, nonce, lh, got), "truncated check rejected");
}

// Seed ordering vs. the gate, by hand: seeds delivered out of order, twice, corrupted; acks; resends.
void TestGateUnit() {
    FakeMem hm, jm;
    Capture ht, jt;
    std::vector<std::string> hl, jl;
    auto mk = [](bool host, Netcore::Transport& t, FakeMem& m, std::vector<std::string>& logs, int interval) {
        Net::StateSyncConfig c;
        c.host = host;
        c.nonce = 42;
        c.items = Items();
        c.check_interval = interval;
        c.seed_wait_ms = 1000;
        return std::make_unique<Net::StateSync>(
            std::move(c), t, m.Access(), [&logs](Net::StateSync::Level, const std::string& s) { logs.push_back(s); });
    };
    auto host = mk(true, ht, hm, hl, 0);
    auto join = mk(false, jt, jm, jl, 0);
    MiniGame hg, jg; // only Load() is used; memories are hm/jm
    hg.boot_seed = 5;
    jg.boot_seed = 6;

    // nothing resolves: no event, no hold
    CHECK(host->AtBoundary(0, 0) == Net::Gate::Proceed && join->AtBoundary(0, 0) == Net::Gate::Proceed,
          "no event, no hold");
    CHECK(ht.out.empty(), "no seed without an event");

    // load 1 on both, boundary 10
    hg.mem = hm;
    jg.mem = jm;
    hg.Load(0);
    jg.Load(0);
    hm = hg.mem;
    jm = jg.mem;
    CHECK(host->AtBoundary(10, 1000) == Net::Gate::Proceed, "the host never holds");
    CHECK(ht.out.size() == 1, "host sent seed 1 (%zu packets)", ht.out.size());
    const auto seed1 = ht.out.back();
    CHECK(join->AtBoundary(10, 1000) == Net::Gate::Hold && join->Holding(), "joiner holds frame 10");
    CHECK(join->AtBoundary(10, 2000) == Net::Gate::Hold, "still holds");

    // load 2 on the host (new address) before the joiner got seed 1: seed 2 goes out
    hg.mem = hm;
    hg.Load(1);
    hm = hg.mem;
    CHECK(host->AtBoundary(20, 3000) == Net::Gate::Proceed && ht.out.size() == 2, "host sent seed 2");
    const auto seed2 = ht.out.back();
    const auto rng2 = hg.Rng();

    // seed 2 arrives first: not the one frame 10 waits for
    join->OnPacket(seed2.data(), seed2.size(), 3500);
    CHECK(join->AtBoundary(10, 3500) == Net::Gate::Hold, "seed 2 does not open frame 10");
    // a corrupted seed 1: rejected, not acked
    auto bad = seed1;
    bad[bad.size() - 12] ^= 1;
    const size_t acks_before = jt.out.size();
    join->OnPacket(bad.data(), bad.size(), 3600);
    CHECK(jt.out.size() == acks_before && join->Stats().seed_rejects == 1, "corrupted seed not acked");
    CHECK(join->AtBoundary(10, 3600) == Net::Gate::Hold, "corrupted seed does not open the gate");
    // host resends seed 1 and 2 after 100 ms
    const size_t before = ht.out.size();
    host->Poll(3000 + 50'000);
    CHECK(ht.out.size() == before, "no resend before 100 ms");
    host->Poll(3000 + 100'000);
    CHECK(ht.out.size() == before + 2, "both unacked seeds resent (%zu)", ht.out.size() - before);
    // seed 1 arrives (twice)
    join->OnPacket(seed1.data(), seed1.size(), 4000);
    join->OnPacket(seed1.data(), seed1.size(), 4001);
    CHECK(join->Stats().seeds_received == 2, "seed 1 and 2 received once each (%u)", join->Stats().seeds_received);
    CHECK(join->AtBoundary(10, 4100) == Net::Gate::Proceed, "seed 1 opens frame 10");
    // the joiner's RNG now holds the host's load-1 bytes
    {
        MiniGame ref, own;
        ref.boot_seed = 5;
        ref.Load(0);
        own.boot_seed = 6;
        own.Load(0);
        jg.mem = jm;
        CHECK(jg.Rng() == ref.Rng(), "joiner holds the host's seed-1 RNG");
        CHECK(jg.Rng() != own.Rng(), "and no longer its own");
    }
    CHECK(join->Stats().seeds_applied == 1 && !join->Holding(), "applied 1");
    // joiner reaches load 2 at frame 20: seed 2 already here, no hold
    jg.mem = jm;
    jg.Load(1);
    jm = jg.mem;
    CHECK(join->AtBoundary(20, 5000) == Net::Gate::Proceed, "seed 2 already here: frame 20 not held");
    jg.mem = jm;
    CHECK(jg.Rng() == rng2, "joiner holds the host's seed-2 RNG");
    CHECK(join->Stats().seeds_applied == 2 && join->Stats().seed_frame_mismatches == 0, "applied 2, frames match");
    // acks: one per received copy, delivered to the host
    int acks = 0;
    for (const auto& p : jt.out) {
        if (p.size() > 3 && p[3] == uint8_t(Net::SyncPacket::SeedAck)) {
            host->OnPacket(p.data(), p.size(), 6000);
            ++acks;
        }
    }
    CHECK(acks == 3, "joiner acked each good copy (%d)", acks);
    CHECK(host->Stats().seeds_acked == 2, "host saw both acks (%u)", host->Stats().seeds_acked);
    const size_t after_ack = ht.out.size();
    host->Poll(10'000'000);
    CHECK(ht.out.size() == after_ack, "nothing resent once acked");
    CHECK(HasLog(hl, "seed 1 sent at frame 10: grng = ") && HasLog(jl, "seed 1 applied before frame 10: grng = "),
          "both sides log the seed");
    // a seed for another session is ignored
    auto other = seed1;
    other[4] ^= 1; // nonce byte
    const size_t acks_now = jt.out.size();
    join->OnPacket(other.data(), other.size(), 7000);
    CHECK(jt.out.size() == acks_now, "other session's seed ignored");

    // timeout: event with no seed
    auto j2 = mk(false, jt, jm, jl, 0);
    CHECK(j2->AtBoundary(30, 0) == Net::Gate::Hold, "fresh joiner holds on its first event");
    CHECK(j2->AtBoundary(30, 999'000) == Net::Gate::Hold, "holds below the limit");
    CHECK(j2->AtBoundary(30, 1'000'000) == Net::Gate::Proceed && j2->Stats().seed_timeouts == 1,
          "gives up after seed_wait_ms");
    CHECK(HasLog(jl, "did not arrive within 1000 ms"), "timeout logged");

    // unwritable memory on the joiner: rejected and logged, frame still runs
    FakeMem rm = hm;
    rm.readonly_from = kMemBase; // everything read-only
    Capture rt;
    std::vector<std::string> rl;
    auto j3 = mk(false, rt, rm, rl, 0);
    CHECK(j3->AtBoundary(20, 0) == Net::Gate::Hold, "read-only joiner holds");
    j3->OnPacket(seed1.data(), seed1.size(), 1);
    CHECK(j3->AtBoundary(20, 2) == Net::Gate::Proceed, "read-only joiner proceeds");
    CHECK(j3->Stats().seeds_applied == 0 && j3->Stats().seed_rejects == 1 && j3->Stats().seed_frame_mismatches == 1,
          "write failure counted (applied %u rejects %u)", j3->Stats().seeds_applied, j3->Stats().seed_rejects);
    CHECK(HasLog(rl, "writing grng at") && HasLog(rl, "seed 1 is from host frame 10, applied here before frame 20"),
          "write failure and frame mismatch logged");
}

// Sync check by hand: equal reports pass, a differing part is named with its frame.
void TestCheckUnit() {
    FakeMem hm, jm;
    Capture ht, jt;
    std::vector<std::string> hl, jl;
    auto mk = [](bool host, Netcore::Transport& t, FakeMem& m, std::vector<std::string>& logs) {
        Net::StateSyncConfig c;
        c.host = host;
        c.nonce = 43;
        c.items = Items();
        c.check_interval = 60;
        return std::make_unique<Net::StateSync>(
            std::move(c), t, m.Access(), [&logs](Net::StateSync::Level, const std::string& s) { logs.push_back(s); });
    };
    auto h = mk(true, ht, hm, hl);
    auto j = mk(false, jt, jm, jl);
    auto deliver = [](Capture& from, Net::StateSync& to) {
        for (const auto& p : from.out)
            to.OnPacket(p.data(), p.size(), 0);
        from.out.clear();
    };
    for (Frame f = 1; f <= 240; ++f) {
        if (f == 150) { // the joiner's pos differs from here on
            uint64_t v = 5;
            jm.Write(kEboot + 0x200, &v, 8);
        }
        h->AtBoundary(f, f * 33333);
        j->AtBoundary(f, f * 33333);
        if (f % 2 == 0) { // reports cross in both orders
            deliver(ht, *j);
            deliver(jt, *h);
        } else {
            deliver(jt, *h);
            deliver(ht, *j);
        }
    }
    for (auto* s : {h.get(), j.get()}) {
        const auto& st = s->Stats();
        CHECK(st.checks_local == 4 && st.checks_compared == 4, "4 checks compared (%u / %u)", st.checks_local,
              st.checks_compared);
        CHECK(st.checks_ok == 2 && st.check_mismatches == 2, "2 OK, 2 mismatched (%u / %u)", st.checks_ok,
              st.check_mismatches);
        CHECK(st.first_desync_frame == 180 && st.first_desync_parts == "pos", "first desync at %d: '%s'",
              st.first_desync_frame, st.first_desync_parts.c_str());
        CHECK(s->FirstMismatch()[1] == 180 && s->FirstMismatch()[0] == -1, "per-part first mismatch");
    }
    CHECK(HasLog(hl, "desync at frame 180: pos") && HasLog(jl, "desync at frame 180: pos"),
          "both log 'desync at frame 180: pos'");
    CHECK(HasLog(hl, "check at frame 60 OK"), "first OK check logged");

    // another item list: reports ignored, logged once
    Capture xt;
    std::vector<std::string> xl;
    FakeMem xm;
    Net::StateSyncConfig c;
    c.host = false;
    c.nonce = 43;
    c.items = Items("pos eboot+0x200 0x8 check\n");
    c.check_interval = 60;
    Net::StateSync x(std::move(c), xt, xm.Access(), [&xl](Net::StateSync::Level, const std::string& s) {
        xl.push_back(s);
    });
    h->AtBoundary(300, 0);
    for (const auto& p : ht.out)
        x.OnPacket(p.data(), p.size(), 0);
    CHECK(x.Stats().list_mismatch && HasLog(xl, "another item list"), "other list detected");
}

// ------------------------------------------------------------------------------------------------ end to end

void Baseline() {
    SyncRun r;
    r.sync = false;
    r.frames = 900;
    const auto res = RunSync(r);
    const auto& e = res.s[0]->loop->End();
    CHECK(e.kind == Net::EndKind::Desync && e.frame > 300 && e.frame < 400,
          "without the seed sync the copies desync after the load: %s at %d", Net::EndKindName(e.kind), e.frame);
}

void Synced(const char* name, Netcore::LinkParams link, uint64_t seed, int drop_seeds = 0) {
    SyncRun r;
    r.link = link;
    r.seed = seed;
    r.drop_seeds = drop_seeds;
    const auto res = RunSync(r);
    const SSide& h = *res.s[0];
    const SSide& j = *res.s[1];
    CHECK(res.finished, "%s: did not finish: %d / %d, ended %s / %s (%s)", name, h.reached, j.reached,
          Net::EndKindName(h.loop->End().kind), Net::EndKindName(j.loop->End().kind), j.loop->End().message.c_str());
    CHECK(FirstDiff(h, j) == -1, "%s: states differ from frame %d", name, FirstDiff(h, j));
    CHECK(h.failures.empty() && j.failures.empty(), "%s: %s", name,
          h.failures.empty() ? (j.failures.empty() ? "" : j.failures[0].c_str()) : h.failures[0].c_str());
    const auto& hs = h.sync->Stats();
    const auto& js = j.sync->Stats();
    CHECK(hs.events == 2 && js.events == 2, "%s: events %u / %u", name, hs.events, js.events);
    CHECK(hs.seeds_sent == 2 && js.seeds_applied == 2 && js.seed_frame_mismatches == 0 && js.seed_timeouts == 0 &&
              js.seed_rejects == 0,
          "%s: sent %u applied %u mismatches %u timeouts %u rejects %u", name, hs.seeds_sent, js.seeds_applied,
          js.seed_frame_mismatches, js.seed_timeouts, js.seed_rejects);
    CHECK(hs.holds == 0, "%s: the host never holds (%u)", name, hs.holds);
    // ordering: the frames right after each load ran with the same RNG bytes on both PCs
    for (const auto& [f, bytes] : h.rng_at) {
        const auto it = j.rng_at.find(f);
        CHECK(it != j.rng_at.end() && it->second == bytes, "%s: frame %d ran with another RNG on the joiner", name,
              f);
    }
    CHECK(h.rng_at.size() == 4, "%s: recorded %zu post-load frames", name, h.rng_at.size());
    CHECK(js.checks_compared >= js.checks_local * 8 / 10 && js.checks_local >= 38 && js.check_mismatches == 0 &&
              hs.check_mismatches == 0 && hs.checks_compared >= hs.checks_local * 8 / 10,
          "%s: checks local %u/%u compared %u/%u mismatched %u/%u", name, hs.checks_local, js.checks_local,
          hs.checks_compared, js.checks_compared, hs.check_mismatches, js.check_mismatches);
    if (drop_seeds > 0) {
        CHECK(h.drop && h.drop->dropped == drop_seeds && hs.seed_packets >= 2u + unsigned(drop_seeds),
              "%s: dropped %d, sent %u packets", name, h.drop ? h.drop->dropped : -1, hs.seed_packets);
        CHECK(js.holds > 0, "%s: the joiner held while seeds were lost", name);
    }
    char key[96];
    std::snprintf(key, sizeof key, "%s_joiner_held_ticks", name);
    RESULT(key, "%u", js.holds);
    std::snprintf(key, sizeof key, "%s_checks_compared", name);
    RESULT(key, "%u", js.checks_compared);
    std::snprintf(key, sizeof key, "%s_seed_packets", name);
    RESULT(key, "%u", hs.seed_packets);
}

void FrameMismatch() {
    SyncRun r;
    r.shift1 = 1; // the joiner's scene appears one frame later
    r.checksum = false;
    r.frames = 1800;
    const auto res = RunSync(r);
    const auto& js = res.s[1]->sync->Stats();
    CHECK(res.finished, "frame mismatch: finished");
    CHECK(js.seeds_applied == 2 && js.seed_frame_mismatches == 2, "frame mismatch: applied %u, mismatches %u",
          js.seeds_applied, js.seed_frame_mismatches);
    CHECK(HasLog(res.s[1]->logs, "seed 1 is from host frame 301, applied here before frame 302"),
          "frame mismatch logged");
}

void SeedTimeout() {
    SyncRun r;
    r.drop_seeds = -1;
    r.seed_wait_ms = 400;
    r.checksum = false;
    r.frames = 1800;
    const auto res = RunSync(r);
    const auto& js = res.s[1]->sync->Stats();
    CHECK(res.finished, "timeout: the match goes on (%d / %d, %s)", res.s[0]->reached, res.s[1]->reached,
          Net::EndKindName(res.s[1]->loop->End().kind));
    CHECK(js.seed_timeouts == 2 && js.seeds_applied == 0, "timeout: %u timeouts, %u applied", js.seed_timeouts,
          js.seeds_applied);
    CHECK(js.first_desync_frame > 300 && js.first_desync_parts.find("grng") != std::string::npos,
          "timeout: the sync check names grng (frame %d, '%s')", js.first_desync_frame,
          js.first_desync_parts.c_str());
}

void CheckReportsMismatch() {
    SyncRun r;
    r.inject1 = 777; // joiner's pos differs after frame 777 runs
    r.checksum = false;
    r.frames = 1200;
    r.link = Link(40, 8, 0.02);
    const auto res = RunSync(r);
    CHECK(res.finished, "check mismatch: finished");
    for (int i = 0; i < 2; ++i) {
        const auto& st = res.s[i]->sync->Stats();
        // frame 780's boundary = state after 779: the first check after the injection
        CHECK(st.first_desync_frame == 780 && st.first_desync_parts == "pos", "side %d: first desync %d '%s'", i,
              st.first_desync_frame, st.first_desync_parts.c_str());
        CHECK(HasLog(res.s[i]->logs, "desync at frame 780: pos"), "side %d logs 'desync at frame 780: pos'", i);
        CHECK(st.checks_ok >= 10, "side %d: %u checks OK before", i, st.checks_ok);
    }
    RESULT("check_mismatch_first_frame", "%d", res.s[0]->sync->Stats().first_desync_frame);
}

void OtherList() {
    SyncRun r;
    r.list1 = "grng eboot+0x100->0x28->0x78 0x10 seed\npos eboot+0x200 0x8 check\n";
    r.checksum = false;
    r.frames = 900;
    const auto res = RunSync(r);
    const auto& js = res.s[1]->sync->Stats();
    CHECK(res.finished, "other list: finished");
    CHECK(js.seeds_applied == 0 && js.seed_rejects >= 1 && js.list_mismatch, "other list: applied %u rejects %u",
          js.seeds_applied, js.seed_rejects);
    CHECK(HasLog(res.s[1]->logs, "another item list"), "other list logged");
}

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    TestChains();
    TestLists();
    TestPackets();
    TestGateUnit();
    TestCheckUnit();
    Baseline();
    Synced("sync_link_0_0_0", Link(0, 0, 0), 1);
    Synced("sync_link_60_10_1", Link(60, 10, 0.01), 2);
    Synced("sync_link_130_36_2", Link(130, 36, 0.02), 3);
    Synced("sync_lossy_dup_reorder", Link(50, 20, 0.05, 0.05, 0.10), 4);
    Synced("sync_first_seeds_lost", Link(30, 5, 0), 5, 3);
    if (Check::g_long)
        for (uint64_t s = 10; s < 16; ++s)
            Synced("long_lossy", Link(80, 30, 0.05, 0.05, 0.10), s);
    FrameMismatch();
    SeedTimeout();
    CheckReportsMismatch();
    OtherList();
    return Check::Finish("state_sync_test");
}
