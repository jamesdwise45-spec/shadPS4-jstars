// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// profile_store_test.cpp -- host test of src/jstars/profile/profile_store.{h,cpp}: name rules, create / list / rename / remove, pad bindings
// and their Guest fallback, atomic writes under injected failures, damaged and newer-version files, id uniqueness over 10,000 creates and
// a 200-profile stress. Usage: profile_store_test <scratch dir> (everything is written under it).

#include "jstars/profile/profile_store.h"

#include <chrono>
#include <cstdio>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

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

static int CountTemps(const fs::path& dir)
{
    int n = 0;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
        if (it->path().filename().string().find(".tmp") != std::string::npos) ++n;
    return n;
}

static std::string Repeat(const std::string& s, int n)
{
    std::string out;
    for (int i = 0; i < n; ++i) out += s;
    return out;
}

// ---- names -------------------------------------------------------------------------------------------------------------------------

static void TestNames()
{
    CHECK(NormalizeName("  Goku   Son  ") == "Goku Son");
    CHECK(NormalizeName("a  b   c") == "a b c");
    CHECK(NormalizeName("   ").empty());

    CHECK(ValidateName("") == NameError::Empty);
    CHECK(ValidateName("     ") == NameError::Empty);
    CHECK(ValidateName("A") == NameError::None);
    CHECK(ValidateName(std::string(16, 'x')) == NameError::None);
    CHECK(ValidateName(std::string(17, 'x')) == NameError::TooLong);
    CHECK(ValidateName("  " + std::string(16, 'x') + "   ") == NameError::None);   // trimming happens before the count
    CHECK(ValidateName("a" + std::string(14, ' ') + "b") == NameError::None);       // collapses to "a b"

    // UTF-8: code points are counted, not bytes
    const std::string e_acute = "\xC3\xA9";   // U+00E9
    CHECK(ValidateName(Repeat(e_acute, 16)) == NameError::None);
    CHECK(Repeat(e_acute, 16).size() == 32);
    CHECK(ValidateName(Repeat(e_acute, 17)) == NameError::TooLong);
    CHECK(CountCodePoints("Zo\xC3\xAB") == 3);
    CHECK(CountCodePoints("\xC3") == SIZE_MAX);
    CHECK(ValidateName("Zo\xC3\xAB") == NameError::None);                         // Zoe with diaeresis
    CHECK(ValidateName("\xC5\x81ukasz") == NameError::None);                      // L with stroke (Latin Extended-A)
    CHECK(ValidateName("\xC3\x9Cnal-\xC3\x87" "elik") == NameError::None);
    CHECK(ValidateName("O'Neil!?._-x") == NameError::None);
    CHECK(ValidateName("Stra\xC3\x9F" "e") == NameError::None);                    // sharp s

    CHECK(ValidateName("a\tb") == NameError::BadChar);
    CHECK(ValidateName("a@b") == NameError::BadChar);
    CHECK(ValidateName("a/b") == NameError::BadChar);
    CHECK(ValidateName("a\\b") == NameError::BadChar);
    CHECK(ValidateName("a\"b") == NameError::BadChar);
    CHECK(ValidateName("a\nb") == NameError::BadChar);
    CHECK(ValidateName("\xC3\x97") == NameError::BadChar);                        // multiplication sign
    CHECK(ValidateName("\xC3\xB7") == NameError::BadChar);                        // division sign
    CHECK(ValidateName("a\xC2\xA0" "b") == NameError::BadChar);                    // no-break space
    CHECK(ValidateName("\xF0\x9F\x98\x80") == NameError::BadChar);                // emoji
    CHECK(ValidateName("\xE3\x81\x82") == NameError::BadChar);                    // kana (not in the allowed set)
    CHECK(ValidateName("\xC3") == NameError::BadChar);                            // truncated
    CHECK(ValidateName("\xC0\xAF") == NameError::BadChar);                        // overlong
    CHECK(ValidateName("\xED\xA0\x80") == NameError::BadChar);                    // surrogate
    CHECK(ValidateName("\xF4\x90\x80\x80") == NameError::BadChar);                // above U+10FFFF
    CHECK(ValidateName("e\xCC\x81") == NameError::BadChar);                       // combining accent (decomposed form)
    CHECK(ValidateName(std::string("a\0b", 3)) == NameError::BadChar);
    CHECK(ValidateName(std::string(17, 'x') + "@") == NameError::BadChar);        // BadChar is reported before TooLong

    CHECK(FoldName("ALICE") == FoldName("alice"));
    CHECK(FoldName("\xC3\x89" "COLE") == FoldName("\xC3\xA9" "cole"));             // E acute
    CHECK(FoldName("\xC5\x81\xC3\x93" "D\xC5\xB9") == FoldName("\xC5\x82\xC3\xB3" "d\xC5\xBA"));   // Lodz with accents
    CHECK(FoldName("\xC5\xB8") == FoldName("\xC3\xBF"));                         // Y diaeresis
    CHECK(FoldName("\xC4\xBD") == FoldName("\xC4\xBE"));                         // L caron (odd/even range)
    CHECK(FoldName("Bob") != FoldName("Rob"));

    CHECK(IsValidId("0123456789abcdef0123456789abcdef"));
    CHECK(!IsValidId("0123456789ABCDEF0123456789abcdef"));
    CHECK(!IsValidId("0123456789abcdef0123456789abcde"));
    CHECK(!IsValidId(".."));
    CHECK(!IsValidId(""));
    CHECK(IsValidId(NewId()));
    CHECK(NewId() != NewId());
    CHECK(std::string(ToString(NameError::Duplicate)) == "Duplicate");
}

