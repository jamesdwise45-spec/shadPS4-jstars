// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// match_record.h -- ENHANCEMENT (profile layer; research PROFILE_HUD_SPEC A3/A9, ONLINE_MENUS_SPEC 3.2/3.3, PLATFORM_FEATURES_SPEC 1.2):
// the append-only per-profile match records and the queries every profile screen is folded from. Pure: the standard library and
// nlohmann json only. Host-tested by tests/match_record_test.cpp (tools/profile/Test-Profile.ps1).
//
// Files, under one profile's folder (Store::ProfileDir):
//   records/YYYY-MM.jrec   JSON lines, one immutable record per counted match, each line "<json>\t<crc32 as 8 hex digits>\n".
//                          The month is the record's local date. A line is never rewritten; a record id already present is a no-op.
//   records/abandoned.json the count of offline matches quit before a result (PLATFORM_FEATURES_SPEC 2.3 A5: no record, "abandoned" + 1)
//
// Appends are one write of one line, flushed and committed to the disk. A torn last line (a crash in the middle of an append) is ignored
// on read and cut off (through WriteFileAtomic) before the next append, so the retried record lands on a clean line. A line whose crc
// does not match is ignored and kept as it is.
//
// Records are the truth: totals, per-fighter, per-partner, per-stage, per-opponent records, streaks, mastery and feats are folds of
// them (RecordSet). Every record carries a trust tier (local / agreed / verified); aggregates are kept per tier and never summed across
// tiers (TrustTally has no total on purpose).
//
// Schema: "v" = kRecordSchemaVersion. v0 (an early draft: no "v", no crc, flat fighter / partner / opp fields) is migrated in memory on
// read; RecordStore::MigrateFiles() rewrites such files as v1 after copying each to <file>.v0.bak. Lines with a "v" above the current
// one are counted as future and skipped (never rewritten).
//
// Not thread-safe: one RecordStore per profile, used from one thread.
#ifndef JSTARS_PROFILE_MATCH_RECORD_H
#define JSTARS_PROFILE_MATCH_RECORD_H

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace JStars::Profile {

constexpr int kRecordSchemaVersion = 1;
constexpr const char* kRecordsDir = "records";
constexpr const char* kAbandonedFile = "abandoned.json";
constexpr size_t kRecordIdMax = 128;

// ---- line files (shared with the XP, feats and titles ledgers) -------------------------------------------------------------------------
uint32_t Crc32(std::string_view data);

// An append-only JSON-lines file. With crc on, each line carries "\t<crc32 hex>" after the JSON.
class LineLog {
public:
    LineLog(std::filesystem::path path, bool crc);
    struct ReadReport {
        size_t lines = 0;   // complete lines handed to the callback
        size_t bad = 0;     // complete lines whose crc did not match (skipped, kept on the disk)
        size_t torn = 0;    // 1 when the file ends in a partial line (ignored; cut before the next append)
    };
    // on_line(json text, had_crc). Reading also remembers where the last complete line ends.
    ReadReport Read(const std::function<void(std::string_view, bool)>& on_line);
    // One line (no '\n' inside). Repairs a torn tail first. false = nothing new is on the disk as a complete line.
    bool Append(std::string_view json);
    const std::filesystem::path& Path() const { return path_; }

private:
    bool Repair();
    std::filesystem::path path_;
    bool crc_ = false;
    bool scanned_ = false;
    uintmax_t valid_end_ = 0;
};

namespace Testing {
// Makes the next LineLog::Append calls fail: Fail = before anything is written; Torn = half the line is written, then the "crash".
enum class AppendFault : uint8_t { None = 0, Fail, Torn };
void SetAppendFault(AppendFault f);
} // namespace Testing

// ---- the record --------------------------------------------------------------------------------------------------------------------
enum class Mode : uint8_t { Unknown = 0, Friendly1v1, Friendly2v2, Ranked1v1, FreeBattle, Arcade, VictoryRoad, JAdventure, Training };
enum class SeatKind : uint8_t { Pad = 0, Com, Remote };     // a pad on this PC / the game's COM / a human on another PC
enum class Result : uint8_t { Win = 0, Loss, Draw, NoResult };   // from the record owner's side; NoResult = desync, counts for nothing
enum class EndKind : uint8_t { Unknown = 0, KO, TimeUpPoints, TimeUpHealth, Forfeit };
enum class Forfeit : uint8_t { None = 0, Me, Them };        // who left (quit / disconnect past the grace)
enum class Trust : uint8_t { Local = 0, Agreed, Verified }; // self-recorded / both clients signed / server co-signed
constexpr size_t kTrustCount = 3;

const char* ToString(Mode m);
const char* ToString(SeatKind k);
const char* ToString(Result r);
const char* ToString(EndKind e);
const char* ToString(Forfeit f);
const char* ToString(Trust t);
std::optional<Mode> ModeFromString(std::string_view s);
std::optional<Trust> TrustFromString(std::string_view s);
bool IsOnline(Mode m);

struct Seat {
    SeatKind kind = SeatKind::Pad;
    int pad = 0;                         // 1..4 for SeatKind::Pad, else 0
    std::string who;                     // a local profile id (Pad), an online id (Remote), "" for COM or Guest
    uint16_t fighter = 0;
    std::optional<uint16_t> support;     // support set id, when known
};

struct Side {
    std::vector<Seat> members;           // 1 or 2
    std::optional<int> points;           // K.O. points at the end (0..3), a G field: absent until the read is verified
};

struct MatchRecord {
    int v = kRecordSchemaVersion;
    std::string id;                      // stable: online H(session, seq, ids), offline "<boot session>:<battle counter>"
    std::string profile;                 // the owner's profile id
    int64_t when = 0;                    // Unix seconds at the result
    std::string date;                    // the local date at the result, YYYY-MM-DD (daily bonuses, the month file)
    std::string build;                   // build stamp
    Mode mode = Mode::Unknown;
    Trust trust = Trust::Local;
    std::array<Side, 2> sides;
    int me_side = 0;                     // which side / member is the owner
    int me_member = 0;
    std::optional<uint16_t> stage;       // G field
    Result result = Result::NoResult;
    EndKind end = EndKind::Unknown;
    Forfeit forfeit = Forfeit::None;
    std::optional<int64_t> fight_frames; // game frames of fight time, pause excluded (30 fps)
    std::optional<int64_t> session_ms;   // wall time from fight start to the result
    std::optional<int> active_permille;  // share of fight frames with input from the owner's pad (A2)
    bool opponent_idle = false;          // the opposing human gave no input on > 60 % of frames (feats rule)
    bool reconnected = false;            // the owner reconnected inside the grace and finished
    bool disputed = false;               // A8: counts for nothing until resolved
    std::string ineligible;              // A6 reason ("savestate", "speed", "frame_limit_off"); "" = eligible
    std::string progress;                // Arcade course id / Victory Road mission id / J-Adventure "<save fingerprint>:<chapter>"
    bool cleared = false;                // the course / mission / chapter was cleared by this match
    std::optional<int64_t> training_ms;  // Training: active fight time

    // derived
    bool Online() const { return IsOnline(mode); }
    bool Counted() const;                // has a result, not disputed, eligible, known mode
    const Seat* MySeat() const;
    std::optional<uint16_t> MyFighter() const;
    std::optional<uint16_t> Partner() const;           // the other member of the owner's side (CPU partner or human)
    const Seat* PartnerSeat() const;
    std::string HumanPartner() const;                  // the partner's id when a human, else ""
    std::string Opponent() const;                      // the first human on the other side ("" = COM only)
    std::vector<uint16_t> OpponentFighters() const;
    std::pair<uint16_t, uint16_t> Pair() const;        // owner's side fighters, sorted (0 for none)
    std::optional<int> MyPoints() const;
    std::optional<int> TheirPoints() const;
    bool Won() const { return result == Result::Win; }
};

// Calendar helpers (proleptic Gregorian). CivilDate takes seconds already shifted to the wanted zone.
std::string CivilDate(int64_t seconds);               // "YYYY-MM-DD"
std::optional<int64_t> DayNumber(std::string_view date);   // days since 1970-01-01 for a valid "YYYY-MM-DD", else nullopt

std::string MonthOf(const MatchRecord& r);            // "YYYY-MM"
bool IsValidRecordId(std::string_view id);            // 1..128 of [A-Za-z0-9._:-]
std::string CheckRecord(const MatchRecord& r);        // "" = fine, else why it cannot be stored
std::string SerializeRecord(const MatchRecord& r);    // one line of compact JSON
// Parses one line's JSON (v0 or v1). Returns nullopt when it does not parse or check; future = a newer "v" (skipped).
std::optional<MatchRecord> ParseRecord(std::string_view json, bool* future = nullptr, bool* migrated = nullptr);

// ---- aggregates --------------------------------------------------------------------------------------------------------------------
struct Tally {
    uint32_t matches = 0, wins = 0, losses = 0, draws = 0;
    int64_t fight_frames = 0;            // sum over records that have it
    int64_t last_when = 0;
    std::optional<double> WinRate() const;   // nullopt with no matches (show an em dash, never 0 %)
    void Add(const MatchRecord& r);
};

// Kept per trust tier; deliberately no sum across tiers.
struct TrustTally {
    std::array<Tally, kTrustCount> tier{};
    const Tally& operator[](Trust t) const { return tier[(size_t)t]; }
    Tally& operator[](Trust t) { return tier[(size_t)t]; }
};

struct Filter {
    std::optional<Mode> mode;
    std::optional<bool> online;
    std::optional<Trust> trust;
    std::optional<uint16_t> fighter;     // the owner's fighter
    std::optional<uint16_t> partner;
    std::optional<uint16_t> stage;
    std::optional<std::string> opponent;
    std::optional<Result> result;
    bool counted_only = true;
    bool Match(const MatchRecord& r) const;
};

struct Streaks {
    char current_kind = 0;               // 'W', 'L', 'D' or 0 with no matches
    uint32_t current = 0;
    uint32_t best_win = 0;
    uint32_t best_loss = 0;
};

// Mastery (PROFILE_HUD_SPEC A2, PLATFORM_FEATURES_SPEC 2.10): 10 points per counted match with a fighter the owner controlled, +5 for a
// win; stars 1..10 at kMasteryStarPoints. Pair mastery: same points per unordered pair, 5 stars at kPairStarPoints.
// Mastery skips idle matches and matches with a known fight time under 20 s (PROFILE_TRACKING C2).
constexpr std::array<int64_t, 10> kMasteryStarPoints = {0, 50, 150, 300, 500, 750, 1050, 1400, 1800, 2250};
constexpr std::array<int64_t, 5> kPairStarPoints = {0, 30, 100, 250, 500};
int StarsFor(int64_t points);            // 0 = no matches yet (call only with points from >= 1 match), else 1..10
int PairStarsFor(int64_t points);
const char* MasteryName(int stars);      // every 2 stars: Rookie, Regular, Veteran, Ace, Headliner; "" for 0
bool CountsForMastery(const MatchRecord& r);

class RecordSet {
public:
    void Add(MatchRecord r);             // keeps (when, id) order; a known id is ignored
    void Clear();
    size_t Size() const { return records_.size(); }
    const std::vector<MatchRecord>& All() const { return records_; }
    bool Has(std::string_view id) const { return ids_.count(std::string(id)) != 0; }

    TrustTally Total(const Filter& f = {}) const;
    std::map<Mode, TrustTally> ByMode(const Filter& f = {}) const;
    std::map<uint16_t, TrustTally> ByFighter(const Filter& f = {}) const;
    std::map<uint16_t, TrustTally> ByPartner(const Filter& f = {}) const;           // CPU or human partner's fighter
    std::map<std::string, TrustTally> ByHumanPartner(const Filter& f = {}) const;   // by partner id
    std::map<uint16_t, TrustTally> ByStage(const Filter& f = {}) const;
    std::map<std::string, TrustTally> ByOpponent(const Filter& f = {}) const;
    std::map<uint16_t, TrustTally> ByOpponentFighter(const Filter& f = {}) const;
    std::map<std::pair<uint16_t, uint16_t>, TrustTally> ByPair(const Filter& f = {}) const;
    std::map<uint16_t, TrustTally> BySupport(const Filter& f = {}) const;
    std::map<EndKind, TrustTally> ByEnd(const Filter& f = {}) const;

    // Streaks run over the filtered records in time order; give a trust (and a mode) in the filter for a per-bucket streak.
    Streaks StreakOf(const Filter& f = {}) const;
    std::vector<const MatchRecord*> Recent(size_t n, const Filter& f = {}) const;   // newest first
    std::string Form(size_t n, const Filter& f = {}) const;                         // newest last, e.g. "WWLDW"

    std::map<uint16_t, int64_t> MasteryPoints(const Filter& f = {}) const;
    std::map<std::pair<uint16_t, uint16_t>, int64_t> PairMasteryPoints(const Filter& f = {}) const;

    // Rival: the opponent with the most counted matches in the last `days` days before `now`, at least `min_matches`; "" = none.
    std::string Rival(int64_t now, int days = 90, uint32_t min_matches = 5) const;

private:
    template <class Key, class KeyFn>
    std::map<Key, TrustTally> GroupBy(const Filter& f, KeyFn key) const;
    std::vector<MatchRecord> records_;
    std::set<std::string> ids_;
};

// ---- the store ---------------------------------------------------------------------------------------------------------------------
class RecordStore {
public:
    explicit RecordStore(std::filesystem::path profile_dir);

    enum class AppendStatus : uint8_t { Added = 0, Duplicate, BadRecord, IoError };
    struct LoadReport {
        size_t loaded = 0, migrated = 0, bad = 0, torn = 0, future = 0, duplicates = 0, files = 0;
    };

    // Reads every month file into `out` (cleared first) and rebuilds the id set used by Append.
    LoadReport Load(RecordSet& out);
    // Appends one record (loads the id set first if needed). A known id is Duplicate and writes nothing.
    AppendStatus Append(const MatchRecord& r, std::string* why = nullptr);
    // Rewrites month files that hold v0 lines as v1 (+crc), each after a copy to <file>.v0.bak. false = a write failed (that file is
    // left as it was). `rewritten` counts files.
    bool MigrateFiles(size_t* rewritten = nullptr);

    bool NoteAbandoned();                // A5: offline quit before a result
    int64_t Abandoned() const;

    std::filesystem::path Dir() const { return dir_ / kRecordsDir; }

private:
    std::filesystem::path dir_;
    bool ids_loaded_ = false;
    std::set<std::string> ids_;
};

} // namespace JStars::Profile

#endif // JSTARS_PROFILE_MATCH_RECORD_H
