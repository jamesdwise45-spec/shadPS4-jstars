// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// match_record.cpp -- see match_record.h.

#include "match_record.h"
#include "profile_store.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <system_error>

#include <nlohmann/json.hpp>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace JStars::Profile {

namespace fs = std::filesystem;
using json = nlohmann::json;

// ---- crc32 (IEEE, reflected) ---------------------------------------------------------------------------------------------------------
uint32_t Crc32(std::string_view data)
{
    static const auto table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    uint32_t c = 0xFFFFFFFFu;
    for (unsigned char b : data) c = table[(c ^ b) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

static std::string Hex8(uint32_t v)
{
    char buf[9];
    std::snprintf(buf, sizeof buf, "%08x", v);
    return buf;
}

// ---- line log ------------------------------------------------------------------------------------------------------------------------
static std::atomic<Testing::AppendFault> g_append_fault{Testing::AppendFault::None};
void Testing::SetAppendFault(AppendFault f) { g_append_fault.store(f); }

static bool ReadWhole(const fs::path& p, std::string& out)
{
    std::ifstream in(p, std::ios::binary);
    if (!in) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    if (in.bad()) return false;
    out = ss.str();
    return true;
}

LineLog::LineLog(fs::path path, bool crc) : path_(std::move(path)), crc_(crc) {}

LineLog::ReadReport LineLog::Read(const std::function<void(std::string_view, bool)>& on_line)
{
    ReadReport rep;
    std::string data;
    scanned_ = true;
    valid_end_ = 0;
    std::error_code ec;
    if (!fs::exists(path_, ec) || !ReadWhole(path_, data)) return rep;
    size_t pos = 0;
    while (pos < data.size()) {
        const size_t nl = data.find('\n', pos);
        if (nl == std::string::npos) {   // a partial last line: a crash in the middle of an append
            rep.torn = 1;
            break;
        }
        std::string_view line(data.data() + pos, nl - pos);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        pos = nl + 1;
        valid_end_ = pos;
        if (line.empty()) continue;
        bool had_crc = false;
        std::string_view body = line;
        if (crc_) {
            const size_t tab = line.rfind('\t');
            if (tab != std::string_view::npos && line.size() - tab - 1 == 8) {
                const std::string_view hex = line.substr(tab + 1);
                body = line.substr(0, tab);
                if (Hex8(Crc32(body)) != hex) { ++rep.bad; continue; }
                had_crc = true;
            }
        }
        ++rep.lines;
        on_line(body, had_crc);
    }
    return rep;
}

bool LineLog::Repair()
{
    std::error_code ec;
    if (!scanned_) {   // find where the last complete line ends without parsing
        std::string data;
        valid_end_ = 0;
        if (fs::exists(path_, ec) && ReadWhole(path_, data)) {
            const size_t nl = data.rfind('\n');
            valid_end_ = nl == std::string::npos ? 0 : nl + 1;
        }
        scanned_ = true;
    }
    if (!fs::exists(path_, ec)) { valid_end_ = 0; return true; }
    const uintmax_t size = fs::file_size(path_, ec);
    if (ec) return false;
    if (size == valid_end_) return true;
    std::string data;
    if (!ReadWhole(path_, data) || data.size() < valid_end_) return false;
    return WriteFileAtomic(path_, std::string_view(data.data(), (size_t)valid_end_));
}

bool LineLog::Append(std::string_view json_text)
{
    if (json_text.find('\n') != std::string_view::npos) return false;
    std::error_code ec;
    fs::create_directories(path_.parent_path(), ec);
    if (!Repair()) return false;
    std::string line(json_text);
    if (crc_) line += "\t" + Hex8(Crc32(json_text));
    line += '\n';
    const auto fault = g_append_fault.load();
    if (fault == Testing::AppendFault::Fail) return false;
#ifdef _WIN32
    std::FILE* f = _wfopen(path_.c_str(), L"ab");
#else
    std::FILE* f = std::fopen(path_.c_str(), "ab");
#endif
    if (!f) return false;
    const size_t n = fault == Testing::AppendFault::Torn ? line.size() / 2 : line.size();
    bool ok = std::fwrite(line.data(), 1, n, f) == n;
    ok = ok && std::fflush(f) == 0;
#ifdef _WIN32
    ok = ok && _commit(_fileno(f)) == 0;
#else
    ok = ok && fsync(fileno(f)) == 0;
#endif
    ok = (std::fclose(f) == 0) && ok;
    if (fault == Testing::AppendFault::Torn) return false;
    if (ok) valid_end_ += line.size();
    else scanned_ = false;   // unknown state: rescan before the next append
    return ok;
}

// ---- enums ---------------------------------------------------------------------------------------------------------------------------
static const char* const kModeNames[] = {"unknown", "friendly_1v1", "friendly_2v2", "ranked_1v1", "free_battle",
                                         "arcade", "victory_road", "j_adventure", "training"};
static const char* const kSeatNames[] = {"pad", "com", "remote"};
static const char* const kResultNames[] = {"win", "loss", "draw", "no_result"};
static const char* const kEndNames[] = {"unknown", "ko", "time_up_points", "time_up_health", "forfeit"};
static const char* const kForfeitNames[] = {"none", "me", "them"};
static const char* const kTrustNames[] = {"local", "agreed", "verified"};

const char* ToString(Mode m) { return (size_t)m < std::size(kModeNames) ? kModeNames[(size_t)m] : "unknown"; }
const char* ToString(SeatKind k) { return kSeatNames[(size_t)k % 3]; }
const char* ToString(Result r) { return kResultNames[(size_t)r % 4]; }
const char* ToString(EndKind e) { return kEndNames[(size_t)e % 5]; }
const char* ToString(Forfeit f) { return kForfeitNames[(size_t)f % 3]; }
const char* ToString(Trust t) { return kTrustNames[(size_t)t % 3]; }

template <class E, size_t N>
static std::optional<E> FromNames(const char* const (&names)[N], std::string_view s)
{
    for (size_t i = 0; i < N; ++i)
        if (s == names[i]) return (E)i;
    return std::nullopt;
}

std::optional<Mode> ModeFromString(std::string_view s) { return FromNames<Mode>(kModeNames, s); }
std::optional<Trust> TrustFromString(std::string_view s) { return FromNames<Trust>(kTrustNames, s); }

bool IsOnline(Mode m) { return m == Mode::Friendly1v1 || m == Mode::Friendly2v2 || m == Mode::Ranked1v1; }

// ---- calendar --------------------------------------------------------------------------------------------------------------------------
// H. Hinnant's days_from_civil / civil_from_days.
static int64_t DaysFromCivil(int64_t y, unsigned m, unsigned d)
{
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

std::string CivilDate(int64_t seconds)
{
    int64_t z = (seconds >= 0 ? seconds : seconds - 86399) / 86400 + 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = (unsigned)(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = (int64_t)yoe + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    const unsigned d = doy - (153 * mp + 2) / 5 + 1;
    const unsigned m = mp < 10 ? mp + 3 : mp - 9;
    y += m <= 2;
    char buf[32];
    std::snprintf(buf, sizeof buf, "%04lld-%02u-%02u", (long long)y, m, d);
    return buf;
}

std::optional<int64_t> DayNumber(std::string_view s)
{
    if (s.size() != 10 || s[4] != '-' || s[7] != '-') return std::nullopt;
    auto num = [&](size_t a, size_t n) -> int {
        int v = 0;
        for (size_t i = a; i < a + n; ++i) {
            if (s[i] < '0' || s[i] > '9') return -1;
            v = v * 10 + (s[i] - '0');
        }
        return v;
    };
    const int y = num(0, 4), m = num(5, 2), d = num(8, 2);
    if (y < 0 || m < 1 || m > 12 || d < 1 || d > 31) return std::nullopt;
    const int64_t days = DaysFromCivil(y, (unsigned)m, (unsigned)d);
    if (CivilDate(days * 86400) != s) return std::nullopt;   // 2026-02-30 and friends
    return days;
}

// ---- the record ----------------------------------------------------------------------------------------------------------------------
bool MatchRecord::Counted() const
{
    return result != Result::NoResult && !disputed && ineligible.empty() && mode != Mode::Unknown;
}

const Seat* MatchRecord::MySeat() const
{
    if (me_side < 0 || me_side > 1) return nullptr;
    const auto& m = sides[(size_t)me_side].members;
    return me_member >= 0 && (size_t)me_member < m.size() ? &m[(size_t)me_member] : nullptr;
}

std::optional<uint16_t> MatchRecord::MyFighter() const
{
    const Seat* s = MySeat();
    return s ? std::optional<uint16_t>(s->fighter) : std::nullopt;
}

const Seat* MatchRecord::PartnerSeat() const
{
    if (me_side < 0 || me_side > 1) return nullptr;
    const auto& m = sides[(size_t)me_side].members;
    for (size_t i = 0; i < m.size(); ++i)
        if ((int)i != me_member) return &m[i];
    return nullptr;
}

std::optional<uint16_t> MatchRecord::Partner() const
{
    const Seat* s = PartnerSeat();
    return s ? std::optional<uint16_t>(s->fighter) : std::nullopt;
}

std::string MatchRecord::HumanPartner() const
{
    const Seat* s = PartnerSeat();
    return s && s->kind != SeatKind::Com ? s->who : std::string();
}

std::string MatchRecord::Opponent() const
{
    if (me_side < 0 || me_side > 1) return {};
    for (const auto& s : sides[(size_t)(1 - me_side)].members)
        if (s.kind != SeatKind::Com && !s.who.empty()) return s.who;
    return {};
}

std::vector<uint16_t> MatchRecord::OpponentFighters() const
{
    std::vector<uint16_t> out;
    if (me_side < 0 || me_side > 1) return out;
    for (const auto& s : sides[(size_t)(1 - me_side)].members) out.push_back(s.fighter);
    return out;
}

std::pair<uint16_t, uint16_t> MatchRecord::Pair() const
{
    uint16_t a = MyFighter().value_or(0), b = Partner().value_or(0);
    return a <= b ? std::make_pair(a, b) : std::make_pair(b, a);
}

std::optional<int> MatchRecord::MyPoints() const
{
    return me_side >= 0 && me_side <= 1 ? sides[(size_t)me_side].points : std::nullopt;
}

std::optional<int> MatchRecord::TheirPoints() const
{
    return me_side >= 0 && me_side <= 1 ? sides[(size_t)(1 - me_side)].points : std::nullopt;
}

std::string MonthOf(const MatchRecord& r)
{
    if (DayNumber(r.date)) return r.date.substr(0, 7);
    return CivilDate(r.when).substr(0, 7);
}

bool IsValidRecordId(std::string_view id)
{
    if (id.empty() || id.size() > kRecordIdMax) return false;
    for (char c : id) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' ||
                        c == ':' || c == '-';
        if (!ok) return false;
    }
    return true;
}

std::string CheckRecord(const MatchRecord& r)
{
    if (!IsValidRecordId(r.id)) return "bad record id";
    if (!r.profile.empty() && !IsValidId(r.profile)) return "bad profile id";
    if (!DayNumber(r.date)) return "bad date";
    if (r.mode == Mode::Unknown) return "unknown mode";
    if (r.me_side < 0 || r.me_side > 1) return "bad side";
    for (const auto& side : r.sides) {
        if (side.members.empty() || side.members.size() > 2) return "a side needs 1 or 2 members";
        if (side.points && (*side.points < 0 || *side.points > 3)) return "points out of 0..3";
        for (const auto& s : side.members) {
            if (s.kind == SeatKind::Pad && (s.pad < 1 || s.pad > kPadCount)) return "bad pad";
            if (s.who.size() > kOnlineKeyMax) return "id too long";
        }
    }
    if (!r.MySeat()) return "bad member";
    if (r.MySeat()->kind != SeatKind::Pad) return "the owner must sit at a pad";
    if (r.active_permille && (*r.active_permille < 0 || *r.active_permille > 1000)) return "active_permille out of range";
    if (r.fight_frames && *r.fight_frames < 0) return "negative fight time";
    if (r.build.size() > 128 || r.progress.size() > 128 || r.ineligible.size() > 32) return "text too long";
    return {};
}

std::string SerializeRecord(const MatchRecord& r)
{
    json j;
    j["v"] = kRecordSchemaVersion;
    j["id"] = r.id;
    j["profile"] = r.profile;
    j["when"] = r.when;
    j["date"] = r.date;
    j["build"] = r.build;
    j["mode"] = ToString(r.mode);
    j["trust"] = ToString(r.trust);
    json sides = json::array();
    for (const auto& side : r.sides) {
        json js;
        json members = json::array();
        for (const auto& s : side.members) {
            json m;
            m["seat"] = ToString(s.kind);
            if (s.kind == SeatKind::Pad) m["pad"] = s.pad;
            if (!s.who.empty()) m["who"] = s.who;
            m["fighter"] = s.fighter;
            if (s.support) m["support"] = *s.support;
            members.push_back(std::move(m));
        }
        js["members"] = std::move(members);
        if (side.points) js["points"] = *side.points;
        sides.push_back(std::move(js));
    }
    j["sides"] = std::move(sides);
    j["me"] = {{"side", r.me_side}, {"member", r.me_member}};
    if (r.stage) j["stage"] = *r.stage;
    j["result"] = ToString(r.result);
    j["end"] = ToString(r.end);
    if (r.forfeit != Forfeit::None) j["forfeit"] = ToString(r.forfeit);
    if (r.fight_frames) j["fight_frames"] = *r.fight_frames;
    if (r.session_ms) j["session_ms"] = *r.session_ms;
    if (r.active_permille) j["active_permille"] = *r.active_permille;
    if (r.opponent_idle) j["opponent_idle"] = true;
    if (r.reconnected) j["reconnected"] = true;
    if (r.disputed) j["disputed"] = true;
    if (!r.ineligible.empty()) j["ineligible"] = r.ineligible;
    if (!r.progress.empty()) {
        j["progress"] = r.progress;
        j["cleared"] = r.cleared;
    }
    if (r.training_ms) j["training_ms"] = *r.training_ms;
    return j.dump(-1, ' ', false, json::error_handler_t::replace);
}

// json helpers: absent -> fallback; wrong type -> failure
static bool Int(const json& j, const char* k, int64_t lo, int64_t hi, std::optional<int64_t>& out)
{
    auto it = j.find(k);
    if (it == j.end()) return true;
    if (!it->is_number_integer()) return false;
    const int64_t v = it->get<int64_t>();
    if (v < lo || v > hi) return false;
    out = v;
    return true;
}

static bool Str(const json& j, const char* k, std::string& out)
{
    auto it = j.find(k);
    if (it == j.end()) return true;
    if (!it->is_string()) return false;
    out = it->get<std::string>();
    return true;
}

static bool Bool(const json& j, const char* k, bool& out)
{
    auto it = j.find(k);
    if (it == j.end()) return true;
    if (!it->is_boolean()) return false;
    out = it->get<bool>();
    return true;
}

template <class E, size_t N>
static bool Enum(const json& j, const char* k, const char* const (&names)[N], E& out)
{
    auto it = j.find(k);
    if (it == j.end()) return true;
    if (!it->is_string()) return false;
    auto v = FromNames<E>(names, it->get<std::string>());
    if (!v) return false;
    out = *v;
    return true;
}

// v0 (an early draft): {"mid","pid","ts","mode":"friendly1v1"|"friendly2v2"|"ranked","fighter","partner","opponent","opp":[a,b],
// "stage","win","draw","ko","secs"}. Becomes a v1 record with trust local and the owner on pad 1.
static std::optional<MatchRecord> FromV0(const json& j)
{
    MatchRecord r;
    std::optional<int64_t> ts, fighter, partner, stage, secs;
    std::string mode;
    if (!Str(j, "mid", r.id) || !Str(j, "pid", r.profile) || !Int(j, "ts", 0, INT64_C(1) << 40, ts) || !Str(j, "mode", mode) ||
        !Int(j, "fighter", 0, 0xFFFF, fighter) || !Int(j, "partner", 0, 0xFFFF, partner) || !Int(j, "stage", 0, 0xFFFF, stage) ||
        !Int(j, "secs", 0, 86400, secs))
        return std::nullopt;
    if (!ts || !fighter) return std::nullopt;
    if (mode == "friendly1v1") r.mode = Mode::Friendly1v1;
    else if (mode == "friendly2v2") r.mode = Mode::Friendly2v2;
    else if (mode == "ranked") r.mode = Mode::Ranked1v1;
    else return std::nullopt;
    r.when = *ts;
    r.date = CivilDate(*ts);   // v0 kept no local date: the UTC date stands in
    r.build = "v0";
    r.trust = Trust::Local;
    r.sides[0].members.push_back({SeatKind::Pad, 1, r.profile, (uint16_t)*fighter, std::nullopt});
    if (partner) r.sides[0].members.push_back({SeatKind::Com, 0, "", (uint16_t)*partner, std::nullopt});
    std::string opponent;
    if (!Str(j, "opponent", opponent)) return std::nullopt;
    auto opp = j.find("opp");
    if (opp == j.end() || !opp->is_array() || opp->empty() || opp->size() > 2) return std::nullopt;
    for (size_t i = 0; i < opp->size(); ++i) {
        if (!(*opp)[i].is_number_integer()) return std::nullopt;
        const int64_t f = (*opp)[i].get<int64_t>();
        if (f < 0 || f > 0xFFFF) return std::nullopt;
        if (i == 0) r.sides[1].members.push_back({SeatKind::Remote, 0, opponent, (uint16_t)f, std::nullopt});
        else r.sides[1].members.push_back({SeatKind::Com, 0, "", (uint16_t)f, std::nullopt});
    }
    if (stage) r.stage = (uint16_t)*stage;
    bool win = false, draw = false, ko = false;
    if (!Bool(j, "win", win) || !Bool(j, "draw", draw) || !Bool(j, "ko", ko)) return std::nullopt;
    r.result = draw ? Result::Draw : (win ? Result::Win : Result::Loss);
    r.end = ko ? EndKind::KO : EndKind::Unknown;
    if (secs) r.fight_frames = *secs * 30;
    if (!CheckRecord(r).empty()) return std::nullopt;
    return r;
}

std::optional<MatchRecord> ParseRecord(std::string_view text, bool* future, bool* migrated)
{
    if (future) *future = false;
    if (migrated) *migrated = false;
    json j = json::parse(text.begin(), text.end(), nullptr, false);
    if (j.is_discarded() || !j.is_object()) return std::nullopt;
    auto vit = j.find("v");
    if (vit == j.end()) {
        auto r = FromV0(j);
        if (r && migrated) *migrated = true;
        return r;
    }
    if (!vit->is_number_integer()) return std::nullopt;
    const int64_t v = vit->get<int64_t>();
    if (v > kRecordSchemaVersion) {
        if (future) *future = true;
        return std::nullopt;
    }
    if (v < 1) return std::nullopt;
    MatchRecord r;
    std::optional<int64_t> when, stage, fight, session, active, training;
    if (!Str(j, "id", r.id) || !Str(j, "profile", r.profile) || !Int(j, "when", INT64_MIN / 2, INT64_MAX / 2, when) ||
        !Str(j, "date", r.date) || !Str(j, "build", r.build) || !Enum(j, "mode", kModeNames, r.mode) ||
        !Enum(j, "trust", kTrustNames, r.trust) || !Int(j, "stage", 0, 0xFFFF, stage) || !Enum(j, "result", kResultNames, r.result) ||
        !Enum(j, "end", kEndNames, r.end) || !Enum(j, "forfeit", kForfeitNames, r.forfeit) ||
        !Int(j, "fight_frames", 0, INT64_C(1) << 40, fight) || !Int(j, "session_ms", 0, INT64_C(1) << 40, session) ||
        !Int(j, "active_permille", 0, 1000, active) || !Bool(j, "opponent_idle", r.opponent_idle) ||
        !Bool(j, "reconnected", r.reconnected) || !Bool(j, "disputed", r.disputed) || !Str(j, "ineligible", r.ineligible) ||
        !Str(j, "progress", r.progress) || !Bool(j, "cleared", r.cleared) || !Int(j, "training_ms", 0, INT64_C(1) << 40, training))
        return std::nullopt;
    if (!when) return std::nullopt;
    r.when = *when;
    if (stage) r.stage = (uint16_t)*stage;
    r.fight_frames = fight;
    r.session_ms = session;
    if (active) r.active_permille = (int)*active;
    r.training_ms = training;
    auto sides = j.find("sides");
    if (sides == j.end() || !sides->is_array() || sides->size() != 2) return std::nullopt;
    for (size_t i = 0; i < 2; ++i) {
        const json& js = (*sides)[i];
        if (!js.is_object()) return std::nullopt;
        std::optional<int64_t> points;
        if (!Int(js, "points", 0, 3, points)) return std::nullopt;
        if (points) r.sides[i].points = (int)*points;
        auto members = js.find("members");
        if (members == js.end() || !members->is_array()) return std::nullopt;
        for (const auto& m : *members) {
            if (!m.is_object()) return std::nullopt;
            Seat s;
            std::optional<int64_t> pad, fighter, support;
            if (!Enum(m, "seat", kSeatNames, s.kind) || !Int(m, "pad", 0, kPadCount, pad) || !Str(m, "who", s.who) ||
                !Int(m, "fighter", 0, 0xFFFF, fighter) || !Int(m, "support", 0, 0xFFFF, support) || !fighter)
                return std::nullopt;
            s.pad = (int)pad.value_or(0);
            s.fighter = (uint16_t)*fighter;
            if (support) s.support = (uint16_t)*support;
            r.sides[i].members.push_back(std::move(s));
        }
    }
    auto me = j.find("me");
    if (me == j.end() || !me->is_object()) return std::nullopt;
    std::optional<int64_t> ms, mm;
    if (!Int(*me, "side", 0, 1, ms) || !Int(*me, "member", 0, 1, mm) || !ms || !mm) return std::nullopt;
    r.me_side = (int)*ms;
    r.me_member = (int)*mm;
    if (!CheckRecord(r).empty()) return std::nullopt;
    return r;
}

// ---- aggregates ------------------------------------------------------------------------------------------------------------------------
std::optional<double> Tally::WinRate() const
{
    if (!matches) return std::nullopt;
    return (double)wins / (double)matches;
}

void Tally::Add(const MatchRecord& r)
{
    ++matches;
    if (r.result == Result::Win) ++wins;
    else if (r.result == Result::Loss) ++losses;
    else if (r.result == Result::Draw) ++draws;
    if (r.fight_frames) fight_frames += *r.fight_frames;
    last_when = std::max(last_when, r.when);
}

bool Filter::Match(const MatchRecord& r) const
{
    if (counted_only && !r.Counted()) return false;
    if (mode && r.mode != *mode) return false;
    if (online && r.Online() != *online) return false;
    if (trust && r.trust != *trust) return false;
    if (fighter && r.MyFighter() != fighter) return false;
    if (partner && r.Partner() != partner) return false;
    if (stage && r.stage != stage) return false;
    if (opponent && r.Opponent() != *opponent) return false;
    if (result && r.result != *result) return false;
    return true;
}

int StarsFor(int64_t points)
{
    int s = 0;
    for (size_t i = 0; i < kMasteryStarPoints.size(); ++i)
        if (points >= kMasteryStarPoints[i]) s = (int)i + 1;
    return s;
}

int PairStarsFor(int64_t points)
{
    int s = 0;
    for (size_t i = 0; i < kPairStarPoints.size(); ++i)
        if (points >= kPairStarPoints[i]) s = (int)i + 1;
    return s;
}

const char* MasteryName(int stars)
{
    static const char* const names[] = {"Rookie", "Regular", "Veteran", "Ace", "Headliner"};
    if (stars <= 0) return "";
    return names[std::min(4, (stars - 1) / 2)];
}

bool CountsForMastery(const MatchRecord& r)
{
    if (!r.Counted() || r.mode == Mode::Training) return false;
    if (r.active_permille && *r.active_permille < 400) return false;
    if (r.fight_frames && *r.fight_frames < 20 * 30) return false;
    return true;
}

void RecordSet::Add(MatchRecord r)
{
    if (!ids_.insert(r.id).second) return;
    auto less = [](const MatchRecord& a, const MatchRecord& b) { return a.when != b.when ? a.when < b.when : a.id < b.id; };
    if (records_.empty() || !less(r, records_.back())) records_.push_back(std::move(r));
    else records_.insert(std::upper_bound(records_.begin(), records_.end(), r, less), std::move(r));
}

void RecordSet::Clear()
{
    records_.clear();
    ids_.clear();
}

template <class Key, class KeyFn>
std::map<Key, TrustTally> RecordSet::GroupBy(const Filter& f, KeyFn key) const
{
    std::map<Key, TrustTally> out;
    std::vector<Key> keys;
    for (const auto& r : records_) {
        if (!f.Match(r)) continue;
        keys.clear();
        key(r, keys);
        for (const auto& k : keys) out[k][r.trust].Add(r);
    }
    return out;
}

TrustTally RecordSet::Total(const Filter& f) const
{
    TrustTally t;
    for (const auto& r : records_)
        if (f.Match(r)) t[r.trust].Add(r);
    return t;
}

std::map<Mode, TrustTally> RecordSet::ByMode(const Filter& f) const
{
    return GroupBy<Mode>(f, [](const MatchRecord& r, std::vector<Mode>& k) { k.push_back(r.mode); });
}

std::map<uint16_t, TrustTally> RecordSet::ByFighter(const Filter& f) const
{
    return GroupBy<uint16_t>(f, [](const MatchRecord& r, std::vector<uint16_t>& k) {
        if (auto x = r.MyFighter()) k.push_back(*x);
    });
}

std::map<uint16_t, TrustTally> RecordSet::ByPartner(const Filter& f) const
{
    return GroupBy<uint16_t>(f, [](const MatchRecord& r, std::vector<uint16_t>& k) {
        if (auto x = r.Partner()) k.push_back(*x);
    });
}

std::map<std::string, TrustTally> RecordSet::ByHumanPartner(const Filter& f) const
{
    return GroupBy<std::string>(f, [](const MatchRecord& r, std::vector<std::string>& k) {
        auto p = r.HumanPartner();
        if (!p.empty()) k.push_back(std::move(p));
    });
}

std::map<uint16_t, TrustTally> RecordSet::ByStage(const Filter& f) const
{
    return GroupBy<uint16_t>(f, [](const MatchRecord& r, std::vector<uint16_t>& k) {
        if (r.stage) k.push_back(*r.stage);
    });
}

std::map<std::string, TrustTally> RecordSet::ByOpponent(const Filter& f) const
{
    return GroupBy<std::string>(f, [](const MatchRecord& r, std::vector<std::string>& k) {
        auto o = r.Opponent();
        if (!o.empty()) k.push_back(std::move(o));
    });
}

std::map<uint16_t, TrustTally> RecordSet::ByOpponentFighter(const Filter& f) const
{
    return GroupBy<uint16_t>(f, [](const MatchRecord& r, std::vector<uint16_t>& k) {
        for (auto x : r.OpponentFighters())
            if (std::find(k.begin(), k.end(), x) == k.end()) k.push_back(x);   // once per match
    });
}

std::map<std::pair<uint16_t, uint16_t>, TrustTally> RecordSet::ByPair(const Filter& f) const
{
    return GroupBy<std::pair<uint16_t, uint16_t>>(f, [](const MatchRecord& r, std::vector<std::pair<uint16_t, uint16_t>>& k) {
        if (r.Partner()) k.push_back(r.Pair());
    });
}

std::map<uint16_t, TrustTally> RecordSet::BySupport(const Filter& f) const
{
    return GroupBy<uint16_t>(f, [](const MatchRecord& r, std::vector<uint16_t>& k) {
        const Seat* s = r.MySeat();
        if (s && s->support) k.push_back(*s->support);
    });
}

std::map<EndKind, TrustTally> RecordSet::ByEnd(const Filter& f) const
{
    return GroupBy<EndKind>(f, [](const MatchRecord& r, std::vector<EndKind>& k) { k.push_back(r.end); });
}

static char ResultChar(Result r) { return r == Result::Win ? 'W' : r == Result::Loss ? 'L' : r == Result::Draw ? 'D' : '-'; }

Streaks RecordSet::StreakOf(const Filter& f) const
{
    Streaks s;
    for (const auto& r : records_) {
        if (!f.Match(r) || r.result == Result::NoResult) continue;
        const char c = ResultChar(r.result);
        if (c == s.current_kind) ++s.current;
        else { s.current_kind = c; s.current = 1; }
        if (c == 'W') s.best_win = std::max(s.best_win, s.current);
        if (c == 'L') s.best_loss = std::max(s.best_loss, s.current);
    }
    return s;
}

std::vector<const MatchRecord*> RecordSet::Recent(size_t n, const Filter& f) const
{
    std::vector<const MatchRecord*> out;
    for (auto it = records_.rbegin(); it != records_.rend() && out.size() < n; ++it)
        if (f.Match(*it)) out.push_back(&*it);
    return out;
}

std::string RecordSet::Form(size_t n, const Filter& f) const
{
    std::string s;
    for (const auto* r : Recent(n, f)) s.insert(s.begin(), ResultChar(r->result));
    return s;
}

std::map<uint16_t, int64_t> RecordSet::MasteryPoints(const Filter& f) const
{
    std::map<uint16_t, int64_t> out;
    for (const auto& r : records_) {
        if (!f.Match(r) || !CountsForMastery(r)) continue;
        if (auto x = r.MyFighter()) out[*x] += 10 + (r.Won() ? 5 : 0);
    }
    return out;
}

std::map<std::pair<uint16_t, uint16_t>, int64_t> RecordSet::PairMasteryPoints(const Filter& f) const
{
    std::map<std::pair<uint16_t, uint16_t>, int64_t> out;
    for (const auto& r : records_) {
        if (!f.Match(r) || !CountsForMastery(r) || !r.Partner()) continue;
        out[r.Pair()] += 10 + (r.Won() ? 5 : 0);
    }
    return out;
}

std::string RecordSet::Rival(int64_t now, int days, uint32_t min_matches) const
{
    std::map<std::string, std::pair<uint32_t, int64_t>> n;   // matches, last met
    const int64_t from = now - (int64_t)days * 86400;
    for (const auto& r : records_) {
        if (!r.Counted() || r.when < from || r.when > now) continue;
        auto o = r.Opponent();
        if (o.empty()) continue;
        auto& e = n[o];
        ++e.first;
        e.second = std::max(e.second, r.when);
    }
    std::string best;
    std::pair<uint32_t, int64_t> top{0, 0};
    for (const auto& [k, v] : n)
        if (v.first >= min_matches && v > top) { top = v; best = k; }   // ties: the most recently met
    return best;
}

// ---- the store -----------------------------------------------------------------------------------------------------------------------
RecordStore::RecordStore(fs::path profile_dir) : dir_(std::move(profile_dir)) {}

static std::vector<fs::path> MonthFiles(const fs::path& dir)
{
    std::vector<fs::path> out;
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return out;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        const auto name = e.path().filename().string();
        if (e.is_regular_file(ec) && name.size() == 12 && name.substr(7) == ".jrec") out.push_back(e.path());
    }
    std::sort(out.begin(), out.end());
    return out;
}

RecordStore::LoadReport RecordStore::Load(RecordSet& out)
{
    LoadReport rep;
    out.Clear();
    ids_.clear();
    for (const auto& file : MonthFiles(Dir())) {
        ++rep.files;
        LineLog log(file, true);
        auto r = log.Read([&](std::string_view line, bool had_crc) {
            bool future = false, migrated = false;
            auto rec = ParseRecord(line, &future, &migrated);
            if (future) { ++rep.future; return; }
            if (!rec || (!had_crc && !migrated)) { ++rep.bad; return; }   // v1 lines must carry their crc
            if (migrated) ++rep.migrated;
            if (!ids_.insert(rec->id).second) { ++rep.duplicates; return; }
            ++rep.loaded;
            out.Add(std::move(*rec));
        });
        rep.bad += r.bad;
        rep.torn += r.torn;
    }
    ids_loaded_ = true;
    return rep;
}

RecordStore::AppendStatus RecordStore::Append(const MatchRecord& r, std::string* why)
{
    const std::string err = CheckRecord(r);
    if (!err.empty()) {
        if (why) *why = err;
        return AppendStatus::BadRecord;
    }
    if (!ids_loaded_) {
        RecordSet tmp;
        Load(tmp);
    }
    if (ids_.count(r.id)) return AppendStatus::Duplicate;
    LineLog log(Dir() / (MonthOf(r) + ".jrec"), true);
    if (!log.Append(SerializeRecord(r))) {
        if (why) *why = "write failed";
        return AppendStatus::IoError;
    }
    ids_.insert(r.id);
    return AppendStatus::Added;
}

bool RecordStore::MigrateFiles(size_t* rewritten)
{
    if (rewritten) *rewritten = 0;
    bool all_ok = true;
    for (const auto& file : MonthFiles(Dir())) {
        bool any_v0 = false;
        std::string original, out;
        if (!ReadWhole(file, original)) { all_ok = false; continue; }
        size_t pos = 0;
        while (pos < original.size()) {   // every line but a v0 one is kept byte for byte (bad crc, future, current, a torn tail)
            size_t nl = original.find('\n', pos);
            const bool complete = nl != std::string::npos;
            if (!complete) nl = original.size();
            const std::string_view line(original.data() + pos, nl - pos);
            pos = complete ? nl + 1 : nl;
            bool future = false, migrated = false;
            std::optional<MatchRecord> rec;
            if (complete && line.find('\t') == std::string_view::npos) rec = ParseRecord(line, &future, &migrated);
            if (rec && migrated) {
                any_v0 = true;
                const std::string body = SerializeRecord(*rec);
                out += body + "\t" + Hex8(Crc32(body)) + "\n";
            } else {
                out.append(line.data(), line.size());
                if (complete) out += '\n';
            }
        }
        if (!any_v0) continue;
        fs::path bak = file;
        bak += ".v0.bak";
        std::error_code ec;
        if (!fs::exists(bak, ec) && !WriteFileAtomic(bak, original)) { all_ok = false; continue; }
        if (!WriteFileAtomic(file, out)) { all_ok = false; continue; }
        if (rewritten) ++*rewritten;
    }
    return all_ok;
}

bool RecordStore::NoteAbandoned()
{
    json j;
    j["v"] = 1;
    j["abandoned"] = Abandoned() + 1;
    std::error_code ec;
    fs::create_directories(Dir(), ec);
    return WriteFileAtomic(Dir() / kAbandonedFile, j.dump(2) + "\n");
}

int64_t RecordStore::Abandoned() const
{
    std::string text;
    if (!ReadWhole(Dir() / kAbandonedFile, text)) return 0;
    json j = json::parse(text, nullptr, false);
    if (j.is_discarded() || !j.is_object() || !j.contains("abandoned") || !j["abandoned"].is_number_integer()) return 0;
    return std::max<int64_t>(0, j["abandoned"].get<int64_t>());
}

} // namespace JStars::Profile
