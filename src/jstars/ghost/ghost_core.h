// SPDX-FileCopyrightText: Copyright 2026 jamesdwise45-spec
// SPDX-License-Identifier: GPL-2.0-or-later
//
// ghost_core.h -- ENHANCEMENT (opt-in, off by default): the ghost CPU, Phase 1. Pure: the .jghost file (load + validate), the situation
// key, the back-off lookup and the policy (reaction delay, levels, punish memory, seeded picks, the input chunk player). No game or runtime
// calls, so src/jstars/ghost/tests/ghost_core_test.cpp runs it on the host (tools/ghost/Test-Ghost.ps1). The game glue (pad injection,
// fighter state reads) is not ported yet. The Python builder is tools/ghost/ghost_build.py in the project repo; the two share
// tools/ghost/ghost_key_vectors.csv, so the key cannot drift between them.
// Ported from the project's earlier port (see THIRD_PARTY_CODE.md); the "Phase 2" notes at the end describe that port's game layout.
//
// File (little-endian, uncompressed; the full spec is the docstring of ghost_build.py and P1_RESULTS.md):
//   header 160 bytes: magic "JGHOST\r\n", u16 version 1 or 2 (2: may carry OPTIONAL sections, a lower-case tag such as "idnt", which a loader
//   that does not know them skips; an unknown UPPER-case tag is refused in both), u16 header size 160, u32 gameplay id (kGameplayId: the disc + the state map +
//   the key layout, NOT the port's build, so a port update that does not change fighting keeps every ghost), u32 schema id, u16 feature
//   mask, u16 character, u16 costume (0xFFFF any), u16 opponent (0xFFFF any), u8 default level 1-4, u8 flags (bit 0 house ghost, bit 1
//   sharing agreed, bit 2 credit by alias), u16 0, char alias[32], u64 created (Unix s), u32 matches, u32 ticks, u32 body size,
//   u8 sha256[32] of the body, u32 recorder build id (information only), 40 bytes 0.
//   body: u16 section count, u16 0, then {u32 tag, u32 offset, u32 size} per section (offsets from the body start), then the sections:
//     BAND 64  distance edges f32[5], height edges f32[2] (opp below / above), angle edges f32[2] (front / side, degrees), u16 hp low
//              per-mille, u16 hp gap per-mille, i32 gauge edges[2], f32 airborne y, u8 min counts[4] (L0..L3), 4 bytes 0
//     MOVE 8n  {u32 action id, u8 class, 3 x 0} sorted by action id (the game's .ocm action ids: stable game data)
//     ACTN 100n {u8 steps 1-16, u8 class, u16 ticks}, then 16 x {u16 buttons, u8 dir 0-8, u8 mag 0-2, u8 ticks 1-45, u8 0}
//     KEY0..KEY3 16n {u64 key, u32 first choice, u16 choices, u16 total} strictly increasing keys
//     CHOI 4n  {u16 action, u16 count}
//     REAC 64  u16[32] reaction histogram (ticks 0-31)
//     LEVL 32  4 x {u16 temperature x100, u8 delay add, u8 delay mode (0 histogram, 1 25th percentile, 2 fixed = delay add), u16 mistakes
//              per-mille, u8 punish factor x100 (0 = off), u8 0}
//     STAT 32  u16[16] the builder's numbers (per-mille; see ghost_build.py)
//     STYL 64  OPTIONAL style profile (a later lane, e.g. per-player priors from videos): u16 version 1, u16 source (0 none, 1 video,
//              2 recordings, 3 hand), u32 0, f32 class multipliers[8], f32 distance band multipliers[6]; each 0.25..4.0. Multiplies the
//              pick weights. Absent = all 1.
//     tune     OPTIONAL (lower case, format 2): the player's edits kept for sharing (ghost_tune.h tune_section_bytes has the layout);
//              validated like ngrm: a corrupt one refuses the file. "Edited" = present.
//     srcs     OPTIONAL: the training data summary, no names: u16 version 1, u16 included, u16 excluded, u8 weighting mode (0 off, 1 light,
//              2 strong), u8 half-life days / 10, u8 share vs humans (/255), u8 0, u8 sha256[32] of the sorted selection lines (42 bytes).
// Creative control (ghost_tune.h): Policy::set_tune / set_filter reweight the ghost's own choices; null = this file's ghost, bit for bit.
#pragma once
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>
#include "jstars/ghost/sha256.h"   // JStars::Sha256 (pure)

