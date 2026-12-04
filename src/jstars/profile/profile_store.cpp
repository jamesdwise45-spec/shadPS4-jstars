// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// profile_store.cpp -- see profile_store.h.

#include "profile_store.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cstdio>
#include <fstream>
#include <random>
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
#include <fcntl.h>
#include <unistd.h>
#endif

namespace JStars::Profile {

namespace fs = std::filesystem;
using json = nlohmann::json;
using ojson = nlohmann::ordered_json;

// ---- text ------------------------------------------------------------------------------------------------------------------------------

const char* ToString(NameError e)
{
    switch (e) {
    case NameError::None: return "None";
    case NameError::Empty: return "Empty";
    case NameError::TooLong: return "TooLong";
    case NameError::BadChar: return "BadChar";
    case NameError::Duplicate: return "Duplicate";
    }
    return "?";
}

const char* ToString(EntryState s)
{
    switch (s) {
    case EntryState::Ok: return "Ok";
    case EntryState::Damaged: return "Damaged";
    case EntryState::FutureVersion: return "FutureVersion";
    }
    return "?";
}

const char* ToString(Status s)
{
    switch (s) {
    case Status::Ok: return "Ok";
    case Status::BadName: return "BadName";
    case Status::NotFound: return "NotFound";
    case Status::Damaged: return "Damaged";
    case Status::ReadOnly: return "ReadOnly";
    case Status::BadValue: return "BadValue";
    case Status::BadPad: return "BadPad";
    case Status::IoError: return "IoError";
    }
    return "?";
}

// ---- UTF-8 and names -------------------------------------------------------------------------------------------------------------------

bool DecodeUtf8(std::string_view s, std::u32string& out)
{
    out.clear();
    size_t i = 0;
    while (i < s.size()) {
        const uint8_t b0 = (uint8_t)s[i];
        char32_t c;
        size_t n;
        if (b0 < 0x80) { c = b0; n = 1; }
        else if (b0 >= 0xC2 && b0 <= 0xDF) { c = b0 & 0x1F; n = 2; }
        else if (b0 >= 0xE0 && b0 <= 0xEF) { c = b0 & 0x0F; n = 3; }
        else if (b0 >= 0xF0 && b0 <= 0xF4) { c = b0 & 0x07; n = 4; }
        else return false;
        if (i + n > s.size()) return false;
        for (size_t k = 1; k < n; ++k) {
            const uint8_t b = (uint8_t)s[i + k];
            if ((b & 0xC0) != 0x80) return false;
            c = (c << 6) | (b & 0x3F);
        }
        if ((n == 3 && c < 0x800) || (n == 4 && (c < 0x10000 || c > 0x10FFFF)) || (c >= 0xD800 && c <= 0xDFFF)) return false;
        out.push_back(c);
        i += n;
    }
    return true;
}

size_t CountCodePoints(std::string_view s)
{
    std::u32string u;
    return DecodeUtf8(s, u) ? u.size() : SIZE_MAX;
}

static void EncodeUtf8(char32_t c, std::string& out)
{
    if (c < 0x80) out.push_back((char)c);
    else if (c < 0x800) { out.push_back((char)(0xC0 | (c >> 6))); out.push_back((char)(0x80 | (c & 0x3F))); }
    else if (c < 0x10000) {
        out.push_back((char)(0xE0 | (c >> 12))); out.push_back((char)(0x80 | ((c >> 6) & 0x3F))); out.push_back((char)(0x80 | (c & 0x3F)));
    } else {
        out.push_back((char)(0xF0 | (c >> 18))); out.push_back((char)(0x80 | ((c >> 12) & 0x3F)));
        out.push_back((char)(0x80 | ((c >> 6) & 0x3F))); out.push_back((char)(0x80 | (c & 0x3F)));
    }
}

bool IsNameChar(char32_t c)
{
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) return true;
    switch (c) {
    case ' ': case '-': case '_': case '.': case '\'': case '!': case '?': return true;
    default: break;
    }
    if (c >= 0xC0 && c <= 0xFF) return c != 0xD7 && c != 0xF7;   // Latin-1 letters (not the multiply and divide signs)
    return c >= 0x100 && c <= 0x17F;                              // Latin Extended-A
}