// ---- create / list / rename / remove -----------------------------------------------------------------------------------------------

static void TestBasics(const fs::path& root)
{
    Store st(root);
    int64_t t = 1700000000;
    st.SetClock([&] { return t; });

    CHECK(st.List().empty());
    CHECK(st.Bindings() == (std::array<std::string, kPadCount>{}));
    CHECK(!fs::exists(root));   // nothing is written by reading

    Outcome a = st.Create("  Alice  ");
    CHECK(a && IsValidId(a.id));
    t += 10;
    Outcome b = st.Create("Bob");
    CHECK(b && b.id != a.id);
    t -= 5;
    Outcome c = st.Create("\xC3\x89lodie");   // created between Alice and Bob
    CHECK(c);
    t += 100;

    Outcome d = st.Create("alice");
    CHECK(d.status == Status::BadName && d.name == NameError::Duplicate && d.id.empty());
    CHECK(st.Create(" ALICE ").name == NameError::Duplicate);
    CHECK(st.Create("\xC3\xA9LODIE").name == NameError::Duplicate);
    CHECK(st.Create("").name == NameError::Empty);
    CHECK(st.Create(std::string(17, 'z')).name == NameError::TooLong);
    CHECK(st.Create("x<y").name == NameError::BadChar);

    auto list = st.List();
    CHECK(list.size() == 3);
    if (list.size() == 3) {
        CHECK(list[0].profile.id == a.id && list[0].profile.name == "Alice");
        CHECK(list[1].profile.id == c.id);
        CHECK(list[2].profile.id == b.id);
        CHECK(list[0].state == EntryState::Ok && list[0].profile.created == 1700000000 && list[0].profile.renamed == 0);
        CHECK(list[0].profile.portrait == 0 && list[0].profile.favourites.empty() && list[0].profile.online_public_key.empty());
        CHECK(list[0].profile.schema == kSchemaVersion);
    }
    CHECK(fs::is_regular_file(root / "profiles" / a.id / "profile.json"));

    // rename
    Outcome r = st.Rename(a.id, "Alicia");
    CHECK(r && r.id == a.id);
    auto la = st.Load(a.id);
    CHECK(la && la->profile.name == "Alicia" && la->profile.created == 1700000000 && la->profile.renamed == t);
    CHECK(st.Rename(a.id, "bob").name == NameError::Duplicate);
    CHECK(st.Rename(a.id, "ALICIA"));   // recasing its own name is fine
    CHECK(st.Load(a.id)->profile.name == "ALICIA");
    const std::string before = ReadAll(root / "profiles" / a.id / "profile.json");
    t += 50;
    CHECK(st.Rename(a.id, "  ALICIA "));   // same name: no write
    CHECK(ReadAll(root / "profiles" / a.id / "profile.json") == before);
    CHECK(st.Create("Alice"));   // the old name is free again
    CHECK(st.Rename(a.id, "").name == NameError::Empty);
    CHECK(st.Rename("0123456789abcdef0123456789abcdef", "Zed").status == Status::NotFound);
    CHECK(st.Rename("../../etc", "Zed").status == Status::NotFound);

    // portrait and favourites
    CHECK(st.SetPortrait(b.id, 273));
    CHECK(st.SetFavourites(b.id, { 5, 12, 40 }));
    CHECK(st.SetFavourites(b.id, { 1, 2, 3, 4 }).status == Status::BadValue);
    CHECK(st.SetFavourites(b.id, { 7, 7 }).status == Status::BadValue);
    CHECK(st.SetOnlinePublicKey(b.id, "ed25519:AbCd+/=="));
    CHECK(st.SetOnlinePublicKey(b.id, "has space").status == Status::BadValue);
    CHECK(st.SetOnlinePublicKey(b.id, std::string(kOnlineKeyMax + 1, 'k')).status == Status::BadValue);
    auto lb = st.Load(b.id);
    CHECK(lb && lb->profile.portrait == 273 && lb->profile.favourites == (std::vector<uint16_t>{ 5, 12, 40 }));
    CHECK(lb && lb->profile.online_public_key == "ed25519:AbCd+/==");
    CHECK(st.SetFavourites(b.id, {}));
    CHECK(st.Load(b.id)->profile.favourites.empty());

    // remove: moved, never deleted
    t = 1800000000;
    CHECK(st.Bind(3, b.id));
    CHECK(st.Binding(3) == b.id);
    Outcome rm = st.Remove(b.id);
    CHECK(rm);
    CHECK(!fs::exists(root / "profiles" / b.id));
    const fs::path moved = root / "profiles" / ".removed" / (b.id + "-1800000000");
    CHECK(fs::is_regular_file(moved / "profile.json"));
    CHECK(ReadAll(moved / "profile.json").find("\"Bob\"") != std::string::npos);
    CHECK(st.Binding(3).empty());   // falls back to Guest
    CHECK(!st.Load(b.id));
    CHECK(st.Remove(b.id).status == Status::NotFound);
    CHECK(st.List().size() == 3);   // Alicia, Elodie, Alice; .removed is not listed
    CHECK(st.Create("BOB"));       // the removed name is free

    // removing twice in the same second never overwrites an earlier removal
    Outcome e1 = st.Create("Twin");
    CHECK(st.Remove(e1.id));
    fs::create_directories(root / "profiles" / e1.id);
    WriteAll(root / "profiles" / e1.id / "profile.json", "{}");
    CHECK(st.Remove(e1.id));
    CHECK(fs::exists(root / "profiles" / ".removed" / (e1.id + "-1800000000")));
    CHECK(fs::exists(root / "profiles" / ".removed" / (e1.id + "-1800000000-2")));

    // foreign folders and files are ignored
    fs::create_directories(root / "profiles" / "not-an-id");
    WriteAll(root / "profiles" / "stray.txt", "x");
    CHECK(st.List().size() == 4);
    CHECK(CountTemps(root) == 0);
}

