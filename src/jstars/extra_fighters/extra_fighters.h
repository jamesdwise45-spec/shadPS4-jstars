// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// Extra fighters (Enhanced; setting jstars.extra_fighters, off by default).
//
// Offers a fighter in one of the game's empty roster slots (unit 021) from a generated pack:
//   * files: the pack's CPKs are mounted from their own folder (<game>-mods-extra, or
//     JSTARS_EXTRA_FIGHTERS_DIR) above the -mods overlay, only when the setting is on and the
//     pack's manifest.json checks out;
//   * code (unless JSTARS_EXTRA_FIGHTERS_PATCH=0, which mounts the pack only; eboot v1.02, applied
//   when the eboot is mapped, before its first instruction):
//       - opt-in (JSTARS_EXTRA_FIGHTERS_LIST=1): the "offered units" list (52 x u32 at
//       .text+0x540260; fighters ascending, then 13
//         supports) is copied into the zero tail of the text segment (+0x730100) with the unit
//         inserted among the fighters, and the three routines that walk it are pointed at the copy
//         (lea disp32, start counter -39 -> -40, end 0xd0 -> 0xd4);
//       - the unit-availability reader (.text+0x275e90, IsUnitAvailable(save, unit)) is entered
//         through a stub that answers 1 for the unit and runs the stock code for everyone else, so
//         the save's 96-bit mask at save+0x15d4 is never written by us (memory only).
//     Every patched byte and the zero tail are compared with the stock bytes first; any mismatch
//     (another game version, another patch) refuses the whole plan and changes nothing.
//
// This header and extra_fighters.cpp are pure (host tests, no emulator); extra_fighters_runtime.cpp
// is the emulator glue.
namespace JStars::ExtraFighters {

// ---- eboot v1.02 layout (offsets from the eboot base = ELF vaddr)
// ---------------------------------

inline constexpr std::uint64_t kR2 = 0x540260; // offered units, kR2Count x u32
inline constexpr int kR2Count = 52;
inline constexpr int kR2Supports = 13; // the last 13 entries (ids 200..)
inline constexpr int kR2Fighters = kR2Count - kR2Supports;
inline constexpr std::uint32_t kSupportFirst = 200; // supports are ids 200..231 (bit = id - 136)
inline constexpr std::uint32_t kFighterIds = 42;    // fighter ids 0..41 (bit = id)
inline constexpr std::uint64_t kTextEnd = 0x7300e4; // end of the text segment's file bytes
inline constexpr std::uint64_t kTail = 0x730100;    // relocated list (kR2Count + 1 entries)
inline constexpr std::uint64_t kStub = 0x7301e0;    // reader stub
inline constexpr std::uint64_t kStubSize = 0x20;
inline constexpr std::uint64_t kTailEnd = kStub + kStubSize; // [kTail, kTailEnd) must be zero
inline constexpr std::uint64_t kReader = 0x275e90;           // IsUnitAvailable(save, unit) entry
inline constexpr std::uint64_t kReaderBody = 0x275e95;       // after `cmp esi,-1; je`
inline constexpr std::uint64_t kReaderRet0 = 0x275ec4;       // `xor eax,eax; ret`
inline constexpr std::uint64_t kMaskOffset = 0x15d4;         // the mask inside the save object

/// One of the three routines that walk the list (same loop, different registers).
struct LoopSite {
    std::uint64_t mov;   // mov r64, imm32 (start counter)    49 c7 <modrm> imm32
    std::uint64_t lea;   // lea r64, [rip + disp32] -> list   4c 8d <modrm> disp32
    std::uint64_t split; // cmp r64, 13 (supports split)      49 83 <modrm> 0d  (checked, kept)
    std::uint64_t cmp;   // cmp rbx, imm32 (end, bytes)       48 81 fb imm32
    std::uint8_t mov_modrm;
    std::uint8_t lea_modrm;
    std::uint8_t split_modrm;
};
inline constexpr LoopSite kLoops[3] = {
    {0x275680, 0x275687, 0x27569a, 0x2756db, 0xc4, 0x2d, 0xfc}, // r12 counter, r13 list
    {0x275aec, 0x275af3, 0x275b0a, 0x275b4b, 0xc7, 0x25, 0xff}, // r15 counter, r12 list
    {0x275ccc, 0x275cd3, 0x275cea, 0x275d2b, 0xc7, 0x25, 0xff}, // r15 counter, r12 list
};

/// The default unit (an empty roster slot: no model, portrait or voice in the stock game).
inline constexpr int kDefaultUnit = 21;

// ---- the patch planner --------------------------------------------------------------------------

struct Options {
    int unit = kDefaultUnit;
    /// The list relocation. Off by default: the routines that walk the list OR every listed unit's
    /// bit into the save's mask, so with it on the unit's bit can end up in the save file.
    bool relocate_list = false;
    bool reader_hook = true; // the availability reader answers 1 for the unit
    /// Host function the stub jumps to for the unit (u32 fn(u64 save, s32 unit), SysV ABI); it
    /// must return 1. 0 = the stub answers 1 itself (no host call).
    std::uint64_t host_hook = 0;
};

struct Write {
    std::uint64_t offset = 0;
    std::vector<std::uint8_t> old_bytes; // what the stock eboot holds there (checked)
    std::vector<std::uint8_t> new_bytes;
    std::string what;  // "list", "loop 1 start counter", "reader entry", ...
    std::string table; // the log line it belongs to: "list", "loop 1".."loop 3", "reader"
};

struct Plan {
    bool ok = false;
    std::string refusal; // why nothing may be patched ("" when ok)
    std::vector<Write> writes;
    std::vector<std::uint32_t> list; // the relocated list (when relocate_list)
};

/// Checks `image` (the mapped eboot from its base) against the stock bytes and plans every write.
/// Pure; never writes. Refuses (ok = false, no writes) on any mismatch.
Plan BuildPlan(std::span<const std::uint8_t> image, const Options& opt);

/// Copies a plan's new bytes into `image` (does nothing for a refused plan). Returns the bytes
/// written.
std::size_t ApplyPlan(std::span<std::uint8_t> image, const Plan& plan);

/// "0x275680 49c7c4d9ffffff -> 49c7c4d8ffffff" (long writes are shortened).
std::string Describe(const Write& w);
/// One line per table: "loop 1: 0x275680 ... -> ...; 0x275687 ...; 0x2756db ..." (plan order).
std::vector<std::string> DescribeTables(const Plan& plan);

/// The stock list's shape check alone ("" = fine): kR2Fighters ascending fighter ids < kFighterIds
/// without `unit`, then kR2Supports ascending ids in [kSupportFirst, kSupportFirst + 32).
std::string CheckList(std::span<const std::uint32_t> list, int unit);
/// The list with `unit` inserted among the fighters, ascending.
std::vector<std::uint32_t> InsertUnit(std::span<const std::uint32_t> list, int unit);

// ---- settings -----------------------------------------------------------------------------------

enum class Source : std::uint8_t { Default, LauncherFile, Env };

struct Setting {
    bool on = false;
    Source source = Source::Default;
    std::string note; // why a value was not used
};

/// "1/0", "on/off", "true/false", "yes/no" (any case, spaces ignored).
std::optional<bool> ParseBool(std::string_view text);
/// JSTARS_EXTRA_FIGHTERS (nullptr = unset) wins, then "extra_fighters" (bool) in launcher.json,
/// then off.
Setting ResolveSetting(const char* env_value, const std::optional<std::string>& launcher_json);

// ---- the generated pack -------------------------------------------------------------------------

inline constexpr const char* kFolderSuffix = "-mods-extra";
inline constexpr const char* kManifestName = "manifest.json";
inline constexpr const char* kCpkDir = "data/PS4"; // inside the folder, as in the game

struct PackCheck {
    bool ok = false;
    std::string note; // why the pack is refused, or a summary when ok
    int unit = -1;
    std::vector<std::string> cpks;     // file names under kCpkDir
    std::uint64_t manifest_digest = 0; // ManifestDigest(text)
};

/// Size of a file under the pack folder (relative path with '/'), nullopt when missing.
using SizeFn = std::function<std::optional<std::uint64_t>(const std::string& rel)>;

/// Reads the generator's manifest.json: "id" must be "021", "template" "015", "cpk" must list
/// CPK file names (plain names, *.cpk), each present and not empty under kCpkDir.
PackCheck CheckPack(std::string_view manifest_text, const SizeFn& size_of);

/// FNV-1a 64 of the manifest text, CR ignored (the same pack on two PCs gives the same value).
std::uint64_t ManifestDigest(std::string_view manifest_text);

// ---- netplay
// -------------------------------------------------------------------------------------

/// What the feature did in this run (both PCs must agree).
struct State {
    bool requested = false; // setting on and the mode allows it
    bool mounted = false;   // pack accepted and mounted
    bool patched = false;   // code plan applied
    bool list = false;      // the list relocation was part of it
    std::uint64_t manifest_digest = 0;
};

/// "extra_fighters=off" (also when the pack was refused: the game runs stock) or
/// "extra_fighters=on:p<0|1>:l<0|1>:<16 hex manifest digest>" (p = code patched, l = list
/// relocated).
std::string ConfigWord(const State& s);
/// FNV-1a 64 of ConfigWord(s): fold into the handshake's config digest.
std::uint64_t Digest(const State& s);

// ---- the running game (extra_fighters_runtime.cpp)
// ------------------------------------------------

/// Before /app0 is mounted: resolves the setting (and the Base/Enhanced gate), checks the pack and
/// returns the folder to mount above -mods, or nullopt (stock files). Logs one line.
std::optional<std::filesystem::path> PrepareMount(const std::filesystem::path& game_folder);
/// Right after the eboot is mapped and the user's memory patches are applied (before static code
/// patching and before its first instruction): plans and applies the code patches when the pack
/// was mounted. Logs.
void OnEbootLoaded(std::uint64_t base, std::uint64_t size);
/// This run's state (after both calls above).
State Current();
/// ConfigWord(Current()) / Digest(Current()) for the netplay handshake config.
std::string CurrentConfigWord();
std::uint64_t CurrentDigest();

} // namespace JStars::ExtraFighters
