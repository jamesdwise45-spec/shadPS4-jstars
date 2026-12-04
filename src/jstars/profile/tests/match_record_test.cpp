// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// match_record_test.cpp -- host test of src/jstars/profile/match_record.{h,cpp}: calendar helpers, record (de)serialisation and checks,
// the append-only month files (duplicates, torn last line, crc damage, write failures leave prior data intact), the v0 -> v1 migration
// from a fixture, trust tiers kept apart, streaks, mastery, rivals, and aggregates over a synthetic 10,000-match history (timed).
// Usage: match_record_test <scratch dir>

#include "jstars/profile/match_record.h"
#include "jstars/profile/profile_store.h"

#include <algorithm>
#include <chrono>
#include <map>
#include <cstdio>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace JStars::Profile;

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

static double Ms(std::chrono::steady_clock::time_point a, std::chrono::steady_clock::time_point b)
{
    return std::chrono::duration<double, std::milli>(b - a).count();
}

static const std::string kPid = "0123456789abcdef0123456789abcdef";
static const std::string kPid2 = "fedcba9876543210fedcba9876543210";

static MatchRecord Rec(const std::string& id, int64_t when, Mode mode, Result res, uint16_t fighter, const std::string& opp,
                       std::optional<uint16_t> partner = 40, Trust trust = Trust::Local)
{
    MatchRecord r;
    r.id = id;
    r.profile = kPid;
    r.when = when;
    r.date = CivilDate(when);
    r.build = "1.02+test";
    r.mode = mode;
    r.trust = trust;
    r.sides[0].members.push_back({SeatKind::Pad, 1, kPid, fighter, std::nullopt});
    if (partner) r.sides[0].members.push_back({SeatKind::Com, 0, "", *partner, std::nullopt});
    r.sides[1].members.push_back({IsOnline(mode) ? SeatKind::Remote : SeatKind::Com, 0, opp, 7, std::nullopt});
    r.sides[1].members.push_back({SeatKind::Com, 0, "", 8, std::nullopt});
    r.result = res;
    r.end = EndKind::KO;
    r.fight_frames = 30 * 120;
    return r;
}

static void TestCalendar()
{
    CHECK(CivilDate(0) == "1970-01-01");
    CHECK(CivilDate(-1) == "1969-12-31");
    CHECK(CivilDate(1764800000) == "2025-12-03");
    CHECK(DayNumber("1970-01-01") == 0);
    CHECK(DayNumber("2026-12-03").has_value());
    CHECK(CivilDate(*DayNumber("2026-12-03") * 86400) == "2026-12-03");
    CHECK(DayNumber("2024-02-29").has_value());
    CHECK(!DayNumber("2026-02-29"));
    CHECK(!DayNumber("2026-13-01"));
    CHECK(!DayNumber("2026-1-01"));
    CHECK(!DayNumber(""));
}

