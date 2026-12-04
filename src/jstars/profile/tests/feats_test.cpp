// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// feats_test.cpp -- host test of src/jstars/profile/feats.{h,cpp}: the starter catalogue loads and checks, bad catalogues are refused,
// every metric over hand-made histories, the anti-farm rules (half weight from the 11th match against one opponent a day, idle
// opponents, short fights, disputed matches), unlocks exactly once (also after a reload and after a crash between the feats ledger and
// the XP ledger), set titles and level titles once, and a timed evaluation over 10,000 records.
// Usage: feats_test <scratch dir> <feats_catalogue.json>

#include "jstars/profile/feats.h"
#include "jstars/profile/profile_store.h"

#include <cctype>
#include <chrono>
#include <set>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace JStars::Profile;
using namespace JStars::Profile::Feats;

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

static const std::string kPid = "0123456789abcdef0123456789abcdef";
static const std::string kPid2 = "fedcba9876543210fedcba9876543210";

static MatchRecord Rec(const std::string& id, int64_t when, Mode mode, Result res, uint16_t fighter, const std::string& opp,
                       std::optional<uint16_t> partner = 40)
{
    MatchRecord r;
    r.id = id;
    r.profile = kPid;
    r.when = when;
    r.date = CivilDate(when);
    r.build = "b1";
    r.mode = mode;
    r.trust = IsOnline(mode) ? Trust::Agreed : Trust::Local;
    r.sides[0].members.push_back({SeatKind::Pad, 1, kPid, fighter, std::nullopt});
    if (partner) r.sides[0].members.push_back({SeatKind::Com, 0, "", *partner, std::nullopt});
    r.sides[1].members.push_back({IsOnline(mode) ? SeatKind::Remote : SeatKind::Com, 0, opp, 7, std::nullopt});
    r.result = res;
    r.end = EndKind::KO;
    r.fight_frames = 30 * 120;
    return r;
}

static const FeatProgress* P(const std::vector<FeatProgress>& v, const std::string& id)
{
    for (const auto& p : v)
        if (p.id == id) return &p;
    return nullptr;
}

static bool Bad(const std::string& json)
{
    Catalogue c;
    std::string err;
    return !LoadCatalogue(json, c, err) && !err.empty();
}

static void TestCatalogue(const Catalogue& cat)
{
    CHECK(cat.feats.size() >= 38 && cat.feats.size() <= 45);
    std::set<std::string> ids, families;
    for (const auto& f : cat.feats) {
        CHECK(f.id.size() == 4 && f.id[0] == 'F' && std::isdigit((unsigned char)f.id[1]) && std::isdigit((unsigned char)f.id[2]) &&
              std::isdigit((unsigned char)f.id[3]));
        CHECK(ids.insert(f.id).second);
        CHECK(!f.name.empty() && !f.text.empty() && !f.family.empty());
        families.insert(f.family);
    }
    for (const char* fam : {"Starter", "Volume", "Result shapes", "Cast", "Partner", "Ranked", "Social", "Offline", "Meta"})
        CHECK(families.count(fam) == 1);
    CHECK(cat.Find("F012") && cat.Find("F012")->tiers == std::vector<int64_t>({100, 500, 1000}));
    CHECK(cat.sets.size() == 8);
    for (const auto& s : cat.sets) CHECK(s.pending);   // every spec set needs a feat from a later lane
    std::printf("  starter catalogue: %zu feats in %zu families, %zu sets (pending until their feats land)\n", cat.feats.size(),
                families.size(), cat.sets.size());

    CHECK(Bad("{"));
    CHECK(Bad(R"({"v":2,"feats":[]})"));
    CHECK(Bad(R"({"v":1})"));
    CHECK(Bad(R"({"v":1,"feats":[{"id":"F1","name":"x","metric":"nope","tiers":[1]}]})"));
    CHECK(Bad(R"({"v":1,"feats":[{"id":"F1","name":"x","metric":"count","tiers":[5,3]}]})"));
    CHECK(Bad(R"({"v":1,"feats":[{"id":"F1","name":"x","metric":"count","tiers":[]}]})"));
    CHECK(Bad(R"({"v":1,"feats":[{"id":"F1","name":"x","metric":"count","tiers":[1,2,3,4]}]})"));
    CHECK(Bad(R"({"v":1,"feats":[{"id":"F1","name":"x","metric":"count","where":{"colour":"red"},"tiers":[1]}]})"));
    CHECK(Bad(R"({"v":1,"feats":[{"id":"F1","name":"x","metric":"count","where":{"mode":"space"},"tiers":[1]}]})"));
    CHECK(Bad(R"({"v":1,"feats":[{"id":"F1","name":"x","metric":"distinct","of":"colour","tiers":[1]}]})"));
    CHECK(Bad(R"({"v":1,"feats":[{"id":"F1","name":"x","metric":"count","tiers":[1]},{"id":"F1","name":"y","metric":"count","tiers":[1]}]})"));
    CHECK(Bad(R"({"v":1,"feats":[{"id":"a:b","name":"x","metric":"count","tiers":[1]}]})"));
}

