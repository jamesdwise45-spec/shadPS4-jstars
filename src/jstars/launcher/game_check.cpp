// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cctype>
#include <fstream>

#include "jstars/ghost/sha256.h"
#include "jstars/launcher/game_check.h"

namespace JStars::Launcher {

namespace fs = std::filesystem;

namespace {

std::uint32_t U32(std::span<const std::uint8_t> b, size_t o) {
    return static_cast<std::uint32_t>(b[o]) | (static_cast<std::uint32_t>(b[o + 1]) << 8) |
           (static_cast<std::uint32_t>(b[o + 2]) << 16) | (static_cast<std::uint32_t>(b[o + 3]) << 24);
}

std::uint16_t U16(std::span<const std::uint8_t> b, size_t o) {
    return static_cast<std::uint16_t>(b[o] | (b[o + 1] << 8));
}

std::optional<std::vector<std::uint8_t>> ReadAll(const fs::path& p, size_t max_bytes) {
    std::ifstream in(p, std::ios::binary);
    if (!in) {
        return std::nullopt;
    }
    std::vector<std::uint8_t> out;
    std::array<char, 4096> buf{};
    while (in && out.size() < max_bytes) {
        in.read(buf.data(), buf.size());
        out.insert(out.end(), buf.data(), buf.data() + in.gcount());
    }
    return out;
}

std::string Utf8(const fs::path& p) {
    const auto u = p.u8string();
    return std::string(reinterpret_cast<const char*>(u.data()), u.size());
}

std::string LowerExt(const fs::path& p) {
    std::string ext = Utf8(p.extension());
    for (auto& c : ext) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return ext;
}

bool IEquals(const fs::path& name, std::string_view want) {
    const std::string s = Utf8(name);
    if (s.size() != want.size()) {
        return false;
    }
    for (size_t i = 0; i < s.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(s[i])) !=
            std::tolower(static_cast<unsigned char>(want[i]))) {
            return false;
        }
    }
    return true;
}

bool Exists(const fs::path& p) {
    std::error_code ec;
    return fs::exists(p, ec);
}

bool IsFile(const fs::path& p) {
    std::error_code ec;
    return fs::is_regular_file(p, ec);
}

} // namespace

std::optional<Sfo> ParseSfo(std::span<const std::uint8_t> b) {
    if (b.size() < 20 || b[0] != 0 || b[1] != 0x50 || b[2] != 0x53 || b[3] != 0x46) {
        return std::nullopt;
    }
    const std::uint32_t kt = U32(b, 8), dt = U32(b, 12), n = U32(b, 16);
    if (n > 512 || 20 + static_cast<size_t>(n) * 16 > b.size()) {
        return std::nullopt;
    }
    Sfo out;
    for (std::uint32_t i = 0; i < n; ++i) {
        const size_t e = 20 + static_cast<size_t>(i) * 16;
        const std::uint16_t ko = U16(b, e), fmt = U16(b, e + 2);
        const std::uint32_t len = U32(b, e + 4), dof = U32(b, e + 12);
        std::string key;
        for (size_t p = static_cast<size_t>(kt) + ko; p < b.size() && b[p] != 0; ++p) {
            key.push_back(static_cast<char>(b[p]));
        }
        const size_t at = static_cast<size_t>(dt) + dof;
        if (at + len > b.size()) {
            continue;
        }
        if (fmt == 0x0404) {
            if (len >= 4) {
                out.numbers[key] = U32(b, at);
            }
        } else {
            std::string v(reinterpret_cast<const char*>(b.data() + at), len);
            while (!v.empty() && v.back() == '\0') {
                v.pop_back();
            }
            out.strings[key] = v;
        }
    }
    return out;
}

fs::path ResolveGameFolder(const fs::path& picked) {
    if (picked.empty()) {
        return picked;
    }
    if (IsFile(picked)) {
        return IEquals(picked.filename(), "eboot.bin") ? picked.parent_path() : picked;
    }
    if (Exists(picked / "eboot.bin")) {
        return picked;
    }
    for (const std::string& sub : {std::string(kTitleId), std::string(kTitleId) + "-app",
                                  std::string(kTitleId) + "-patch"}) {
        if (Exists(picked / sub / "eboot.bin")) {
            return picked / sub;
        }
    }
    return picked;
}

std::string FileSha256(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        return {};
    }
    JStars::Sha256 h;
    std::vector<char> buf(1 << 20);
    while (in) {
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const auto got = in.gcount();
        if (got > 0) {
            h.update(reinterpret_cast<const std::uint8_t*>(buf.data()), static_cast<size_t>(got));
        }
    }
    const auto d = h.finish();
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    for (const auto x : d) {
        out.push_back(kHex[x >> 4]);
        out.push_back(kHex[x & 15]);
    }
    return out;
}

