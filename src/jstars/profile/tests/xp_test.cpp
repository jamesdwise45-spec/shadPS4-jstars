// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// xp_test.cpp -- host test of src/jstars/profile/xp.{h,cpp}: the curve against the spec's milestone table, "Vol." labels and titles,
// every participation rule and anti-farm rule (A1-A9), daily bonuses over midnight, both DST changes and a clock moved backwards,
// one-time keys, the ledger's exactly-once behaviour (replaying a ledger twice gives the same level), torn-line recovery, write
// failures, compaction and its crash cases, and the peak level.
// Usage: xp_test <scratch dir>

#include "jstars/profile/xp.h"
#include "jstars/profile/profile_store.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <map>
#include <random>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace JStars::Profile;
using namespace JStars::Profile::Xp;

static int g_checks = 0;
static std::vector<std::string> g_failures;

#define CHECK(cond)                                                                                                                    \
    do {                                                                                                                               \
        ++g_checks;                                                                                                                    \
        if (!(cond)) {                                                                                                                 \
            g_failures.push_back(std::string(__FILE__ ":") + std::to_string(__LINE__) + ": " #cond);                                   \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                                                \
        }                                                                                                                              \
    } while (0)

static std::string ReadAll(const fs::path& p)
{
    std::ifstream in(p, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

static void WriteAll(const fs::path& p, const std::string& s)
{
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out << s;
}

static int64_t Noon(const std::string& date) { return *DayNumber(date) * 86400 + 43200; }

static MatchFacts F(const std::string& id, const std::string& date, Mode mode = Mode::Friendly1v1, bool won = true,
                    const std::string& vs = "opp1")
{
    MatchFacts f;
    f.record_id = id;
    f.mode = mode;
    f.won = won;
    f.date = date;
    f.t = Noon(date);
    f.fight_frames = 30 * 150;
    f.active_permille = 900;
    f.fighters = {12};
    f.versus = vs;
    return f;
}

static int64_t Sum(const std::vector<Grant>& g)
{
    int64_t s = 0;
    for (const auto& x : g) s += x.xp;
    return s;
}

static bool HasKey(const std::vector<Grant>& g, const std::string& e)
{
    for (const auto& x : g)
        if (x.e == e) return true;
    return false;
}

static int CountKind(const std::vector<Grant>& g, const std::string& k)
{
    int n = 0;
    for (const auto& x : g) n += x.k == k;
    return n;
}

static int Granted(const std::vector<Ledger::AppendResult>& v)
{
    int n = 0;
    for (const auto& r : v) n += r.status == Ledger::Status::Granted;
    return n;
}

// ---- the curve: PLATFORM_FEATURES_SPEC 2.4 table, every row ------------------------------------------------------------------------
static void TestCurve()
{
    struct Row { int level; int64_t next, total, matches; };
    static const Row rows[] = {
        {1, 50, 0, 0},           {2, 75, 50, 4},          {3, 100, 125, 10},       {4, 125, 225, 18},       {5, 150, 350, 28},
        {6, 175, 500, 40},       {7, 200, 675, 54},       {8, 225, 875, 70},       {9, 250, 1100, 88},      {10, 275, 1350, 108},
        {11, 300, 1625, 130},    {12, 325, 1925, 154},    {13, 350, 2250, 180},    {14, 375, 2600, 208},    {15, 400, 2975, 238},
        {16, 425, 3375, 270},    {17, 450, 3800, 304},    {18, 475, 4250, 340},    {19, 500, 4725, 378},    {20, 525, 5225, 418},
        {21, 550, 5750, 460},    {22, 575, 6300, 504},    {23, 600, 6875, 550},    {24, 625, 7475, 598},    {25, 650, 8100, 648},
        {26, 675, 8750, 700},    {27, 700, 9425, 754},    {28, 725, 10125, 810},   {29, 750, 10850, 868},   {30, 775, 11600, 928},
        {31, 800, 12375, 990},   {32, 825, 13175, 1054},  {33, 850, 14000, 1120},  {34, 875, 14850, 1188},  {35, 900, 15725, 1258},
        {36, 925, 16625, 1330},  {37, 950, 17550, 1404},  {38, 975, 18500, 1480},  {39, 1000, 19475, 1558}, {40, 1025, 20475, 1638},
        {41, 1050, 21500, 1720}, {42, 1075, 22550, 1804}, {43, 1100, 23625, 1890}, {44, 1125, 24725, 1978}, {45, 1150, 25850, 2068},
        {46, 1175, 27000, 2160}, {47, 1200, 28175, 2254}, {48, 1225, 29375, 2350}, {49, 1250, 30600, 2448}, {50, 1275, 31850, 2548},
    };
    int ok = 0;
    for (const auto& r : rows) {
        const bool good = Need(r.level) == r.next && TotalFor(r.level) == r.total &&
                          (int64_t)std::llround((double)TotalFor(r.level) / 12.5) == r.matches;
        CHECK(good);
        ok += good;
    }
    std::printf("  curve: %d / 50 table rows match\n", ok);
    // beyond the table
    CHECK(TotalFor(60) == 45725 && std::llround(45725 / 12.5) == 3658);   // spec: ~3,660
    CHECK(TotalFor(75) == 68600);
    CHECK(TotalFor(100) == 106725);
    CHECK(Need(59) == 1500 && Need(60) == 1525 && Need(61) == 1525 && Need(500) == 1525);
    // T(L) closed form for L <= 61
    for (int l = 1; l <= 61; ++l) CHECK(TotalFor(l) == 50 * (l - 1) + 25 * (int64_t)(l - 1) * (l - 2) / 2);
    // LevelFor is the inverse at every boundary, uncapped
    bool inv = true;
    for (int l = 2; l <= 400; ++l) inv = inv && LevelFor(TotalFor(l)) == l && LevelFor(TotalFor(l) - 1) == l - 1;
    CHECK(inv);
    CHECK(LevelFor(0) == 1 && LevelFor(-5) == 1 && LevelFor(49) == 1 && LevelFor(50) == 2);
    CHECK(LevelFor(INT64_C(10000000)) > 6000);

    // labels
    CHECK(VolLabel(12) == "Vol. 12");
    CHECK(Thousands(31850) == "31,850" && Thousands(5) == "5" && Thousands(1234567) == "1,234,567");
    const auto p = ProgressFor(1500);
    CHECK(p.level == 10 && p.into == 150 && p.need == 275);
    CHECK(ProgressLabel(p) == "150 / 275 to Vol. 11");
    const auto held = ProgressFor(1500, 12);   // a peak above the curve holds the shown rank
    CHECK(held.level == 12 && held.into == 0);

    // titles
    CHECK(TitleAt(1) == "First Issue" && TitleAt(4) == "First Issue" && TitleAt(5) == "Back-Issue Hunter");
    CHECK(TitleAt(10) == "Weekly Reader" && TitleAt(59) == "Golden Volume");
    CHECK(TitleAt(60) == "Volume Collector I" && TitleAt(69) == "Volume Collector I" && TitleAt(75) == "Volume Collector II");
    CHECK(TitleAt(140) == "Volume Collector IX");
    CHECK(TitlesUpTo(10).size() == 3 && TitlesUpTo(70).size() == 10 + 2);
    CHECK(NextReward(1)->level == 3 && NextReward(50)->level == 60 && NextReward(64)->title == "Volume Collector II");
    CHECK(Roman(4) == "IV" && Roman(19) == "XIX");
}

// ---- XpFor: participation, bonuses and anti-farm (pure, no ledger) ---------------------------------------------------------------------
static void TestRules()
{
    Context none;
    // a normal online win: participation 10, win 5, first of day 20, first win 30, first with the fighter 15, new opponent 10
    auto g = XpFor(F("m1", "2026-12-03"), none);
    CHECK(Sum(g) == 10 + 5 + 20 + 30 + 15 + 10);
    CHECK(HasKey(g, "match:m1") && HasKey(g, "win:m1") && HasKey(g, "day:2026-12-03:first") && HasKey(g, "day:2026-12-03:firstwin") &&
          HasKey(g, "fighter:12:first") && HasKey(g, "opp:opp1"));
    for (const auto& x : g) CHECK(x.r == kRulesVersion && x.src == "m1" && x.d == "2026-12-03");
    // a loss: no win, no first win
    g = XpFor(F("m2", "2026-12-03", Mode::Friendly1v1, false), none);
    CHECK(Sum(g) == 10 + 20 + 15 + 10 && !HasKey(g, "win:m2"));
    // ranked participation 15
    g = XpFor(F("m3", "2026-12-03", Mode::Ranked1v1, false, ""), none);
    CHECK(Sum(g) == 15 + 20 + 15);
    // a draw: participation only (plus one-time keys)
    auto draw = F("m4", "2026-12-03", Mode::FreeBattle, false, "");
    draw.draw = true;
    g = XpFor(draw, none);
    CHECK(Sum(g) == 10 + 20 + 15 && !HasKey(g, "win:m4"));
    // 2v2 with a human partner +3, reconnect +5, folded into the match line
    auto duo = F("m5", "2026-12-03", Mode::Friendly2v2, false, "");
    duo.human_partner = true;
    duo.reconnected = true;
    g = XpFor(duo, none);
    CHECK(g.size() >= 1 && g[0].e == "match:m5" && g[0].xp == 18);

    // A1 short match: participation 2, no win bonus, no daily bonus
    auto s = F("a1", "2026-12-03");
    s.fight_frames = 1349;
    g = XpFor(s, none);
    CHECK(!HasKey(g, "win:a1") && !HasKey(g, "day:2026-12-03:first") && !HasKey(g, "day:2026-12-03:firstwin"));
    CHECK(g[0].e == "match:a1" && g[0].xp == 2);
    s.fight_frames = 1350;
    g = XpFor(s, none);
    CHECK(g[0].xp == 10 && HasKey(g, "win:a1") && HasKey(g, "day:2026-12-03:first"));
    // A2 idle pad: no input on more than 60 % of fight frames -> 0 XP
    auto idle = F("a2", "2026-12-03");
    idle.active_permille = 399;
    CHECK(XpFor(idle, none).empty());
    idle.active_permille = 400;
    CHECK(!XpFor(idle, none).empty());
    // A5 leaver 0; the stayer gets participation + win
    auto leaver = F("a5", "2026-12-03");
    leaver.leaver = true;
    CHECK(XpFor(leaver, none).empty());
    auto stayer = F("a5b", "2026-12-03", Mode::Friendly1v1, false);
    stayer.opponent_left = true;
    g = XpFor(stayer, none);
    CHECK(HasKey(g, "match:a5b") && HasKey(g, "win:a5b") && HasKey(g, "day:2026-12-03:firstwin"));
    // A6 savestate / speed-up / frame limit off; A8 disputed; A9 replays etc.; desync
    auto a6 = F("a6", "2026-12-03");
    a6.ineligible = true;
    CHECK(XpFor(a6, none).empty());
    auto a8 = F("a8", "2026-12-03");
    a8.disputed = true;
    CHECK(XpFor(a8, none).empty());
    auto a9 = F("a9", "2026-12-03");
    a9.never_counted = true;
    CHECK(XpFor(a9, none).empty());
    auto nr = F("nr", "2026-12-03");
    nr.no_result = true;
    CHECK(XpFor(nr, none).empty());
    // A3 / A4 caps through the context
    Context capped;
    capped.pair_matches_today = 10;
    g = XpFor(F("a3", "2026-12-03", Mode::FreeBattle, true, "0123456789abcdef0123456789abcdef"), capped);
    CHECK(HasKey(g, "match:a3") && !HasKey(g, "win:a3"));
    capped.pair_matches_today = 9;
    CHECK(HasKey(XpFor(F("a3", "2026-12-03", Mode::FreeBattle, true, "x"), capped), "win:a3"));
    // A7 through the context: daily bonuses paused, everything else goes on
    Context paused;
    paused.daily_paused = true;
    g = XpFor(F("a7", "2026-12-01"), paused);
    CHECK(HasKey(g, "match:a7") && HasKey(g, "win:a7") && !HasKey(g, "day:2026-12-01:first") && !HasKey(g, "day:2026-12-01:firstwin"));
    // new opponent: at most 3 a day
    Context three;
    three.new_opponents_today = 3;
    CHECK(!HasKey(XpFor(F("o4", "2026-12-03", Mode::Friendly1v1, true, "fresh"), three), "opp:fresh"));
    CHECK(!HasKey(XpFor(F("o5", "2026-12-03", Mode::FreeBattle, true, "fresh"), none), "opp:fresh"));   // online only

    // training: 2 per full minute, at most 10, nothing else
    auto tr = F("t1", "2026-12-03", Mode::Training, false, "");
    tr.training_ms = 4 * 60000 + 59000;
    g = XpFor(tr, none);
    CHECK(g.size() == 1 && g[0].xp == 8 && g[0].k == "training");
    tr.training_ms = 30 * 60000;
    CHECK(XpFor(tr, none)[0].xp == 10);
    tr.training_ms = 59000;
    CHECK(XpFor(tr, none).empty());

    // mastery stars and pair stars: every star reached once
    auto ms = F("ms", "2026-12-03");
    ms.mastery_points = {{12, 160}};
    ms.pair_points = {{{12, 40}, 30}};
    g = XpFor(ms, none);
    CHECK(HasKey(g, "mastery:12:1") && HasKey(g, "mastery:12:2") && HasKey(g, "mastery:12:3") && !HasKey(g, "mastery:12:4"));
    CHECK(HasKey(g, "pair:12-40:1") && HasKey(g, "pair:12-40:2") && !HasKey(g, "pair:12-40:3"));
    CHECK(CountKind(g, "mastery_star") == 3 && CountKind(g, "pair_star") == 2);
    // rival first beaten
    auto rv = F("rv", "2026-12-03");
    rv.beaten_rival = "opp1";
    CHECK(HasKey(XpFor(rv, none), "rival:opp1"));
    rv.won = false;
    CHECK(!HasKey(XpFor(rv, none), "rival:opp1"));

    // one-time grants outside matches
    CHECK(FeatGrant("F012", 1, 5).e == "feat:F012:1" && FeatGrant("F012", 1, 5).xp == 50);
    CHECK(FeatGrant("F012", 2, 5).xp == 100 && FeatGrant("F012", 3, 5).xp == 200);
    CHECK(SeasonPlacedGrant(1, 5).e == "season:1:placed" && SeasonPlacedGrant(1, 5).xp == 100);
    CHECK(SeasonClaimGrant(2, 5).e == "season:2:claim" && SeasonClaimGrant(2, 5).xp == 200);

    // grant lines round-trip; a line without "r" reads as rules v1
    Grant gl;
    gl.e = "match:x";
    gl.k = "participation";
    gl.xp = 10;
    gl.t = 1764800000;
    gl.src = "x";
    gl.d = "2026-12-03";
    gl.vs = "opp";
    gl.tr = Trust::Agreed;
    auto back = ParseGrantLine(GrantLine(gl));
    CHECK(back && *back == gl);
    auto old = ParseGrantLine(R"({"e":"match:y","k":"participation","xp":10,"t":1,"src":"y"})");
    CHECK(old && old->r == 1 && old->tr == Trust::Local);
    CHECK(!ParseGrantLine(R"({"e":"","xp":1})") && !ParseGrantLine(R"({"e":"a","xp":-1})") && !ParseGrantLine("{x"));
}

// ---- the ledger: one-time keys and anti-farm across matches ---------------------------------------------------------------------------
static void TestLedgerRules(const fs::path& root)
{
    Ledger L(root / "rules");
    L.Load();
    // arcade: +50 first clear of a course, +20 each later clear; a retried first clear grants nothing more
    auto a = F("arc1", "2026-12-03", Mode::Arcade, true, "");
    a.progress = "course-3";
    a.cleared = true;
    L.Commit(a);
    CHECK(L.Has("course:course-3:first") && L.Find("course:course-3:first")->xp == 50);
    CHECK(Granted(L.Commit(a)) == 0);
    CHECK(!L.Has("course:course-3:clear:arc1"));
    auto a2 = a;
    a2.record_id = "arc2";
    L.Commit(a2);
    CHECK(L.Has("course:course-3:clear:arc2") && L.Find("course:course-3:clear:arc2")->xp == 20);
    // victory road and adventure: once per id
    auto vr = F("vr1", "2026-12-03", Mode::VictoryRoad, true, "");
    vr.progress = "m-17";
    vr.cleared = true;
    L.Commit(vr);
    auto vr2 = vr;
    vr2.record_id = "vr2";
    L.Commit(vr2);
    CHECK(L.Find("vr:m-17") && L.Find("vr:m-17")->src == "vr1");
    auto adv = F("ad1", "2026-12-03", Mode::JAdventure, true, "");
    adv.progress = "save9f:ch2";
    adv.cleared = true;
    L.Commit(adv);
    CHECK(L.Find("adv:save9f:ch2") && L.Find("adv:save9f:ch2")->xp == 50);
    // first with a fighter: once
    CHECK(L.Find("fighter:12:first") && L.Find("fighter:12:first")->src == "arc1");

    // A3: the same two local profiles, 12 matches in a day: win bonus for the first 10 only; participation for all; next day resets
    Ledger P(root / "pair");
    P.Load();
    const std::string other = "fedcba9876543210fedcba9876543210";
    for (int i = 0; i < 12; ++i) P.Commit(F("p" + std::to_string(i), "2026-12-03", Mode::FreeBattle, true, other));
    int wins = 0, parts = 0;
    for (int i = 0; i < 12; ++i) {
        wins += P.Has("win:p" + std::to_string(i));
        parts += P.Has("match:p" + std::to_string(i));
    }
    CHECK(wins == 10 && parts == 12);
    P.Commit(F("p12", "2026-12-04", Mode::FreeBattle, true, other));
    CHECK(P.Has("win:p12"));
    // a different opponent the same day is not capped
    P.Commit(F("p13", "2026-12-03", Mode::FreeBattle, true, "0123456789abcdef0123456789abcdef"));
    CHECK(P.Has("win:p13"));
    // a retried commit of the 10th match does not count itself as "earlier"
    Ledger P2(root / "pair");
    P2.Load();
    CHECK(P2.ContextFor(F("p9", "2026-12-03", Mode::FreeBattle, true, other)).pair_matches_today == 11);
    CHECK(P2.ContextFor(F("p99", "2026-12-03", Mode::FreeBattle, true, other)).pair_matches_today == 12);

    // A4: the same online opponent, 12 matches in a day
    Ledger O(root / "online");
    O.Load();
    for (int i = 0; i < 12; ++i) O.Commit(F("o" + std::to_string(i), "2026-12-03", Mode::Friendly1v1, true, "same-opp"));
    wins = 0;
    for (int i = 0; i < 12; ++i) wins += O.Has("win:o" + std::to_string(i));
    CHECK(wins == 10);
    CHECK(O.Find("opp:same-opp") && O.Find("opp:same-opp")->src == "o0");
    // new opponents: at most 3 grants a day; the rest wait for another day
    for (int i = 0; i < 5; ++i) O.Commit(F("n" + std::to_string(i), "2026-12-05", Mode::Friendly1v1, false, "new" + std::to_string(i)));
    int news = 0;
    for (int i = 0; i < 5; ++i) news += O.Has("opp:new" + std::to_string(i));
    CHECK(news == 3);
    O.Commit(F("n5", "2026-12-06", Mode::Friendly1v1, false, "new4"));
    CHECK(O.Has("opp:new4"));

    // A8: disputed gives nothing; resolved in favour, the same record id is granted then
    auto d = F("disp", "2026-12-07");
    d.disputed = true;
    CHECK(O.Commit(d).empty());
    d.disputed = false;
    CHECK(Granted(O.Commit(d)) > 0 && O.Has("match:disp") && O.Has("win:disp"));
}

// ---- daily bonuses over midnight, DST and a clock moved backwards ------------------------------------------------------------------
static int64_t Utc(const std::string& date, int h, int m) { return *DayNumber(date) * 86400 + h * 3600 + m * 60; }

static void TestDaily(const fs::path& root)
{
    // midnight (UTC zone)
    const OffsetFn utc = [](int64_t) { return (int64_t)0; };
    Ledger M(root / "midnight");
    M.Load();
    auto f1 = F("mid1", "x");
    f1.t = Utc("2026-12-03", 23, 59) + 59;
    f1.date = LocalDate(f1.t, utc);
    auto f2 = F("mid2", "x");
    f2.t = Utc("2026-12-04", 0, 0) + 1;
    f2.date = LocalDate(f2.t, utc);
    CHECK(f1.date == "2026-12-03" && f2.date == "2026-12-04");
    M.Commit(f1);
    M.Commit(f2);
    CHECK(M.Has("day:2026-12-03:first") && M.Has("day:2026-12-04:first"));
    CHECK(M.Has("day:2026-12-03:firstwin") && M.Has("day:2026-12-04:firstwin"));

    // DST, central European rules for 2026: +1 h, +2 h from 2026-03-29 01:00 UTC to 2026-10-25 01:00 UTC
    const int64_t spring = Utc("2026-03-29", 1, 0), fall = Utc("2026-10-25", 1, 0);
    const OffsetFn cet = [=](int64_t t) { return (int64_t)((t >= spring && t < fall) ? 7200 : 3600); };
    CHECK(LocalDate(Utc("2026-03-28", 22, 50), cet) == "2026-03-28");   // 23:50 local
    CHECK(LocalDate(Utc("2026-03-28", 23, 30), cet) == "2026-03-29");   // 00:30 local
    CHECK(LocalDate(Utc("2026-03-29", 1, 30), cet) == "2026-03-29");    // 03:30 local, after the jump
    CHECK(LocalDate(Utc("2026-03-29", 21, 59), cet) == "2026-03-29");   // 23:59 local, a 23-hour day
    CHECK(LocalDate(Utc("2026-03-29", 22, 0), cet) == "2026-03-30");
    CHECK(LocalDate(Utc("2026-10-25", 0, 30), cet) == "2026-10-25");    // 02:30 local, first time
    CHECK(LocalDate(Utc("2026-10-25", 1, 30), cet) == "2026-10-25");    // 02:30 local, again
    CHECK(LocalDate(Utc("2026-10-25", 22, 59), cet) == "2026-10-25");   // 23:59 local, a 25-hour day
    CHECK(LocalDate(Utc("2026-10-25", 23, 0), cet) == "2026-10-26");
    Ledger D(root / "dst");
    D.Load();
    const int64_t times[] = {Utc("2026-03-28", 22, 50), Utc("2026-03-28", 23, 30), Utc("2026-03-29", 1, 30), Utc("2026-03-29", 21, 59),
                             Utc("2026-10-25", 0, 30),  Utc("2026-10-25", 1, 30),  Utc("2026-10-25", 22, 59), Utc("2026-10-25", 23, 0)};
    int i = 0;
    for (int64_t t : times) {
        auto f = F("dst" + std::to_string(i++), "x");
        f.t = t;
        f.date = LocalDate(t, cet);
        D.Commit(f);
    }
    int firsts = 0;
    for (const char* d : {"2026-03-28", "2026-03-29", "2026-03-30", "2026-10-25", "2026-10-26"}) firsts += D.Has(std::string("day:") + d + ":first");
    CHECK(firsts == 4);   // 03-28, 03-29 (three matches, one bonus), 10-25 (three matches over the repeated hour, one bonus), 10-26
    CHECK(D.Find("day:2026-03-29:first")->src == "dst1" && D.Find("day:2026-10-25:first")->src == "dst4");
    // the system zone gives a valid date
    CHECK(DayNumber(LocalDate(1764800000)).has_value());

    // A7: the clock moved backwards pauses daily bonuses until it passes the newest ledger date again
    Ledger C(root / "clock");
    C.Load();
    C.Commit(F("c1", "2026-12-05", Mode::Friendly1v1, false, ""));
    CHECK(C.Has("day:2026-12-05:first") && C.NewestDate() == "2026-12-05");
    C.Commit(F("c2", "2026-12-04", Mode::Friendly1v1, true, ""));
    CHECK(C.Has("match:c2") && C.Has("win:c2"));
    CHECK(!C.Has("day:2026-12-04:first") && !C.Has("day:2026-12-04:firstwin"));
    C.Commit(F("c3", "2026-12-05", Mode::Friendly1v1, true, ""));   // the same date as the newest: not paused
    CHECK(C.Has("day:2026-12-05:firstwin") && C.Find("day:2026-12-05:firstwin")->src == "c3");
    C.Commit(F("c4", "2026-12-06", Mode::Friendly1v1, true, ""));
    CHECK(C.Has("day:2026-12-06:first"));
    C.Commit(F("c5", "2026-12-04", Mode::Friendly1v1, true, ""));   // still behind the newest date
    CHECK(!C.Has("day:2026-12-04:first"));
    Ledger C2(root / "clock");   // the pause survives a restart (rebuilt from the ledger)
    C2.Load();
    CHECK(C2.ContextFor(F("c6", "2026-12-05")).daily_paused && !C2.ContextFor(F("c6", "2026-12-06")).daily_paused);
}

// ---- exactly once, torn lines, failures, compaction ---------------------------------------------------------------------------------
static std::vector<MatchFacts> History(int n, uint32_t seed)
{
    std::mt19937 rng(seed);
    std::vector<MatchFacts> out;
    const Mode modes[] = {Mode::Friendly1v1, Mode::Friendly2v2, Mode::Ranked1v1, Mode::FreeBattle, Mode::Arcade};
    std::map<uint16_t, int64_t> mastery;
    for (int i = 0; i < n; ++i) {
        const std::string date = CivilDate((*DayNumber("2026-11-01") + i / 15) * 86400);
        auto f = F("h" + std::to_string(i), date, modes[rng() % 5], rng() % 2 == 0, "opp" + std::to_string(rng() % 20));
        if (!IsOnline(f.mode)) f.versus = (rng() % 3 == 0) ? "fedcba9876543210fedcba9876543210" : "";
        f.fighters = {(uint16_t)(rng() % 39)};
        mastery[f.fighters[0]] += 10 + (f.won ? 5 : 0);
        f.mastery_points = {{f.fighters[0], mastery[f.fighters[0]]}};
        if (rng() % 10 == 0) f.fight_frames = 900;
        if (f.mode == Mode::Arcade && rng() % 4 == 0) {
            f.progress = "course-" + std::to_string(rng() % 6);
            f.cleared = true;
        }
        out.push_back(f);
    }
    return out;
}

static void TestExactlyOnce(const fs::path& root)
{
    const auto hist = History(300, 99);
    const fs::path dir = root / "once";
    Ledger L(dir);
    L.SetCompactEvery(1 << 30);
    L.Load();
    auto t0 = std::chrono::steady_clock::now();
    for (const auto& f : hist) L.Commit(f);
    auto t1 = std::chrono::steady_clock::now();
    const int64_t total = L.Total();
    const int level = L.Level();
    const uint64_t hash = L.IdSetHash();
    CHECK(total > 0 && level > 1);
    std::printf("  ledger: 300 matches -> %zu grants, %lld XP, %s, commit %.1f ms\n", L.Grants(), (long long)total,
                VolLabel(level).c_str(), std::chrono::duration<double, std::milli>(t1 - t0).count());
    // committing the same matches again grants nothing
    int again = 0;
    for (const auto& f : hist) again += Granted(L.Commit(f));
    CHECK(again == 0 && L.Total() == total);
    // a fresh reader rebuilds the same state
    Ledger R(dir);
    auto rep = R.Load();
    CHECK(rep.lines == L.Grants() && rep.torn == 0 && rep.bad == 0);
    CHECK(R.Total() == total && R.Level() == level && R.IdSetHash() == hash);
    // replaying the ledger twice (every line duplicated) yields the identical total and level
    const std::string text = ReadAll(dir / kLedgerFile);
    WriteAll(dir / kLedgerFile, text + text);
    Ledger R2(dir);
    rep = R2.Load();
    CHECK(rep.duplicates == rep.lines && R2.Total() == total && R2.Level() == level && R2.IdSetHash() == hash);
    for (const auto& f : hist) again += Granted(R2.Commit(f));
    CHECK(again == 0);
    // per-trust totals add up to the total (kept apart, summed only here to check)
    CHECK(R2.TotalFor(Trust::Local) + R2.TotalFor(Trust::Agreed) + R2.TotalFor(Trust::Verified) == total);

    // torn last line: a crash in the middle of a commit, then the retry gives exactly the clean result
    const auto small = History(60, 7);
    Ledger ref(root / "ref");
    ref.Load();
    for (const auto& f : small) ref.Commit(f);
    const fs::path tdir = root / "torn";
    Ledger T(tdir);
    T.Load();
    for (int i = 0; i < 30; ++i) T.Commit(small[(size_t)i]);
    const std::string before = ReadAll(tdir / kLedgerFile);
    Testing::SetAppendFault(Testing::AppendFault::Torn);
    auto res = T.Commit(small[30]);
    Testing::SetAppendFault(Testing::AppendFault::None);
    CHECK(!res.empty() && res[0].status == Ledger::Status::IoError);
    const std::string torn = ReadAll(tdir / kLedgerFile);
    CHECK(torn.size() > before.size() && torn.back() != '\n');
    Ledger T2(tdir);
    rep = T2.Load();
    CHECK(rep.torn == 1 && rep.bad == 0);
    CHECK(T2.Total() == T.Total());   // the torn line counted for nothing
    for (int i = 30; i < 60; ++i) T2.Commit(small[(size_t)i]);
    CHECK(T2.Total() == ref.Total() && T2.IdSetHash() == ref.IdSetHash() && T2.Level() == ref.Level());
    Ledger T3(tdir);
    rep = T3.Load();
    CHECK(rep.torn == 0 && rep.bad == 0 && T3.Total() == ref.Total());

    // a failed append writes nothing and changes nothing in memory
    const std::string clean = ReadAll(tdir / kLedgerFile);
    Testing::SetAppendFault(Testing::AppendFault::Fail);
    Grant g;
    g.e = "feat:F001:1";
    g.k = "feat";
    g.xp = 50;
    CHECK(T3.Append(g).status == Ledger::Status::IoError);
    Testing::SetAppendFault(Testing::AppendFault::None);
    CHECK(!T3.Has("feat:F001:1") && ReadAll(tdir / kLedgerFile) == clean);
    CHECK(T3.Append(g).status == Ledger::Status::Granted);
    auto known = T3.Append(g);
    CHECK(known.status == Ledger::Status::Known && known.grant.xp == 50);
    Grant bad;
    CHECK(T3.Append(bad).status == Ledger::Status::Invalid);
}

static size_t CountBaks(const fs::path& dir)
{
    size_t n = 0;
    for (const auto& e : fs::directory_iterator(dir)) n += e.path().extension() == ".bak";
    return n;
}

static void TestCompaction(const fs::path& root)
{
    const auto hist = History(400, 5);
    Ledger ref(root / "cref");
    ref.SetCompactEvery(1 << 30);
    ref.Load();
    for (const auto& f : hist) ref.Commit(f);

    const fs::path dir = root / "compact";
    Ledger L(dir);
    L.SetCompactEvery(40);
    L.Load();
    for (const auto& f : hist) L.Commit(f);
    CHECK(fs::exists(dir / kSnapshotFile));
    CHECK(CountBaks(dir) >= 3);
    CHECK(L.LinesInFile() < 40);
    CHECK(L.Total() == ref.Total() && L.IdSetHash() == ref.IdSetHash());
    Ledger R(dir);
    auto rep = R.Load();
    CHECK(rep.snapshot && !rep.snapshot_bad);
    CHECK(R.Total() == ref.Total() && R.IdSetHash() == ref.IdSetHash() && R.Level() == ref.Level());
    int again = 0;
    for (const auto& f : hist) again += Granted(R.Commit(f));
    CHECK(again == 0);   // exactly once across compactions

    // a crash between the snapshot and the move: the old lines read as duplicates
    const auto baks = [&] {
        std::vector<fs::path> v;
        for (const auto& e : fs::directory_iterator(dir))
            if (e.path().extension() == ".bak") v.push_back(e.path());
        std::sort(v.begin(), v.end());
        return v;
    }();
    const std::string live = ReadAll(dir / kLedgerFile);
    WriteAll(dir / kLedgerFile, ReadAll(baks.back()) + live);
    Ledger C(dir);
    rep = C.Load();
    CHECK(rep.duplicates > 0 && C.Total() == ref.Total());
    WriteAll(dir / kLedgerFile, live);

    // a damaged snapshot: rebuilt from the .bak files and the live ledger
    const std::string snap = ReadAll(dir / kSnapshotFile);
    WriteAll(dir / kSnapshotFile, snap.substr(0, snap.size() / 2));
    Ledger B(dir);
    rep = B.Load();
    CHECK(rep.snapshot_bad && rep.backups_read >= 3);
    CHECK(B.Total() == ref.Total() && B.IdSetHash() == ref.IdSetHash());
    WriteAll(dir / kSnapshotFile, snap);

    // a snapshot write failure leaves the ledger as it was, and the next compaction succeeds
    const fs::path d2 = root / "compact_fail";
    Ledger F2(d2);
    F2.SetCompactEvery(1 << 30);
    F2.Load();
    for (int i = 0; i < 30; ++i) F2.Commit(hist[(size_t)i]);
    const std::string bytes = ReadAll(d2 / kLedgerFile);
    for (auto stage : {Testing::WriteFault::Open, Testing::WriteFault::Write, Testing::WriteFault::Flush, Testing::WriteFault::Commit,
                       Testing::WriteFault::Close, Testing::WriteFault::Replace}) {
        Testing::SetWriteFault(stage);
        CHECK(!F2.Compact());
        Testing::SetWriteFault(Testing::WriteFault::None);
        CHECK(ReadAll(d2 / kLedgerFile) == bytes && !fs::exists(d2 / kSnapshotFile));
    }
    const int64_t t30 = F2.Total();
    CHECK(F2.Compact() && fs::exists(d2 / kSnapshotFile) && !fs::exists(d2 / kLedgerFile));
    Ledger F3(d2);
    F3.Load();
    CHECK(F3.Total() == t30);
}

static void TestPeak(const fs::path& root)
{
    const fs::path dir = root / "peak";
    Ledger L(dir);
    L.Load();
    L.Commit(F("pk1", "2026-12-03"));
    CHECK(L.Total() == 90 && L.Level() == 2 && L.ShownLevel() == 2);   // 90 XP: Vol. 2 at 50, Vol. 3 at 125
    CHECK(L.NoteShown(30));
    CHECK(L.ShownLevel() == 30 && L.Level() < 30);
    Testing::SetWriteFault(Testing::WriteFault::Replace);
    CHECK(!L.NoteShown(40));
    Testing::SetWriteFault(Testing::WriteFault::None);
    CHECK(L.Peak() == 30);
    Ledger R(dir);
    R.Load();
    CHECK(R.ShownLevel() == 30 && R.GetProgress().level == 30);
}

static void TestFactsFromRecord()
{
    RecordSet set;
    auto mk = [](const std::string& id, int64_t when, Result res) {
        MatchRecord r;
        r.id = id;
        r.profile = "0123456789abcdef0123456789abcdef";
        r.when = when;
        r.date = CivilDate(when);
        r.mode = Mode::Friendly1v1;
        r.trust = Trust::Agreed;
        r.sides[0].members.push_back({SeatKind::Pad, 1, r.profile, 12, std::nullopt});
        r.sides[0].members.push_back({SeatKind::Com, 0, "", 40, std::nullopt});
        r.sides[1].members.push_back({SeatKind::Remote, 0, "riv", 7, std::nullopt});
        r.result = res;
        r.end = EndKind::KO;
        r.fight_frames = 3000;
        r.active_permille = 800;
        return r;
    };
    for (int i = 0; i < 5; ++i) set.Add(mk("r" + std::to_string(i), 1780000000 + i * 3600, Result::Loss));
    MatchRecord last = mk("r5", 1780000000 + 5 * 3600, Result::Win);
    last.forfeit = Forfeit::None;
    set.Add(last);
    const auto f = FactsFromRecord(last, &set);
    CHECK(f.record_id == "r5" && f.won && f.trust == Trust::Agreed && f.versus == "riv" && f.date == last.date);
    CHECK(f.fighters == std::vector<uint16_t>({12}));
    CHECK(f.beaten_rival == "riv");
    CHECK(f.mastery_points.size() == 1 && f.mastery_points[0].second == 6 * 10 + 5);
    CHECK((f.pair_points.size() == 1 && f.pair_points[0].first == std::make_pair<uint16_t, uint16_t>(12, 40)));
    const auto g = XpFor(f, Context{});
    CHECK(HasKey(g, "rival:riv") && HasKey(g, "mastery:12:2") && HasKey(g, "pair:12-40:2") && !HasKey(g, "pair:12-40:3"));
    for (const auto& x : g) CHECK(x.tr == Trust::Agreed);
    MatchRecord left = mk("r6", 1780000000 + 6 * 3600, Result::Loss);
    left.forfeit = Forfeit::Me;
    CHECK(FactsFromRecord(left).leaver && XpFor(FactsFromRecord(left), Context{}).empty());
}

int main(int argc, char** argv)
{
    if (argc < 2) {
        std::printf("usage: xp_test <scratch dir>\n");
        return 2;
    }
    const fs::path root = fs::path(argv[1]) / "xp";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root);
    auto t0 = std::chrono::steady_clock::now();
    TestCurve();
    TestRules();
    TestLedgerRules(root);
    TestDaily(root);
    TestExactlyOnce(root);
    TestCompaction(root);
    TestPeak(root);
    TestFactsFromRecord();
    auto t1 = std::chrono::steady_clock::now();
    std::printf("xp_test: %d checks, %zu failed, %.0f ms\n", g_checks, g_failures.size(),
                std::chrono::duration<double, std::milli>(t1 - t0).count());
    return g_failures.empty() ? 0 : 1;
}