namespace jgh {

inline constexpr const char* kPlayKey = "JSTARS_GHOST_PLAY";     // <file.jghost>: the ghost plays a CPU slot in offline fights (off when unset)
inline constexpr const char* kLevelKey = "JSTARS_GHOST_LEVEL";   // 1-4 (Easy, Normal, Hard, Full); default the file's
inline constexpr const char* kHouseKey = "JSTARS_GHOST_HOUSE";   // <file.jghost>: asked when the player ghost has no answer
inline constexpr const char* kSlotKey = "JSTARS_GHOST_SLOT";     // setup slot the ghost plays, default 2 (the human's opponent)
inline constexpr const char* kTraceKey = "JSTARS_GHOST_TRACE";   // 1: ghost_trace_<date>.csv per fight in run/
inline constexpr const char* kNgramKey = "JSTARS_GHOST_NGRAM";        // the sequence layer (ngrm section): ON when the file has one; "0" = off
inline constexpr double kNgramBeta = 2.0;                            // ghost_build.py NGRAM_BETA (ghost_eval v2 sweep, 2026-11-29)
inline constexpr uint32_t kNgramMin = 3;                             // ghost_build.py NGRAM_MIN: the builder writes only contexts with 3+ samples
inline constexpr int kNgramHitWindow = 12;                           // ghost_build.py NGRAM_HIT_WINDOW: my hit connected within 12 ticks
inline constexpr const char* kNoRepeatKey = "JSTARS_GHOST_NOREPEAT";   // N (2..9): no N+1-th same pick in a row when another is close; unset / 0 = off
inline constexpr const char* kStarsKey = "JSTARS_GHOST_CPU_STARS";     // 1: the CPU fallback plays at the ghost level's stars (fallback_stars); off by default
inline constexpr const char* kModesKey = "JSTARS_GHOST_MODES";   // allow-list: "fb" (default, Free Battle) and/or "training" ("fb,training")

// The modes a ghost may play (review G4): an explicit allow-list, never "any offline mode". The battle mode object's class tells Free Battle
// from the others (Arcade, Story, online ...); Training runs inside Free Battle's mode with the port's Training flag, Turn-based Training
// drives port 1 itself and is never allowed. The class address is game data the glue sets once it is mapped on PS4 (g_free_battle_vt);
// while it is 0 (not mapped) no mode qualifies, so the ghost stays off.
enum Mode : int { kModeNone = 0, kModeFreeBattle = 1, kModeTraining = 2, kModeTurnBased = 3 };
inline uint64_t g_free_battle_vt = 0;
inline constexpr unsigned kAllowFreeBattle = 1u, kAllowTraining = 2u;
// training: 0 off, 1 Training, 2 Turn-based Training
inline int mode_kind(uint64_t mode_vt, int training)
{
    if (g_free_battle_vt == 0 || mode_vt != g_free_battle_vt) return kModeNone;
    return training == 2 ? kModeTurnBased : training == 1 ? kModeTraining : kModeFreeBattle;
}
inline bool mode_allowed(int kind, unsigned allow)
{
    return (kind == kModeFreeBattle && (allow & kAllowFreeBattle)) || (kind == kModeTraining && (allow & kAllowTraining));
}
// "fb", "training", "fb,training" (case, spaces ignored); empty or unknown words = Free Battle only
inline unsigned parse_modes(const char* v)
{
    if (!v || !*v) return kAllowFreeBattle;
    unsigned m = 0; std::string w;
    for (const char* p = v; ; p++) {
        if (*p == ',' || !*p) { if (w == "fb" || w == "freebattle") m |= kAllowFreeBattle; else if (w == "training") m |= kAllowTraining; w.clear(); if (!*p) break; }
        else if (*p != ' ') w += (char)((*p >= 'A' && *p <= 'Z') ? *p + 32 : *p);
    }
    return m ? m : kAllowFreeBattle;
}
inline const char* mode_name(int k) { return k == kModeFreeBattle ? "Free Battle" : k == kModeTraining ? "Training" : k == kModeTurnBased ? "Turn-based Training" : "another mode"; }
inline constexpr int kVersion = 1, kVersionMax = 2, kHeader = 160, kActRec = 100, kMaxSteps = 16, kMaxTicks = 45;
inline constexpr size_t kMaxFile = 4u << 20;
inline constexpr uint32_t kMaxSections = 32;   // 16 in format 1 files in practice; room for optional sections

// FNV-1a 32 of a text: the ids below are hashes of fixed texts (ghost_build.py computes the same).
inline constexpr uint32_t fnv(const char* s) { uint32_t h = 2166136261u; while (*s) { h ^= (uint8_t)*s++; h *= 16777619u; } return h; }
inline constexpr uint32_t kGameplayId = fnv("J-Stars Victory VS+ CUSA01593 1.02 | ghost state map 0 (PS4, not mapped yet)");
inline constexpr uint32_t kSchemaId = fnv("ghost key 1: D6 H3 A3 S8 O8 L- P4 M3 C8; levels L0 DHASOPMC L1 DHASO L2 D3SO L3 D3S; actn100");

// action classes (MOVE map, chunk classes, S / O / C features)
enum Cls : uint8_t { kNeutral = 0, kMove = 1, kLight = 2, kHeavy = 3, kSpecial = 4, kAir = 5, kGuard = 6, kHit = 7, kU = 15 };
// features in nibble order
enum Feat : int { fD = 0, fH, fA, fS, fO, fL, fP, fM, fC, kFeats };
inline constexpr uint16_t kMaskAll = 0x1FF & ~(1u << fL);   // L is not built in v1

// fight buttons only: no START (0x0008), SELECT (0x0001), PS
inline constexpr uint16_t kFightButtons = 0xFF00u | 0x0002u | 0x0004u;   // L2 R2 L1 R1 Tri Cir Cross Sq, L3, R3

struct Band {
    float dist[5] = { 2.5f, 5.0f, 9.0f, 15.0f, 25.0f };
    float h_lo = -1.5f, h_hi = 1.5f;
    float a_front = 60.0f, a_side = 120.0f;
    uint16_t hp_low = 300, hp_gap = 150;
    int32_t vg[2] = { 2500, 7500 };
    float air_y = 100.0f;   // off: stage floors are not at y = 0, so AIR comes from the action class (MOVE map)
    uint8_t min_count[4] = { 6, 4, 3, 2 };
};
struct Step { uint16_t buttons; uint8_t dir, mag, ticks; };
struct Action { uint8_t steps = 0, cls = 0; uint16_t ticks = 0; Step s[kMaxSteps]; };
struct KeyEnt { uint64_t key; uint32_t first; uint16_t n, total; };
struct Choice { uint16_t action, count; };
struct Level { float temp = 1.0f; uint8_t delay_add = 0, delay_mode = 0; uint16_t mistakes = 0; uint8_t punish = 50; };
struct Style { bool on = false; uint16_t source = 0; float cls[8] = { 1, 1, 1, 1, 1, 1, 1, 1 }; float band[6] = { 1, 1, 1, 1, 1, 1 }; };

struct Ghost {
    uint32_t gameplay = 0, schema = 0, build = 0;
    uint16_t mask = 0, character = 0, costume = 0xFFFF, opponent = 0xFFFF;
    uint8_t level = 4, flags = 0;
    std::string alias;
    uint64_t created = 0;
    uint32_t matches = 0, ticks = 0;
    uint8_t sha[32] = {};
    Band band;
    std::vector<std::pair<uint32_t, uint8_t>> move;
    std::vector<Action> act;
    std::vector<KeyEnt> keys[4];
    std::vector<Choice> choi;
    uint16_t reac[32] = {};
    Level lev[4];
    uint16_t stat[16] = {};
    Style style;
    uint16_t version = 1;              // the file's format version (1 or 2)
    std::vector<uint32_t> skipped;     // optional sections (lower-case tags) this loader does not know, skipped
    // ngrm (optional): after my hit connected, what the player did next after each chunk: {prev, next, count} sorted by (prev, next)
    struct Ngram { uint16_t prev, next, count; };
    std::vector<Ngram> ngram;
    // tune / srcs (optional, validated; ghost_tune.h tune_from_section turns tune_sec into a jgh::Tune)
    struct TuneSec {
        bool on = false; uint16_t flags = 0; int8_t step[8] = {};
        float cls_band[3][8] = {}, dir_band[3][3] = {};
        uint8_t beta10 = 20, window = 12, no_repeat = 0, close100 = 60;
        float guard = 1, presses3 = 1, single = 1, close_heavy = 1, temp_mul = 1; int8_t punish_shift = 0;
        struct Lv { int8_t react = 0; uint8_t punish = 0xFF; uint16_t temp100 = 0; } lvl[4];
        struct Fam { uint32_t family; uint8_t use, opener, punish; };
        std::vector<Fam> fam;
    } tune_sec;
    struct SrcsSec { bool on = false; uint16_t included = 0, excluded = 0; uint8_t mode = 0, half_life10 = 0, vs_humans = 0; uint8_t sha[32] = {}; } srcs;
    bool edited() const { return tune_sec.on; }
    // the count of `next` after `prev` (0 none); *ctx = the context's total (0 = no context)
    uint32_t ngram_count(uint16_t prev, uint16_t next, uint32_t* ctx) const
    {
        size_t lo = 0, hi = ngram.size();
        while (lo < hi) { const size_t m = (lo + hi) / 2; if (ngram[m].prev < prev) lo = m + 1; else hi = m; }
        uint32_t tot = 0, n = 0;
        for (size_t i = lo; i < ngram.size() && ngram[i].prev == prev; i++) { tot += ngram[i].count; if (ngram[i].next == next) n = ngram[i].count; }
        if (ctx) *ctx = tot;
        return n;
    }
    int cls_of(int32_t a) const
    {
        size_t lo = 0, hi = move.size();
        while (lo < hi) { const size_t m = (lo + hi) / 2; if (move[m].first < (uint32_t)a) lo = m + 1; else hi = m; }
        return (lo < move.size() && move[lo].first == (uint32_t)a) ? move[lo].second : kU;
    }
    const KeyEnt* find(int level, uint64_t key) const
    {
        const auto& v = keys[level];
        size_t lo = 0, hi = v.size();
        while (lo < hi) { const size_t m = (lo + hi) / 2; if (v[m].key < key) lo = m + 1; else hi = m; }
        return (lo < v.size() && v[lo].key == key) ? &v[lo] : nullptr;
    }
};

// ---- little-endian reads ----
inline uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
inline uint32_t rd32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
inline uint64_t rd64(const uint8_t* p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); }
inline float rdf(const uint8_t* p) { uint32_t u = rd32(p); float f; std::memcpy(&f, &u, 4); return f; }
inline uint32_t tag(const char* t) { return (uint32_t)(uint8_t)t[0] | ((uint32_t)(uint8_t)t[1] << 8) | ((uint32_t)(uint8_t)t[2] << 16) | ((uint32_t)(uint8_t)t[3] << 24); }
inline bool alias_ok(const std::string& a)
{
    if (a.empty() || a.size() > 31) return false;
    for (char c : a) if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == ' ' || c == '_' || c == '-')) return false;
    return true;
}
inline bool finite_in(float v, float lo, float hi) { return v == v && v >= lo && v <= hi; }