namespace {

/// The folder itself without a trailing separator, so its name and siblings can be taken.
fs::path Trimmed(const fs::path& dir) {
    return dir.has_filename() ? dir : dir.parent_path();
}

bool IEndsWith(const std::string& s, std::string_view tail) {
    if (s.size() <= tail.size()) {
        return false;
    }
    for (size_t i = 0; i < tail.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(s[s.size() - tail.size() + i])) !=
            std::tolower(static_cast<unsigned char>(tail[i]))) {
            return false;
        }
    }
    return true;
}

bool IsDir(const fs::path& p) {
    std::error_code ec;
    return fs::is_directory(p, ec);
}

struct SfoFacts {
    bool present = false, readable = false;
    std::string title_id, app_ver;
};

SfoFacts ReadSfoFacts(const fs::path& folder) {
    SfoFacts f;
    const fs::path sfo = folder / "sce_sys" / "param.sfo";
    if (!Exists(sfo)) {
        return f;
    }
    f.present = true;
    const auto bytes = ReadAll(sfo, 1 << 20);
    const auto s = bytes ? ParseSfo(*bytes) : std::nullopt;
    if (!s) {
        return f;
    }
    f.readable = true;
    if (const auto it = s->strings.find("TITLE_ID"); it != s->strings.end()) {
        f.title_id = it->second;
    }
    if (const auto it = s->strings.find("APP_VER"); it != s->strings.end()) {
        f.app_ver = it->second;
    }
    return f;
}

/// The .cpk file names (lower case) in <folder>/data/PS4.
void AddCpks(const fs::path& folder, std::vector<std::string>& names) {
    std::error_code ec;
    for (fs::directory_iterator it(folder / "data" / "PS4", ec), end; !ec && it != end;
         it.increment(ec)) {
        if (LowerExt(it->path()) != ".cpk") {
            continue;
        }
        std::string n = Utf8(it->path().filename());
        for (auto& c : n) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        if (std::find(names.begin(), names.end(), n) == names.end()) {
            names.push_back(std::move(n));
        }
    }
}

/// When `dir` is named <base>-UPDATE or <base>-patch: the <base> part of its name.
std::optional<std::string> UpdateBaseName(const fs::path& dir) {
    const std::string name = Utf8(Trimmed(dir).filename());
    for (const std::string_view tail : {std::string_view("-UPDATE"), std::string_view("-patch")}) {
        if (IEndsWith(name, tail)) {
            return name.substr(0, name.size() - tail.size());
        }
    }
    return std::nullopt;
}

} // namespace

fs::path SiblingUpdateFolder(const fs::path& dir) {
    const fs::path d = Trimmed(dir);
    if (d.empty() || !d.has_filename()) {
        return {};
    }
    for (const char* tail : {"-UPDATE", "-patch"}) {
        fs::path p = d;
        p += tail;
        if (IsDir(p)) {
            return p;
        }
    }
    return {};
}