static void TestSerialize()
{
    MatchRecord r = Rec("s1:4", 1780000000, Mode::Friendly2v2, Result::Win, 12, "onlineid-abc", std::nullopt, Trust::Agreed);
    r.sides[0].members.push_back({SeatKind::Remote, 0, "partner-xyz", 33, (uint16_t)5});
    r.sides[0].points = 3;
    r.sides[1].points = 1;
    r.stage = 4;
    r.session_ms = 200000;
    r.active_permille = 870;
    r.reconnected = true;
    r.progress = "course-2";
    r.cleared = true;
    const std::string line = SerializeRecord(r);
    CHECK(line.find('\n') == std::string::npos);
    bool future = true, migrated = true;
    auto back = ParseRecord(line, &future, &migrated);
    CHECK(back.has_value());
    CHECK(!future && !migrated);
    if (back) {
        CHECK(SerializeRecord(*back) == line);
        CHECK(back->trust == Trust::Agreed);
        CHECK(back->HumanPartner() == "partner-xyz");
        CHECK(back->Partner() == 33);
        CHECK(back->Opponent() == "onlineid-abc");
        CHECK(back->MyPoints() == 3 && back->TheirPoints() == 1);
        CHECK((back->Pair() == std::make_pair<uint16_t, uint16_t>(12, 33)));
        CHECK(back->sides[0].members[1].support == 5);
    }
    // absent stays absent
    MatchRecord plain = Rec("s1:5", 1780000000, Mode::FreeBattle, Result::Loss, 3, "");
    plain.fight_frames.reset();
    const std::string pl = SerializeRecord(plain);
    CHECK(pl.find("stage") == std::string::npos && pl.find("fight_frames") == std::string::npos && pl.find("points") == std::string::npos);
    auto pb = ParseRecord(pl);
    CHECK(pb && !pb->stage && !pb->fight_frames && !pb->MyPoints());

    // checks
    MatchRecord bad = plain;
    bad.id = "has space";
    CHECK(!CheckRecord(bad).empty());
    bad = plain;
    bad.date = "2026-02-30";
    CHECK(!CheckRecord(bad).empty());
    bad = plain;
    bad.sides[0].members[0].kind = SeatKind::Com;
    CHECK(!CheckRecord(bad).empty());
    bad = plain;
    bad.sides[1].members.clear();
    CHECK(!CheckRecord(bad).empty());
    bad = plain;
    bad.sides[0].points = 4;
    CHECK(!CheckRecord(bad).empty());
    CHECK(CheckRecord(plain).empty());
    CHECK(!ParseRecord("{not json"));
    CHECK(!ParseRecord("[]"));
    bool fut = false;
    CHECK(!ParseRecord(R"({"v":99,"id":"x"})", &fut) && fut);
}

static void TestStore(const fs::path& root)
{
    const fs::path dir = root / "store";
    RecordStore store(dir);
    RecordSet set;
    auto rep = store.Load(set);
    CHECK(rep.loaded == 0 && rep.files == 0);
    MatchRecord a = Rec("boot1:1", 1780000000, Mode::Friendly1v1, Result::Win, 12, "opp1");
    MatchRecord b = Rec("boot1:2", 1780000300, Mode::Friendly1v1, Result::Loss, 12, "opp1");
    CHECK(store.Append(a) == RecordStore::AppendStatus::Added);
    CHECK(store.Append(a) == RecordStore::AppendStatus::Duplicate);
    CHECK(store.Append(b) == RecordStore::AppendStatus::Added);
    MatchRecord bad = a;
    bad.id = "";
    std::string why;
    CHECK(store.Append(bad, &why) == RecordStore::AppendStatus::BadRecord && !why.empty());
    const fs::path month = dir / "records" / (MonthOf(a) + ".jrec");
    CHECK(fs::exists(month));
    const std::string text = ReadAll(month);
    CHECK(std::count(text.begin(), text.end(), '\n') == 2);
    CHECK(text.find('\t') != std::string::npos);

    // a fresh store sees the duplicate from the disk
    RecordStore again(dir);
    CHECK(again.Append(a) == RecordStore::AppendStatus::Duplicate);
    rep = again.Load(set);
    CHECK(rep.loaded == 2 && rep.bad == 0 && rep.torn == 0 && set.Size() == 2);

    // torn last line: the crash leaves half a line; it is ignored, then the retry lands on a clean line
    MatchRecord c = Rec("boot1:3", 1780000600, Mode::Friendly1v1, Result::Win, 13, "opp2");
    Testing::SetAppendFault(Testing::AppendFault::Torn);
    CHECK(again.Append(c) == RecordStore::AppendStatus::IoError);
    Testing::SetAppendFault(Testing::AppendFault::None);
    CHECK(ReadAll(month).size() > text.size());
    RecordStore after_crash(dir);
    rep = after_crash.Load(set);
    CHECK(rep.loaded == 2 && rep.torn == 1 && rep.bad == 0);
    CHECK(after_crash.Append(c) == RecordStore::AppendStatus::Added);
    rep = after_crash.Load(set);
    CHECK(rep.loaded == 3 && rep.torn == 0 && rep.bad == 0);
    CHECK(set.Has("boot1:3"));

    // a write failure leaves the file as it was
    const std::string before = ReadAll(month);
    MatchRecord d = Rec("boot1:4", 1780000900, Mode::Friendly1v1, Result::Draw, 13, "opp2");
    Testing::SetAppendFault(Testing::AppendFault::Fail);
    CHECK(after_crash.Append(d) == RecordStore::AppendStatus::IoError);
    Testing::SetAppendFault(Testing::AppendFault::None);
    CHECK(ReadAll(month) == before);

    // a torn tail whose repair cannot be written: the append fails and nothing changes
    Testing::SetAppendFault(Testing::AppendFault::Torn);
    CHECK(after_crash.Append(d) == RecordStore::AppendStatus::IoError);
    Testing::SetAppendFault(Testing::AppendFault::None);
    const std::string torn = ReadAll(month);
    RecordStore r2(dir);
    r2.Load(set);
    Testing::SetWriteFault(Testing::WriteFault::Replace);
    CHECK(r2.Append(d) == RecordStore::AppendStatus::IoError);
    Testing::SetWriteFault(Testing::WriteFault::None);
    CHECK(ReadAll(month) == torn);
    CHECK(r2.Append(d) == RecordStore::AppendStatus::Added);
    rep = r2.Load(set);
    CHECK(rep.loaded == 4 && rep.torn == 0);

    // crc damage: the damaged line is skipped and kept; the others load
    std::string damaged = ReadAll(month);
    const size_t at = damaged.find("boot1:2");
    damaged[at + 5] = '9';   // "boot9:2": the crc no longer matches
    WriteAll(month, damaged);
    rep = r2.Load(set);
    CHECK(rep.bad == 1 && rep.loaded == 3);
    CHECK(ReadAll(month) == damaged);

    // a newer version line is skipped and never rewritten
    {
        std::ofstream out(month, std::ios::binary | std::ios::app);
        out << R"({"v":7,"id":"future:1"})" << "\n";
    }
    rep = r2.Load(set);
    CHECK(rep.future == 1 && rep.loaded == 3);

    // abandoned counter (A5)
    CHECK(r2.Abandoned() == 0);
    CHECK(r2.NoteAbandoned() && r2.NoteAbandoned());
    CHECK(r2.Abandoned() == 2);
    Testing::SetWriteFault(Testing::WriteFault::Flush);
    CHECK(!r2.NoteAbandoned());
    Testing::SetWriteFault(Testing::WriteFault::None);
    CHECK(r2.Abandoned() == 2);
}