// Load and validate a whole file: false (and *why) on ANY failure; nothing is half loaded. expect_char < 0 = any character.
inline bool load(const uint8_t* d, size_t n, Ghost* g, std::string* why, uint32_t expect_gameplay = kGameplayId, int expect_char = -1)
{
    auto no = [&](const std::string& w) { if (why) *why = w; return false; };
    Ghost x;
    if (n < (size_t)kHeader || n > kMaxFile) return no("size");
    if (std::memcmp(d, "JGHOST\r\n", 8)) return no("magic");
    // forward-compatible (GHOST_ECOSYSTEM_PLAN 4.2): format 1 and 2 load. Format 2 only adds OPTIONAL sections (a lower-case tag, e.g. "idnt"),
    // which a loader that does not know them skips; every other rule is the same for both.
    x.version = rd16(d + 8);
    if (x.version < kVersion || x.version > kVersionMax) return no("format version " + std::to_string(rd16(d + 8)));
    if (rd16(d + 10) != kHeader) return no("header size");
    x.gameplay = rd32(d + 12); x.schema = rd32(d + 16); x.mask = rd16(d + 20); x.character = rd16(d + 22); x.costume = rd16(d + 24);
    x.opponent = rd16(d + 26); x.level = d[28]; x.flags = d[29];
    if (rd16(d + 30)) return no("reserved bytes");
    for (int i = 116 + 4; i < kHeader; i++) if (d[i]) return no("reserved bytes");
    if (x.gameplay != expect_gameplay) return no("built for gameplay id " + std::to_string(x.gameplay) + ", this game is " + std::to_string(expect_gameplay));
    if (x.schema != kSchemaId) return no("key schema");
    if (x.mask & ~0x1FFu) return no("feature mask");
    if (x.character > 999) return no("character id");
    if (expect_char >= 0 && x.character != expect_char) return no("ghost of character " + std::to_string(x.character) + ", the slot plays " + std::to_string(expect_char));
    if (x.level < 1 || x.level > 4 || (x.flags & ~7u)) return no("level / flags");
    { size_t k = 0; while (k < 32 && d[32 + k]) k++;
      for (size_t j = k; j < 32; j++) if (d[32 + j]) return no("alias padding");
      x.alias.assign((const char*)d + 32, k); if (!alias_ok(x.alias)) return no("alias"); }
    x.created = rd64(d + 64); x.matches = rd32(d + 72); x.ticks = rd32(d + 76);
    const uint32_t body = rd32(d + 80);
    if ((size_t)body != n - kHeader) return no("body size");
    std::memcpy(x.sha, d + 84, 32);
    x.build = rd32(d + 116);
    const uint8_t* b = d + kHeader;
    { JStars::Sha256 h; h.update(b, body); const JStars::Sha256Digest dg = h.finish(); if (std::memcmp(dg.data(), x.sha, 32)) return no("body SHA-256"); }
    if (body < 4) return no("section table");
    const uint32_t cnt = rd16(b);
    if (cnt == 0 || cnt > kMaxSections || rd16(b + 2) || 4 + 12ull * cnt > body) return no("section table");
    static const char* kTags[] = { "BAND", "MOVE", "ACTN", "KEY0", "KEY1", "KEY2", "KEY3", "CHOI", "REAC", "LEVL", "STAT", "STYL" };
    static const uint32_t kRec[] = { 64, 8, (uint32_t)kActRec, 16, 16, 16, 16, 4, 64, 32, 32, 64 };
    static const uint32_t kMaxN[] = { 1, 4096, 1024, 65536, 65536, 65536, 65536, 65536 * 16, 1, 1, 1, 1 };
    const uint8_t* sec[12] = {}; uint32_t ssz[12] = {};
    const uint8_t* ngrm_p = nullptr; uint32_t ngrm_n = 0;
    const uint8_t* tune_p = nullptr; uint32_t tune_sz = 0; const uint8_t* srcs_p = nullptr; uint32_t srcs_sz = 0;
    std::vector<std::pair<uint32_t, uint32_t>> spans;
    for (uint32_t i = 0; i < cnt; i++) {
        const uint8_t* e = b + 4 + 12 * i;
        const uint32_t t = rd32(e), off = rd32(e + 4), sz = rd32(e + 8);
        int k = -1; for (int j = 0; j < 12; j++) if (t == tag(kTags[j])) k = j;
        if (off < 4 + 12 * cnt || (uint64_t)off + sz > body) return no("section outside the body");
        if (k < 0) {   // unknown: a lower-case first byte = optional (skipped, but still bounded, unique and not overlapping); upper case = refused
            const uint8_t c0 = (uint8_t)(t & 0xFF);
            if (c0 < 'a' || c0 > 'z') return no("unknown section");
            for (int q = 1; q < 4; q++) { const uint8_t c = (uint8_t)(t >> (8 * q)); if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) return no("section tag"); }
            for (uint32_t u : x.skipped) if (u == t) return no("section twice");
            for (auto& sp : spans) if (off < sp.first + sp.second && sp.first < off + sz) return no("sections overlap");
            spans.push_back({ off, sz });
            if (t == tag("ngrm")) {   // known optional: validated (a corrupt one refuses the file), checked against ACTN below
                if (sz % 8 || sz / 8 > 65536) return no("section size ngrm");
                ngrm_p = b + off; ngrm_n = sz / 8;
                continue;
            }
            if (t == tag("tune")) {   // creative control edits (ghost_tune.h): checked below
                if (sz < 186 || (sz - 186) % 8 || (sz - 186) / 8 > 4096) return no("section size tune");
                tune_p = b + off; tune_sz = sz;
                continue;
            }
            if (t == tag("srcs")) {
                if (sz != 42) return no("section size srcs");
                srcs_p = b + off; srcs_sz = sz;
                continue;
            }
            x.skipped.push_back(t);
            continue;
        }
        if (sec[k]) return no("section twice");
        if (sz % kRec[k] || sz / kRec[k] > kMaxN[k] || ((k == 0 || k >= 8) && sz != kRec[k])) return no(std::string("section size ") + kTags[k]);
        for (auto& s : spans) if (off < s.first + s.second && s.first < off + sz) return no("sections overlap");
        spans.push_back({ off, sz });
        sec[k] = b + off; ssz[k] = sz;
    }
    for (int k = 0; k <= 10; k++) if (!sec[k]) return no(std::string("missing section ") + kTags[k]);
    {   // BAND
        const uint8_t* p = sec[0];
        for (int i = 0; i < 5; i++) { x.band.dist[i] = rdf(p + 4 * i); if (!finite_in(x.band.dist[i], 0.01f, 1000.0f) || (i && x.band.dist[i] <= x.band.dist[i - 1])) return no("BAND distance"); }
        x.band.h_lo = rdf(p + 20); x.band.h_hi = rdf(p + 24); x.band.a_front = rdf(p + 28); x.band.a_side = rdf(p + 32);
        if (!finite_in(x.band.h_lo, -100, 0) || !finite_in(x.band.h_hi, 0, 100) || !finite_in(x.band.a_front, 1, 179) || !finite_in(x.band.a_side, x.band.a_front, 180)) return no("BAND edges");
        x.band.hp_low = rd16(p + 36); x.band.hp_gap = rd16(p + 38);
        x.band.vg[0] = (int32_t)rd32(p + 40); x.band.vg[1] = (int32_t)rd32(p + 44);
        x.band.air_y = rdf(p + 48);
        if (x.band.hp_low > 1000 || x.band.hp_gap > 1000 || x.band.vg[0] < 0 || x.band.vg[1] < x.band.vg[0] || !finite_in(x.band.air_y, 0, 100)) return no("BAND values");
        for (int i = 0; i < 4; i++) { x.band.min_count[i] = p[52 + i]; if (!x.band.min_count[i]) return no("BAND min count"); }
        for (int i = 56; i < 64; i++) if (p[i]) return no("BAND reserved");
    }
    for (uint32_t i = 0; i < ssz[1] / 8; i++) {   // MOVE
        const uint8_t* p = sec[1] + 8 * i;
        const uint32_t a = rd32(p); const uint8_t c = p[4];
        if (c > kHit || p[5] || p[6] || p[7]) return no("MOVE entry");
        if (!x.move.empty() && a <= x.move.back().first) return no("MOVE order");
        x.move.push_back({ a, c });
    }
    for (uint32_t i = 0; i < ssz[2] / kActRec; i++) {   // ACTN
        const uint8_t* p = sec[2] + kActRec * i;
        Action a; a.steps = p[0]; a.cls = p[1]; a.ticks = rd16(p + 2);
        if (a.steps < 1 || a.steps > kMaxSteps || a.cls > kGuard) return no("ACTN steps / class");
        unsigned sum = 0;
        for (int s = 0; s < kMaxSteps; s++) {
            const uint8_t* q = p + 4 + 6 * s;
            Step st{ rd16(q), q[2], q[3], q[4] };
            if (s >= a.steps) { if (st.buttons || st.dir || st.mag || st.ticks || q[5]) return no("ACTN padding"); continue; }
            if ((st.buttons & ~kFightButtons) || st.dir > 8 || st.mag > 2 || st.ticks < 1 || st.ticks > kMaxTicks || q[5] || ((st.dir == 0) != (st.mag == 0))) return no("ACTN step");
            a.s[s] = st; sum += st.ticks;
        }
        if (sum != a.ticks || sum > 4u * kMaxTicks) return no("ACTN ticks");
        x.act.push_back(a);
    }
    if (x.act.empty()) return no("no actions");
    for (uint32_t i = 0; i < ssz[7] / 4; i++) {   // CHOI
        const uint8_t* p = sec[7] + 4 * i;
        Choice c{ rd16(p), rd16(p + 2) };
        if (c.action >= x.act.size() || !c.count) return no("CHOI entry");
        x.choi.push_back(c);
    }
    for (int lv = 0; lv < 4; lv++) {   // KEY0..3
        for (uint32_t i = 0; i < ssz[3 + lv] / 16; i++) {
            const uint8_t* p = sec[3 + lv] + 16 * i;
            KeyEnt k{ rd64(p), rd32(p + 8), rd16(p + 12), rd16(p + 14) };
            if ((int)(k.key >> 60) != lv) return no("KEY level nibble");
            if (!x.keys[lv].empty() && k.key <= x.keys[lv].back().key) return no("KEY order");
            if (!k.n || k.n > 16 || (uint64_t)k.first + k.n > x.choi.size() || !k.total) return no("KEY choices");
            unsigned s = 0; for (unsigned j = 0; j < k.n; j++) s += x.choi[k.first + j].count;
            if (s > k.total) return no("KEY total");
            x.keys[lv].push_back(k);
        }
    }
    for (int i = 0; i < 32; i++) x.reac[i] = rd16(sec[8] + 2 * i);
    for (int i = 0; i < 4; i++) {   // LEVL
        const uint8_t* p = sec[9] + 8 * i;
        Level l; l.temp = rd16(p) / 100.0f; l.delay_add = p[2]; l.delay_mode = p[3]; l.mistakes = rd16(p + 4); l.punish = p[6];
        if (rd16(p) < 10 || rd16(p) > 1000 || l.delay_add > 31 || l.delay_mode > 2 || l.mistakes > 1000 || l.punish > 100 || p[7]) return no("LEVL entry");
        x.lev[i] = l;
    }
    for (int i = 0; i < 16; i++) x.stat[i] = rd16(sec[10] + 2 * i);
    if (sec[11]) {   // STYL (optional)
        const uint8_t* p = sec[11];
        if (rd16(p) != 1 || rd16(p + 2) > 3 || rd32(p + 4)) return no("STYL header");
        x.style.on = true; x.style.source = rd16(p + 2);
        for (int i = 0; i < 8; i++) { x.style.cls[i] = rdf(p + 8 + 4 * i); if (!finite_in(x.style.cls[i], 0.25f, 4.0f)) return no("STYL value"); }
        for (int i = 0; i < 6; i++) { x.style.band[i] = rdf(p + 40 + 4 * i); if (!finite_in(x.style.band[i], 0.25f, 4.0f)) return no("STYL value"); }
    }
    for (uint32_t i = 0; i < ngrm_n; i++) {   // ngrm (optional)
        const uint8_t* p = ngrm_p + 8 * i;
        Ghost::Ngram e{ rd16(p), rd16(p + 2), rd16(p + 4) };
        if (rd16(p + 6) || !e.count || e.prev >= x.act.size() || e.next >= x.act.size()) return no("ngrm entry");
        if (!x.ngram.empty() && (e.prev < x.ngram.back().prev || (e.prev == x.ngram.back().prev && e.next <= x.ngram.back().next))) return no("ngrm order");
        x.ngram.push_back(e);
    }
    if (tune_p) {   // tune (optional): every value in its clamp range, or the file is refused
        const uint8_t* p = tune_p; Ghost::TuneSec& t = x.tune_sec;
        if (rd16(p) != 1 || rd16(p + 2)) return no("tune header");
        for (int i = 0; i < 8; i++) { t.step[i] = (int8_t)p[4 + i]; if (t.step[i] < -3 || t.step[i] > 3 || (i == 7 && t.step[i])) return no("tune step"); }
        auto mul_ok = [](float v) { return finite_in(v, 0.25f, 4.0f); };
        for (int i = 0; i < 24; i++) { t.cls_band[i / 8][i % 8] = rdf(p + 12 + 4 * i); if (!mul_ok(t.cls_band[i / 8][i % 8])) return no("tune value"); }
        for (int i = 0; i < 9; i++) { t.dir_band[i / 3][i % 3] = rdf(p + 108 + 4 * i); if (!mul_ok(t.dir_band[i / 3][i % 3])) return no("tune value"); }
        t.beta10 = p[144]; t.window = p[145]; t.no_repeat = p[146]; t.close100 = p[147];
        if (t.beta10 > 40 || t.window < 1 || t.window > 31 || t.no_repeat == 1 || t.no_repeat > 9 || t.close100 < 10 || t.close100 > 100) return no("tune value");
        float* fv[5] = { &t.guard, &t.presses3, &t.single, &t.close_heavy, &t.temp_mul };
        for (int i = 0; i < 5; i++) { *fv[i] = rdf(p + 148 + 4 * i); if (!mul_ok(*fv[i])) return no("tune value"); }
        t.punish_shift = (int8_t)p[168];
        if (t.punish_shift < -50 || t.punish_shift > 50 || p[169]) return no("tune value");
        for (int i = 0; i < 4; i++) {
            const uint8_t* q = p + 170 + 4 * i;
            Ghost::TuneSec::Lv l; l.react = (int8_t)q[0]; l.punish = q[1]; l.temp100 = rd16(q + 2);
            if (l.react < -3 || l.react > 6 || (l.punish > 100 && l.punish != 0xFF) || (l.temp100 && (l.temp100 < 80 || l.temp100 > 1000))) return no("tune level");
            t.lvl[i] = l;
        }
        for (uint32_t i = 0; i < (tune_sz - 186) / 8; i++) {
            const uint8_t* q = p + 186 + 8 * i;
            Ghost::TuneSec::Fam f{ rd32(q), q[4], q[5], q[6] };
            if (!f.family || f.use > 5 || f.opener < 100 || f.opener > 200 || f.punish < 100 || f.punish > 200 || q[7]) return no("tune family");
            if (!t.fam.empty() && f.family <= t.fam.back().family) return no("tune family order");
            t.fam.push_back(f);
        }
        t.on = true;
    }
    if (srcs_p) {   // srcs (optional)
        const uint8_t* p = srcs_p; Ghost::SrcsSec& s = x.srcs; (void)srcs_sz;
        if (rd16(p) != 1) return no("srcs header");
        s.included = rd16(p + 2); s.excluded = rd16(p + 4); s.mode = p[6]; s.half_life10 = p[7]; s.vs_humans = p[8];
        if (!s.included || s.mode > 2 || p[9] || (s.mode && !s.half_life10)) return no("srcs value");
        std::memcpy(s.sha, p + 10, 32); s.on = true;
    }
    *g = std::move(x);
    return true;
}