GameCheck CheckGame(const fs::path& dir, std::span<const std::string_view> known) {
    GameCheck r;
    if (dir.empty() || !Exists(dir)) {
        r.problems.push_back("That folder does not exist.");
        return r;
    }
    if (IsFile(dir)) {
        r.problems.push_back(LowerExt(dir) == ".pkg"
                                 ? "That is a .pkg file. Unpack it to a folder first, then pick the folder."
                                 : "Pick the game folder (the one holding eboot.bin), not a file.");
        return r;
    }
    const std::string name = Utf8(Trimmed(dir).filename());
    const SfoFacts own = ReadSfoFacts(dir);
    // The emulator lays <dir>-UPDATE (or -patch) over the folder whenever it exists: checked below.
    fs::path update;
    if (!own.present) {
        r.problems.push_back("No sce_sys\\param.sfo in this folder.");
    } else if (!own.readable) {
        r.problems.push_back("sce_sys\\param.sfo could not be read.");
    } else {
        r.title_id = own.title_id;
        r.app_ver = own.app_ver;
        if (r.title_id != kTitleId) {
            r.problems.push_back("This is " + r.title_id + ", not " + std::string(kTitleId) +
                                 " (J-Stars Victory VS+ for PS4).");
        } else {
            // The emulator lays the sibling update over the folder whenever it exists (fs.cpp Mount), whatever
            // the folder's own version: check it every time, and use it as the game will.
            const fs::path sib = SiblingUpdateFolder(dir);
            const SfoFacts up = sib.empty() ? SfoFacts{} : ReadSfoFacts(sib);
            const std::string sib_name = sib.empty() ? std::string() : Utf8(sib.filename());
            if (!sib.empty() && up.title_id == kTitleId && up.app_ver == kAppVer) {
                update = sib;
                r.update_dir = sib;
                r.base_app_ver = r.app_ver;
                r.app_ver = up.app_ver;
            } else if (!sib.empty() && r.app_ver == kAppVer && !up.present && !Exists(sib / "eboot.bin")) {
                // no game files of its own (say an empty folder): it hides nothing, the 1.02 folder plays as is
            } else if (!sib.empty()) {
                const std::string what =
                    !up.present || !up.readable ? " (its sce_sys\\param.sfo is missing or can't be read)"
                    : up.title_id != kTitleId   ? " (it belongs to another game, " + up.title_id + ")"
                    : up.app_ver.empty()        ? std::string()
                                                : " (it is version " + up.app_ver + ")";
                if (r.app_ver == kAppVer) {
                    r.problems.push_back("The folder next to this game folder, " + sib_name +
                                         ", is not the 1.02 update" + what +
                                         ", but the game would use it as the update. Move it somewhere else "
                                         "or rename it (for example to " + sib_name +
                                         "-old), then pick this game folder again.");
                } else {
                    r.problems.push_back("This copy of the game is version " + r.app_ver +
                                         ", and the folder next to it, " + sib_name +
                                         ", is not the 1.02 update" + what +
                                         ". This build needs the game with the 1.02 update. Put the 1.02 "
                                         "update there instead, or move that folder away.");
                }
            } else if (r.app_ver != kAppVer) {
                r.problems.push_back(
                    "This copy of the game is version " + r.app_ver +
                    ". This build needs the 1.02 update as well. If you have the update as its own "
                    "folder, put it next to this game folder and name it " +
                    name + "-UPDATE, then pick this game folder again.");
            }
        }
    }
    // A file counts when it is in the update folder or in the game folder, as the game sees them.
    const auto has = [&](const fs::path& rel) {
        return (!update.empty() && Exists(update / rel)) || Exists(dir / rel);
    };
    const fs::path eboot =
        !update.empty() && Exists(update / "eboot.bin") ? update / "eboot.bin" : dir / "eboot.bin";
    if (!Exists(eboot)) {
        r.problems.insert(r.problems.begin(),
                          "No eboot.bin in this folder. Pick the unpacked game folder (it holds "
                          "eboot.bin, sce_sys and sce_module).");
    }
    if (!has("sce_module")) {
        r.problems.push_back("No sce_module folder (the game's own libraries).");
    }
    {
        std::vector<std::string> cpks;
        if (!update.empty()) {
            AddCpks(update, cpks);
        }
        AddCpks(dir, cpks);
        r.cpk_count = static_cast<int>(cpks.size());
    }
    if (r.cpk_count == 0) {
        r.problems.push_back("No data\\PS4\\*.cpk files (the game data).");
    }
    r.npbind = has(fs::path("sce_sys") / "npbind.dat");
    if (!r.npbind) {
        r.warnings.push_back("Trophies use a fallback (sce_sys\\npbind.dat is missing); the game plays "
                             "normally.");
    }
    if (Exists(eboot)) {
        r.eboot_sha256 = FileSha256(eboot);
        // Only the caller's list (none by default): the game is identified by TITLE_ID and APP_VER.
        for (const auto k : known) {
            r.eboot_known = r.eboot_known || r.eboot_sha256 == k;
        }
    }
    // The update picked on its own: one plain line naming the folder to pick instead. With the game
    // folder beside it that is always right (the game reads the update from there); without one only
    // when this folder cannot start the game (a full copy may be named -patch).
    if (const auto base = UpdateBaseName(dir)) {
        const fs::path base_dir = Trimmed(dir).parent_path() /
                                  fs::path(std::u8string(reinterpret_cast<const char8_t*>(base->data()),
                                                         base->size()));
        if (IsDir(base_dir)) {
            r.problems.clear();
            r.problems.push_back("This is the game's update on its own, not the game. Pick the folder "
                                 "next to it named " +
                                 *base + " instead. The update is used from where it is.");
        } else if (!r.problems.empty()) {
            r.problems.clear();
            r.problems.push_back(
                "This is the game's update on its own, not the game. Pick the main game folder instead "
                "(the one with the game data in it). Keep this update folder next to it, named like "
                "the game folder with -UPDATE at the end.");
        }
    }
    r.ok = r.problems.empty();
    return r;
}

} // namespace JStars::Launcher