// v0 fixture: the early draft's flat lines, no "v", no crc.
static const char* kV0Fixture =
    R"({"mid":"legacy:1","pid":"0123456789abcdef0123456789abcdef","ts":1793500000,"mode":"friendly1v1","fighter":12,"partner":40,"opponent":"opp-old","opp":[3,7],"stage":2,"win":true,"ko":true,"secs":185})"
    "\n"
    R"({"mid":"legacy:2","pid":"0123456789abcdef0123456789abcdef","ts":1793500400,"mode":"ranked","fighter":12,"partner":41,"opponent":"opp-old","opp":[3,7],"win":false,"ko":false,"secs":300})"
    "\n"
    R"({"mid":"legacy:3","pid":"0123456789abcdef0123456789abcdef","ts":1793500800,"mode":"friendly2v2","fighter":5,"opponent":"opp-two","opp":[9],"draw":true,"secs":90})"
    "\n"
    R"({"mid":"legacy:bad","pid":"0123456789abcdef0123456789abcdef","ts":1793501000,"mode":"arcade","fighter":5,"opp":[9]})"
    "\n";

static void TestMigration(const fs::path& root)
{
    const fs::path dir = root / "migrate";
    const fs::path month = dir / "records" / "2026-11.jrec";
    std::string fixture = kV0Fixture;
    MatchRecord current = Rec("new:1", 1793600000, Mode::Friendly1v1, Result::Win, 12, "opp-old");
    current.date = "2026-11-02";
    const std::string body = SerializeRecord(current);
    char crc[9];
    std::snprintf(crc, sizeof crc, "%08x", Crc32(body));
    fixture += body + "\t" + crc + "\n";
    WriteAll(month, fixture);

    RecordStore store(dir);
    RecordSet set;
    auto rep = store.Load(set);
    CHECK(rep.migrated == 3);
    CHECK(rep.loaded == 4);
    CHECK(rep.bad == 1);   // "arcade" was not a v0 mode
    const MatchRecord* l1 = nullptr;
    for (const auto& r : set.All())
        if (r.id == "legacy:1") l1 = &r;
    CHECK(l1 != nullptr);
    if (l1) {
        CHECK(l1->v == kRecordSchemaVersion);
        CHECK(l1->mode == Mode::Friendly1v1 && l1->trust == Trust::Local);
        CHECK(l1->MyFighter() == 12 && l1->Partner() == 40);
        CHECK(l1->Opponent() == "opp-old");
        CHECK(l1->OpponentFighters() == std::vector<uint16_t>({3, 7}));
        CHECK(l1->stage == 2 && l1->result == Result::Win && l1->end == EndKind::KO);
        CHECK(l1->fight_frames == 185 * 30);
        CHECK(l1->date == CivilDate(1793500000));
    }
    const auto before = set.Total();

    // a failed rewrite leaves the file as it was
    Testing::SetWriteFault(Testing::WriteFault::Replace);
    size_t n = 99;
    CHECK(!store.MigrateFiles(&n) && n == 0);
    Testing::SetWriteFault(Testing::WriteFault::None);
    CHECK(ReadAll(month) == fixture);

    CHECK(store.MigrateFiles(&n) && n == 1);
    fs::path bak = month;
    bak += ".v0.bak";
    CHECK(fs::exists(bak) && ReadAll(bak) == fixture);
    const std::string migrated = ReadAll(month);
    CHECK(migrated.find("\"mid\"") != std::string::npos);   // the bad legacy line is kept byte for byte
    rep = store.Load(set);
    CHECK(rep.migrated == 0 && rep.loaded == 4 && rep.bad == 1);
    const auto after = set.Total();
    for (size_t t = 0; t < kTrustCount; ++t) {
        CHECK(after.tier[t].matches == before.tier[t].matches);
        CHECK(after.tier[t].wins == before.tier[t].wins);
        CHECK(after.tier[t].fight_frames == before.tier[t].fight_frames);
    }
    CHECK(store.MigrateFiles(&n) && n == 0);   // nothing left to migrate
}