// ---- the situation ----
struct Obs { bool ok = false; float x = 0, y = 0, z = 0, yaw = 0; int32_t hp = 0, hp_max = 0, act = -1; };   // yaw degrees [0, 360)

inline double wrap180(double a) { while (a > 180.0) a -= 360.0; while (a < -180.0) a += 360.0; return a; }

// own state class: the MOVE map, airborne when off the ground in a neutral / moving state
inline int state_class(const Ghost& g, const Obs& o)
{
    if (!o.ok) return kU;
    int c = g.cls_of(o.act);
    if ((c == kNeutral || c == kMove) && o.y > g.band.air_y) c = kAir;
    return c;
}

// features of `me` against `opp` (opp_state: the opponent's row taken `delay` ticks ago), vg = my team's gauge (-1 unknown), prev = the
// class of my previous chunk (kU none)
inline void features(const Ghost& g, const Obs& me, const Obs& opp_now, const Obs& opp_then, int32_t vg, int prev, uint8_t f[kFeats])
{
    for (int i = 0; i < kFeats; i++) f[i] = kU;
    const Band& b = g.band;
    if (me.ok && opp_now.ok) {
        const double dx = (double)opp_now.x - me.x, dz = (double)opp_now.z - me.z, d = std::sqrt(dx * dx + dz * dz);
        int k = 0; while (k < 5 && d >= b.dist[k]) k++;
        f[fD] = (uint8_t)k;
        const double dy = (double)opp_now.y - me.y;
        f[fH] = dy < b.h_lo ? 0 : dy > b.h_hi ? 2 : 1;
        if (d > 1e-4) {
            double dir = std::atan2(dx, dz) * 57.29577951308232;
            const double a = std::fabs(wrap180(dir - me.yaw));
            f[fA] = a < b.a_front ? 0 : a < b.a_side ? 1 : 2;
        } else f[fA] = 0;
        if (me.hp_max > 0 && opp_now.hp_max > 0) {
            const int mf = (int)((int64_t)me.hp * 1000 / me.hp_max), of = (int)((int64_t)opp_now.hp * 1000 / opp_now.hp_max);
            f[fP] = mf < b.hp_low ? 0 : mf < of - b.hp_gap ? 1 : mf > of + b.hp_gap ? 3 : 2;
        }
    }
    f[fS] = (uint8_t)state_class(g, me);
    f[fO] = (uint8_t)state_class(g, opp_then);
    if (vg >= 0) f[fM] = vg < b.vg[0] ? 0 : vg < b.vg[1] ? 1 : 2;
    f[fC] = (uint8_t)(prev < 0 || prev > 15 ? kU : prev);
    for (int i = 0; i < kFeats; i++) if (!((g.mask >> i) & 1)) f[i] = kU;
}