static void TestMetrics(const Catalogue& cat)
{
    RecordSet s;
    int64_t t = 1780000000;   // 2026-05-28
    int n = 0;
    auto add = [&](MatchRecord r) { s.Add(std::move(r)); };
    // 6 online wins in a row against 6 opponents, the first a 3-0 inside 90 s
    for (int i = 0; i < 6; ++i) {
        auto r = Rec("w" + std::to_string(n++), t += 600, Mode::Friendly1v1, Result::Win, (uint16_t)(i % 3), "o" + std::to_string(i));
        if (i == 0) {
            r.sides[0].points = 3;
            r.sides[1].points = 0;
            r.fight_frames = 30 * 80;
        }
        add(r);
    }
    // a loss to o9, then a win over o9 (revenge, rematch)
    add(Rec("w" + std::to_string(n++), t += 600, Mode::Friendly1v1, Result::Loss, 1, "o9"));
    add(Rec("w" + std::to_string(n++), t += 600, Mode::Friendly1v1, Result::Win, 1, "o9"));
    // a 3-2 ranked win on points after 295 s
    {
        auto r = Rec("w" + std::to_string(n++), t += 600, Mode::Ranked1v1, Result::Win, 2, "o10");
        r.sides[0].points = 3;
        r.sides[1].points = 2;
        r.fight_frames = 30 * 295;
        r.end = EndKind::TimeUpPoints;
        add(r);
    }
    // a 2v2 win with four humans and a human partner
    {
        auto r = Rec("w" + std::to_string(n++), t += 600, Mode::Friendly2v2, Result::Win, 4, "o11", std::nullopt);
        r.sides[0].members.push_back({SeatKind::Remote, 0, "mate1", 9, std::nullopt});
        r.sides[1].members.push_back({SeatKind::Remote, 0, "o12", 8, std::nullopt});
        add(r);
    }
    // offline: an arcade clear, a local versus win against another profile, a couch co-op win, training 90 minutes
    {
        auto r = Rec("off1", t += 600, Mode::Arcade, Result::Win, 5, "");
        r.progress = "course-1";
        r.cleared = true;
        add(r);
        auto v = Rec("off2", t += 600, Mode::FreeBattle, Result::Win, 5, "");
        v.sides[1].members[0] = {SeatKind::Pad, 2, kPid2, 7, std::nullopt};
        add(v);
        auto c = Rec("off3", t += 600, Mode::FreeBattle, Result::Win, 5, "", std::nullopt);
        c.sides[0].members.push_back({SeatKind::Pad, 2, "", 6, std::nullopt});
        add(c);
        auto tr = Rec("off4", t += 600, Mode::Training, Result::Draw, 5, "");
        tr.training_ms = 90 * 60000;
        tr.fight_frames.reset();
        add(tr);
    }
    // a win after a 31-day break
    add(Rec("late", t += 31 * 86400, Mode::Friendly1v1, Result::Win, 3, "o20"));

    const auto ev = Evaluate(cat, s);
    auto val = [&](const char* id) { return P(ev, id) ? P(ev, id)->value : -1.0; };
    auto tier = [&](const char* id) { return P(ev, id) ? P(ev, id)->tier : -1; };
    CHECK(val("F001") == 14 && tier("F001") == 1);   // training is not a match for F001
    CHECK(val("F002") == 13);
    CHECK(val("F003") == 10);   // online wins
    CHECK(val("F004") == 1 && val("F005") == 1);
    CHECK(val("F007") == 1);    // o9 twice in a row
    CHECK(val("F013") == 2);    // two dates
    CHECK(val("F016") == 11);   // o0..o5, o9, o10, o11 (the first human opposite in the 2v2), the local profile, o20
    CHECK(val("F018") == 1);
    CHECK(val("F019") == 1);    // a single week run before the break
    CHECK(val("F020") == 1);
    CHECK(val("F021") == 1 && val("F029") == 1 && tier("F029") == 1);
    CHECK(val("F026") == 1 && val("F030") == 1 && val("F031") == 1);
    CHECK(val("F032") == 7);    // the loss breaks the first run of 6; the 7 wins after it (training is not in the sequence)
    CHECK(tier("F032") == 1 && P(ev, "F032")->next == 10);
    CHECK(val("F033") == 1);
    CHECK(val("F072") == 1);
    CHECK(val("F076") == 1 && val("F071") == 1);
    CHECK(val("F090") == 1 && val("F091") == 1);
    CHECK(val("F105") == 1 && tier("F105") == 1);
    CHECK(val("F112") == 1 && val("F113") == 1);
    CHECK(std::fabs(val("F111") - 1.5) < 1e-9 && tier("F111") == 1);
    CHECK(val("F059") == 6);    // fighters 0..5
    // F115 counts the feats reached by the others
    int reached = 0;
    for (const auto& p : ev)
        if (p.id != "F115" && p.tier > 0) ++reached;
    CHECK(val("F115") == reached);

    // Four Weeks: a match in four calendar weeks in a row (Monday-based)
    RecordSet w;
    const int64_t mon = *DayNumber("2026-11-02") * 86400 + 43200;   // a Monday
    for (int i = 0; i < 4; ++i) w.Add(Rec("wk" + std::to_string(i), mon + i * 7 * 86400 + (i == 2 ? 6 * 86400 : 0), Mode::Friendly1v1,
                                          Result::Loss, 1, "x" + std::to_string(i)));
    CHECK(P(Evaluate(cat, w), "F019")->value == 4 && P(Evaluate(cat, w), "F019")->tier == 1);
}