// ---- bindings ----------------------------------------------------------------------------------------------------------------------

static void TestBindings(const fs::path& root)
{
    Store st(root);
    const std::string p1 = st.Create("One").id, p2 = st.Create("Two").id;
    CHECK(!p1.empty() && !p2.empty());

    CHECK(st.Binding(1).empty() && st.Binding(4).empty());
    CHECK(st.Bind(0, p1).status == Status::BadPad);
    CHECK(st.Bind(5, p1).status == Status::BadPad);
    CHECK(st.Binding(0).empty() && st.Binding(5).empty());
    CHECK(st.Bind(1, "0123456789abcdef0123456789abcdef").status == Status::NotFound);
    CHECK(st.Bind(1, "..").status == Status::NotFound);

    CHECK(st.Bind(1, p1));
    CHECK(st.Bind(2, p2));
    CHECK(st.Binding(1) == p1 && st.Binding(2) == p2);
    CHECK(st.Bind(4, p1));   // a profile is on one pad at a time
    CHECK(st.Binding(1).empty() && st.Binding(4) == p1);
    CHECK(st.Bind(4, ""));   // Guest
    CHECK(st.Binding(4).empty());
    CHECK(st.Bind(1, p1));

    // persisted
    Store again(root);
    CHECK(again.Binding(1) == p1 && again.Binding(2) == p2);

    // a stale id in the file (folder gone) reads as Guest
    WriteAll(root / "bindings.json", "{\"v\":1,\"pads\":[\"" + p1 + "\",\"ffffffffffffffffffffffffffffffff\",\"junk\",42]}");
    CHECK(st.Binding(1) == p1 && st.Binding(2).empty() && st.Binding(3).empty() && st.Binding(4).empty());

    // a damaged profile reads as Guest and cannot be bound
    WriteAll(root / "profiles" / p2 / "profile.json", "{ not json");
    WriteAll(root / "bindings.json", "{\"v\":1,\"pads\":[\"" + p1 + "\",\"" + p2 + "\",\"\",\"\"]}");
    CHECK(st.Binding(2).empty());
    CHECK(st.Bind(3, p2).status == Status::Damaged);

    // a damaged bindings.json reads as all Guest; the next Bind replaces it
    WriteAll(root / "bindings.json", "\x01garbage");
    CHECK(st.Bindings() == (std::array<std::string, kPadCount>{}));
    CHECK(st.Bind(1, p1));
    CHECK(st.Binding(1) == p1);

    // a newer build's bindings.json is read but never written
    const std::string future = "{\"v\":9,\"pads\":[\"" + p1 + "\",\"\",\"\",\"\"],\"extra\":true}";
    WriteAll(root / "bindings.json", future);
    CHECK(st.Binding(1) == p1);
    CHECK(st.Bind(2, "").status == Status::ReadOnly);
    CHECK(ReadAll(root / "bindings.json") == future);
    fs::remove(root / "bindings.json");
    CHECK(st.Binding(1).empty());

    // Guest is not a profile
    CHECK(!st.Load(""));
    CHECK(st.Remove("").status == Status::NotFound);
    CHECK(st.Rename("", "Guest").status == Status::NotFound);
}