inline uint8_t d3(uint8_t d) { return d == kU ? kU : d <= 1 ? 0 : d <= 3 ? 1 : 2; }
// level 0: D H A S O P M C; 1: D H A S O; 2: D3 S O; 3: D3 S. Nibble i = feature i (D in nibble 0), unused 0xF, level in the top nibble.
inline uint64_t make_key(int level, const uint8_t f[kFeats])
{
    uint8_t v[kFeats];
    for (int i = 0; i < kFeats; i++) v[i] = kU;
    v[fD] = f[fD]; v[fS] = f[fS];
    if (level <= 2) v[fO] = f[fO];
    if (level <= 1) { v[fH] = f[fH]; v[fA] = f[fA]; }
    if (level == 0) { v[fP] = f[fP]; v[fM] = f[fM]; v[fC] = f[fC]; }
    if (level >= 2) v[fD] = d3(f[fD]);
    uint64_t k = (uint64_t)level << 60;
    for (int i = 0; i < 15; i++) k |= (uint64_t)(i < kFeats ? (v[i] & 0xF) : 0xF) << (4 * i);
    return k;
}

}  // namespace jgh
// creative control (Tune, Filter, tune_weight, likeness): needs the types above, and the Policy below needs it
#define JSTARS_GHOST_CORE_TYPES 1
#include "ghost_tune.h"
namespace jgh {

// ---- RNG: splitmix64 ----
struct Rng {
    uint64_t s = 0;
    uint64_t next() { uint64_t z = (s += 0x9E3779B97F4A7C15ull); z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull; z = (z ^ (z >> 27)) * 0x94D049BB133111EBull; return z ^ (z >> 31); }
    double unit() { return (next() >> 11) * (1.0 / 9007199254740992.0); }
};
inline uint64_t fight_seed(uint32_t game_seed, const uint8_t sha[32], uint32_t fight_no)
{
    uint64_t h = 1469598103934665603ull;
    auto mix = [&](uint8_t c) { h ^= c; h *= 1099511628211ull; };
    for (int i = 0; i < 4; i++) mix((uint8_t)(game_seed >> (8 * i)));
    for (int i = 0; i < 8; i++) mix(sha[i]);
    for (int i = 0; i < 4; i++) mix((uint8_t)(fight_no >> (8 * i)));
    return h;
}

// ---- the policy ----
// Output of one tick: buttons, and a stick direction RELATIVE to the line to the opponent (dir 0 neutral, 1 toward, then 45 degrees each
// toward "right" = (tz, -tx) of the unit vector t to the opponent: 2 toward-right, 3 right, 4 away-right, 5 away, 6 away-left, 7 left,
// 8 toward-left), mag 0-2 (half / full). cpu = 1: hand the slot back to the game's own CPU this tick.
struct Out { uint16_t buttons = 0; uint8_t dir = 0, mag = 0; bool cpu = false; };

// The game's CPU that plays the slot when the ghost has no answer: its COM stars follow the ghost level (Easy 2, Normal 3, Hard 4, Full 5;
// plan 3.7, UX review C3), so a miss never plays above the level the player chose. The setup slot's COM level is stars - 1 (0..4).
inline int fallback_stars(int level) { return level <= 1 ? 2 : level == 2 ? 3 : level == 3 ? 4 : 5; }
inline int fallback_com_level(int level) { return fallback_stars(level) - 1; }
// JSTARS_GHOST_NOREPEAT: "" / "0" / junk = 0 (off), else 2..9 (1 is raised to 2: one repeat is always fine)
inline int parse_norepeat(const char* v) { if (!v || v[0] < '1' || v[0] > '9' || (v[1] && v[1] != ' ' && v[1] != '\r' && v[1] != '\n')) return 0; const int n = v[0] - '0'; return n < 2 ? 2 : n; }
// Anti-repetition (plan 3.6): after the same action was picked `limit` times in a row, it is left out of the next pick IF another choice of the
// same entry is close (its weight at least kClose of the repeated one's). A clear favourite still repeats: that is the player's habit, not a loop.
inline constexpr double kRepeatClose = 0.6;

// kSrcHold: a drill filter (set_filter) held the ghost still outside the drill's situation (never without a filter)
enum Src : uint8_t { kSrcL0 = 0, kSrcL1, kSrcL2, kSrcL3, kSrcHouse, kSrcCpu, kSrcMistake, kSrcHold, kSrcN };

struct Stats { uint32_t decisions = 0, src[kSrcN] = {}, interrupts = 0, punished = 0, cpu_ticks = 0, ticks = 0; uint32_t cls[8] = {}; uint32_t no_repeat = 0, ngram = 0;
               uint32_t tuned = 0, ban_skips = 0; };   // tuned: decisions made with a tune or filter on; ban_skips: trusted ladder steps whose choices were all zero

// Decision trace (JSTARS_GHOST_TRACE) for one decision
struct Trace { uint32_t tick; uint8_t src, level, delay, cls; uint64_t key; int action; double weight; const char* why; };

class Policy {
public:
    static constexpr int kRing = 32;
    static constexpr int kCpuStay = 30;      // ticks the game's CPU keeps the slot after a miss
    static constexpr int kPunishWatch = 20;  // ticks after a chunk starts that a hit counts against it
    static constexpr int kMinRun = 4;        // a chunk runs this long before an interrupt can stop it

    void reset(const Ghost* g, const Ghost* house, int level, uint64_t seed)
    {
        g_ = g; h_ = house; lv_ = level < 1 ? 1 : level > 4 ? 4 : level; rng_.s = seed;
        cur_ = -1; step_ = 0; left_ = 0; ran_ = 0; prev_cls_ = -1; cpu_until_ = 0; tick_ = 0; n_ = 0;
        punish_.clear(); watch_ = 0; st_ = Stats(); opp_cls_prev_ = kU; opp_new_at_ = -1000; in_hit_ = false; mist_wait_ = 0;
        last_pick_ = -1; same_run_ = 0; opp_hp_last_ = -1; opp_hit_at_ = -1000;
        atk_on_ = false; atk_hurt_ = false; atk_hp_ = 0; atk_end_ = -1000; ctx_ = TuneCtx();
    }
    // Creative control (ghost_tune.h). Both pointers are the caller's (keep them alive while set), kept across reset(), read at each
    // decision (a change applies at the next one). nullptr (or on = false) = the plain ghost, bit for bit; a decision still makes exactly
    // three draws either way.
    void set_tune(const Tune* t) { tune_ = t; }
    void set_filter(const Filter* f) { filt_ = f; }
    const Tune* tune() const { return tune_; }
    const Filter* filter() const { return filt_; }
    const TuneCtx& last_ctx() const { return ctx_; }      // the context of the last tuned decision (the preview's parity test)
    uint64_t rng_state() const { return rng_.s; }        // test: three draws per decision = seed + 3 x decisions x the splitmix step
    // the sequence layer (ngrm): on by default when the file has one (JSTARS_GHOST_NGRAM=0 turns it off). Kept across reset().
    void set_ngram(bool on) { ngram_on_ = on; }
    // JSTARS_GHOST_NOREPEAT (off = 0). Kept across reset(); set before the fight.
    void set_no_repeat(int limit) { no_repeat_ = limit < 0 ? 0 : limit; }
    const Stats& stats() const { return st_; }
    // The pause menu (not ported yet): the level changes live from the pause menu (the stream of draws does not shift);
    // the class of the last chunk (the C feature of the next decision) and the level in play, for "What would they do here?"
    void set_level(int level) { lv_ = level < 1 ? 1 : level > 4 ? 4 : level; }
    int level() const { return lv_; }
    int prev_cls() const { return prev_cls_; }
    // GT1 (the after-match panel: "their go-to punishes"): the action being played now (nullptr: none, the CPU or hit-stun)
    const Action* now_action() const { return cur_ >= 0 && g_ ? &act_of(cur_) : nullptr; }

