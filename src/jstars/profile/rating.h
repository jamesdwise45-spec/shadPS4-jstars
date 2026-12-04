// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// rating.h -- ENHANCEMENT (profile layer; research PROFILE_HUD_SPEC A6/A8, ONLINE_MENUS_SPEC 3.4, PROFILE_TRACKING_RESEARCH 3.1/3.3):
// one Glicko-1 rating per ranked mode, the manga-career tiers, the game's own rank badges, placement, inactivity RD growth and the
// display-only buffers. Pure maths plus one small file. Host-tested by tests/rating_test.cpp (tools/profile/Test-Profile.ps1).
//
// The rating is computed by our server from results both clients signed; the client keeps the server's numbers here (Book::Set) and uses
// the same maths only to preview "+12 / -9" before a match and in tests. It never moves XP and XP never moves it.
//
// File, under one profile's folder: rating.json {"v":1,"modes":{"ranked_1v1":{"r","rd","last","games","shown","protect","peak"}}},
// written through WriteFileAtomic.
#ifndef JSTARS_PROFILE_RATING_H
#define JSTARS_PROFILE_RATING_H

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace JStars::Profile::Ranked {

constexpr int kFileVersion = 1;
constexpr const char* kRatingFile = "rating.json";

struct Constants {
    double start = 1200.0;
    double start_rd = 350.0;
    double rd_min = 45.0;
    double rd_max = 350.0;
    double c_per_day = 15.0;          // inactivity growth: RD' = min(sqrt(RD^2 + c^2 t), rd_max), t in days
    double floor = 100.0;             // the rating never goes below this
    double provisional_rd = 110.0;    // "?" while RD is above this
    int placement_matches = 5;        // "Tryout n/5"
    double demotion_buffer = 25.0;    // display only
    int promotion_protect = 3;        // display only: ranked matches after a tier-up with no demotion
    int ranked_min_counted = 10;      // ranked needs 10 counted matches first (PROFILE_HUD_SPEC D11)
};

struct Rating {
    double r = 1200.0;
    double rd = 350.0;
    int64_t last = 0;                 // Unix seconds of the last rated match (0 = never)
    int games = 0;
};

struct Opponent {
    double r = 1500.0;
    double rd = 350.0;
    double score = 0.5;               // 1 win, 0.5 draw, 0 loss
    double weight = 1.0;              // repeat-pair weight (RepeatPairWeight); 1 = a normal match
};

// Glicko-1 (Glickman): q = ln 10 / 400, g(RD) = 1 / sqrt(1 + 3 q^2 RD^2 / pi^2), E = 1 / (1 + 10^(-g(RDj)(r - rj) / 400)),
// d^2 = 1 / (q^2 sum g^2 E (1 - E)), r' = r + q / (1/RD^2 + 1/d^2) sum g (s - E), RD' = sqrt(1 / (1/RD^2 + 1/d^2)).
// A weight w scales an opponent's terms in both sums (w = 0: that game changes nothing).
double G(double rd);
double Expected(double r, double rj, double rdj);
// One rating period. Clamps: RD to [rd_min, rd_max], r to >= floor. clamp = false gives the paper's raw numbers (tests).
Rating Update(const Rating& me, const std::vector<Opponent>& games, const Constants& k = {}, bool clamp = true);
double RdAfterIdle(double rd, double days, const Constants& k = {});
Rating Age(const Rating& me, int64_t now, const Constants& k = {});   // RD grown for the idle days since me.last
// Rating change for a win and for a loss against one opponent, after ageing to `now`: {win delta, loss delta}.
std::pair<double, double> Preview(const Rating& me, const Opponent& opp, int64_t now, const Constants& k = {});
// Anti-boost weight for the n-th rated match against one online id inside 24 h (1-based): 1 up to the 3rd, 0.5 from the 4th, 0 from the
// 8th (PROFILE_HUD_SPEC A8 / D10).
double RepeatPairWeight(int nth_in_24h);
bool IsProvisional(const Rating& me, const Constants& k = {});

// ---- tiers -----------------------------------------------------------------------------------------------------------------------------
// Names are drafts (owner decision). Bands: Newcomer < 900; One-Shot 900-1049; Serial 1050-1199; Color Page 1200-1349;
// Lead Story 1350-1499; Cover Star 1500-1649 (each III / II / I, 50 points per division); Legend >= 1650;
// Victory Star = Legend + top 25 of the board + a ranked match in the last 14 days.
enum class Tier : uint8_t { Tryout = 0, Newcomer, OneShot, Serial, ColorPage, LeadStory, CoverStar, Legend, VictoryStar };
const char* TierName(Tier t);

// One rung of the 19-step ladder (Tryout, Newcomer, 15 divisions, Legend, Victory Star). Step 0 = Tryout, 18 = Victory Star.
struct Step {
    Tier tier = Tier::Tryout;
    int division = 0;                 // 3, 2, 1 (III, II, I) inside divided tiers, else 0
    int Index() const;
    static Step FromIndex(int i);
    bool operator==(const Step&) const = default;
};
constexpr int kStepCount = 19;

// The game's own rank badges: online_rank_tx_000..021, read off the decoded sheet as S1 S2 S3 A1 A2 A3 B1 .. F3 G (000 = S1, 021 = G).
// Each tier takes one letter, low to high: Tryout G, Newcomer F (F3), One-Shot E, Serial D, Color Page C, Lead Story B, Cover Star A,
// Legend S3, Victory Star S1; division III / II / I = the letter's 3 / 2 / 1. Assumes 1 is the best number inside a letter [U: the owner's
// badge sheet decides]; the table is this one function.
int BadgeId(const Step& s);                       // 0..21
std::string BadgeTexture(const Step& s);          // "online_rank_tx_014"
double StepFloor(const Step& s);                  // the lowest rating of the step's band (Tryout: -inf)

Step RawStep(double r, bool top25_active);        // from the rating alone (no provisional check)

struct View {
    Step step;                        // what to show (after the display buffers)
    bool provisional = false;
    std::string label;                // "Unranked", "Tryout 3/5", "?", "Serial II", "Legend", "Victory Star"
    int badge = -1;                   // -1 = no badge (Unranked)
    int rating = 0;                   // rounded, always shown next to the mark
};

// Display state carried between matches (rating untouched).
struct Display {
    int shown = -1;                   // step index shown last; -1 = none yet
    int protect = 0;                  // ranked matches of promotion protection left
    int peak = -1;                    // highest non-provisional step
};
// Advances the display after one rated match. Promotion shows at once; a demotion waits for the demotion buffer and for promotion
// protection to run out.
Display Advance(const Display& d, const Rating& r, bool top25_active, const Constants& k = {});
View ViewOf(const Rating& r, const Display& d, bool top25_active, const Constants& k = {});

// ---- persistence -----------------------------------------------------------------------------------------------------------------------
struct ModeEntry {
    Rating rating;
    Display display;
};

class Book {
public:
    explicit Book(std::filesystem::path profile_dir);
    bool Load();                                  // false = missing or unreadable (the book is then empty); a newer "v" is read-only
    bool Save() const;                            // atomic; false leaves the old file
    bool ReadOnly() const { return read_only_; }

    const ModeEntry* Get(std::string_view mode) const;
    ModeEntry Entry(std::string_view mode) const; // a fresh entry (start 1200 / 350) when absent
    // One rated match: ages RD, applies Glicko-1, advances the display, then saves. false = not saved (nothing changed in memory either).
    bool Apply(std::string_view mode, const Opponent& opp, int64_t now, bool top25_active = false, const Constants& k = {});
    // The server's numbers (the truth for ranked); advances the display when games went up.
    bool Set(std::string_view mode, const Rating& r, bool top25_active = false, const Constants& k = {});
    const std::map<std::string, ModeEntry>& Modes() const { return modes_; }

private:
    std::filesystem::path dir_;
    std::map<std::string, ModeEntry> modes_;
    bool read_only_ = false;
};

} // namespace JStars::Profile::Ranked

#endif // JSTARS_PROFILE_RATING_H