static void TestFolds()
{
    RecordSet s;
    const char seq[] = "WWLWWWD";
    for (int i = 0; i < 7; ++i) {
        const Result r = seq[i] == 'W' ? Result::Win : seq[i] == 'L' ? Result::Loss : Result::Draw;
        s.Add(Rec("f:" + std::to_string(i), 1780000000 + i * 600, Mode::Friendly1v1, r, 12, i < 5 ? "rival" : "other"));
    }
    // a disputed and an ineligible record count for nothing
    MatchRecord disputed = Rec("f:d", 1780009000, Mode::Friendly1v1, Result::Win, 12, "rival");
    disputed.disputed = true;
    s.Add(disputed);
    MatchRecord ineligible = Rec("f:i", 1780009100, Mode::Friendly1v1, Result::Win, 12, "rival");
    ineligible.ineligible = "savestate";
    s.Add(ineligible);
    // a verified record stays in its own tier
    s.Add(Rec("f:v", 1780009200, Mode::Ranked1v1, Result::Win, 12, "rival", 40, Trust::Verified));

    const auto st = s.StreakOf(Filter{.trust = Trust::Local});
    CHECK(st.current_kind == 'D' && st.current == 1 && st.best_win == 3 && st.best_loss == 1);
    CHECK(s.Form(5, Filter{.trust = Trust::Local}) == "LWWWD");
    const auto total = s.Total();
    CHECK(total[Trust::Local].matches == 7 && total[Trust::Local].wins == 5 && total[Trust::Local].draws == 1);
    CHECK(total[Trust::Verified].matches == 1 && total[Trust::Agreed].matches == 0);
    CHECK(!total[Trust::Agreed].WinRate());
    Filter all;
    all.counted_only = false;
    CHECK(s.Total(all)[Trust::Local].matches == 9);
    const auto opp = s.ByOpponent();
    CHECK(opp.at("rival")[Trust::Local].matches == 5 && opp.at("rival")[Trust::Verified].matches == 1);
    CHECK(s.ByMode().at(Mode::Ranked1v1)[Trust::Local].matches == 0);
    CHECK(s.Recent(2).size() == 2 && s.Recent(2)[0]->id == "f:v");
    CHECK(s.Rival(1780010000) == "rival");
    CHECK(s.Rival(1780010000, 90, 7) == "");

    // mastery
    CHECK(StarsFor(0) == 1 && StarsFor(49) == 1 && StarsFor(50) == 2 && StarsFor(2249) == 9 && StarsFor(2250) == 10);
    CHECK(PairStarsFor(29) == 1 && PairStarsFor(30) == 2 && PairStarsFor(500) == 5);
    CHECK(std::string(MasteryName(1)) == "Rookie" && std::string(MasteryName(4)) == "Regular" &&
          std::string(MasteryName(10)) == "Headliner");
    const auto m = s.MasteryPoints();
    CHECK(m.at(12) == 8 * 10 + 6 * 5);   // 8 counted (local 7 + verified 1), 6 wins
    MatchRecord short_one = Rec("f:s", 1780009300, Mode::Friendly1v1, Result::Win, 30, "x");
    short_one.fight_frames = 30 * 19;
    CHECK(!CountsForMastery(short_one));
    MatchRecord idle = Rec("f:idle", 1780009300, Mode::Friendly1v1, Result::Win, 30, "x");
    idle.active_permille = 399;
    CHECK(!CountsForMastery(idle));
    CHECK(s.PairMasteryPoints().at({12, 40}) == 8 * 10 + 6 * 5);
}