    // One fight tick. me/opp: this tick's rows; vg: my team's gauge. tr (optional): set when a decision was made this tick.
    Out tick(const Obs& me, const Obs& opp, int32_t vg, Trace* tr = nullptr, bool* decided = nullptr)
    {
        if (decided) *decided = false;
        st_.ticks++;
        ring_[tick_ % kRing] = opp; tick_++; if (n_ < kRing) n_++;
        if (opp.ok && opp_hp_last_ >= 0 && opp.hp < opp_hp_last_) opp_hit_at_ = (int64_t)tick_;   // my hit connected (seen at once: my own hit)
        opp_hp_last_ = opp.ok ? opp.hp : -1;
        const Ghost& g = *g_;
        const int my_cls = state_class(g, me), opp_cls = state_class(g, opp);
        if (opp_cls != opp_cls_prev_) { opp_cls_prev_ = opp_cls; opp_new_at_ = (int64_t)tick_; }
        {   // "they whiffed" (design 4.2, until phase E): the player's attack ended without hurting the ghost (read by the tune only)
            const bool atk = opp_cls == kLight || opp_cls == kHeavy || opp_cls == kSpecial;
            if (atk && !atk_on_) { atk_on_ = true; atk_hp_ = me.hp; }
            else if (!atk && atk_on_) { atk_on_ = false; atk_end_ = (int64_t)tick_; atk_hurt_ = me.ok && me.hp < atk_hp_; }
        }
        // punish memory: a hit taken soon after a chunk started marks it
        if (watch_ > 0) {
            watch_--;
            if (my_cls == kHit && me.hp_max > 0 && (int64_t)(watch_hp_ - me.hp) * 1000 >= (int64_t)me.hp_max * 50) {
                const uint8_t pf = tune_on(tune_) ? tuned_punish(tune_, *g_, lv_) : lvl().punish;
                if (pf) { float& w = punish_[watch_key_ ^ ((uint64_t)watch_act_ << 48)]; if (w == 0) w = 1; w = w * (pf / 100.0f); if (w < 0.1f) w = 0.1f; st_.punished++; }
                watch_ = 0;
            }
        }
        Out o;
        if (cpu_until_ > tick_) { o.cpu = true; st_.cpu_ticks++; return o; }
        if (my_cls == kHit) { cur_ = -1; in_hit_ = true; return o; }   // hit-stun: neutral, decide when it ends
        if (mist_wait_ > 0) { mist_wait_--; ran_++; if (mist_wait_ > 0) return o; }
        bool need = cur_ < 0 && mist_wait_ == 0;
        if (in_hit_) { in_hit_ = false; need = true; }
        if (!need && cur_ >= 0 && ran_ >= kMinRun) {   // the opponent started something new, seen after the reaction delay
            const Action& a = act_of(cur_);
            const bool soft = a.cls == kNeutral || a.cls == kMove || a.cls == kGuard;
            if (soft && (opp_cls == kLight || opp_cls == kHeavy || opp_cls == kSpecial) && (int64_t)tick_ - opp_new_at_ == react_) { need = true; st_.interrupts++; }
        }
        if (need) decide(me, opp, vg, tr, decided);
        if (cpu_until_ > tick_) { o.cpu = true; st_.cpu_ticks++; return o; }
        if (mist_wait_ > 0) return o;
        if (cur_ < 0) return o;
        const Action& a = act_of(cur_);
        const Step& s = a.s[step_];
        o.buttons = s.buttons; o.dir = s.dir; o.mag = s.mag;
        ran_++;
        if (++left_ >= s.ticks) { left_ = 0; if (++step_ >= a.steps) { cur_ = -1; } }
        return o;
    }

private:
    const Level& lvl() const { return g_->lev[lv_ - 1]; }
    bool active() const { return tune_on(tune_) || filter_on(filt_); }
    const Action& act_of(int id) const { return (id & 0x10000) ? h_->act[id & 0xFFFF] : g_->act[id]; }
    int pct_delay(double q) const
    {
        uint32_t tot = 0; for (int i = 0; i < 32; i++) tot += g_->reac[i];
        if (!tot) return 6;
        uint32_t acc = 0; for (int i = 0; i < 32; i++) { acc += g_->reac[i]; if (acc >= q * tot) return i; }
        return 31;
    }
    int draw_delay(double u) const
    {
        const Level& l = lvl();
        int d;
        if (l.delay_mode == 2) d = 0;
        else if (l.delay_mode == 1) d = pct_delay(0.25);
        else d = pct_delay(u <= 0 ? 1e-9 : u);
        d += l.delay_add;
        d = d < 0 ? 0 : d > kRing - 1 ? kRing - 1 : d;
        return tune_on(tune_) ? tuned_delay(tune_, lv_, d) : d;
    }
    const Obs& opp_back(int d) const { const int k = d < n_ - 1 ? d : n_ - 1; return ring_[(tick_ - 1 - k) % kRing]; }

