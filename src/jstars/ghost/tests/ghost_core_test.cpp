// SPDX-FileCopyrightText: Copyright 2026 jamesdwise45-spec
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Host test of src/jstars/ghost/ghost_core.h (ghost CPU Phase 1): the .jghost loader and its refusals (plus random mutations),
// the situation key against the shared vectors from ghost_build.py, the back-off lookup, the policy's determinism, its pad (fight
// buttons only, chunks played as written), the levels and the stick maths. No game, no GPU.
//   ghost_core_test <ghost_key_vectors.csv> <synth.jghost> <synth_style.jghost>
#include "../ghost_core.h"   // (and ghost_tune.h, which it includes)
#include <algorithm>
#include <cstdio>
#include <iterator>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>
static int fails = 0, checks = 0;
#define CHECK(c) do { checks++; if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)
using namespace jgh;

static std::vector<uint8_t> slurp(const char* p)
{
    std::ifstream f(p, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}
static void put32(std::vector<uint8_t>& d, size_t o, uint32_t v) { for (int i = 0; i < 4; i++) d[o + i] = (uint8_t)(v >> (8 * i)); }
static void reseal(std::vector<uint8_t>& d)   // a body edit with a fresh SHA, so the rule behind the SHA is the one tested
{
    JStars::Sha256 h; h.update(d.data() + kHeader, d.size() - kHeader); const JStars::Sha256Digest g = h.finish();
    std::memcpy(d.data() + 84, g.data(), 32);
}
static size_t sec_off(const std::vector<uint8_t>& d, const char* t, uint32_t* size = nullptr)
{
    const uint8_t* b = d.data() + kHeader;
    for (uint32_t i = 0; i < rd16(b); i++) if (rd32(b + 4 + 12 * i) == tag(t)) { if (size) *size = rd32(b + 12 + 12 * i); return kHeader + rd32(b + 8 + 12 * i); }
    return 0;
}

int main(int argc, char** argv)
{
    if (argc < 4) { std::printf("usage: ghost_core_test vectors.csv synth.jghost synth_style.jghost\n"); return 2; }
    // ---- the key: the same as the Python builder's, row by row
    Ghost tg; tg.mask = kMaskAll;
    {
        std::ifstream f(argv[1]); std::string line; int n = 0, bad = 0;
        while (std::getline(f, line)) {
            if (line.empty() || (line.size() > 1 && line[0] == 'F' && line[1] == ',')) continue;   // "F," rows: the family vectors (ghost_tune_test)
            if (line[0] == '#') {
                const size_t p = line.find("move map:");
                if (p != std::string::npos) { std::istringstream is(line.substr(p + 9)); std::string kv;
                    while (is >> kv) { const size_t c = kv.find(':'); tg.move.push_back({ (uint32_t)std::stoul(kv.substr(0, c)), (uint8_t)std::stoi(kv.substr(c + 1)) }); }
                    std::sort(tg.move.begin(), tg.move.end()); }
                continue;
            }
            std::vector<std::string> c; std::stringstream ss(line); std::string x;
            while (std::getline(ss, x, ',')) c.push_back(x);
            if (c.size() != 24 + 3 + 4) { bad++; continue; }
            auto ob = [&](int b) { Obs o; o.ok = std::stoi(c[b]) != 0; o.x = std::stof(c[b + 1]); o.y = std::stof(c[b + 2]); o.z = std::stof(c[b + 3]); o.yaw = std::stof(c[b + 4]);
                                   o.hp = std::stoi(c[b + 5]); o.hp_max = std::stoi(c[b + 6]); o.act = std::stoi(c[b + 7]); return o; };
            const Obs me = ob(0), on = ob(8), ot = ob(16);
            tg.mask = (uint16_t)std::stoi(c[26]);
            uint8_t fe[kFeats]; features(tg, me, on, ot, std::stoi(c[24]), std::stoi(c[25]), fe);
            for (int lv = 0; lv < 4; lv++) { const uint64_t want = std::stoull(c[27 + lv], nullptr, 16); if (make_key(lv, fe) != want) { bad++; if (bad < 4) std::printf("key mismatch line %d L%d: %016llX want %016llX\n", n, lv, (unsigned long long)make_key(lv, fe), (unsigned long long)want); } }
            n++;
        }
        CHECK(n >= 300); CHECK(bad == 0);
        std::printf("key vectors: %d rows, %d mismatches\n", n, bad);
    }
    // ---- the loader
    const std::vector<uint8_t> good = slurp(argv[2]), sty = slurp(argv[3]);
    Ghost g; std::string why;
    CHECK(good.size() > 1000);
    CHECK(load(good.data(), good.size(), &g, &why)); if (!why.empty()) std::printf("load: %s\n", why.c_str());
    CHECK(g.character == 39 && g.alias == "synth test" && (g.flags & 1) && g.level == 4 && g.gameplay == kGameplayId && !g.style.on);
    {   // review G1: the band a builder-written file carries is the band the shared vectors were made with (and the C++ default), so the
        // runtime key (which uses the file's BAND) cannot drift from the builder's; and the vectors again with the file's own band
        const Band d;
        bool same = g.band.h_lo == d.h_lo && g.band.h_hi == d.h_hi && g.band.a_front == d.a_front && g.band.a_side == d.a_side && g.band.air_y == d.air_y
                    && g.band.hp_low == d.hp_low && g.band.hp_gap == d.hp_gap && g.band.vg[0] == d.vg[0] && g.band.vg[1] == d.vg[1];
        for (int i = 0; i < 5; i++) same = same && g.band.dist[i] == d.dist[i];
        CHECK(same);
        CHECK(g.band.air_y >= 100.0f);   // airborne comes from the action class only (stage floors differ: 0.6 and -0.05 on stage 2)
        tg.band = g.band;
        std::ifstream f(argv[1]); std::string line; int n = 0, bad = 0;
        while (std::getline(f, line)) {
            if (line.empty() || line[0] == '#') continue;
            std::vector<std::string> c; std::stringstream ss(line); std::string x;
            while (std::getline(ss, x, ',')) c.push_back(x);
            if (c.size() != 31) continue;
            auto ob = [&](int b) { Obs o; o.ok = std::stoi(c[b]) != 0; o.x = std::stof(c[b + 1]); o.y = std::stof(c[b + 2]); o.z = std::stof(c[b + 3]); o.yaw = std::stof(c[b + 4]);
                                   o.hp = std::stoi(c[b + 5]); o.hp_max = std::stoi(c[b + 6]); o.act = std::stoi(c[b + 7]); return o; };
            tg.mask = (uint16_t)std::stoi(c[26]);
            uint8_t fe[kFeats]; features(tg, ob(0), ob(8), ob(16), std::stoi(c[24]), std::stoi(c[25]), fe);
            for (int lv = 0; lv < 4; lv++) if (make_key(lv, fe) != std::stoull(c[27 + lv], nullptr, 16)) bad++;
            n++;
        }
        CHECK(n >= 300 && bad == 0);
        std::printf("key vectors with the file's own BAND: %d rows, %d mismatches\n", n, bad);
    }
    CHECK(!g.act.empty() && !g.keys[3].empty() && !g.choi.empty() && g.lev[3].temp == 1.0f && g.lev[0].mistakes > 0);
    Ghost gs; CHECK(load(sty.data(), sty.size(), &gs, &why) && gs.style.on && gs.style.cls[kLight] == 2.0f);
    { Ghost x; CHECK(!load(good.data(), good.size(), &x, &why, kGameplayId ^ 1) && why.find("gameplay id") != std::string::npos); }   // another game build of fighting
    { Ghost x; CHECK(!load(good.data(), good.size(), &x, &why, kGameplayId, 17) && why.find("character") != std::string::npos); }
    CHECK(load(good.data(), good.size(), &g, &why, kGameplayId, 39));
    auto refused = [&](std::vector<uint8_t> d, const char* expect) { Ghost x; std::string w; const bool ok = load(d.data(), d.size(), &x, &w);
        if (ok || w.find(expect) == std::string::npos) std::printf("  expected refusal '%s', got %s '%s'\n", expect, ok ? "loaded" : "refused", w.c_str()); return !ok && w.find(expect) != std::string::npos; };
    { auto d = good; d.resize(d.size() - 1); CHECK(refused(d, "body size")); }
    { auto d = good; d.resize(100); CHECK(refused(d, "size")); }
    { auto d = good; d[0] = 'X'; CHECK(refused(d, "magic")); }
    { auto d = good; d[8] = 3; CHECK(refused(d, "format version")); }
    { auto d = good; d[8] = 0; CHECK(refused(d, "format version")); }
    // ---- forward-compatible loader (GHOST_ECOSYSTEM_PLAN 4.2): format 1 and 2 load; a lower-case (optional) section is skipped; an unknown
    // upper-case one, or an optional one that breaks a rule (outside the body, overlapping, twice, bad tag), is refused
    {
        Ghost g1; CHECK(load(good.data(), good.size(), &g1, &why) && g1.version == 1 && g1.skipped.empty());   // the old (format 1) ghost
        // a copy of `src` with one more section (tag t, data) at the end of the body; ovl: point it at the first section's bytes instead
        auto add_sec = [&](const std::vector<uint8_t>& src, const char* t, const std::vector<uint8_t>& data, int ver, bool ovl = false, int64_t off_fix = -1) {
            std::vector<uint8_t> d(src.begin(), src.begin() + kHeader);
            const uint8_t* b = src.data() + kHeader; const uint32_t cnt = rd16(b);
            std::vector<uint8_t> body; body.push_back((uint8_t)(cnt + 1)); body.push_back((uint8_t)((cnt + 1) >> 8)); body.push_back(0); body.push_back(0);
            const size_t old_tab = 4 + 12 * cnt, new_tab = old_tab + 12;
            uint32_t first_off = 0;
            for (uint32_t i = 0; i < cnt; i++) {
                const uint8_t* e = b + 4 + 12 * i; const uint32_t off = rd32(e + 4) + 12; if (!i) first_off = off;
                for (int k = 0; k < 4; k++) body.push_back(e[k]);
                for (int k = 0; k < 4; k++) body.push_back((uint8_t)(off >> (8 * k)));
                for (int k = 0; k < 4; k++) body.push_back(e[8 + k]);
            }
            const uint32_t rest = (uint32_t)(src.size() - kHeader - old_tab);
            uint32_t noff = (uint32_t)(new_tab + rest);
            if (ovl) noff = first_off;
            if (off_fix >= 0) noff = (uint32_t)off_fix;
            for (int k = 0; k < 4; k++) body.push_back((uint8_t)t[k]);
            for (int k = 0; k < 4; k++) body.push_back((uint8_t)(noff >> (8 * k)));
            for (int k = 0; k < 4; k++) body.push_back((uint8_t)(data.size() >> (8 * k)));
            body.insert(body.end(), b + old_tab, b + old_tab + rest);
            body.insert(body.end(), data.begin(), data.end());
            d.insert(d.end(), body.begin(), body.end());
            put32(d, 80, (uint32_t)body.size()); d[8] = (uint8_t)ver; d[9] = 0;
            reseal(d);
            return d;
        };
        const std::vector<uint8_t> idnt(96, 0);
        { auto d = add_sec(good, "idnt", idnt, 2); Ghost x; std::string w;
          CHECK(load(d.data(), d.size(), &x, &w) && x.version == 2 && x.skipped.size() == 1 && x.skipped[0] == tag("idnt"));
          if (!w.empty()) std::printf("idnt load: %s\n", w.c_str());
          CHECK(x.act.size() == g1.act.size() && x.choi.size() == g1.choi.size() && x.keys[3].size() == g1.keys[3].size() && x.lev[0].mistakes == g1.lev[0].mistakes);   // same tables
          Policy pa, pb; pa.reset(&g1, nullptr, 4, 77); pb.reset(&x, nullptr, 4, 77); Obs me, op; me.ok = op.ok = true; me.hp = op.hp = me.hp_max = op.hp_max = 1000; op.z = 3; me.act = op.act = 0;
          bool same = true; for (int t = 0; t < 2000; t++) { const Out a = pa.tick(me, op, 0), c = pb.tick(me, op, 0); same = same && a.buttons == c.buttons && a.dir == c.dir && a.cpu == c.cpu; }
          CHECK(same); }   // an optional section changes nothing the ghost does
        { auto d = add_sec(good, "idnt", idnt, 1); Ghost x; CHECK(load(d.data(), d.size(), &x, &why) && x.skipped.size() == 1); }   // the rule is the tag's, not the version's
        { auto d = add_sec(good, "zzzz", std::vector<uint8_t>(7, 1), 2); Ghost x; CHECK(load(d.data(), d.size(), &x, &why) && x.skipped.size() == 1); }   // any size
        CHECK(refused(add_sec(good, "IDNT", idnt, 2), "unknown section"));        // an unknown REQUIRED (upper-case) section
        CHECK(refused(add_sec(good, "idnt", idnt, 2, true), "sections overlap"));   // optional, but over another section's bytes
        CHECK(refused(add_sec(good, "idnt", idnt, 2, false, 0x7FFFFFF0), "section outside the body"));
        CHECK(refused(add_sec(good, "id\x01t", idnt, 2), "section tag"));
        { auto d1 = add_sec(good, "idnt", idnt, 2); auto d2 = add_sec(d1, "idnt", std::vector<uint8_t>(4, 0), 2); CHECK(refused(d2, "section twice")); }
        { auto d = add_sec(good, "idnt", idnt, 2); d[d.size() - 1] ^= 1; CHECK(refused(d, "SHA-256")); }   // a corrupt optional section still fails the body hash
        { auto d = add_sec(good, "idnt", idnt, 2); d[8] = 3; CHECK(refused(d, "format version")); }
    }
    { auto d = good; d[good.size() - 1] ^= 1; CHECK(refused(d, "SHA-256")); }
    { auto d = good; d[130] = 1; CHECK(refused(d, "reserved")); }
    { auto d = good; d[40] = '!'; CHECK(refused(d, "alias")); }
    { auto d = good; put32(d, 16, 0); CHECK(refused(d, "schema")); }
    { auto d = good; uint32_t sz; const size_t o = sec_off(d, "ACTN", &sz); d[o + 4] = 0x08; d[o + 5] = 0x00; reseal(d); CHECK(refused(d, "ACTN")); }   // START in a step
    { auto d = good; const size_t o = sec_off(d, "ACTN"); d[o] = 17; reseal(d); CHECK(refused(d, "ACTN")); }
    { auto d = good; uint32_t sz; const size_t o = sec_off(d, "KEY3", &sz); if (sz >= 32) { std::swap_ranges(d.begin() + o, d.begin() + o + 16, d.begin() + o + 16); reseal(d); CHECK(refused(d, "KEY order")); } }
    { auto d = good; const size_t o = sec_off(d, "CHOI"); d[o] = 0xFF; d[o + 1] = 0xFF; reseal(d); CHECK(refused(d, "CHOI")); }
    { auto d = good; const size_t o = sec_off(d, "LEVL"); d[o] = 0; d[o + 1] = 0; reseal(d); CHECK(refused(d, "LEVL")); }
    { auto d = good; d[kHeader + 4] = 'Z'; reseal(d); CHECK(refused(d, "unknown section")); }
    { // random mutations of the body: never a crash, never a load of a changed body (the SHA), and resealed ones only load if valid
        std::srand(5); int loaded_changed = 0, resealed_ok = 0;
        for (int i = 0; i < 20000; i++) {
            auto d = good; const int nb = 1 + std::rand() % 4;
            for (int k = 0; k < nb; k++) d[kHeader + (size_t)std::rand() % (d.size() - kHeader)] ^= (uint8_t)(1 + std::rand() % 255);
            Ghost x; std::string w;
            if (d != good && load(d.data(), d.size(), &x, &w)) loaded_changed++;
            reseal(d); if (load(d.data(), d.size(), &x, &w)) resealed_ok++;   // must not crash; may load when the change is benign (counts)
        }
        CHECK(loaded_changed == 0);
        std::printf("mutations: 20000, changed bodies loaded without a fresh SHA: %d, resealed that still pass the rules: %d\n", loaded_changed, resealed_ok);
    }
    // ---- the policy: synthetic fight rows
    auto run = [&](const Ghost& gh, int level, uint64_t seed, std::vector<uint32_t>* stream, Stats* st) {
        Policy p; p.reset(&gh, nullptr, level, seed);
        std::srand(9);
        Obs me, op; me.ok = op.ok = true; me.hp = op.hp = me.hp_max = op.hp_max = 400000;
        const int32_t acts[] = { 0, 10, 23, 35, 88, 60, 50, 70 };
        int bad = 0;
        for (int t = 0; t < 10000; t++) {
            if (t % 7 == 0) { me.act = acts[std::rand() % 8]; op.act = acts[std::rand() % 8]; }
            me.x = (float)(std::rand() % 2000) / 100.0f - 10; me.z = 0; op.x = 0; op.z = (float)(std::rand() % 400) / 100.0f; me.yaw = 90;
            if (me.act == 70) me.hp -= 100;
            const Out o = p.tick(me, op, t % 9000);
            if (o.buttons & ~kFightButtons) bad++;
            if (stream) stream->push_back(((uint32_t)o.buttons << 16) | ((uint32_t)o.dir << 8) | ((uint32_t)o.mag << 4) | (o.cpu ? 1u : 0u));
        }
        if (st) *st = p.stats();
        return bad;
    };
    std::vector<uint32_t> s1, s2, s3; Stats a1, a4;
    CHECK(run(g, 4, 1234, &s1, &a4) == 0);
    run(g, 4, 1234, &s2, nullptr); run(g, 4, 999, &s3, nullptr);
    CHECK(s1 == s2); CHECK(s1 != s3);
    CHECK(run(g, 1, 1234, nullptr, &a1) == 0);
    CHECK(a4.decisions > 300 && a4.src[kSrcMistake] == 0 && a1.src[kSrcMistake] > 0);
    { uint32_t sum = 0; for (int i = 0; i < kSrcN; i++) sum += a4.src[i]; CHECK(sum == a4.decisions); }
    { int press = 0; for (uint32_t v : s1) press += (v >> 16) != 0; CHECK(press > 500); }
    std::printf("policy: level 4 decisions %u (L0 %u L1 %u L2 %u L3 %u cpu %u), level 1 decisions %u mistakes %u, punished %u\n", a4.decisions, a4.src[0], a4.src[1],
                a4.src[2], a4.src[3], a4.src[kSrcCpu], a1.decisions, a1.src[kSrcMistake], a4.punished);
    // ---- anti-repetition (JSTARS_GHOST_NOREPEAT, off by default): off = the stream above, unchanged; on = deterministic, fewer long runs of one pick
    {
        auto run_nr = [&](int limit, uint64_t seed, std::vector<uint32_t>* stream, int* longest, Stats* st) {
            Policy p; p.reset(&g, nullptr, 4, seed); p.set_no_repeat(limit);
            std::srand(9);
            Obs me, op; me.ok = op.ok = true; me.hp = op.hp = me.hp_max = op.hp_max = 400000;
            const int32_t acts[] = { 0, 10, 23, 35, 88, 60, 50, 70 };
            int last = -2, runlen = 0; *longest = 0;
            for (int t = 0; t < 10000; t++) {
                if (t % 7 == 0) { me.act = acts[std::rand() % 8]; op.act = acts[std::rand() % 8]; }
                me.x = (float)(std::rand() % 2000) / 100.0f - 10; me.z = 0; op.x = 0; op.z = (float)(std::rand() % 400) / 100.0f; me.yaw = 90;
                if (me.act == 70) me.hp -= 100;
                Trace tr{}; bool dec = false;
                const Out o = p.tick(me, op, t % 9000, &tr, &dec);
                if (dec && tr.action >= 0) { if (tr.action == last) runlen++; else { last = tr.action; runlen = 1; } if (runlen > *longest) *longest = runlen; }
                if (stream) stream->push_back(((uint32_t)o.buttons << 16) | ((uint32_t)o.dir << 8) | ((uint32_t)o.mag << 4) | (o.cpu ? 1u : 0u));
            }
            *st = p.stats();
        };
        std::vector<uint32_t> off, on1, on2; int l_off = 0, l_on = 0, l_on2 = 0; Stats s_off, s_on, s_on2;
        run_nr(0, 1234, &off, &l_off, &s_off);
        run_nr(3, 1234, &on1, &l_on, &s_on);
        run_nr(3, 1234, &on2, &l_on2, &s_on2);
        CHECK(off == s1 && s_off.no_repeat == 0);          // off: the very same stream as without the feature
        CHECK(on1 == on2 && s_on.no_repeat == s_on2.no_repeat);   // on: deterministic for a seed
        CHECK(l_on <= l_off);                               // never a longer run of one pick
        CHECK(s_on.decisions > 300);
        std::printf("anti-repetition (varied fight): longest run of one pick %d off, %d with 3 (left out %u times in %u decisions)\n", l_off, l_on, s_on.no_repeat, s_on.decisions);
        // one unchanging situation (the same key every decision): there the ghost would repeat; with the cap it must not exceed it
        // whenever another choice is close
        auto still = [&](int limit, int* longest, Stats* st, std::vector<int>* picks) {
            Policy p; p.reset(&g, nullptr, 4, 4321); p.set_no_repeat(limit);
            Obs me, op; me.ok = op.ok = true; me.hp = op.hp = me.hp_max = op.hp_max = 400000; me.act = 0; op.act = 0; op.z = 3; me.yaw = 0;
            int last = -2, runlen = 0; *longest = 0;
            for (int t = 0; t < 6000; t++) {
                Trace tr{}; bool dec = false; p.tick(me, op, 0, &tr, &dec);
                if (dec && tr.action >= 0) { picks->push_back(tr.action); if (tr.action == last) runlen++; else { last = tr.action; runlen = 1; } if (runlen > *longest) *longest = runlen; }
            }
            *st = p.stats();
        };
        int lo = 0, ln = 0; Stats so, sn; std::vector<int> po, pn;
        still(0, &lo, &so, &po); still(2, &ln, &sn, &pn);
        CHECK(so.no_repeat == 0 && sn.decisions > 50);
        CHECK(lo < 3 || (sn.no_repeat > 0 && ln < lo));   // the plain ghost repeated 3+ times: the cap stepped in and shortened the run
        std::printf("anti-repetition (one situation): longest run %d off, %d with 2 (left out %u times in %u decisions)\n", lo, ln, sn.no_repeat, sn.decisions);
    }
    // ---- the sequence layer (ngrm, test17): on by default when the file has one; off = the plain ghost exactly
    {
        CHECK(!g.ngram.empty());   // the synth build writes one
        Ghost plain = g; plain.ngram.clear();
        auto hits = [&](const Ghost& gh, bool on, std::vector<uint32_t>* stream, Stats* st) {
            Policy p; p.reset(&gh, nullptr, 4, 99); p.set_ngram(on);
            std::srand(11);
            Obs me, op; me.ok = op.ok = true; me.hp = op.hp = me.hp_max = op.hp_max = 400000;
            const int32_t acts[] = { 0, 10, 23, 35, 88, 60, 50 };
            for (int t = 0; t < 8000; t++) {
                if (t % 7 == 0) { me.act = acts[std::rand() % 7]; op.act = acts[std::rand() % 7]; }
                me.x = (float)(std::rand() % 600) / 100.0f - 3; me.z = 0; op.x = 0; op.z = 1.5f; me.yaw = 90;
                if (t % 23 == 0) op.hp -= 500;   // my hits land now and then
                const Out o = p.tick(me, op, 0);
                stream->push_back(((uint32_t)o.buttons << 16) | ((uint32_t)o.dir << 8) | ((uint32_t)o.mag << 4) | (o.cpu ? 1u : 0u));
            }
            *st = p.stats();
        };
        std::vector<uint32_t> on1, on2, off, pl; Stats a1, a2, a3, a4;
        hits(g, true, &on1, &a1); hits(g, true, &on2, &a2); hits(g, false, &off, &a3); hits(plain, true, &pl, &a4);
        CHECK(on1 == on2);                                     // deterministic
        CHECK(off == pl && a3.ngram == 0 && a4.ngram == 0);   // off = a ghost without the section
        std::printf("sequence layer: used in %u of %u decisions; stream %s the plain ghost's\n", a1.ngram, a1.decisions, on1 == off ? "SAME as" : "differs from");
        CHECK(a1.ngram > 0 || on1 == off);
        uint32_t ctx = 0; const Ghost::Ngram e0 = g.ngram[0];
        CHECK(g.ngram_count(e0.prev, e0.next, &ctx) == e0.count && ctx >= e0.count && g.ngram_count(0xFFFE, 0, &ctx) == 0 && ctx == 0);
        // a corrupt ngrm refuses the whole file (a known optional section is validated)
        auto ng_off = [&](const std::vector<uint8_t>& d) { const uint8_t* b = d.data() + kHeader;
            for (uint32_t i = 0; i < rd16(b); i++) if (rd32(b + 4 + 12 * i) == tag("ngrm")) return std::pair<size_t, uint32_t>(kHeader + rd32(b + 8 + 12 * i), rd32(b + 12 + 12 * i));
            return std::pair<size_t, uint32_t>(0, 0); };
        { auto d = good; auto o = ng_off(d); CHECK(o.first > 0); d[o.first] = 0xFF; d[o.first + 1] = 0xFF; reseal(d); CHECK(refused(d, "ngrm entry")); }
        { auto d = good; auto o = ng_off(d); d[o.first + 6] = 1; reseal(d); CHECK(refused(d, "ngrm entry")); }
        { auto d = good; auto o = ng_off(d); if (o.second >= 16) { std::swap_ranges(d.begin() + o.first, d.begin() + o.first + 8, d.begin() + o.first + 8); reseal(d); CHECK(refused(d, "ngrm order")); } }
        CHECK(std::string(kNgramKey) == "JSTARS_GHOST_NGRAM" && kNgramBeta == 2.0);
    }
    CHECK(parse_norepeat(nullptr) == 0 && parse_norepeat("") == 0 && parse_norepeat("0") == 0 && parse_norepeat("x") == 0 && parse_norepeat("12") == 0);
    CHECK(parse_norepeat("1") == 2 && parse_norepeat("3") == 3 && parse_norepeat("3\r\n") == 3 && parse_norepeat("9") == 9);
    CHECK(std::string(kNoRepeatKey) == "JSTARS_GHOST_NOREPEAT" && std::string(kStarsKey) == "JSTARS_GHOST_CPU_STARS");
    // the CPU fallback's stars follow the level (Easy 2, Normal 3, Hard 4, Full 5); the setup COM level is stars - 1
    CHECK(fallback_stars(1) == 2 && fallback_stars(2) == 3 && fallback_stars(3) == 4 && fallback_stars(4) == 5 && fallback_stars(0) == 2 && fallback_stars(9) == 5);
    CHECK(fallback_com_level(1) == 1 && fallback_com_level(4) == 4);
    // an empty ghost (no keys) hands the slot to the game's CPU, for kCpuStay ticks at a time
    { Ghost e = g; for (auto& k : e.keys) k.clear(); Policy p; p.reset(&e, nullptr, 4, 1); Obs me, op; me.ok = op.ok = true; me.hp_max = op.hp_max = me.hp = op.hp = 1; me.act = 0; op.act = 0; op.z = 3;
      int cpu = 0; for (int t = 0; t < 300; t++) cpu += p.tick(me, op, 0).cpu; CHECK(cpu >= 280);
      // ... unless the house ghost answers
      Policy q; q.reset(&e, &g, 4, 1); int cpu2 = 0; for (int t = 0; t < 300; t++) cpu2 += q.tick(me, op, 0).cpu; CHECK(cpu2 < 30 && q.stats().src[kSrcHouse] > 0); }
    // hit-stun drops the chunk at once: neutral pad while hit
    { Policy p; p.reset(&g, nullptr, 4, 3); Obs me, op; me.ok = op.ok = true; me.hp_max = op.hp_max = me.hp = op.hp = 1; op.z = 3; me.act = 0;
      for (int t = 0; t < 50; t++) p.tick(me, op, 0);
      me.act = 70; Out o = p.tick(me, op, 0); CHECK(o.buttons == 0 && o.dir == 0 && !o.cpu); }
    // ---- directions and the stick: toward the opponent with the camera looking at it is stick up
    { double wx, wz; dir_world(1, 0, 1, &wx, &wz); CHECK(std::fabs(wx) < 1e-9 && std::fabs(wz - 1) < 1e-9);
      dir_world(5, 0, 1, &wx, &wz); CHECK(std::fabs(wz + 1) < 1e-9);
      dir_world(3, 0, 1, &wx, &wz); CHECK(std::fabs(wx - 1) < 1e-9);   // right of +z is (tz, -tx) = (1, 0)
      uint8_t sx, sy; stick_for(0, 1, 1, 0, 0, 1, 2, &sx, &sy); CHECK(sx == 128 && sy == 1);
      stick_for(1, 0, 1, 0, 0, 1, 2, &sx, &sy); CHECK(sx == 255 && sy == 128);
      stick_for(1, 0, 1, 0, 0, 1, 0, &sx, &sy); CHECK(sx == 128 && sy == 128); }
    // review G4: the mode allow-list (Free Battle by default; Training only when listed; Turn-based, Arcade / Story / online never)
    CHECK(g_free_battle_vt == 0 && mode_kind(0, 0) == kModeNone && mode_kind(0x1234u, 0) == kModeNone);   // not mapped: always off
    g_free_battle_vt = 0x1234u;   // a stand-in class address for the test
    CHECK(mode_kind(0x1234u, 0) == kModeFreeBattle && mode_kind(0x1234u, 1) == kModeTraining && mode_kind(0x1234u, 2) == kModeTurnBased);
    CHECK(mode_kind(0x5678u, 0) == kModeNone && mode_kind(0, 0) == kModeNone);
    g_free_battle_vt = 0;
    CHECK(parse_modes(nullptr) == kAllowFreeBattle && parse_modes("") == kAllowFreeBattle && parse_modes("Training") == kAllowTraining
          && parse_modes("fb, training") == (kAllowFreeBattle | kAllowTraining) && parse_modes("story") == kAllowFreeBattle);
    CHECK(mode_allowed(kModeFreeBattle, parse_modes(nullptr)) && !mode_allowed(kModeTraining, parse_modes(nullptr)));
    CHECK(mode_allowed(kModeTraining, parse_modes("fb,training")) && !mode_allowed(kModeTurnBased, parse_modes("fb,training")) && !mode_allowed(kModeNone, ~0u));
    CHECK(!mode_allowed(kModeFreeBattle, parse_modes("training")));
    // Phase 2: a pad as the pad driver's action word (the CPU slot's input). Bits: 4 and 13 Square, 7 Cross, 8 R1 (guard), 14 R1+Square,
    // 18 stick up + Circle, 0-3 the left stick's directions, 25-28 the d-pad; Start is bit 21 (never sent: not a fight button).
    { CHECK(device_word(0x8000, 128, 128) == 0x80 && device_word(0x4000, 128, 128) == 0x40 && device_word(0x0800, 128, 128) == 0x200);
      CHECK(device_word(0x0400, 128, 128) == 0x100 && device_word(0x0100, 128, 128) == 0x400 && device_word(0x0200, 128, 128) == 0x800);
      CHECK(device_word(0x0010, 128, 128) == 0x1 && device_word(0x0080, 128, 128) == 0x4 && device_word(0, 128, 0) == 0x1000 && device_word(0, 255, 128) == 0x8000);
      CHECK(action_word(device_word(0x8000, 128, 128)) == ((1u << 4) | (1u << 13)));
      CHECK(action_word(device_word(0x4000, 128, 128)) == (1u << 7) && action_word(device_word(0x0800, 128, 128)) == (1u << 8));
      CHECK(action_word(device_word(0x8800, 128, 128)) == ((1u << 4) | (1u << 13) | (1u << 8) | (1u << 14)));
      CHECK(action_word(device_word(0x2000, 128, 1)) == ((1u << 0) | (1u << 6) | (1u << 17) | (1u << 18) | (1u << 20)));
      CHECK(action_word(device_word(0x0020, 128, 128)) == (1u << 28) && action_word(device_word(0, 128, 128)) == 0);
      CHECK(action_word(device_word(0x0008, 128, 128)) == (1u << 21) && (kFightButtons & 0x0009) == 0);
      DriverOut o = driver_out(0, 128, 128); CHECK(o.word == 0 && o.lx == 127 && o.ly == 127 && o.rx == 127 && o.ry == 127);
      o = driver_out(0, 128, 1); CHECK(o.ly >= 0xFC && o.lx == 127 && o.word == (1u | (1u << 20)));   // stick up: the driver's y is up = high
      o = driver_out(0, 255, 128); CHECK(o.lx >= 0xFC && o.ly == 127 && o.word == ((1u << 3) | (1u << 20)));
      o = driver_out(0, 135, 122); CHECK(o.lx == 127 && o.ly == 127 && o.word == 0); }   // inside the dead zone
    // ---- creative control hooks (ghost_tune.h; the full measurements are in ghost_tune_test) ----
    {
        auto run_t = [&](const Tune* t, uint64_t seed, std::vector<uint32_t>* stream, Stats* st, uint64_t* rng) {
            Policy p; p.set_tune(t); p.reset(&g, nullptr, 4, seed);   // set before reset(): kept across it
            std::srand(9);
            Obs me, op; me.ok = op.ok = true; me.hp = op.hp = me.hp_max = op.hp_max = 400000;
            const int32_t acts[] = { 0, 10, 23, 35, 88, 60, 50, 70 };
            for (int t2 = 0; t2 < 10000; t2++) {
                if (t2 % 7 == 0) { me.act = acts[std::rand() % 8]; op.act = acts[std::rand() % 8]; }
                me.x = (float)(std::rand() % 2000) / 100.0f - 10; me.z = 0; op.x = 0; op.z = (float)(std::rand() % 400) / 100.0f; me.yaw = 90;
                if (me.act == 70) me.hp -= 100;
                const Out o = p.tick(me, op, t2 % 9000);
                stream->push_back(((uint32_t)o.buttons << 16) | ((uint32_t)o.dir << 8) | ((uint32_t)o.mag << 4) | (o.cpu ? 1u : 0u));
            }
            *st = p.stats(); *rng = p.rng_state() - seed;
        };
        const uint64_t step3 = 3ull * 0x9E3779B97F4A7C15ull;
        Tune off, neutral; neutral.on = true;   // neutral: on, every multiplier 1 ("Like me")
        std::vector<uint32_t> n0, n1, n2; Stats sn0, sn1, sn2; uint64_t r0, r1, r2;
        run_t(nullptr, 1234, &n0, &sn0, &r0); run_t(&off, 1234, &n1, &sn1, &r1); run_t(&neutral, 1234, &n2, &sn2, &r2);
        CHECK(n0 == s1 && n1 == s1 && n2 == s1);   // null / off / neutral tune = the plain stream
        CHECK(r0 == sn0.decisions * step3 && r2 == sn2.decisions * step3 && sn0.tuned == 0 && sn2.tuned == sn2.decisions);   // three draws per decision
        Tune agg; agg.step[kAggr] = 3; agg.step[kDef] = -2; agg.step[kVar] = 2; tune_from_steps(&agg); tune_clamp(&agg);
        std::vector<uint32_t> a1s, a2s; Stats sa1, sa2; uint64_t ra1, ra2;
        run_t(&agg, 1234, &a1s, &sa1, &ra1); run_t(&agg, 1234, &a2s, &sa2, &ra2);
        CHECK(a1s == a2s && a1s != s1 && ra1 == sa1.decisions * step3);   // a tune: deterministic per seed, the same draw count
        // every family banned: every trusted entry is all zero, the ladder falls through to the game's CPU (no house ghost here)
        Tune ban; ban.on = true; for (const Action& a : g.act) { FamilyRule r; r.family = family_id(a); r.use = kUseNever; ban.fam.push_back(r); } tune_clamp(&ban);
        std::vector<uint32_t> bs; Stats sb; uint64_t rb; run_t(&ban, 1234, &bs, &sb, &rb);
        CHECK(sb.src[kSrcCpu] == sb.decisions && sb.ban_skips > 0 && rb == sb.decisions * step3);
        { uint32_t sum = 0; for (int i = 0; i < kSrcN; i++) sum += sb.src[i]; CHECK(sum == sb.decisions); }
        // one family banned: never played, the rest still from the ghost
        Tune one; one.on = true; { FamilyRule r; r.family = family_id(g.act[0]); r.use = kUseNever; one.fam.push_back(r); } tune_clamp(&one);
        { Policy p; p.set_tune(&one); p.reset(&g, nullptr, 4, 77); Obs me, op; me.ok = op.ok = true; me.hp = op.hp = me.hp_max = op.hp_max = 1000; me.act = 0; op.act = 0; op.z = 3;
          bool never = true; uint32_t own = 0;
          for (int t2 = 0; t2 < 4000; t2++) { op.act = (t2 / 50) % 2 ? 23 : 0; Trace tr{}; bool dec = false; p.tick(me, op, 0, &tr, &dec);
              if (dec && tr.action >= 0) { own++; if (family_id(g.act[tr.action & 0xFFFF]) == family_id(g.act[0])) never = false; } }
          CHECK(never && own > 50); }
        // clamps: multipliers 0.25..4, the temperature floor 0.8, the reaction floor 6
        Tune wild; wild.on = true; for (auto& r : wild.cls_band) for (float& v : r) v = 50; wild.temp_mul = 0.01f; wild.lvl[3].react = -9; tune_clamp(&wild);
        CHECK(wild.cls_band[0][kLight] == 4.0f && wild.temp_mul == 0.25f && wild.lvl[3].react == -3);
        CHECK(tuned_temp(&wild, g, 4) == 0.8f && tuned_delay(&wild, 4, 7) == 6 && tuned_delay(&wild, 4, 3) == 3);
        bool in = true; for (const Action& a : g.act) for (int db = 0; db < 6; db++) { const double w = tune_weight(wild, g, a, db, kLight, 0, false); in = in && w >= 0.25 && w <= 4.0; }
        CHECK(in);
        std::printf("creative control: null / off / neutral tune = the plain stream (%u decisions, 3 draws each); Aggression +3 stream deterministic; all banned = CPU %u of %u (%u ladder skips)\n",
                    sn0.decisions, sb.src[kSrcCpu], sb.decisions, sb.ban_skips);
    }
    // ids are fixed texts (a change is a format change: ghost_build.py must change with it)
    CHECK(kGameplayId == fnv("J-Stars Victory VS+ CUSA01593 1.02 | ghost state map 0 (PS4, not mapped yet)"));
    std::printf("%s: %d checks, %d failed\n", fails ? "FAIL" : "PASS", checks, fails);
    return fails ? 1 : 0;
}