static char32_t FoldChar(char32_t c)
{
    if (c >= 'A' && c <= 'Z') return c + 32;
    if (c >= 0xC0 && c <= 0xDE && c != 0xD7) return c + 0x20;
    if (c == 0x178) return 0xFF;                                  // Y diaeresis
    if (c == 0x130 || c == 0x131) return 'i';                     // dotted capital I, dotless i
    if (c == 0x17F) return 's';                                   // long s
    if (c >= 0x100 && c <= 0x137) return (c & 1) ? c : c + 1;
    if (c >= 0x139 && c <= 0x148) return (c & 1) ? c + 1 : c;
    if (c >= 0x14A && c <= 0x177) return (c & 1) ? c : c + 1;
    if (c >= 0x179 && c <= 0x17E) return (c & 1) ? c + 1 : c;
    return c;
}

std::string FoldName(std::string_view name)
{
    std::u32string u;
    std::string out;
    if (!DecodeUtf8(name, u)) {
        for (char ch : name) out.push_back((ch >= 'A' && ch <= 'Z') ? (char)(ch + 32) : ch);
        return out;
    }
    for (char32_t c : u) EncodeUtf8(FoldChar(c), out);
    return out;
}

std::string NormalizeName(std::string_view raw)
{
    std::string out;
    out.reserve(raw.size());
    bool pending_space = false;
    for (char ch : raw) {
        if (ch == ' ') { pending_space = !out.empty(); continue; }
        if (pending_space) out.push_back(' ');
        pending_space = false;
        out.push_back(ch);
    }
    return out;
}

NameError ValidateName(std::string_view raw)
{
    const std::string n = NormalizeName(raw);
    if (n.empty()) return NameError::Empty;
    std::u32string u;
    if (!DecodeUtf8(n, u)) return NameError::BadChar;
    for (char32_t c : u)
        if (!IsNameChar(c)) return NameError::BadChar;
    if (u.size() > kNameMaxChars) return NameError::TooLong;
    return NameError::None;
}

// ---- ids -------------------------------------------------------------------------------------------------------------------------------

bool IsValidId(std::string_view id)
{
    if (id.size() != 32) return false;
    for (char c : id)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    return true;
}

std::string NewId()
{
    static std::random_device rd;   // the system's secure source (rand_s on Windows, /dev/urandom elsewhere)
    std::string out;
    char b[12];
    for (int i = 0; i < 4; ++i) {
        std::snprintf(b, sizeof b, "%08x", (unsigned)rd());
        out += b;
    }
    return out;
}

// ---- profile.json ----------------------------------------------------------------------------------------------------------------------

static bool ValidOnlineKey(std::string_view k)
{
    if (k.size() > kOnlineKeyMax) return false;
    for (char c : k)
        if ((uint8_t)c < 0x21 || (uint8_t)c > 0x7E) return false;
    return true;
}

static bool ValidFavourites(const std::vector<uint16_t>& f)
{
    if (f.size() > kMaxFavourites) return false;
    for (size_t i = 0; i < f.size(); ++i)
        for (size_t k = i + 1; k < f.size(); ++k)
            if (f[i] == f[k]) return false;
    return true;
}

std::string Serialize(const Profile& p)
{
    ojson j;
    j["v"] = kSchemaVersion;
    j["id"] = p.id;
    j["name"] = p.name;
    j["portrait"] = p.portrait;
    j["favourites"] = p.favourites;
    j["created"] = p.created;
    j["renamed"] = p.renamed;
    j["online_public_key"] = p.online_public_key;
    return j.dump(2, ' ', false, json::error_handler_t::replace) + "\n";
}

