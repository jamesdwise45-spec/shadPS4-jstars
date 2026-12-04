// SPDX-FileCopyrightText: Copyright 2026 jamesdwise45-spec
// SPDX-License-Identifier: GPL-2.0-or-later
//
// session_save.h -- the shared save of a linked lobby session (LOBBY_REVIEW F3). Both PCs of a lobby match boot from
// the same save: the HOST's own save, sent once through the meeting Worker. The players' own saves are never read by
// the linked game and never written: the linked game's save folder is a temporary copy.
//
//   host lobby (game)   MakeBlob(<home>/<user>/savedata, serial) -> "save_blob" in Ready / session start (Worker lane:
//                       optional, at most kMaxBlobChars, held in memory only, deleted when the session starts)
//   both lobbies (game) the session start carries save_blob -> StashBlob(JSTARS_SESSION_DIR, sid, blob) before writing
//                       the link hand-off (lobby_handoff.json); the stash names its session id
//   launcher            StartGame: PrepareRoot(previous session folder, sid, ...) reads and deletes the stash (used only
//                       when it names the session being started), writes the files into
//                       <user>/jstars/session_save/root and gives the game JSTARS_NETPLAY_SAVE_ROOT=<that>. EVERY linked
//                       start (lobby or join-by-code) runs on that folder, never on the players' own saves: no host save
//                       = the release's minimal save (user/minimal_save) when one is shipped, else an EMPTY folder (the
//                       game makes a fresh save there, on both PCs). A host save this PC cannot use (refused, not
//                       writable) never falls back: the start is refused (kHostSaveUnusableText, bye to the other PC).
//                       Unlinked starts: the copy is removed. A refused hand-off deletes its stash. Launcher start:
//                       CleanUp.
//   both games          JSTARS_NETPLAY_SAVE_ID (SaveId: which save the root holds) is a word of the match settings
//                       (netplay_profile.h ConfigText "save="): two PCs on different saves (a blob lost on the way)
//                       never link; both name the "save" setting and say kSavesDifferText.
//   game                save_instance.cpp / savedata.cpp: JSTARS_NETPLAY_SAVE_ROOT stands in for <home>/<user>/savedata
//                       (every user id shares it; only player 1's user saves in this game).
//
// Blob = base64(zlib(Pack(files))). Files = only the game's two save files (ExpectedFile: SYSTEM-DATA/SAVE-DATA.DAT and
// SYSTEM-DATA/sce_sys/param.sfo of CUSA01593, at sane sizes); no pictures (icon0.png is 32 KB of PNG; without it the
// save dialog shows the game's own sce_sys/save_data.png). A fresh save is 2 files, ~760 bytes compressed, ~1020
// characters of base64. An archive with any other file is refused.
//
// This header is pure (no files, no zlib): the archive, base64 and the path rules. Host test:
// tests/session_save_test.cpp. Files and zlib: session_save.cpp (in the exe only).
#ifndef JSTARS_ONLINE_SESSION_SAVE_H
#define JSTARS_ONLINE_SESSION_SAVE_H

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace JStars::Online::SessionSave {

inline constexpr const char* kEnvSaveRoot = "JSTARS_NETPLAY_SAVE_ROOT";
inline constexpr const char* kEnvSaveId = "JSTARS_NETPLAY_SAVE_ID"; // "host-<16 hex>", "minimal-<16 hex>" or "none"
// This PC could not use the host's save (refused, not writable): the start is refused here (launcher, lobby).
inline constexpr const char* kHostSaveUnusableText = "Couldn't use the host's save, so the match can't start.";
// The linked games' handshake found different save ids (a blob lost on the way): both PCs say this, after "Match
// settings differ between the two PCs: the session save (save) differs."
inline constexpr const char* kSavesDifferText =
    "The two games started from different saves. Start the match again from the lobby.";
// The bye's reason key for that case (lobby_handoff.h req_bye).
inline constexpr const char* kByeReasonSave = "host_save_unusable";
inline constexpr const char* kStashFile = "session_save.b64"; // in the lobby game's JSTARS_SESSION_DIR: "<sid>\n<blob>"
inline constexpr size_t kMaxBlobChars = 4096;                 // = the Worker's save_blob limit
inline constexpr size_t kMaxRawBytes = 1u << 20;              // unpacked, all files
inline constexpr size_t kMaxFiles = 16;
inline constexpr size_t kMaxPath = 160;
inline constexpr char kMagic[4] = {'J', 'S', 'S', '1'};

struct File {
    std::string path;  // relative, '/' separated: "<serial>/<dir>/<file>"
    std::string bytes;
};

// A Windows device name (CON, PRN, AUX, NUL, COM1-9, LPT1-9) in any case, with or without an extension, with or
// without trailing dots / spaces: "nul", "Com1.txt", "LPT9.a.b", "aux . " all open the device, not a file.
inline bool WindowsDeviceName(const std::string& part) {
    std::string base = part.substr(0, part.find('.'));
    while (!base.empty() && (base.back() == ' ' || base.back() == '.'))
        base.pop_back();
    for (char& c : base)
        if (c >= 'a' && c <= 'z')
            c = static_cast<char>(c - 'a' + 'A');
    if (base == "CON" || base == "PRN" || base == "AUX" || base == "NUL")
        return true;
    return base.size() == 4 && (base.compare(0, 3, "COM") == 0 || base.compare(0, 3, "LPT") == 0) && base[3] >= '1' &&
           base[3] <= '9';
}

// A relative path made of plain names: letters, digits, '_', '-', '.', separated by single '/'; no "." or ".."
// part, no part ending in '.' (Windows drops it: "a." would be "a"), no Windows device name, no drive, no leading
// '/', at most kMaxPath bytes.
inline bool SafeRelPath(const std::string& p) {
    if (p.empty() || p.size() > kMaxPath || p.front() == '/' || p.back() == '/')
        return false;
    size_t start = 0;
    while (start <= p.size()) {
        size_t end = p.find('/', start);
        if (end == std::string::npos)
            end = p.size();
        const std::string part = p.substr(start, end - start);
        if (part.empty() || part == "." || part == ".." || part.back() == '.' || part.back() == ' ' ||
            WindowsDeviceName(part))
            return false;
        for (char c : part) {
            const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
                            c == '-' || c == '.';
            if (!ok)
                return false;
        }
        start = end + 1;
    }
    return true;
}

// Files of the save that travel: no pictures, no emulator markers.
inline bool Travels(const std::string& rel) {
    const auto ends = [&](const char* s) {
        const std::string e(s);
        if (rel.size() < e.size())
            return false;
        for (size_t i = 0; i < e.size(); ++i) {
            char c = rel[rel.size() - e.size() + i];
            if (c >= 'A' && c <= 'Z')
                c = static_cast<char>(c - 'A' + 'a');
            if (c != e[i])
                return false;
        }
        return true;
    };
    return SafeRelPath(rel) && !ends(".png") && !ends("/corrupted");
}

// The only files a shared save may hold (CUSA01593's save layout): the save data and its parameter file, each at a sane
// size. Case is ignored (Windows names). Anything else in an archive refuses the archive.
inline constexpr size_t kMaxSaveDat = 512u * 1024;
inline constexpr size_t kMaxParamSfo = 64u * 1024;
inline bool ExpectedFile(const std::string& rel, size_t size) {
    const auto same = [&](const char* want) {
        const std::string w(want);
        if (rel.size() != w.size())
            return false;
        for (size_t i = 0; i < w.size(); ++i) {
            char c = rel[i], d = w[i];
            if (c >= 'a' && c <= 'z')
                c = static_cast<char>(c - 'a' + 'A');
            if (d >= 'a' && d <= 'z')
                d = static_cast<char>(d - 'a' + 'A');
            if (c != d)
                return false;
        }
        return true;
    };
    if (same("CUSA01593/SYSTEM-DATA/SAVE-DATA.DAT"))
        return size <= kMaxSaveDat;
    if (same("CUSA01593/SYSTEM-DATA/sce_sys/param.sfo"))
        return size <= kMaxParamSfo;
    return false;
}

// The id of a session save, the same on both PCs for the same files: "host-" / "minimal-" + FNV-1a 64 of the blob text
// (or of the packed minimal files), "none" for an empty folder.
inline std::string SaveId(const char* kind, const std::string& bytes) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (const char c : bytes)
        h = (h ^ static_cast<uint8_t>(c)) * 0x100000001b3ull;
    static const char* hex = "0123456789abcdef";
    std::string out = std::string(kind) + "-";
    for (int i = 15; i >= 0; --i)
        out += hex[(h >> (4 * i)) & 15];
    return out;
}