// ---- atomic writes -----------------------------------------------------------------------------------------------------------------

static void TestAtomic(const fs::path& root)
{
    using Testing::WriteFault;
    Store st(root);
    const std::string id = st.Create("Keeper").id;
    CHECK(!id.empty());
    CHECK(st.SetPortrait(id, 11));
    const fs::path file = root / "profiles" / id / "profile.json";
    const std::string good = ReadAll(file);

    uint16_t portrait = 100;
    for (WriteFault f : { WriteFault::Open, WriteFault::Write, WriteFault::Flush, WriteFault::Commit, WriteFault::Close, WriteFault::Replace }) {
        Testing::SetWriteFault(f);
        CHECK(st.SetPortrait(id, portrait++).status == Status::IoError);
        CHECK(st.Rename(id, "Changed").status == Status::IoError);
        Testing::SetWriteFault(WriteFault::None);
        CHECK(ReadAll(file) == good);
        CHECK(CountTemps(root) == 0);
        CHECK(st.Load(id)->profile.portrait == 11 && st.Load(id)->profile.name == "Keeper");
    }

    // a failed Create leaves no folder behind
    const size_t n = st.List().size();
    Testing::SetWriteFault(WriteFault::Replace);
    CHECK(st.Create("Ghost Write").status == Status::IoError);
    Testing::SetWriteFault(WriteFault::None);
    CHECK(st.List().size() == n);
    CHECK(st.CheckName("Ghost Write") == NameError::None);

    // a failed bindings write keeps the old file
    CHECK(st.Bind(1, id));
    const std::string bind_good = ReadAll(root / "bindings.json");
    Testing::SetWriteFault(WriteFault::Commit);
    CHECK(st.Bind(1, "").status == Status::IoError);
    Testing::SetWriteFault(WriteFault::None);
    CHECK(ReadAll(root / "bindings.json") == bind_good && st.Binding(1) == id);

    // direct
    const fs::path plain = root / "plain.txt";
    CHECK(WriteFileAtomic(plain, "first"));
    CHECK(WriteFileAtomic(plain, "second"));
    CHECK(ReadAll(plain) == "second");
    Testing::SetWriteFault(WriteFault::Flush);
    CHECK(!WriteFileAtomic(plain, "third"));
    Testing::SetWriteFault(WriteFault::None);
    CHECK(ReadAll(plain) == "second");
    CHECK(!WriteFileAtomic(root / "no_such_dir" / "x.txt", "y"));
    CHECK(CountTemps(root) == 0);

#ifdef _WIN32
    // a real failure: the replace is refused on a read-only target
    const std::wstring w = file.wstring();
    CHECK(SetFileAttributesW(w.c_str(), FILE_ATTRIBUTE_READONLY) != 0);
    CHECK(st.SetPortrait(id, 222).status == Status::IoError);
    CHECK(ReadAll(file) == good);
    CHECK(CountTemps(root) == 0);
    SetFileAttributesW(w.c_str(), FILE_ATTRIBUTE_NORMAL);
    CHECK(st.SetPortrait(id, 222));
    CHECK(st.Load(id)->profile.portrait == 222);
#endif
}