// An integer field in [lo, hi]. Missing: ok when !required (out untouched).
static bool GetInt(const json& j, const char* key, int64_t lo, int64_t hi, bool required, int64_t& out)
{
    const auto it = j.find(key);
    if (it == j.end()) return !required;
    if (!it->is_number_integer()) return false;
    int64_t v;
    if (it->is_number_unsigned()) {
        const uint64_t u = it->get<uint64_t>();
        if (u > (uint64_t)INT64_MAX) return false;
        v = (int64_t)u;
    } else {
        v = it->get<int64_t>();
    }
    if (v < lo || v > hi) return false;
    out = v;
    return true;
}

static bool GetString(const json& j, const char* key, bool required, std::string& out)
{
    const auto it = j.find(key);
    if (it == j.end()) return !required;
    if (!it->is_string()) return false;
    out = it->get<std::string>();
    return true;
}

static bool GetFavourites(const json& j, std::vector<uint16_t>& out)
{
    const auto it = j.find("favourites");
    if (it == j.end()) return true;
    if (!it->is_array() || it->size() > kMaxFavourites) return false;
    std::vector<uint16_t> f;
    for (const auto& x : *it) {
        if (!x.is_number_integer()) return false;
        if (x.is_number_unsigned() ? x.get<uint64_t>() > 0xFFFF : (x.get<int64_t>() < 0 || x.get<int64_t>() > 0xFFFF)) return false;
        f.push_back((uint16_t)x.get<int64_t>());
    }
    if (!ValidFavourites(f)) return false;
    out = std::move(f);
    return true;
}

// Migrations: one step per version, v(n) -> v(n+1), on the parsed JSON. v1 is the first schema, so there are no steps yet; a v2 adds
// "case 1: ...; [[fallthrough]];" here. false = the file cannot be migrated (Damaged).
static bool Migrate(json& j, int64_t from)
{
    for (int64_t v = from; v < kSchemaVersion; ++v) {
        switch (v) {
        default: return false;
        }
    }
    j["v"] = kSchemaVersion;
    return true;
}

Entry ParseProfile(std::string_view text, std::string_view folder_id)
{
    Entry e;
    e.profile.id = std::string(folder_id);
    e.state = EntryState::Damaged;
    if (text.size() > kProfileFileMax) { e.detail = "file too large"; return e; }
    json j = json::parse(text.begin(), text.end(), nullptr, false);
    if (j.is_discarded()) { e.detail = "not valid JSON"; return e; }
    if (!j.is_object()) { e.detail = "not a JSON object"; return e; }
    int64_t v = 0;
    if (!GetInt(j, "v", 1, INT32_MAX, true, v)) { e.detail = "no valid version"; return e; }
    e.file_version = (int)v;
    e.profile.schema = (int)v;

    if (v > kSchemaVersion) {   // a newer build's file: read what we can for display, never write it
        e.state = EntryState::FutureVersion;
        e.detail = "schema version " + std::to_string(v) + " is newer than " + std::to_string(kSchemaVersion);
        std::string name;
        if (GetString(j, "name", false, name) && ValidateName(name) == NameError::None) e.profile.name = NormalizeName(name);
        int64_t x = 0;
        if (GetInt(j, "created", 0, INT64_MAX, true, x)) e.profile.created = x;
        if (GetInt(j, "renamed", 0, INT64_MAX, true, x)) e.profile.renamed = x;
        if (GetInt(j, "portrait", 0, 0xFFFF, true, x)) e.profile.portrait = (uint16_t)x;
        GetFavourites(j, e.profile.favourites);
        return e;
    }
    if (!Migrate(j, v)) { e.detail = "cannot migrate from version " + std::to_string(v); return e; }

    std::string id, name, key;
    if (!GetString(j, "id", true, id) || id != folder_id) { e.detail = "id does not match its folder"; return e; }
    if (!GetString(j, "name", true, name) || ValidateName(name) != NameError::None || NormalizeName(name) != name) {
        e.detail = "bad name";
        return e;
    }
    int64_t created = 0, renamed = 0, portrait = 0;
    if (!GetInt(j, "created", 0, INT64_MAX, true, created)) { e.detail = "bad created time"; return e; }
    if (!GetInt(j, "renamed", 0, INT64_MAX, false, renamed)) { e.detail = "bad renamed time"; return e; }
    if (!GetInt(j, "portrait", 0, 0xFFFF, false, portrait)) { e.detail = "bad portrait"; return e; }
    std::vector<uint16_t> fav;
    if (!GetFavourites(j, fav)) { e.detail = "bad favourites"; return e; }
    if (!GetString(j, "online_public_key", false, key) || !ValidOnlineKey(key)) { e.detail = "bad online key"; return e; }

    e.profile.name = name;
    e.profile.created = created;
    e.profile.renamed = renamed;
    e.profile.portrait = (uint16_t)portrait;
    e.profile.favourites = std::move(fav);
    e.profile.online_public_key = key;
    e.profile.schema = kSchemaVersion;
    e.state = EntryState::Ok;
    e.detail.clear();
    return e;
}

