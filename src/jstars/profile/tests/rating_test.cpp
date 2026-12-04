// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// rating_test.cpp -- host test of src/jstars/profile/rating.{h,cpp}: Glicko-1 against the paper's worked example (1500 / 200 against
// 1400/30 win, 1550/100 loss, 1700/300 loss -> about 1464.1 / 151.4), clamps and the floor, inactivity RD growth, repeat-pair weights,
// tier bands and the game's 22 rank badges, placement labels, the display buffers, and the rating file (atomic, write failure keeps the
// old file, a newer version is read-only).
// Usage: rating_test <scratch dir>

#include "jstars/profile/profile_store.h"
#include "jstars/profile/rating.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace JStars::Profile;
using namespace JStars::Profile::Ranked;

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

static bool Near(double a, double b, double eps) { return std::fabs(a - b) <= eps; }

static std::string ReadAll(const fs::path& p)
{
    std::ifstream in(p, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

static void TestPaper()
{
    // Glickman's example, by hand: g = 0.9955, 0.9531, 0.7242; E = 0.639, 0.432, 0.303; d = 231.7; r' = 1464.1; RD' = 151.4
    CHECK(Near(G(30), 0.9955, 5e-5) && Near(G(100), 0.9531, 5e-5) && Near(G(300), 0.7242, 5e-5));
    CHECK(Near(Expected(1500, 1400, 30), 0.639, 5e-4) && Near(Expected(1500, 1550, 100), 0.432, 5e-4) &&
          Near(Expected(1500, 1700, 300), 0.303, 5e-4));
    const Rating me{1500, 200, 0, 0};
    const std::vector<Opponent> games = {{1400, 30, 1.0, 1.0}, {1550, 100, 0.0, 1.0}, {1700, 300, 0.0, 1.0}};
    const Rating raw = Update(me, games, {}, false);
    std::printf("  paper example: r' = %.2f, RD' = %.2f (paper 1464.1 / 151.4)\n", raw.r, raw.rd);
    CHECK(Near(raw.r, 1464.1, 0.05));
    CHECK(Near(raw.rd, 151.4, 0.05));
    const Rating clamped = Update(me, games);   // inside every clamp: the same numbers
    CHECK(Near(clamped.r, raw.r, 1e-9) && Near(clamped.rd, raw.rd, 1e-9));
    // symmetric draw between equals moves nothing but RD
    const Rating eq = Update({1500, 100, 0, 0}, {{1500, 100, 0.5, 1.0}});
    CHECK(Near(eq.r, 1500, 1e-9) && eq.rd < 100);
    // no games / weight 0: nothing moves
    CHECK(Update(me, {}).r == me.r && Update(me, {}).rd == me.rd);
    const Rating w0 = Update(me, {{1400, 30, 1.0, 0.0}});
    CHECK(w0.r == me.r && w0.rd == me.rd);
    const Rating w1 = Update(me, {{1400, 30, 1.0, 1.0}});
    const Rating wh = Update(me, {{1400, 30, 1.0, 0.5}});
    CHECK(wh.r > me.r && wh.r < w1.r && wh.rd > w1.rd);
    CHECK(RepeatPairWeight(1) == 1.0 && RepeatPairWeight(3) == 1.0 && RepeatPairWeight(4) == 0.5 && RepeatPairWeight(7) == 0.5 &&
          RepeatPairWeight(8) == 0.0 && RepeatPairWeight(30) == 0.0);
}

static void TestClampsAndIdle()
{
    Constants k;
    // RD never below 45, however many games
    Rating r{1200, 350, 0, 0};
    for (int i = 0; i < 400; ++i) r = Update(r, {{1200, 45, i % 2 ? 1.0 : 0.0, 1.0}});
    CHECK(Near(r.rd, 45.0, 1e-9));
    // the floor: 100
    Rating low{150, 350, 0, 0};
    for (int i = 0; i < 20; ++i) low = Update(low, {{150, 45, 0.0, 1.0}});
    CHECK(low.r >= 100.0 && Near(low.r, 100.0, 1e-9));
    // inactivity: c = 15 a day; from 45, the "?" returns after about 45 idle days; capped at 350
    CHECK(Near(RdAfterIdle(45, 0), 45, 1e-12));
    CHECK(Near(RdAfterIdle(45, 1), std::sqrt(45.0 * 45 + 225), 1e-9));
    CHECK(RdAfterIdle(45, 44) <= 110.0 && RdAfterIdle(45, 45) > 110.0);
    CHECK(Near(RdAfterIdle(200, 10000), 350, 1e-9));
    const Rating est{1400, 45, 1780000000, 40};
    CHECK(!IsProvisional(est));
    const Rating aged = Age(est, est.last + 46 * 86400);
    CHECK(aged.rd > 110 && IsProvisional(aged) && aged.r == est.r);
    CHECK(Age(est, est.last - 100).rd == est.rd);   // a clock behind the last match grows nothing
    // preview
    const auto [win, loss] = Preview(est, {1450, 60, 0.5, 1.0}, est.last + 86400);
    CHECK(win > 0 && loss < 0 && win > std::fabs(loss));   // a higher opponent: more to win than to lose
    std::printf("  preview vs a slightly higher opponent: %+.1f / %+.1f\n", win, loss);
    (void)k;
}

static void TestTiers()
{
    // bands
    CHECK(RawStep(899.99, false) == (Step{Tier::Newcomer, 0}));
    CHECK(RawStep(900, false) == (Step{Tier::OneShot, 3}));
    CHECK(RawStep(949.99, false) == (Step{Tier::OneShot, 3}));
    CHECK(RawStep(950, false) == (Step{Tier::OneShot, 2}));
    CHECK(RawStep(1000, false) == (Step{Tier::OneShot, 1}));
    CHECK(RawStep(1049.99, false) == (Step{Tier::OneShot, 1}));
    CHECK(RawStep(1050, false) == (Step{Tier::Serial, 3}));
    CHECK(RawStep(1200, false) == (Step{Tier::ColorPage, 3}));
    CHECK(RawStep(1350, false) == (Step{Tier::LeadStory, 3}));
    CHECK(RawStep(1500, false) == (Step{Tier::CoverStar, 3}));
    CHECK(RawStep(1649.99, false) == (Step{Tier::CoverStar, 1}));
    CHECK(RawStep(1650, false) == (Step{Tier::Legend, 0}));
    CHECK(RawStep(2400, true) == (Step{Tier::VictoryStar, 0}));
    CHECK(RawStep(1600, true) == (Step{Tier::CoverStar, 1}));   // top 25 alone is not enough
    // 19 steps, round trip, monotonic floors, distinct badges inside 0..21
    std::set<int> badges;
    double last_floor = -1e300;
    for (int i = 0; i < kStepCount; ++i) {
        const Step s = Step::FromIndex(i);
        CHECK(s.Index() == i);
        const int b = BadgeId(s);
        CHECK(b >= 0 && b <= 21);
        badges.insert(b);
        if (i >= 2 && i <= 17) {
            CHECK(StepFloor(s) >= last_floor);
            last_floor = StepFloor(s);
        }
    }
    CHECK(badges.size() == (size_t)kStepCount);
    CHECK(BadgeId({Tier::Tryout, 0}) == 21 && BadgeId({Tier::Newcomer, 0}) == 20);
    CHECK(BadgeId({Tier::OneShot, 3}) == 17 && BadgeId({Tier::OneShot, 1}) == 15);
    CHECK(BadgeId({Tier::Serial, 2}) == 13 && BadgeId({Tier::CoverStar, 1}) == 3);
    CHECK(BadgeId({Tier::Legend, 0}) == 2 && BadgeId({Tier::VictoryStar, 0}) == 0);
    CHECK(BadgeTexture({Tier::ColorPage, 2}) == "online_rank_tx_010");
    CHECK(std::string(TierName(Tier::LeadStory)) == "Lead Story");

    // labels
    Display none;
    CHECK(ViewOf({1200, 350, 0, 0}, none, false).label == "Unranked" && ViewOf({1200, 350, 0, 0}, none, false).badge == -1);
    CHECK(ViewOf({1250, 250, 1, 3}, none, false).label == "Tryout 3/5");
    CHECK(ViewOf({1250, 250, 1, 5}, none, false).label == "Tryout 5/5");
    CHECK(ViewOf({1250, 200, 1, 6}, none, false).label == "?");
    CHECK(ViewOf({1250, 60, 1, 4}, none, false).label == "Tryout 4/5");   // placement runs 5 matches even with a low RD
    const View v = ViewOf({1110, 80, 1, 30}, none, false);
    CHECK(v.label == "Serial II" && v.badge == 13 && v.rating == 1110 && !v.provisional);
    CHECK(ViewOf({1700, 80, 1, 30}, none, true).label == "Victory Star");
    CHECK(ViewOf({1700, 80, 1, 30}, none, false).label == "Legend");
}

static void TestDisplay()
{
    Constants k;
    Display d;
    // provisional: nothing is held
    d = Advance(d, {1300, 200, 1, 3}, false);
    CHECK(d.shown == -1);
    // established at Color Page II
    d = Advance(d, {1260, 100, 1, 10}, false);
    CHECK(Step::FromIndex(d.shown) == (Step{Tier::ColorPage, 2}) && d.protect == 0);
    // division down inside the buffer: held
    d = Advance(d, {1226, 100, 1, 11}, false);
    CHECK(Step::FromIndex(d.shown) == (Step{Tier::ColorPage, 2}));
    // below the buffer (floor 1250 - 25): shown drops
    d = Advance(d, {1224, 100, 1, 12}, false);
    CHECK(Step::FromIndex(d.shown) == (Step{Tier::ColorPage, 3}));
    // tier up: promotion protection for 3 ranked matches
    d = Advance(d, {1360, 100, 1, 13}, false);
    CHECK(Step::FromIndex(d.shown) == (Step{Tier::LeadStory, 3}) && d.protect == 3);
    d = Advance(d, {1200, 100, 1, 14}, false);   // far below, but protected
    CHECK(Step::FromIndex(d.shown) == (Step{Tier::LeadStory, 3}) && d.protect == 2);
    d = Advance(d, {1200, 100, 1, 15}, false);
    d = Advance(d, {1200, 100, 1, 16}, false);
    CHECK(Step::FromIndex(d.shown) == (Step{Tier::LeadStory, 3}) && d.protect == 0);
    d = Advance(d, {1200, 100, 1, 17}, false);   // protection over, below the buffer
    CHECK(Step::FromIndex(d.shown) == (Step{Tier::ColorPage, 3}));
    CHECK((d.peak == Step{Tier::LeadStory, 3}.Index()));
    // Victory Star drops to Legend as soon as the board place is gone; then the usual buffer
    Display top;
    top = Advance(top, {1700, 60, 1, 50}, true);
    CHECK(Step::FromIndex(top.shown).tier == Tier::VictoryStar);
    top = Advance(top, {1700, 60, 1, 51}, false);
    CHECK(Step::FromIndex(top.shown).tier == Tier::Legend);
    top = Advance(top, {1630, 60, 1, 52}, false);   // inside Legend's buffer (1650 - 25)
    CHECK(Step::FromIndex(top.shown).tier == Tier::Legend);
    // a long break brings the "?" back and the next established step starts fresh
    top = Advance(top, {1500, 120, 1, 53}, false);
    CHECK(top.shown == -1);
    (void)k;
}

static void TestBook(const fs::path& root)
{
    const fs::path dir = root / "book";
    Book b(dir);
    CHECK(!b.Load());   // missing
    int64_t now = 1780000000;
    for (int i = 0; i < 30; ++i) {
        now += 3600;
        CHECK(b.Apply("ranked_1v1", {1300, 80, i % 3 ? 1.0 : 0.0, 1.0}, now));
    }
    const ModeEntry e = b.Entry("ranked_1v1");
    CHECK(e.rating.games == 30 && e.rating.last == now && e.rating.r > 1200 && e.rating.rd < 110);
    CHECK(fs::exists(dir / kRatingFile));
    Book r(dir);
    CHECK(r.Load());
    const ModeEntry* re = r.Get("ranked_1v1");
    CHECK(re && Near(re->rating.r, e.rating.r, 1e-6) && Near(re->rating.rd, e.rating.rd, 1e-6) && re->rating.games == 30 &&
          re->display.shown == e.display.shown);
    CHECK(!r.Get("friendly_1v1"));
    CHECK(r.Entry("friendly_1v1").rating.r == 1200 && r.Entry("friendly_1v1").rating.rd == 350);

    // a write failure: Apply reports false, the file and the book keep the old numbers
    const std::string before = ReadAll(dir / kRatingFile);
    Testing::SetWriteFault(Testing::WriteFault::Replace);
    CHECK(!r.Apply("ranked_1v1", {1300, 80, 1.0, 1.0}, now + 3600));
    Testing::SetWriteFault(Testing::WriteFault::None);
    CHECK(ReadAll(dir / kRatingFile) == before && r.Get("ranked_1v1")->rating.games == 30);
    // the server's numbers
    CHECK(r.Set("ranked_1v1", {1555, 70, now + 7200, 31}));
    CHECK(r.Get("ranked_1v1")->rating.r == 1555 && Step::FromIndex(r.Get("ranked_1v1")->display.shown).tier == Tier::CoverStar);
    // a newer file version is read-only
    std::ofstream(dir / kRatingFile, std::ios::trunc) << R"({"v":9,"modes":{"ranked_1v1":{"r":1500,"rd":60}}})";
    Book f(dir);
    CHECK(f.Load() && f.ReadOnly());
    CHECK(!f.Apply("ranked_1v1", {1300, 80, 1.0, 1.0}, now));
    CHECK(ReadAll(dir / kRatingFile).find("\"v\":9") != std::string::npos);
    // a damaged file reads as empty
    std::ofstream(dir / kRatingFile, std::ios::trunc) << "{broken";
    Book g(dir);
    CHECK(!g.Load() && g.Modes().empty());
}

int main(int argc, char** argv)
{
    if (argc < 2) {
        std::printf("usage: rating_test <scratch dir>\n");
        return 2;
    }
    const fs::path root = fs::path(argv[1]) / "rating";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root);
    auto t0 = std::chrono::steady_clock::now();
    TestPaper();
    TestClampsAndIdle();
    TestTiers();
    TestDisplay();
    TestBook(root);
    auto t1 = std::chrono::steady_clock::now();
    std::printf("rating_test: %d checks, %zu failed, %.0f ms\n", g_checks, g_failures.size(),
                std::chrono::duration<double, std::milli>(t1 - t0).count());
    return g_failures.empty() ? 0 : 1;
}