// ---- damaged and newer files -------------------------------------------------------------------------------------------------------

static void TestDamagedAndFuture(const fs::path& root)
{
    Store st(root);
    int64_t t = 1700000000;
    st.SetClock([&] { return t++; });
    const std::string ok_id = st.Create("Fine").id;

    const std::string bad = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa1";
    const std::string garbage = "{\"v\":1,\"id\":\"" + bad + "\",\"name\":\"Tru";   // torn write
    WriteAll(root / "profiles" / bad / "profile.json", garbage);

    const std::string missing = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa2";
    fs::create_directories(root / "profiles" / missing);

    const std::string wrong = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa3";   // id field does not match the folder
    const std::string wrong_text = "{\"v\":1,\"id\":\"" + ok_id + "\",\"name\":\"Copy\",\"created\":5}";
    WriteAll(root / "profiles" / wrong / "profile.json", wrong_text);

    const std::string badname = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa4";
    WriteAll(root / "profiles" / badname / "profile.json", "{\"v\":1,\"id\":\"" + badname + "\",\"name\":\"a<b>\",\"created\":5}");

    const std::string badfav = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa5";
    WriteAll(root / "profiles" / badfav / "profile.json",
             "{\"v\":1,\"id\":\"" + badfav + "\",\"name\":\"Fav\",\"created\":5,\"favourites\":[1,2,3,4]}");

    const std::string nover = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa6";
    WriteAll(root / "profiles" / nover / "profile.json", "{\"id\":\"" + nover + "\",\"name\":\"Old\",\"created\":5}");

    const std::string big = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa7";
    WriteAll(root / "profiles" / big / "profile.json", std::string(kProfileFileMax + 1, ' '));

    const std::string fut = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb1";
    const std::string fut_text = "{\"v\":2,\"id\":\"" + fut + "\",\"name\":\"Futura\",\"created\":3,\"portrait\":9,\"new_thing\":[1,2]}";
    WriteAll(root / "profiles" / fut / "profile.json", fut_text);

    // a v1 file with only the required fields loads (defaults for the rest)
    const std::string minimal = "ccccccccccccccccccccccccccccccc1";
    WriteAll(root / "profiles" / minimal / "profile.json", "{\"v\":1,\"id\":\"" + minimal + "\",\"name\":\"Mini\",\"created\":4}");

    auto list = st.List();
    CHECK(list.size() == 10);
    int damaged = 0, future = 0, ok = 0;
    for (const auto& e : list) {
        if (e.state == EntryState::Damaged) ++damaged;
        if (e.state == EntryState::FutureVersion) ++future;
        if (e.state == EntryState::Ok) ++ok;
        CHECK(IsValidId(e.profile.id));
        CHECK(!e.Usable() || e.detail.empty());
    }
    CHECK(damaged == 7 && future == 1 && ok == 2);
    if (list.size() == 10) {
        CHECK(list[0].profile.id == fut);       // created 3
        CHECK(list[1].profile.id == minimal);   // created 4
        CHECK(list[2].profile.id == ok_id);
        for (size_t i = 3; i < 10; ++i) CHECK(list[i].state == EntryState::Damaged);
        CHECK(list[3].profile.id == bad && !list[3].detail.empty());   // damaged last, by id
    }

    // a damaged profile is never overwritten
    CHECK(st.Rename(bad, "Repaired").status == Status::Damaged);
    CHECK(st.SetPortrait(bad, 1).status == Status::Damaged);
    CHECK(st.SetFavourites(wrong, { 1 }).status == Status::Damaged);
    CHECK(ReadAll(root / "profiles" / bad / "profile.json") == garbage);
    CHECK(ReadAll(root / "profiles" / wrong / "profile.json") == wrong_text);
    CHECK(!fs::exists(root / "profiles" / missing / "profile.json"));
    CHECK(st.CheckName("Copy") == NameError::None);   // a damaged file's name is not trusted

    // a newer version is read-only
    auto f = st.Load(fut);
    CHECK(f && f->state == EntryState::FutureVersion && f->file_version == 2 && f->profile.name == "Futura" && f->profile.portrait == 9);
    CHECK(st.Rename(fut, "Other").status == Status::ReadOnly);
    CHECK(st.SetPortrait(fut, 1).status == Status::ReadOnly);
    CHECK(st.SetOnlinePublicKey(fut, "k").status == Status::ReadOnly);
    CHECK(st.Remove(fut).status == Status::ReadOnly);
    CHECK(st.Bind(1, fut).status == Status::ReadOnly);
    CHECK(st.Create("FUTURA").name == NameError::Duplicate);   // its name is still taken
    CHECK(ReadAll(root / "profiles" / fut / "profile.json") == fut_text);

    // the minimal v1 file is written in full on its first change
    CHECK(st.SetPortrait(minimal, 3));
    auto m = st.Load(minimal);
    CHECK(m && m->state == EntryState::Ok && m->profile.portrait == 3 && m->profile.name == "Mini" && m->profile.created == 4);
    CHECK(ReadAll(root / "profiles" / minimal / "profile.json").find("online_public_key") != std::string::npos);

    // a damaged profile can be removed (moved aside, kept)
    CHECK(st.Remove(bad));
    CHECK(!fs::exists(root / "profiles" / bad));
    CHECK(st.List().size() == 9);
    CHECK(CountTemps(root) == 0);

    // round trip of the pure parser
    Profile p;
    p.id = "dddddddddddddddddddddddddddddddd";
    p.name = "Round Trip";
    p.portrait = 65535;
    p.favourites = { 0, 65535, 2 };
    p.created = 1;
    p.renamed = 2;
    p.online_public_key = "abc";
    Entry e = ParseProfile(Serialize(p), p.id);
    CHECK(e.state == EntryState::Ok && e.profile.name == p.name && e.profile.portrait == 65535 && e.profile.favourites == p.favourites);
    CHECK(e.profile.created == 1 && e.profile.renamed == 2 && e.profile.online_public_key == "abc");
    CHECK(ParseProfile("[]", p.id).state == EntryState::Damaged);
    CHECK(ParseProfile("{\"v\":0}", p.id).state == EntryState::Damaged);
    CHECK(ParseProfile("{\"v\":\"1\"}", p.id).state == EntryState::Damaged);
    CHECK(ParseProfile("{\"v\":1.5}", p.id).state == EntryState::Damaged);
    CHECK(ParseProfile("{\"v\":1,\"id\":\"" + p.id + "\",\"name\":\"X\",\"created\":-1}", p.id).state == EntryState::Damaged);
    CHECK(ParseProfile("{\"v\":1,\"id\":\"" + p.id + "\",\"name\":\"X\",\"created\":1,\"portrait\":65536}", p.id).state == EntryState::Damaged);
    CHECK(ParseProfile("{\"v\":1,\"id\":\"" + p.id + "\",\"name\":\" X\",\"created\":1}", p.id).state == EntryState::Damaged);
    CHECK(ParseProfile("{\"v\":1,\"id\":\"" + p.id + "\",\"name\":\"\xC3\",\"created\":1}", p.id).state == EntryState::Damaged);
    CHECK(ParseProfile("{\"v\":99999999999,\"id\":\"x\"}", p.id).state == EntryState::Damaged);
}