static void TestAntiFarm(const Catalogue& cat)
{
    RecordSet s;
    int64_t t = *DayNumber("2026-12-03") * 86400 + 3600;
    for (int i = 0; i < 12; ++i) s.Add(Rec("same" + std::to_string(i), t += 300, Mode::Friendly1v1, Result::Win, 1, "farm"));
    auto ev = Evaluate(cat, s);
    CHECK(std::fabs(P(ev, "F002")->value - 11.0) < 1e-9);   // 10 full + 2 half
    // the next day the weight is back to full
    s.Add(Rec("next", t + 86400, Mode::Friendly1v1, Result::Win, 1, "farm"));
    CHECK(std::fabs(P(Evaluate(cat, s), "F002")->value - 12.0) < 1e-9);
    // idle opponent, short fight, disputed, ineligible, no result: never count
    auto idle = Rec("idle", t += 300, Mode::Friendly1v1, Result::Win, 1, "other");
    idle.opponent_idle = true;
    auto quick = Rec("quick", t += 300, Mode::Friendly1v1, Result::Win, 1, "other");
    quick.fight_frames = 30 * 19;
    auto disp = Rec("disp", t += 300, Mode::Friendly1v1, Result::Win, 1, "other");
    disp.disputed = true;
    auto inel = Rec("inel", t += 300, Mode::Friendly1v1, Result::Win, 1, "other");
    inel.ineligible = "speed";
    auto nores = Rec("nores", t += 300, Mode::Friendly1v1, Result::NoResult, 1, "other");
    for (auto* r : {&idle, &quick, &disp, &inel, &nores}) s.Add(*r);
    CHECK(std::fabs(P(Evaluate(cat, s), "F002")->value - 12.0) < 1e-9);
    CHECK(P(Evaluate(cat, s), "F016")->value == 1);   // "other" never counted
}