// ---- atomic write ----------------------------------------------------------------------------------------------------------------------

static std::atomic<Testing::WriteFault> g_fault{Testing::WriteFault::None};

void Testing::SetWriteFault(WriteFault f) { g_fault.store(f); }

static bool Fault(Testing::WriteFault stage) { return g_fault.load() == stage; }

bool WriteFileAtomic(const fs::path& path, std::string_view data)
{
    static std::atomic<unsigned> counter{0};
#ifdef _WIN32
    const unsigned long pid = (unsigned long)GetCurrentProcessId();
#else
    const unsigned long pid = (unsigned long)getpid();
#endif
    fs::path tmp = path;
    tmp += ".tmp" + std::to_string(pid) + "-" + std::to_string(counter++);

    if (Fault(Testing::WriteFault::Open)) return false;
#ifdef _WIN32
    std::FILE* f = _wfopen(tmp.c_str(), L"wb");
#else
    std::FILE* f = std::fopen(tmp.c_str(), "wb");
#endif
    if (!f) return false;
    bool ok = std::fwrite(data.data(), 1, data.size(), f) == data.size() && !Fault(Testing::WriteFault::Write);
    ok = ok && std::fflush(f) == 0 && !Fault(Testing::WriteFault::Flush);
#ifdef _WIN32
    ok = ok && _commit(_fileno(f)) == 0 && !Fault(Testing::WriteFault::Commit);   // data on the disk before the replace
#else
    ok = ok && fsync(fileno(f)) == 0 && !Fault(Testing::WriteFault::Commit);
#endif
    ok = (std::fclose(f) == 0) && !Fault(Testing::WriteFault::Close) && ok;
    ok = ok && !Fault(Testing::WriteFault::Replace);
#ifdef _WIN32
    ok = ok && MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    ok = ok && std::rename(tmp.c_str(), path.c_str()) == 0;
    if (ok) {   // the rename itself on the disk
        const fs::path dir = path.has_parent_path() ? path.parent_path() : fs::path(".");
        const int fd = ::open(dir.c_str(), O_RDONLY);
        if (fd >= 0) { (void)fsync(fd); ::close(fd); }
    }
#endif
    if (!ok) {
        std::error_code ec;
        fs::remove(tmp, ec);
    }
    return ok;
}

// ---- store -----------------------------------------------------------------------------------------------------------------------------

// A folder name as ASCII, or nullopt (Windows names are wide; nothing that is not ASCII can be an id).
static std::optional<std::string> AsciiName(const fs::path& p)
{
    std::string out;
    for (auto c : p.native()) {
        if ((unsigned)c > 0x7F) return std::nullopt;
        out.push_back((char)c);
    }
    return out;
}