// ---- 10,000 creates ----------------------------------------------------------------------------------------------------------------

static void TestIdUniqueness(const fs::path& root)
{
    Store st(root);
    std::set<std::string> ids;
    const auto t0 = std::chrono::steady_clock::now();
    int failed = 0;
    for (int i = 0; i < 10000; ++i) {
        Outcome o = st.Create("P" + std::to_string(i));
        if (!o || !IsValidId(o.id)) ++failed;
        else ids.insert(o.id);
    }
    const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::printf("  10,000 creates: %.1f s\n", s);
    CHECK(failed == 0);
    CHECK(ids.size() == 10000);
    Store fresh(root);
    const auto list = fresh.List();
    CHECK(list.size() == 10000);
    std::set<std::string> listed;
    for (const auto& e : list) listed.insert(e.profile.id);
    CHECK(listed == ids);
    CHECK(fresh.CheckName("p9999") == NameError::Duplicate);

    std::set<std::string> more;
    for (int i = 0; i < 100000; ++i) more.insert(NewId());
    CHECK(more.size() == 100000);
}

// ---- 200 profiles with long names ---------------------------------------------------------------------------------------------------

static void TestStress(const fs::path& root)
{
    Store st(root);
    int64_t t = 1600000000;
    st.SetClock([&] { return t++; });
    // 11 code points of accented letters + '-' + 4 digits = 16 code points (27 bytes)
    const std::string stem = "\xC3\x89\xC3\x80\xC3\x9C\xC3\x87\xC3\x91\xC3\x98\xC3\x85\xC3\x9F\xC5\x82\xC5\x92\xC5\xB8";
    CHECK(CountCodePoints(stem) == 11);
    std::vector<std::string> ids;
    for (int i = 0; i < 200; ++i) {
        char num[8];
        std::snprintf(num, sizeof num, "%04d", i);
        const std::string name = stem + "-" + num;
        CHECK(CountCodePoints(name) == 16);
        Outcome o = st.Create(name);
        CHECK(o);
        ids.push_back(o.id);
        CHECK(st.Create(name + "x").name == NameError::TooLong);
        CHECK(st.Create(FoldName(name)).name == NameError::Duplicate);
    }
    auto list = st.List();
    CHECK(list.size() == 200);
    for (size_t i = 0; i < list.size() && i < ids.size(); ++i) CHECK(list[i].profile.id == ids[i]);

    for (int i = 0; i < 200; ++i) {
        char num[8];
        std::snprintf(num, sizeof num, "%04d", i);
        CHECK(st.Rename(ids[i], std::string("Renamed ") + num + " !?."));   // 16 code points
        CHECK(st.SetFavourites(ids[i], { (uint16_t)i, (uint16_t)(i + 1), (uint16_t)(i + 2) }));
    }
    for (int pad = 1; pad <= kPadCount; ++pad) CHECK(st.Bind(pad, ids[pad - 1]));
    for (int i = 0; i < 200; i += 2) CHECK(st.Remove(ids[i]));
    list = st.List();
    CHECK(list.size() == 100);
    for (const auto& e : list) CHECK(e.state == EntryState::Ok && e.profile.name.rfind("Renamed ", 0) == 0);
    const auto b = st.Bindings();
    CHECK(b[0].empty() && b[1] == ids[1] && b[2].empty() && b[3] == ids[3]);
    size_t removed = 0;
    for (const auto& de : fs::directory_iterator(root / "profiles" / ".removed")) { (void)de; ++removed; }
    CHECK(removed == 100);
    CHECK(CountTemps(root) == 0);
}