static void TestUnlocks(const Catalogue& cat, const fs::path& root)
{
    const fs::path dir = root / "unlock";
    RecordSet s;
    int64_t t = 1780000000;
    for (int i = 0; i < 6; ++i) s.Add(Rec("u" + std::to_string(i), t += 600, Mode::Friendly1v1, Result::Win, 1, "o" + std::to_string(i)));
    Xp::Ledger xp(dir);
    xp.Load();
    Book book(dir);
    book.Load();
    auto rep = book.Commit(cat, s, xp, t);
    CHECK(!rep.io_error && !rep.unlocked.empty());
    bool f001 = false;
    for (const auto& u : rep.unlocked)
        if (u.feat == "F001" && u.tier == 1) f001 = u.xp == 50;
    CHECK(f001);
    CHECK(book.Tier("F032") == 1 && xp.Has("feat:F032:1") && xp.Find("feat:F032:1")->xp == 50);
    const int64_t total = xp.Total();
    const size_t lines = book.Feats().Ids().size();
    // again: nothing new
    rep = book.Commit(cat, s, xp, t + 10);
    CHECK(rep.unlocked.empty() && rep.titles.empty() && xp.Total() == total);
    // after a reload: still nothing new
    Xp::Ledger xp2(dir);
    xp2.Load();
    Book book2(dir);
    book2.Load();
    CHECK(book2.Feats().Ids().size() == lines && book2.Tier("F032") == 1);
    rep = book2.Commit(cat, s, xp2, t + 20);
    CHECK(rep.unlocked.empty() && xp2.Total() == total);
    // tiers are bound: fewer records later (rotation) never removes a tier
    RecordSet fewer;
    fewer.Add(s.All()[0]);
    rep = book2.Commit(cat, fewer, xp2, t + 30);
    CHECK(rep.unlocked.empty() && book2.Tier("F032") == 1);
    // the next tier unlocks only the new tier
    for (int i = 6; i < 10; ++i) s.Add(Rec("u" + std::to_string(i), t += 600, Mode::Friendly1v1, Result::Win, 1, "o" + std::to_string(i)));
    rep = book2.Commit(cat, s, xp2, t);
    bool only_new = false;
    for (const auto& u : rep.unlocked)
        if (u.feat == "F032") only_new = u.tier == 2 && u.xp == 100;
    CHECK(only_new && book2.Tier("F032") == 2);
    CHECK(xp2.Total() > total);

    // a write failure: nothing recorded; the next commit finishes the job
    const fs::path d2 = root / "unlock_fail";
    Xp::Ledger x3(d2);
    x3.Load();
    Book b3(d2);
    b3.Load();
    Testing::SetAppendFault(Testing::AppendFault::Fail);
    rep = b3.Commit(cat, s, x3, t);
    Testing::SetAppendFault(Testing::AppendFault::None);
    CHECK(rep.io_error && rep.unlocked.empty() && x3.Total() == 0 && b3.Feats().Ids().empty());
    rep = b3.Commit(cat, s, x3, t);
    CHECK(!rep.io_error && !rep.unlocked.empty() && x3.Total() == xp2.Total() - 0);

    // a crash between the two appends: feats.ledger has the tier, the XP line is missing; the next commit adds only the XP
    const fs::path d4 = root / "unlock_crash";
    fs::create_directories(d4);
    std::ofstream(d4 / kFeatsLedgerFile) << R"({"e":"feat:F002:1","t":1,"rules_ver":1})" << "\n";
    Xp::Ledger x4(d4);
    x4.Load();
    Book b4(d4);
    b4.Load();
    CHECK(b4.Tier("F002") == 1 && !x4.Has("feat:F002:1"));
    rep = b4.Commit(cat, s, x4, t);
    bool listed = false;
    for (const auto& u : rep.unlocked) listed = listed || u.feat == "F002";
    CHECK(!listed && x4.Has("feat:F002:1") && x4.Find("feat:F002:1")->xp == 50);

    // a torn last line in feats.ledger is ignored and repaired
    const fs::path fl = d4 / kFeatsLedgerFile;
    {
        std::ofstream out(fl, std::ios::binary | std::ios::app);
        out << R"({"e":"feat:F0)";
    }
    Book b5(d4);
    b5.Load();
    CHECK(b5.Tier("F002") == 1);
    Xp::Ledger x5(d4);
    x5.Load();
    rep = b5.Commit(cat, s, x5, t);
    CHECK(rep.unlocked.empty() && !rep.io_error);
}