static void TestTenThousand(const fs::path& root)
{
    std::mt19937 rng(12345);
    RecordSet s;
    std::vector<MatchRecord> all;
    const Mode modes[] = {Mode::Friendly1v1, Mode::Friendly2v2, Mode::Ranked1v1, Mode::FreeBattle, Mode::Arcade};
    int64_t when = 1780000000;
    uint32_t exp_matches[kTrustCount] = {}, exp_wins[kTrustCount] = {};
    std::map<uint16_t, uint32_t> exp_fighter;
    for (int i = 0; i < 10000; ++i) {
        when += 60 + (int64_t)(rng() % 3600);
        const Mode mode = modes[rng() % 5];
        const Result res = (Result)(rng() % 3);
        const uint16_t fighter = (uint16_t)(rng() % 39);
        const Trust trust = (Trust)(rng() % 3);
        MatchRecord r = Rec("syn:" + std::to_string(i), when, mode, res, fighter, IsOnline(mode) ? "opp" + std::to_string(rng() % 50) : "",
                            (uint16_t)(rng() % 39), trust);
        r.stage = (uint16_t)(rng() % 12);
        r.fight_frames = 30 * (40 + (int64_t)(rng() % 260));
        if (rng() % 50 == 0) r.disputed = true;
        if (r.Counted()) {
            ++exp_matches[(size_t)trust];
            if (res == Result::Win) ++exp_wins[(size_t)trust];
            ++exp_fighter[fighter];
        }
        all.push_back(r);
    }
    auto t0 = std::chrono::steady_clock::now();
    for (const auto& r : all) s.Add(r);
    auto t1 = std::chrono::steady_clock::now();
    CHECK(s.Size() == 10000);

    const auto total = s.Total();
    const auto by_mode = s.ByMode();
    const auto by_fighter = s.ByFighter();
    const auto by_partner = s.ByPartner();
    const auto by_stage = s.ByStage();
    const auto by_opp = s.ByOpponent();
    const auto by_pair = s.ByPair();
    const auto by_opp_f = s.ByOpponentFighter();
    const auto by_end = s.ByEnd();
    const auto streak = s.StreakOf(Filter{.mode = Mode::Ranked1v1, .trust = Trust::Verified});
    const auto recent = s.Recent(10, Filter{.fighter = (uint16_t)3});
    const auto form = s.Form(10);
    const auto mastery = s.MasteryPoints();
    const auto pairs = s.PairMasteryPoints();
    const auto rival = s.Rival(when);
    auto t2 = std::chrono::steady_clock::now();
    const double agg_ms = Ms(t1, t2);

    for (size_t t = 0; t < kTrustCount; ++t) {
        CHECK(total.tier[t].matches == exp_matches[t]);
        CHECK(total.tier[t].wins == exp_wins[t]);
        uint32_t sum_mode = 0, sum_fighter = 0, sum_stage = 0;
        for (const auto& [k, v] : by_mode) sum_mode += v.tier[t].matches;
        for (const auto& [k, v] : by_fighter) sum_fighter += v.tier[t].matches;
        for (const auto& [k, v] : by_stage) sum_stage += v.tier[t].matches;
        CHECK(sum_mode == exp_matches[t] && sum_fighter == exp_matches[t] && sum_stage == exp_matches[t]);
    }
    for (const auto& [f, n] : exp_fighter) {
        uint32_t got = 0;
        for (size_t t = 0; t < kTrustCount; ++t) got += by_fighter.at(f).tier[t].matches;
        CHECK(got == n);
    }
    CHECK(form.size() == 10 && recent.size() == 10);
    CHECK(by_opp.size() == 50 && !by_pair.empty() && !by_partner.empty() && !by_opp_f.empty() && !by_end.empty());
    CHECK(!mastery.empty() && !pairs.empty() && !rival.empty());
    CHECK(streak.best_win >= 1);
    CHECK(agg_ms < 50.0);
    std::printf("  10,000 records: add %.2f ms, 15 aggregates %.2f ms (limit 50 ms)\n", Ms(t0, t1), agg_ms);

    // the same history through the files: bulk-written month files, then one Load
    const fs::path dir = root / "tenk";
    std::map<std::string, std::string> months;
    for (const auto& r : all) {
        const std::string body = SerializeRecord(r);
        char crc[9];
        std::snprintf(crc, sizeof crc, "%08x", Crc32(body));
        months[MonthOf(r)] += body + "\t" + crc + "\n";
    }
    fs::create_directories(dir / "records");
    for (const auto& [m, text] : months) CHECK(WriteFileAtomic(dir / "records" / (m + ".jrec"), text));
    RecordStore store(dir);
    RecordSet loaded;
    auto t3 = std::chrono::steady_clock::now();
    auto rep = store.Load(loaded);
    auto t4 = std::chrono::steady_clock::now();
    CHECK(rep.loaded == 10000 && rep.bad == 0 && rep.torn == 0);
    const auto total2 = loaded.Total();
    for (size_t t = 0; t < kTrustCount; ++t) CHECK(total2.tier[t].matches == exp_matches[t] && total2.tier[t].wins == exp_wins[t]);
    // 100 real appends (one fsync each)
    auto t5 = std::chrono::steady_clock::now();
    for (int i = 0; i < 100; ++i) {
        when += 600;
        CHECK(store.Append(Rec("live:" + std::to_string(i), when, Mode::Friendly1v1, Result::Win, 1, "opp1")) ==
              RecordStore::AppendStatus::Added);
    }
    auto t6 = std::chrono::steady_clock::now();
    rep = store.Load(loaded);
    CHECK(rep.loaded == 10100);
    std::printf("  10,000 records: load from %zu month files %.1f ms; 100 durable appends %.1f ms\n", months.size(), Ms(t3, t4),
                Ms(t5, t6));
}

int main(int argc, char** argv)
{
    if (argc < 2) {
        std::printf("usage: match_record_test <scratch dir>\n");
        return 2;
    }
    const fs::path root = fs::path(argv[1]) / "match_record";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root);
    auto t0 = std::chrono::steady_clock::now();
    TestCalendar();
    TestSerialize();
    TestStore(root);
    TestMigration(root);
    TestFolds();
    TestTenThousand(root);
    auto t1 = std::chrono::steady_clock::now();
    std::printf("match_record_test: %d checks, %zu failed, %.0f ms\n", g_checks, g_failures.size(), Ms(t0, t1));
    return g_failures.empty() ? 0 : 1;
}
