// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cctype>
#include <fstream>

#include "jstars/ghost/sha256.h"
#include "jstars/launcher/game_check.h"

namespace JStars::Launcher {

namespace fs = std::filesystem;

namespace {

// The v1.02 eboot.bin this build is tested against (SHA-256 of the decrypted, unpacked file).
constexpr std::array<std::string_view, 1> kKnownEboots{
};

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

GameCheck CheckGame(const fs::path& dir, std::span<const std::string_view> known) {
    GameCheck r;
    if (known.empty()) {
        known = kKnownEboots;
    }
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
    const fs::path sfo = dir / "sce_sys" / "param.sfo";
    const fs::path eboot = dir / "eboot.bin";
    if (!Exists(eboot)) {
        r.problems.push_back("No eboot.bin in this folder. Pick the unpacked game folder (it holds "
                             "eboot.bin, sce_sys and sce_module).");
    }
    if (!Exists(sfo)) {
        r.problems.push_back("No sce_sys\\param.sfo in this folder.");
    } else {
        const auto bytes = ReadAll(sfo, 1 << 20);
        const auto s = bytes ? ParseSfo(*bytes) : std::nullopt;
        if (!s) {
            r.problems.push_back("sce_sys\\param.sfo could not be read.");
        } else {
            if (const auto it = s->strings.find("TITLE_ID"); it != s->strings.end()) {
                r.title_id = it->second;
            }
            if (const auto it = s->strings.find("APP_VER"); it != s->strings.end()) {
                r.app_ver = it->second;
            }
            if (r.title_id != kTitleId) {
                r.problems.push_back("This is " + r.title_id + ", not " + std::string(kTitleId) +
                                     " (J-Stars Victory VS+ for PS4).");
            } else if (r.app_ver != kAppVer) {
                r.problems.push_back("This copy is version " + r.app_ver + ". This build needs version " +
                                     std::string(kAppVer) +
                                     " (the base game with the 1.02 update merged in).");
            }
        }
    }
    if (!Exists(dir / "sce_module")) {
        r.problems.push_back("No sce_module folder (the game's own libraries).");
    }
    {
        std::error_code ec;
        for (fs::directory_iterator it(dir / "data" / "PS4", ec), end; !ec && it != end;
             it.increment(ec)) {
            if (LowerExt(it->path()) == ".cpk") {
                ++r.cpk_count;
            }
        }
    }
    if (r.cpk_count == 0) {
        r.problems.push_back("No data\\PS4\\*.cpk files (the game data).");
    }
    r.npbind = Exists(dir / "sce_sys" / "npbind.dat");
    if (!r.npbind) {
        r.warnings.push_back("No sce_sys\\npbind.dat: trophies use a fallback. Unpack again with a "
                             "tool that keeps it if you can.");
    }
    if (Exists(eboot)) {
        r.eboot_sha256 = FileSha256(eboot);
        for (const auto k : known) {
            r.eboot_known = r.eboot_known || r.eboot_sha256 == k;
        }
        if (!r.eboot_known) {
            r.warnings.push_back(
                "eboot.bin is not the one this build was tested with (a different dump tool or a "
                "still-encrypted file). It may work; if the game does not start, make a support "
                "bundle.");
        }
    }
    r.ok = r.problems.empty();
    return r;
}

} // namespace JStars::Launcher