inline void PutU32(std::string& out, uint32_t v) {
    for (int i = 0; i < 4; ++i)
        out.push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
}

inline bool GetU32(const std::string& in, size_t& at, uint32_t* v) {
    if (at > in.size() || in.size() - at < 4)
        return false;
    uint32_t r = 0;
    for (int i = 0; i < 4; ++i)
        r |= static_cast<uint32_t>(static_cast<unsigned char>(in[at + i])) << (8 * i);
    at += 4;
    *v = r;
    return true;
}

// "JSS1", u32 count, then per file u32 path length, path, u32 size, bytes (little endian).
inline std::string Pack(const std::vector<File>& files) {
    std::string out(kMagic, 4);
    PutU32(out, static_cast<uint32_t>(files.size()));
    for (const File& f : files) {
        PutU32(out, static_cast<uint32_t>(f.path.size()));
        out += f.path;
        PutU32(out, static_cast<uint32_t>(f.bytes.size()));
        out += f.bytes;
    }
    return out;
}

// "" on success, otherwise why the archive was refused.
inline std::string Unpack(const std::string& in, std::vector<File>* out) {
    out->clear();
    if (in.size() < 8 || in.compare(0, 4, std::string(kMagic, 4)) != 0)
        return "not a save archive";
    size_t at = 4;
    uint32_t count = 0;
    GetU32(in, at, &count);
    if (count == 0 || count > kMaxFiles)
        return "bad file count";
    size_t total = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t plen = 0, size = 0;
        if (!GetU32(in, at, &plen) || plen > kMaxPath || in.size() - at < plen)
            return "cut short";
        File f;
        f.path = in.substr(at, plen);
        at += plen;
        if (!Travels(f.path))
            return "bad path";
        for (const File& g : *out)
            if (g.path.size() == f.path.size() &&
                std::equal(g.path.begin(), g.path.end(), f.path.begin(), [](char x, char y) {
                    return (x >= 'A' && x <= 'Z' ? x - 'A' + 'a' : x) == (y >= 'A' && y <= 'Z' ? y - 'A' + 'a' : y);
                }))
                return "same path twice"; // Windows names ignore case: "a" and "A" are one file
        if (!GetU32(in, at, &size) || in.size() - at < size)
            return "cut short";
        if (!ExpectedFile(f.path, size))
            return "unexpected file";
        total += size;
        if (total > kMaxRawBytes)
            return "too large";
        f.bytes = in.substr(at, size);
        at += size;
        out->push_back(std::move(f));
    }
    if (at != in.size())
        return "trailing bytes";
    return {};
}