    // the first trusted entry of the back-off ladder in ghost gh (nullptr when none)
    const KeyEnt* lookup(const Ghost& gh, const uint8_t f[kFeats], int* level, uint64_t* key) const
    {
        for (int lv = 0; lv < 4; lv++) {
            const uint64_t k = make_key(lv, f);
            const KeyEnt* e = gh.find(lv, k);
            if (e && e->total >= gh.band.min_count[lv]) { *level = lv; *key = k; return e; }
        }
        return nullptr;
    }
    int pick(const Ghost& gh, const KeyEnt& e, uint64_t key, double u, double* wsel, int dband, bool house = false) const
    {
        double w[16], sum = 0;
        const float t = lvl().temp;
        int rep_j = -1;
        // the sequence layer: right after my hit connected, x (1 + n(next | my previous chunk))^beta, only from my own ghost's actions
        uint32_t ng_ctx = 0; const bool ng = ngram_on_ && !house && !g_->ngram.empty() && last_pick_ >= 0 && !(last_pick_ & 0x10000)
                                             && (int64_t)tick_ - opp_hit_at_ <= kNgramHitWindow;
        if (ng) g_->ngram_count((uint16_t)last_pick_, 0xFFFF, &ng_ctx);
        const bool ng_use = ng && ng_ctx >= kNgramMin;
        if (ng_use) st_.ngram++;
        for (unsigned j = 0; j < e.n; j++) {
            const Choice& c = gh.choi[e.first + j];
            double x = std::pow((double)c.count, 1.0 / t);
            auto it = punish_.find(key ^ ((uint64_t)(c.action | (house ? 0x8000u : 0u)) << 48));
            if (it != punish_.end()) x *= it->second;
            if (g_->style.on) { x *= g_->style.cls[gh.act[c.action].cls & 7]; if (dband >= 0 && dband < 6) x *= g_->style.band[dband]; }
            if (ng_use) x *= std::pow(1.0 + (double)g_->ngram_count((uint16_t)last_pick_, c.action, nullptr), kNgramBeta);
            w[j] = x; sum += x;
            if (no_repeat_ && same_run_ >= no_repeat_ && (int)(c.action | (house ? 0x10000 : 0)) == last_pick_) rep_j = (int)j;
        }
        if (rep_j >= 0) {   // anti-repetition: drop the repeated pick only when another one is close
            bool close = false;
            for (unsigned j = 0; j < e.n; j++) if ((int)j != rep_j && w[j] >= kRepeatClose * w[rep_j] && w[j] > 0) close = true;
            if (close) { sum -= w[rep_j]; w[rep_j] = 0; st_.no_repeat++; }
        }
        double r = u * sum, acc = 0;
        for (unsigned j = 0; j < e.n; j++) { acc += w[j]; if (r < acc || j + 1 == e.n) { *wsel = sum > 0 ? w[j] / sum : 0; return gh.choi[e.first + j].action; } }
        return gh.choi[e.first].action;
    }
    // pick() with a tune / filter on: the same weights times choice_mul, the tuned temperature, beta, window, no-repeat and close value;
    // a zero-weight choice is never picked. (pick() above stays untouched: the plain ghost's stream.)
    int pick_tuned(const Ghost& gh, const KeyEnt& e, uint64_t key, double u, double* wsel, bool house) const
    {
        double w[16], sum = 0;
        const float t = tuned_temp(tune_, *g_, lv_);
        const bool tn = tune_on(tune_);
        const double beta = tn ? tune_->ngram_beta : kNgramBeta;
        const int window = tn ? tune_->ngram_window : kNgramHitWindow;
        const int limit = (tn && tune_->no_repeat) ? tune_->no_repeat : no_repeat_;
        const double close = tn ? tune_->repeat_close : kRepeatClose;
        int rep_j = -1;
        uint32_t ng_ctx = 0; const bool ng = ngram_on_ && !house && !g_->ngram.empty() && last_pick_ >= 0 && !(last_pick_ & 0x10000)
                                             && (int64_t)tick_ - opp_hit_at_ <= window;
        if (ng) g_->ngram_count((uint16_t)last_pick_, 0xFFFF, &ng_ctx);
        const bool ng_use = ng && ng_ctx >= kNgramMin;
        if (ng_use) st_.ngram++;
        for (unsigned j = 0; j < e.n; j++) {
            const Choice& c = gh.choi[e.first + j];
            const double m = choice_mul(tune_, filt_, gh, gh.act[c.action], ctx_);
            double x = 0;
            if (m > 0) {
                x = std::pow((double)c.count, 1.0 / t);
                auto it = punish_.find(key ^ ((uint64_t)(c.action | (house ? 0x8000u : 0u)) << 48));
                if (it != punish_.end()) x *= it->second;
                if (g_->style.on) x *= g_->style.cls[gh.act[c.action].cls & 7];
                if (ng_use) x *= std::pow(1.0 + (double)g_->ngram_count((uint16_t)last_pick_, c.action, nullptr), beta);
                x *= m;
            }
            w[j] = x; sum += x;
            if (limit && same_run_ >= limit && (int)(c.action | (house ? 0x10000 : 0)) == last_pick_) rep_j = (int)j;
        }
        if (rep_j >= 0 && w[rep_j] > 0) {
            bool cl = false;
            for (unsigned j = 0; j < e.n; j++) if ((int)j != rep_j && w[j] > 0 && w[j] >= close * w[rep_j]) cl = true;
            if (cl) { sum -= w[rep_j]; w[rep_j] = 0; st_.no_repeat++; }
        }
        int last = -1; double acc = 0; const double r = u * sum;
        for (unsigned j = 0; j < e.n; j++) {
            if (!(w[j] > 0)) continue;
            acc += w[j]; last = (int)j;
            if (r < acc) break;
        }
        if (last < 0) return -1;
        *wsel = sum > 0 ? w[last] / sum : 0;
        return gh.choi[e.first + last].action;
    }
    void decide(const Obs& me, const Obs& opp, int32_t vg, Trace* tr, bool* decided)
    {
        const double ud = rng_.unit(), um = rng_.unit(), up = rng_.unit();   // always three draws: the stream never shifts
        st_.decisions++;
        if (decided) *decided = true;
        const int d = draw_delay(ud);
        react_ = d;
        uint8_t f[kFeats];
        features(*g_, me, opp, opp_back(d), vg, prev_cls_, f);
        int level = -1; uint64_t key = 0; double wsel = 0; int src = kSrcCpu, action = -1;
        const char* why = "";
        if (active()) decide_tuned(f, um, up, &level, &key, &wsel, &src, &action, &why);
        else if (um * 1000.0 < lvl().mistakes) {   // a mistake: stand still a moment, or a random answer from the coarsest table
            src = kSrcMistake; why = "mistake";
            const uint64_t k3 = make_key(3, f);
            const KeyEnt* e = g_->find(3, k3);
            if (up < 0.5 || !e) { mist_wait_ = 6 + (int)(up * 12.0); cur_ = -1; }
            else { action = g_->choi[e->first + (unsigned)(up * 2.0 * e->n) % e->n].action; level = 3; key = k3; }
        } else {
            const KeyEnt* e = lookup(*g_, f, &level, &key);
            if (e) { src = level; action = pick(*g_, *e, key, up, &wsel, f[fD]); why = "key"; }
            else if (h_) {
                e = lookup(*h_, f, &level, &key);
                if (e) { src = kSrcHouse; action = pick(*h_, *e, key, up, &wsel, f[fD], true) | 0x10000; why = "house"; }
            }
            if (action < 0) { src = kSrcCpu; why = "miss: the game's CPU"; cpu_until_ = tick_ + kCpuStay; cur_ = -1; }
        }
        st_.src[src]++;
        if (action >= 0) {
            if (action == last_pick_) same_run_++; else { last_pick_ = action; same_run_ = 1; }
            cur_ = action; step_ = 0; left_ = 0; ran_ = 0;
            const Action& a = act_of(cur_);
            prev_cls_ = a.cls; st_.cls[a.cls & 7]++;
            watch_ = kPunishWatch; watch_hp_ = me.hp; watch_key_ = key; watch_act_ = (uint32_t)(action & 0xFFFF) | ((action & 0x10000) ? 0x8000u : 0u);
        }
        if (tr) *tr = Trace{ (uint32_t)(tick_ - 1), (uint8_t)src, (uint8_t)(level < 0 ? 15 : level), (uint8_t)d, (uint8_t)(action >= 0 ? act_of(action).cls : 15), key, action, wsel, why };
    }

    // decide() with a tune / filter on: the drill hold, mistakes that respect bans, the ladder with the all-zero skip (then the house
    // ghost, then the CPU; under a filter a hold instead of the CPU). decide() made the three draws before.
    void decide_tuned(const uint8_t f[kFeats], double um, double up, int* level, uint64_t* key, double* wsel, int* src, int* action, const char** why)
    {
        st_.tuned++;
        ctx_.dband = f[fD]; ctx_.opp_cls = f[fO]; ctx_.prev_cls = prev_cls_;
        ctx_.whiffed = !atk_on_ && !atk_hurt_ && (int64_t)tick_ - atk_end_ <= kPunishWatch;
        const bool fil = filter_on(filt_);
        auto hold = [&](const char* w) { *src = kSrcHold; *why = w; mist_wait_ = kHold; cur_ = -1; };
        if (fil && !filter_situation(*filt_, f)) { hold("hold: not the drill's situation"); return; }
        if (um * 1000.0 < lvl().mistakes) {   // a mistake: as the plain ghost, but a random answer is never a banned / filtered one
            *src = kSrcMistake; *why = "mistake";
            const uint64_t k3 = make_key(3, f);
            const KeyEnt* e = g_->find(3, k3);
            int pickj = -1;
            if (!(up < 0.5) && e) {
                const unsigned j0 = (unsigned)(up * 2.0 * e->n) % e->n;
                for (unsigned q = 0; q < e->n && pickj < 0; q++) { const unsigned j = (j0 + q) % e->n;
                    if (choice_mul(tune_, filt_, *g_, g_->act[g_->choi[e->first + j].action], ctx_) > 0) pickj = (int)j; }
            }
            if (pickj < 0) { mist_wait_ = 6 + (int)(up * 12.0); cur_ = -1; }
            else { *action = g_->choi[e->first + pickj].action; *level = 3; *key = k3; }
            return;
        }
        const KeyEnt* e = tuned_ladder(tune_, filt_, *g_, f, ctx_, level, key, &st_.ban_skips);
        if (e) { const int a = pick_tuned(*g_, *e, *key, up, wsel, false); if (a >= 0) { *src = *level; *action = a; *why = "key"; return; } }
        if (h_) {
            e = tuned_ladder(tune_, filt_, *h_, f, ctx_, level, key, &st_.ban_skips);
            if (e) { const int a = pick_tuned(*h_, *e, *key, up, wsel, true); if (a >= 0) { *src = kSrcHouse; *action = a | 0x10000; *why = "house"; return; } }
        }
        *level = -1;
        if (fil) { hold("hold: no answer of the drill's"); return; }
        *src = kSrcCpu; *why = "miss: the game's CPU"; cpu_until_ = tick_ + kCpuStay; cur_ = -1;
    }
    static constexpr int kHold = 6;   // ticks a drill hold stands still before the ghost looks again