int main(int argc, char** argv)
{
    if (argc < 2) {
        std::printf("usage: profile_store_test <scratch dir>\n");
        return 2;
    }
    const fs::path scratch = fs::path(argv[1]) / "profile_store";
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch);

    // a stand-in for data the store must never touch, beside its root
    const fs::path outside = scratch / "outside" / "savedata.bin";
    WriteAll(outside, "SAVE");

    std::printf("names\n");
    TestNames();
    std::printf("basics\n");
    TestBasics(scratch / "basics");
    std::printf("bindings\n");
    TestBindings(scratch / "bindings");
    std::printf("atomic writes\n");
    TestAtomic(scratch / "atomic");
    std::printf("damaged and newer files\n");
    TestDamagedAndFuture(scratch / "damaged");
    std::printf("id uniqueness\n");
    TestIdUniqueness(scratch / "ids");
    std::printf("stress\n");
    TestStress(scratch / "stress");

    CHECK(ReadAll(outside) == "SAVE");
    size_t outside_files = 0;
    for (const auto& de : fs::directory_iterator(scratch / "outside")) { (void)de; ++outside_files; }
    CHECK(outside_files == 1);

    if (!g_failures.empty()) {
        std::printf("profile_store_test: %zu of %d checks failed\n", g_failures.size(), g_checks);
        for (const auto& f : g_failures) std::printf("  %s\n", f.c_str());
        return 1;
    }
    std::printf("%d checks\nprofile_store_test: all passed\n", g_checks);
    fs::remove_all(scratch, ec);
    return 0;
}