inline std::string Base64Encode(const std::string& in) {
    static const char* k = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((in.size() + 2) / 3 * 4);
    size_t i = 0;
    for (; i + 2 < in.size(); i += 3) {
        const uint32_t v = (static_cast<unsigned char>(in[i]) << 16) | (static_cast<unsigned char>(in[i + 1]) << 8) |
                           static_cast<unsigned char>(in[i + 2]);
        out += k[(v >> 18) & 63];
        out += k[(v >> 12) & 63];
        out += k[(v >> 6) & 63];
        out += k[v & 63];
    }
    if (i < in.size()) {
        uint32_t v = static_cast<unsigned char>(in[i]) << 16;
        if (i + 1 < in.size())
            v |= static_cast<unsigned char>(in[i + 1]) << 8;
        out += k[(v >> 18) & 63];
        out += k[(v >> 12) & 63];
        out += i + 1 < in.size() ? k[(v >> 6) & 63] : '=';
        out += '=';
    }
    return out;
}

// Strict: the standard alphabet, padded, no whitespace.
inline bool Base64Decode(const std::string& in, std::string* out) {
    out->clear();
    if (in.empty() || in.size() % 4 != 0)
        return false;
    const auto val = [](char c) -> int {
        if (c >= 'A' && c <= 'Z')
            return c - 'A';
        if (c >= 'a' && c <= 'z')
            return c - 'a' + 26;
        if (c >= '0' && c <= '9')
            return c - '0' + 52;
        if (c == '+')
            return 62;
        if (c == '/')
            return 63;
        return -1;
    };
    for (size_t i = 0; i < in.size(); i += 4) {
        const bool last = i + 4 == in.size();
        int v[4];
        for (int j = 0; j < 4; ++j) {
            const char c = in[i + j];
            if (c == '=') {
                if (!last || j < 2 || (j == 2 && in[i + 3] != '='))
                    return false;
                v[j] = 0;
            } else if ((v[j] = val(c)) < 0) {
                return false;
            }
        }
        const uint32_t w = (v[0] << 18) | (v[1] << 12) | (v[2] << 6) | v[3];
        out->push_back(static_cast<char>((w >> 16) & 0xFF));
        if (in[i + 2] != '=')
            out->push_back(static_cast<char>((w >> 8) & 0xFF));
        if (in[i + 3] != '=')
            out->push_back(static_cast<char>(w & 0xFF));
    }
    return true;
}