static void TestSetsAndTitles(const fs::path& root)
{
    Catalogue c;
    std::string err;
    CHECK(LoadCatalogue(R"({"v":1,"feats":[
        {"id":"F002","family":"Starter","name":"First Win","text":"t","metric":"count","where":{"result":"win"},"tiers":[1]},
        {"id":"F012","family":"Volume","name":"Winner","text":"t","metric":"count","where":{"result":"win"},"tiers":[2,3]}],
      "sets":[{"id":"duo","title":"Test Set","needs":[{"feat":"F002","tier":1},{"feat":"F012","tier":2}]},
              {"id":"later","title":"Later","needs":[{"feat":"F999","tier":1}]}]})",
                        c, err));
    CHECK(c.sets.size() == 2 && !c.sets[0].pending && c.sets[1].pending);
    const fs::path dir = root / "sets";
    RecordSet s;
    s.Add(Rec("a", 1780000000, Mode::Friendly1v1, Result::Win, 1, "x"));
    s.Add(Rec("b", 1780000600, Mode::Friendly1v1, Result::Win, 1, "y"));
    Xp::Ledger xp(dir);
    xp.Load();
    Book b(dir);
    b.Load();
    auto rep = b.Commit(c, s, xp, 1);
    CHECK(rep.titles.empty() && b.CompletedSets(c).empty());   // F012 II needs 3 wins
    s.Add(Rec("c", 1780001200, Mode::Friendly1v1, Result::Win, 1, "z"));
    rep = b.Commit(c, s, xp, 2);
    CHECK(rep.titles.size() == 1 && rep.titles[0] == "set:duo" && b.HasTitle("set:duo"));
    rep = b.Commit(c, s, xp, 3);
    CHECK(rep.titles.empty());
    // level titles: each once
    const auto lv = b.CommitLevelTitles(25, 4);
    CHECK(lv.size() == 6 && lv.front() == "vol:1" && lv.back() == "vol:25");
    CHECK(b.CommitLevelTitles(25, 5).empty());
    CHECK(b.CommitLevelTitles(70, 6).size() == 6);   // 30, 35, 40, 50, 60, 70
    Book r(dir);
    r.Load();
    CHECK(r.HasTitle("set:duo") && r.HasTitle("vol:70") && !r.HasTitle("vol:80"));
}

static void TestTiming(const Catalogue& cat)
{
    std::mt19937 rng(77);
    RecordSet s;
    int64_t t = 1780000000;
    const Mode modes[] = {Mode::Friendly1v1, Mode::Friendly2v2, Mode::Ranked1v1, Mode::FreeBattle, Mode::Arcade};
    for (int i = 0; i < 10000; ++i) {
        const Mode m = modes[rng() % 5];
        auto r = Rec("t" + std::to_string(i), t += 300 + rng() % 7200, m, (Result)(rng() % 3), (uint16_t)(rng() % 39),
                     IsOnline(m) ? "o" + std::to_string(rng() % 300) : "", (uint16_t)(rng() % 39));
        r.sides[0].points = (int)(rng() % 4);
        r.sides[1].points = (int)(rng() % 4);
        r.fight_frames = 30 * (30 + (int64_t)(rng() % 270));
        s.Add(r);
    }
    auto t0 = std::chrono::steady_clock::now();
    const auto ev = Evaluate(cat, s);
    auto t1 = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    CHECK(ev.size() == cat.feats.size() && P(ev, "F011")->tier >= 2);
    std::printf("  evaluate %zu feats over 10,000 records: %.1f ms\n", cat.feats.size(), ms);
    CHECK(ms < 1000.0);
}

int main(int argc, char** argv)
{
    if (argc < 3) {
        std::printf("usage: feats_test <scratch dir> <feats_catalogue.json>\n");
        return 2;
    }
    const fs::path root = fs::path(argv[1]) / "feats";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root);
    Catalogue cat;
    std::string err;
    const bool loaded = LoadCatalogueFile(argv[2], cat, err);
    CHECK(loaded);
    if (!loaded) {
        std::printf("catalogue: %s\n", err.c_str());
        return 1;
    }
    auto t0 = std::chrono::steady_clock::now();
    TestCatalogue(cat);
    TestMetrics(cat);
    TestAntiFarm(cat);
    TestUnlocks(cat, root);
    TestSetsAndTitles(root);
    TestTiming(cat);
    auto t1 = std::chrono::steady_clock::now();
    std::printf("feats_test: %d checks, %zu failed, %.0f ms\n", g_checks, g_failures.size(),
                std::chrono::duration<double, std::milli>(t1 - t0).count());
    return g_failures.empty() ? 0 : 1;
}
