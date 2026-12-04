// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// profile_store.h -- ENHANCEMENT (online menus, profile layer; research ONLINE_MENUS_SPEC 3.1 and 3.5, PROFILE_TRACKING_RESEARCH 1 and 6):
// the local player profiles and the pad -> profile binding table. Pure: the standard library and nlohmann json only, no emulator or game
// calls. Host-tested by src/jstars/profile/tests/profile_store_test.cpp (tools/profile/Test-Profile.ps1).
//
// Layout under the root the caller gives (the fork's per-user folder, user/jstars; never the game's save data):
//   root/profiles/<id>/profile.json        one profile; <id> is 32 lower-case hex digits (128 random bits) and never changes
//   root/profiles/.removed/<id>-<time>/    a removed profile's folder, moved there whole (nothing is ever hard-deleted)
//   root/bindings.json                     pads 1-4 -> profile id, or "" for Guest
// The store only reads and writes inside that root, and only through paths it builds from checked ids.
//
// Every write: a temp file in the same folder, every write checked, flushed, its data on the disk (_commit / fsync), the close checked,
// then one atomic replace (MoveFileExW REPLACE_EXISTING | WRITE_THROUGH on Windows, rename on POSIX). A failed write keeps the old file
// and removes the temp.
//
// Loading never crashes and never rewrites what it cannot read: a profile.json that does not parse or check is listed as Damaged (its id
// from the folder name) and left as it is; one with a schema version above kSchemaVersion is listed as FutureVersion and is read-only
// (every change to it is refused). Older versions are migrated in memory, step by step, and written back only on the next change (the
// old file is first copied to profile.v<N>.bak).
//
// Guest is not a stored profile: it has no id (the empty string), no folder, and records nothing.
//
// Not thread-safe: one Store per root, used from one thread. The duplicate-name check uses the Store's view of the profiles, which List()
// and Refresh() rebuild from the disk (another process writing the same root is seen after that).
#ifndef JSTARS_PROFILE_STORE_H
#define JSTARS_PROFILE_STORE_H

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace JStars::Profile {

constexpr int kSchemaVersion = 1;            // profile.json "v"
constexpr int kBindingsVersion = 1;          // bindings.json "v"
constexpr size_t kNameMaxChars = 16;         // code points, after trimming
constexpr size_t kMaxFavourites = 3;
constexpr int kPadCount = 4;                 // pads are numbered 1..kPadCount
constexpr size_t kOnlineKeyMax = 512;        // bytes of the online public key text
constexpr size_t kProfileFileMax = 64 * 1024; // a larger profile.json is Damaged
constexpr const char* kProfilesDir = "profiles";
constexpr const char* kRemovedDir = ".removed";
constexpr const char* kProfileFile = "profile.json";
constexpr const char* kBindingsFile = "bindings.json";

// ---- names ---------------------------------------------------------------------------------------------------------------------------
// A display name: trimmed of spaces, inner runs of spaces collapsed to one, 1..16 code points of: letters (A-Z, a-z, the Latin-1 letters
// U+00C0-U+00FF except U+00D7 and U+00F7, Latin Extended-A U+0100-U+017F), digits 0-9, space and - _ . ' ! ?
// Only U+0020 counts as a space; tabs, line breaks and other spaces are BadChar. Invalid UTF-8 is BadChar.
enum class NameError : uint8_t { None = 0, Empty, TooLong, BadChar, Duplicate };
const char* ToString(NameError e);

std::string NormalizeName(std::string_view raw);              // trim + collapse spaces; no other change
NameError ValidateName(std::string_view raw);                 // the rules above on NormalizeName(raw), without the duplicate check
std::string FoldName(std::string_view name);                  // case fold for the duplicate check (ASCII, Latin-1, Latin Extended-A)
bool DecodeUtf8(std::string_view s, std::u32string& out);     // strict (no overlongs, surrogates or values above U+10FFFF)
size_t CountCodePoints(std::string_view s);                   // SIZE_MAX for invalid UTF-8
bool IsNameChar(char32_t c);

// ---- ids -----------------------------------------------------------------------------------------------------------------------------
bool IsValidId(std::string_view id);                          // exactly 32 lower-case hex digits
std::string NewId();                                          // 128 random bits from std::random_device, lower-case hex

// ---- the profile ---------------------------------------------------------------------------------------------------------------------
struct Profile {
    std::string id;                          // never changes
    std::string name;                        // display name, normalised
    uint16_t portrait = 0;                   // index into the game's player icons; 0 = default
    std::vector<uint16_t> favourites;        // up to 3 fighter ids, cosmetic only, no repeats
    int64_t created = 0;                     // Unix seconds
    int64_t renamed = 0;                     // Unix seconds of the last rename; 0 = never renamed
    int schema = kSchemaVersion;             // the "v" of the file it was read from (kSchemaVersion after a migration)
    std::string online_public_key;           // empty until the profile first goes online
};

enum class EntryState : uint8_t {
    Ok = 0,         // loaded (and migrated if it was older); can be changed
    Damaged,        // missing, unreadable, not JSON, or a field fails its check; only id (from the folder) is known; never overwritten
    FutureVersion,  // written by a newer build; fields read best-effort for display; read-only
};
const char* ToString(EntryState s);

struct Entry {
    EntryState state = EntryState::Damaged;
    Profile profile;                         // profile.id is always the folder name
    std::string detail;                      // why it is Damaged / which version it is, for logs
    int file_version = 0;                    // the "v" found on the disk (0 = none)
    bool Usable() const { return state == EntryState::Ok; }
};

// pure (de)serialisation, used by the Store; exposed for tests
std::string Serialize(const Profile& p);
Entry ParseProfile(std::string_view text, std::string_view folder_id);

// ---- atomic file write ---------------------------------------------------------------------------------------------------------------
bool WriteFileAtomic(const std::filesystem::path& path, std::string_view data);

namespace Testing {
// Makes the next WriteFileAtomic calls fail at one stage (as a full disk, a failed flush or a locked target would), for the host tests.
enum class WriteFault : uint8_t { None = 0, Open, Write, Flush, Commit, Close, Replace };
void SetWriteFault(WriteFault f);
} // namespace Testing

// ---- the store -----------------------------------------------------------------------------------------------------------------------
enum class Status : uint8_t {
    Ok = 0,
    BadName,        // see Outcome::name
    NotFound,       // no profile with that id (or a malformed id)
    Damaged,        // the profile's file is damaged; only Remove works on it
    ReadOnly,       // a newer build's file (profile.json or bindings.json); nothing is changed
    BadValue,       // favourites: more than 3 or a repeat; online key: too long or not printable ASCII
    BadPad,         // pad outside 1..kPadCount
    IoError,        // a write or move failed; the old files are as they were
};
const char* ToString(Status s);

struct Outcome {
    Status status = Status::Ok;
    NameError name = NameError::None;        // set when status == BadName
    std::string id;                          // the profile's id (Create: the new id)
    explicit operator bool() const { return status == Status::Ok; }
};

class Store {
public:
    using Clock = std::function<int64_t()>;  // Unix seconds

    explicit Store(std::filesystem::path root);

    const std::filesystem::path& Root() const { return root_; }
    std::filesystem::path ProfilesDir() const;
    std::filesystem::path ProfileDir(std::string_view id) const;   // empty path for a malformed id
    void SetClock(Clock c);                                       // tests; default = system clock

    // Every profile folder (hidden folders and folders that are not ids are skipped), sorted by created, then folded name, then id;
    // Damaged entries (created unknown) come last, by id. Rebuilds the Store's view.
    std::vector<Entry> List();
    void Refresh();
    std::optional<Entry> Load(std::string_view id) const;         // nullopt = no such folder (or a malformed id)

    // None, or why `raw` cannot be the name of a new profile (except_id: the profile being renamed, which may keep or recase its name).
    // A FutureVersion profile's name counts for duplicates; a Damaged one's is unknown.
    NameError CheckName(std::string_view raw, std::string_view except_id = {});

    Outcome Create(std::string_view raw_name);
    Outcome Rename(std::string_view id, std::string_view raw_name);        // keeps id and created; sets renamed (no write if unchanged)
    Outcome SetPortrait(std::string_view id, uint16_t portrait);
    Outcome SetFavourites(std::string_view id, const std::vector<uint16_t>& fighters);
    Outcome SetOnlinePublicKey(std::string_view id, std::string_view key);  // printable ASCII, at most kOnlineKeyMax; "" clears
    // Moves the folder to profiles/.removed/<id>-<time> (works on a Damaged profile too; a FutureVersion one is ReadOnly) and drops it
    // from the binding table.
    Outcome Remove(std::string_view id);

    // Pads 1..kPadCount. A binding whose profile is missing, removed, Damaged or FutureVersion reads as Guest ("").
    std::string Binding(int pad) const;
    std::array<std::string, kPadCount> Bindings() const;
    // id "" = Guest. A profile is bound to one pad at a time: binding it to a pad clears any other pad that held it.
    // ReadOnly when bindings.json is from a newer build. A damaged bindings.json reads as all Guest and is replaced by the next Bind.
    Outcome Bind(int pad, std::string_view id);

private:
    struct BindingsFile { bool future = false; std::array<std::string, kPadCount> pads; };
    BindingsFile ReadBindings() const;
    bool WriteBindings(const std::array<std::string, kPadCount>& pads) const;
    Outcome Modify(std::string_view id, const std::function<Status(Profile&)>& change);
    bool WriteProfile(const Profile& p, int file_version) const;
    void EnsureView();
    int64_t Now() const;

    std::filesystem::path root_;
    Clock clock_;
    bool view_valid_ = false;
    std::map<std::string, std::string> folded_names_;   // id -> folded name (Ok and FutureVersion profiles)
};

} // namespace JStars::Profile

#endif // JSTARS_PROFILE_STORE_H