static bool ReadSmallFile(const fs::path& p, size_t max, std::string& out, bool& too_large)
{
    too_large = false;
    std::error_code ec;
    const auto size = fs::file_size(p, ec);
    if (ec) return false;
    if (size > max) { too_large = true; return false; }
    std::ifstream in(p, std::ios::binary);
    if (!in) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    if (in.bad()) return false;
    out = ss.str();
    return true;
}

Store::Store(fs::path root) : root_(std::move(root)) {}

fs::path Store::ProfilesDir() const { return root_ / kProfilesDir; }

fs::path Store::ProfileDir(std::string_view id) const
{
    if (!IsValidId(id)) return {};
    return ProfilesDir() / std::string(id);
}

void Store::SetClock(Clock c) { clock_ = std::move(c); }

int64_t Store::Now() const
{
    if (clock_) return clock_();
    return (int64_t)std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

std::optional<Entry> Store::Load(std::string_view id) const
{
    const fs::path dir = ProfileDir(id);
    std::error_code ec;
    if (dir.empty() || !fs::is_directory(dir, ec)) return std::nullopt;
    const fs::path file = dir / kProfileFile;
    std::string text;
    bool too_large = false;
    if (!fs::exists(file, ec)) {
        Entry e;
        e.profile.id = std::string(id);
        e.detail = "profile.json missing";
        return e;
    }
    if (!ReadSmallFile(file, kProfileFileMax, text, too_large)) {
        Entry e;
        e.profile.id = std::string(id);
        e.detail = too_large ? "file too large" : "cannot read profile.json";
        return e;
    }
    return ParseProfile(text, id);
}

std::vector<Entry> Store::List()
{
    std::vector<Entry> out;
    std::error_code ec;
    for (fs::directory_iterator it(ProfilesDir(), ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code ec2;
        if (!it->is_directory(ec2)) continue;
        const auto name = AsciiName(it->path().filename());
        if (!name || !IsValidId(*name)) continue;   // ".removed", temp or foreign folders
        if (auto e = Load(*name)) out.push_back(std::move(*e));
    }
    std::sort(out.begin(), out.end(), [](const Entry& a, const Entry& b) {
        const bool da = a.state == EntryState::Damaged, db = b.state == EntryState::Damaged;
        if (da != db) return db;
        if (da) return a.profile.id < b.profile.id;
        if (a.profile.created != b.profile.created) return a.profile.created < b.profile.created;
        const std::string fa = FoldName(a.profile.name), fb = FoldName(b.profile.name);
        if (fa != fb) return fa < fb;
        return a.profile.id < b.profile.id;
    });
    folded_names_.clear();
    for (const auto& e : out)
        if (e.state != EntryState::Damaged && !e.profile.name.empty()) folded_names_[e.profile.id] = FoldName(e.profile.name);
    view_valid_ = true;
    return out;
}

void Store::Refresh() { (void)List(); }

void Store::EnsureView()
{
    if (!view_valid_) Refresh();
}

NameError Store::CheckName(std::string_view raw, std::string_view except_id)
{
    const NameError e = ValidateName(raw);
    if (e != NameError::None) return e;
    EnsureView();
    const std::string folded = FoldName(NormalizeName(raw));
    for (const auto& [id, f] : folded_names_)
        if (f == folded && id != except_id) return NameError::Duplicate;
    return NameError::None;
}

bool Store::WriteProfile(const Profile& p, int file_version) const
{
    const fs::path dir = ProfileDir(p.id);
    if (dir.empty()) return false;
    const fs::path file = dir / kProfileFile;
    std::error_code ec;
    if (file_version > 0 && file_version < kSchemaVersion && fs::exists(file, ec)) {   // keep the old version's file before migrating it
        const fs::path bak = dir / ("profile.v" + std::to_string(file_version) + ".bak");
        if (!fs::exists(bak, ec)) {
            fs::copy_file(file, bak, fs::copy_options::skip_existing, ec);
            if (ec) return false;
        }
    }
    return WriteFileAtomic(file, Serialize(p));
}

Outcome Store::Create(std::string_view raw_name)
{
    Outcome o;
    o.name = CheckName(raw_name);
    if (o.name != NameError::None) { o.status = Status::BadName; return o; }
    std::error_code ec;
    fs::create_directories(ProfilesDir(), ec);
    if (ec) { o.status = Status::IoError; return o; }

    std::string id;
    for (int tries = 0; tries < 16 && id.empty(); ++tries) {
        const std::string cand = NewId();
        if (fs::create_directory(ProfileDir(cand), ec)) id = cand;
        else if (ec) { o.status = Status::IoError; return o; }
        // else: the folder exists (an id collision, or a removed profile's folder put back): draw again
    }
    if (id.empty()) { o.status = Status::IoError; return o; }

    Profile p;
    p.id = id;
    p.name = NormalizeName(raw_name);
    p.created = Now();
    if (!WriteProfile(p, kSchemaVersion)) {
        fs::remove(ProfileDir(id), ec);   // our own folder, just made and still empty
        o.status = Status::IoError;
        return o;
    }
    folded_names_[id] = FoldName(p.name);
    o.id = id;
    return o;
}

Outcome Store::Modify(std::string_view id, const std::function<Status(Profile&)>& change)
{
    Outcome o;
    o.id = std::string(id);
    const auto e = Load(id);
    if (!e) { o.status = Status::NotFound; return o; }
    if (e->state == EntryState::Damaged) { o.status = Status::Damaged; return o; }
    if (e->state == EntryState::FutureVersion) { o.status = Status::ReadOnly; return o; }
    Profile p = e->profile;
    o.status = change(p);
    if (o.status != Status::Ok) return o;
    if (e->file_version == kSchemaVersion && Serialize(p) == Serialize(e->profile)) return o;   // nothing changed
    if (!WriteProfile(p, e->file_version)) { o.status = Status::IoError; return o; }
    if (view_valid_) folded_names_[p.id] = FoldName(p.name);
    return o;
}

Outcome Store::Rename(std::string_view id, std::string_view raw_name)
{
    NameError ne = NameError::None;
    Outcome o = Modify(id, [&](Profile& p) {
        const std::string n = NormalizeName(raw_name);
        if (n == p.name) return Status::Ok;
        ne = CheckName(raw_name, p.id);
        if (ne != NameError::None) return Status::BadName;
        p.name = n;
        p.renamed = Now();
        return Status::Ok;
    });
    o.name = ne;
    return o;
}

Outcome Store::SetPortrait(std::string_view id, uint16_t portrait)
{
    return Modify(id, [&](Profile& p) {
        p.portrait = portrait;
        return Status::Ok;
    });
}

Outcome Store::SetFavourites(std::string_view id, const std::vector<uint16_t>& fighters)
{
    if (!ValidFavourites(fighters)) { Outcome o; o.status = Status::BadValue; o.id = std::string(id); return o; }
    return Modify(id, [&](Profile& p) {
        p.favourites = fighters;
        return Status::Ok;
    });
}

Outcome Store::SetOnlinePublicKey(std::string_view id, std::string_view key)
{
    if (!ValidOnlineKey(key)) { Outcome o; o.status = Status::BadValue; o.id = std::string(id); return o; }
    return Modify(id, [&](Profile& p) {
        p.online_public_key = std::string(key);
        return Status::Ok;
    });
}

Outcome Store::Remove(std::string_view id)
{
    Outcome o;
    o.id = std::string(id);
    const auto e = Load(id);
    if (!e) { o.status = Status::NotFound; return o; }
    if (e->state == EntryState::FutureVersion) { o.status = Status::ReadOnly; return o; }

    std::error_code ec;
    const fs::path removed = ProfilesDir() / kRemovedDir;
    fs::create_directories(removed, ec);
    if (ec) { o.status = Status::IoError; return o; }
    const std::string base = std::string(id) + "-" + std::to_string(Now());
    fs::path target = removed / base;
    for (int n = 2; fs::exists(target, ec) && n < 1000; ++n) target = removed / (base + "-" + std::to_string(n));
    if (fs::exists(target, ec)) { o.status = Status::IoError; return o; }
    fs::rename(ProfileDir(id), target, ec);
    if (ec) { o.status = Status::IoError; return o; }
    folded_names_.erase(std::string(id));

    // Drop it from the binding table (it would read as Guest anyway).
    const BindingsFile b = ReadBindings();
    if (!b.future && std::find(b.pads.begin(), b.pads.end(), std::string(id)) != b.pads.end()) {
        auto pads = b.pads;
        for (auto& s : pads)
            if (s == id) s.clear();
        WriteBindings(pads);
    }
    return o;
}

// ---- bindings --------------------------------------------------------------------------------------------------------------------------

Store::BindingsFile Store::ReadBindings() const
{
    BindingsFile b;
    std::string text;
    bool too_large = false;
    if (!ReadSmallFile(root_ / kBindingsFile, kProfileFileMax, text, too_large)) return b;
    json j = json::parse(text, nullptr, false);
    if (j.is_discarded() || !j.is_object()) return b;
    int64_t v = 0;
    if (!GetInt(j, "v", 1, INT32_MAX, true, v)) return b;
    b.future = v > kBindingsVersion;
    const auto it = j.find("pads");
    if (it == j.end() || !it->is_array()) return b;
    for (size_t i = 0; i < it->size() && i < (size_t)kPadCount; ++i) {
        const auto& x = (*it)[i];
        if (x.is_string() && IsValidId(x.get<std::string>())) b.pads[i] = x.get<std::string>();
    }
    return b;
}

bool Store::WriteBindings(const std::array<std::string, kPadCount>& pads) const
{
    std::error_code ec;
    fs::create_directories(root_, ec);
    if (ec) return false;
    ojson j;
    j["v"] = kBindingsVersion;
    j["pads"] = ojson::array();
    for (const auto& s : pads) j["pads"].push_back(s);
    return WriteFileAtomic(root_ / kBindingsFile, j.dump(2) + "\n");
}

std::string Store::Binding(int pad) const
{
    if (pad < 1 || pad > kPadCount) return {};
    const std::string raw = ReadBindings().pads[pad - 1];
    if (raw.empty()) return {};
    const auto e = Load(raw);
    return (e && e->state == EntryState::Ok) ? raw : std::string();
}

std::array<std::string, kPadCount> Store::Bindings() const
{
    std::array<std::string, kPadCount> out;
    const BindingsFile b = ReadBindings();
    for (int i = 0; i < kPadCount; ++i) {
        if (b.pads[i].empty()) continue;
        const auto e = Load(b.pads[i]);
        if (e && e->state == EntryState::Ok) out[i] = b.pads[i];
    }
    return out;
}

Outcome Store::Bind(int pad, std::string_view id)
{
    Outcome o;
    o.id = std::string(id);
    if (pad < 1 || pad > kPadCount) { o.status = Status::BadPad; return o; }
    if (!id.empty()) {
        const auto e = Load(id);
        if (!e) { o.status = Status::NotFound; return o; }
        if (e->state == EntryState::Damaged) { o.status = Status::Damaged; return o; }
        if (e->state == EntryState::FutureVersion) { o.status = Status::ReadOnly; return o; }
    }
    const BindingsFile b = ReadBindings();
    if (b.future) { o.status = Status::ReadOnly; return o; }
    std::array<std::string, kPadCount> pads = Bindings();
    for (auto& s : pads)
        if (!id.empty() && s == id) s.clear();
    pads[pad - 1] = std::string(id);
    std::error_code ec;
    if (pads == b.pads && fs::exists(root_ / kBindingsFile, ec)) return o;   // unchanged
    if (!WriteBindings(pads)) o.status = Status::IoError;
    return o;
}

} // namespace JStars::Profile