    const Ghost* g_ = nullptr; const Ghost* h_ = nullptr;
    const Tune* tune_ = nullptr; const Filter* filt_ = nullptr;   // creative control (kept across reset)
    bool atk_on_ = false, atk_hurt_ = false; int32_t atk_hp_ = 0; int64_t atk_end_ = -1000; TuneCtx ctx_;
    int lv_ = 4;
    Rng rng_;
    int cur_ = -1, step_ = 0, left_ = 0, ran_ = 0, prev_cls_ = -1, react_ = 0, mist_wait_ = 0;
    uint64_t tick_ = 0, cpu_until_ = 0;
    Obs ring_[kRing]; int n_ = 0;
    std::unordered_map<uint64_t, float> punish_;
    int watch_ = 0; int32_t watch_hp_ = 0; uint64_t watch_key_ = 0; uint32_t watch_act_ = 0;
    int opp_cls_prev_ = kU; int64_t opp_new_at_ = -1000; bool in_hit_ = false;
    int no_repeat_ = 0, last_pick_ = -1, same_run_ = 0;   // anti-repetition (off = 0)
    bool ngram_on_ = true; int32_t opp_hp_last_ = -1; int64_t opp_hit_at_ = -1000;   // the sequence layer
    mutable Stats st_;   // mutable: the const pick() counts anti-repetition drops
};

// A relative direction (1..8) as a world (x, z) unit vector, given the unit vector (tx, tz) toward the opponent.
inline void dir_world(uint8_t dir, double tx, double tz, double* wx, double* wz)
{
    const double a = (dir - 1) * 0.7853981633974483, c = std::cos(a), s = std::sin(a);
    const double rx = tz, rz = -tx;   // "right"
    *wx = tx * c + rx * s; *wz = tz * c + rz * s;
}
// The stick for a world direction, from the fighter's camera rows (right rx/rz, look lx/lz on the ground plane): 128 +- 127 * magnitude.
inline void stick_for(double wx, double wz, double crx, double crz, double clx, double clz, uint8_t mag, uint8_t* sx, uint8_t* sy)
{
    double x = wx * crx + wz * crz, y = wx * clx + wz * clz;
    const double l = std::sqrt(x * x + y * y);
    if (l < 1e-6 || !mag) { *sx = 128; *sy = 128; return; }
    const double m = mag == 1 ? 0.55 : 1.0;
    x = x / l * m; y = y / l * m;
    int ix = (int)std::lround(128.0 + x * 127.0), iy = (int)std::lround(128.0 - y * 127.0);
    *sx = (uint8_t)(ix < 0 ? 0 : ix > 255 ? 255 : ix); *sy = (uint8_t)(iy < 0 ? 0 : iy > 255 ? 255 : iy);
}

// ---- Phase 2: the CPU slot's input, at the CPU driver ----
// The .jghost button layout (ACTN steps) is the earlier port's pad layout below; the PS4 glue converts its own pad data into it. The
// offsets and function names in this comment are the earlier port's game build and must be found again in the PS4 build.
// Every fighter reads an input block (pad object + 0x1EC; +0x0C unit, +0x10 driver: 1 pad, 3 CPU). Each frame its driver fills
// {u32 action word, u8 lx, ly, rx, ry}; the block keeps the word at +0x18 (pad +0x204, what the fighter's getters read). The pad driver
// (func_000BDB7C) makes the word from the device's button word (func_0053AABC, below) through the 29-entry key table at block +0x2F4
// (func_000BE884): action bit i is set when ALL bits of table[i] are held. The CPU driver (func_000BDD48) makes the same word from the
// CPU's virtual pad. The ghost replaces the CPU driver's output with the word a human pad would have made: the CPU fighter then reads the
// ghost exactly as it reads a player, and the CPU keeps thinking underneath (the fallback is the CPU's own output, untouched).
inline constexpr uint32_t kKeyTable[29] = {   // func_000BE884: bit i of the action word <- these device bits (all held)
    0x1000, 0x2000, 0x4000, 0x8000, 0x80, 0x10, 0x20, 0x40, 0x200, 0x800, 0x400, 0x200000, 0x100, 0x80, 0x280, 0x10,
    0x210, 0x20, 0x1020, 0x220, 0xF000, 0x400000, 0x240, 0x100000, 0x200000, 0x1, 0x2, 0x4, 0x8 };
// The device word (func_0053AABC) from a cellPad pad (buttons = DIGITAL2 << 8 | DIGITAL1; sticks 0..255, 128 the middle):
//   d-pad up 0x1, down 0x2, left 0x4, right 0x8; Tri 0x10, Cir 0x20, Cross 0x40, Sq 0x80; L1 0x100, R1 0x200; L2 0x400, R2 0x800
//   (analog: past a threshold); left stick up 0x1000, down 0x2000, left 0x4000, right 0x8000 (past kStickBit); right stick 0x10000..
//   0x80000 (camera, not made here); L3 0x100000, R3 0x200000, Start 0x400000, Select 0x800000.
inline constexpr double kStickBit = 0.5;   // ASSUMPTION: the device's direction threshold (its +0x78 at run time); checked in the game
inline uint32_t device_word(uint16_t b, uint8_t lx, uint8_t ly)
{
    uint32_t w = 0;
    const unsigned d1 = b & 0xFFu, d2 = (unsigned)(b >> 8);
    if (d1 & 0x10) w |= 0x1;      if (d1 & 0x40) w |= 0x2;      if (d1 & 0x80) w |= 0x4;      if (d1 & 0x20) w |= 0x8;
    if (d1 & 0x08) w |= 0x400000; if (d1 & 0x01) w |= 0x800000; if (d1 & 0x04) w |= 0x200000; if (d1 & 0x02) w |= 0x100000;
    if (d2 & 0x80) w |= 0x80;     if (d2 & 0x40) w |= 0x40;     if (d2 & 0x20) w |= 0x20;     if (d2 & 0x10) w |= 0x10;
    if (d2 & 0x08) w |= 0x200;    if (d2 & 0x04) w |= 0x100;    if (d2 & 0x01) w |= 0x400;    if (d2 & 0x02) w |= 0x800;
    const double x = (lx - 128) / 127.5, y = (ly - 128) / 127.5;   // pad sticks: y grows downward
    if (y < -kStickBit) w |= 0x1000;
    if (y > kStickBit) w |= 0x2000;
    if (x < -kStickBit) w |= 0x4000;
    if (x > kStickBit) w |= 0x8000;
    return w;
}
inline uint32_t action_word(uint32_t dev, const uint32_t* table = kKeyTable)
{
    uint32_t w = 0;
    for (int i = 0; i < 29; i++) if (table[i] && (dev & table[i]) == table[i]) w |= 1u << i;
    if (dev & 0xF000) w |= 1u << 20;   // bit 20: the left stick is tilted (the pad driver sets it after the table: run p2_g1's key map check)
    return w;
}
// The driver's stick bytes (func_00056610 of the device's -1..1 values: 0..254, 127 the middle; y turned so that up is high).
inline uint8_t stick_byte(double v) { if (v < -1.0) return 0; if (v > 1.0) return 0xFE; return (uint8_t)(int)((v + 1.0) * 127.0); }
struct DriverOut { uint32_t word = 0; uint8_t lx = 127, ly = 127, rx = 127, ry = 127; };
inline DriverOut driver_out(uint16_t b, uint8_t lx, uint8_t ly)
{
    DriverOut o;
    o.word = action_word(device_word(b, lx, ly));
    double x = (lx - 128) / 127.5, y = (ly - 128) / 127.5;
    if (x * x + y * y < 0.2 * 0.2) x = y = 0;   // ASSUMPTION: a small dead zone, as the device has
    o.lx = stick_byte(x); o.ly = stick_byte(-y); o.rx = o.ry = stick_byte(0);
    return o;
}

}  // namespace jgh