// ---- files and zlib (session_save.cpp, exe only) ----

/// The host's blob from its save folder (<home>/<user>/savedata; only <serial>/ travels). "" when there is no save,
/// it is over kMaxBlobChars, or it cannot be read; *why says which (for the log).
std::string MakeBlob(const std::filesystem::path& savedata_dir, const std::string& serial, std::string* why);
/// The lobby game, on session start: keeps the blob for the launcher's relaunch of session `sid` (32 hex). False: not
/// written.
bool StashBlob(const std::filesystem::path& session_dir, const std::string& sid, const std::string& blob);
/// Blob -> files under `root` (the old copy is removed first). "" on success, otherwise why.
std::string WriteRoot(const std::string& blob, const std::filesystem::path& root);
/// The launcher, before starting a game. `prev_session_dir`: the folder of the game that just ended (its stash);
/// `sid`: the lobby session being started ("" = none: join-by-code, offline); `work`: <user>/jstars/session_save;
/// `minimal`: the release's minimal save folder (holds <serial>/...). The stash is always deleted, and only used when
/// `linked` and it names `sid`. A linked start gets a save root (the host's save, else the minimal save, else an empty
/// folder): never the players' own saves. A host save this PC cannot use: an empty path and *host_save_unusable (no
/// fallback: the two PCs would start from different saves). Unlinked: an empty path (no redirect, the old copy is
/// removed). *note: what happened, for the log; *save_id: SaveId of the root ("" when none).
std::filesystem::path PrepareRoot(const std::filesystem::path& prev_session_dir, const std::string& sid,
                                  const std::filesystem::path& work, const std::filesystem::path& minimal, bool linked,
                                  std::string* note, std::string* save_id = nullptr,
                                  bool* host_save_unusable = nullptr);
/// A refused or cancelled hand-off: its stash goes at once.
void DropStash(const std::filesystem::path& session_dir);
/// Launcher start: the temporary copy and any stash left in old session folders go.
void CleanUp(const std::filesystem::path& work, const std::filesystem::path& sessions_dir);

} // namespace JStars::Online::SessionSave

#endif
