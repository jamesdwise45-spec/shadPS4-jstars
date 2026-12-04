// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <map>
#include <memory>

#include <nlohmann/json.hpp>
#include <stb_image_write.h>

#include "jstars/assets/containers.h"
#include "jstars/assets/cpk.h"
#include "jstars/assets/hub_art_builder.h"
#include "jstars/assets/hub_layout_data.h"

namespace JStars::Assets {

namespace fs = std::filesystem;

namespace {

constexpr std::string_view kOp = "partition_op_progress_ps4.cpk";
constexpr std::string_view kOg = "partition_op_game_ps4.cpk";

using N = std::array<int, 4>;
constexpr N kNone{0, 0, 0, 0};

std::string Utf16ToUtf8(ByteView b, std::size_t pos) {
    std::string out;
    const auto put = [&](std::uint32_t cp) {
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    };
    std::size_t p = pos;
    while (p < b.size()) {
        if (p + 1 >= b.size()) {
            put(0xFFFD); // odd trailing byte
            break;
        }
        const std::uint32_t u = b[p] | (b[p + 1] << 8);
        p += 2;
        if (u == 0) {
            break;
        }
        if (u >= 0xD800 && u < 0xDC00) {
            if (p + 1 < b.size()) {
                const std::uint32_t lo = b[p] | (b[p + 1] << 8);
                if (lo >= 0xDC00 && lo < 0xE000) {
                    p += 2;
                    put(0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00));
                    continue;
                }
            }
            put(0xFFFD);
        } else if (u >= 0xDC00 && u < 0xE000) {
            put(0xFFFD);
        } else {
            put(u);
        }
    }
    return out;
}

void WriteText(const fs::path& path, std::string_view text) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f.write(text.data(), static_cast<std::streamsize>(text.size()));
    if (!f) {
        throw std::runtime_error("cannot write " + path.filename().string());
    }
}

// One pack of the game: its two halves expanded into leaves, read once per build.
struct PackData {
    Leaves m, v;
};

class PackCache {
public:
    explicit PackCache(fs::path dir) : dir_(std::move(dir)) {}

    // nullptr when the CPK or the pack is missing or unreadable
    const PackData* Get(const PackSpec& spec, std::vector<std::string>& notes) {
        const std::string key = std::string(spec.cpk) + "|" + std::string(spec.entry);
        if (const auto it = cache_.find(key); it != cache_.end()) {
            return it->second.get();
        }
        std::unique_ptr<PackData> pd;
        if (std::error_code ec; !fs::is_regular_file(dir_ / spec.cpk, ec)) {
            notes.push_back("no " + std::string(spec.cpk) + " for " + std::string(spec.entry));
            cache_[key] = nullptr;
            return nullptr;
        }
        try {
            Cpk& c = Open(std::string(spec.cpk));
            const std::string entry(spec.entry);
            std::string ventry = entry;
            for (std::size_t p = 0; (p = ventry.find("_m.pak", p)) != std::string::npos; p += 6) {
                ventry.replace(p, 6, "_v.pak");
            }
            if (const CpkEntry* m = c.Find(entry)) {
                pd = std::make_unique<PackData>();
                Bytes md = c.Read(*m);
                Bytes vd;
                const CpkEntry* v = c.Find(ventry);
                if (v != nullptr) {
                    vd = c.Read(*v);
                }
                pd->m = Walk(std::move(md));
                if (v != nullptr) {
                    pd->v = Walk(std::move(vd));
                }
            } else {
                notes.push_back("pack not found: " + entry);
            }
        } catch (const std::exception& e) {
            notes.push_back("cannot read " + std::string(spec.entry) + ": " + e.what());
            pd.reset();
        }
        return (cache_[key] = std::move(pd)).get();
    }

private:
    Cpk& Open(const std::string& name) {
        auto it = cpks_.find(name);
        if (it == cpks_.end()) {
            it = cpks_.emplace(name, std::make_unique<Cpk>(dir_ / name)).first;
        }
        return *it->second;
    }

    fs::path dir_;
    std::map<std::string, std::unique_ptr<Cpk>> cpks_;
    std::map<std::string, std::unique_ptr<PackData>> cache_;
};

const PackSpec* FindPack(std::string_view key) {
    for (const auto& p : HubPacks()) {
        if (p.key == key) {
            return &p;
        }
    }
    return nullptr;
}

// Writes font/font_atlas.png and font/font_metrics.json; returns the glyph count.
std::size_t ExportFont(const PackData& pack, const fs::path& outdir) {
    for (const auto& pr : SrdPairs(pack.m, pack.v)) {
        const auto extras = SrdExtras(*pr.srd);
        const auto has = [&](const char* n) {
            for (const auto& [k, d] : extras) {
                if (k == n) {
                    return &d;
                }
            }
            return static_cast<const Bytes*>(nullptr);
        };
        const Bytes* table = has("font_table");
        if (table == nullptr) {
            continue;
        }
        if (table->empty()) {
            throw FormatError("SRD has no font_table");
        }
        const FontInfo info = ParseSpft(*table);
        const auto texs = SrdTextures(*pr.srd);
        if (texs.empty()) {
            throw FormatError("font has no texture");
        }
        if (pr.srdv == nullptr) {
            throw FormatError("font texture data (.srdv) not found");
        }
        const auto& tex = texs[0];
        Image img = DecodeTexture(tex, *pr.srdv);
        for (std::size_t i = 0; i + 3 < img.rgba.size(); i += 4) {
            const std::uint8_t cov = std::max({img.rgba[i], img.rgba[i + 1], img.rgba[i + 2]});
            img.rgba[i] = img.rgba[i + 1] = img.rgba[i + 2] = 255;
            img.rgba[i + 3] = cov;
        }
        fs::create_directories(outdir);
        WritePng(outdir / "font_atlas.png", img);
        nlohmann::ordered_json meta;
        meta["version"] = info.version;
        meta["source_font"] = info.source_font;
        meta["size"] = info.size;
        meta["line_height"] = info.line_height;
        meta["ascent"] = info.ascent;
        meta["glyph_count"] = info.glyph_count;
        nlohmann::ordered_json glyphs = nlohmann::ordered_json::object();
        for (const auto& [cp, g] : info.glyphs) {
            char key[16];
            std::snprintf(key, sizeof(key), "%04X", cp);
            glyphs[key] = nlohmann::ordered_json{{"x", g.x},       {"y", g.y},        {"w", g.w},
                                                 {"h", g.h},       {"left", g.left},  {"right", g.right},
                                                 {"top", g.top},   {"advance", g.advance}};
        }
        meta["glyphs"] = std::move(glyphs);
        meta["atlas"] = nlohmann::ordered_json{{"file", "font_atlas.png"},
                                               {"texture", tex.name},
                                               {"width", img.w},
                                               {"height", img.h},
                                               {"format", FindFormat(tex.format)->kind}};
        WriteText(outdir / "font_metrics.json", meta.dump(1, ' ', true));
        return info.glyphs.size();
    }
    throw FormatError("no font resource found");
}

} // namespace

const std::vector<PackSpec>& HubPacks() {
    static const std::vector<PackSpec> packs = {
        {"online_all", kOp, "progress/online/progress_scene_online_ALL_m.pak"},
        {"online_us", kOp, "progress/online/progress_scene_online_US_m.pak"},
        {"battle_us", kOp, "progress/online/battle/progress_scene_online_battle_US_m.pak"},
        {"option_all", kOp, "progress/option/progress_scene_option_ALL_m.pak"},
        {"room_all", kOp,
         "progress/online/online_room_texture/progress_online_room_texture_ALL_m.pak"},
        {"resident_all", kOg, "game/resident/game_resident_ALL_m.pak"},
        {"resident_us", kOg, "game/resident/game_resident_US_m.pak"},
    };
    return packs;
}

const std::vector<SpriteSpec>& HubSprites() {
    static const std::vector<SpriteSpec> s = {
        {"bg_map", "online_all", "online_bg.srd", "bg_000", kNone, false},
        {"bg_grid", "online_all", "online_bg.srd", "ef_000", kNone, true},
        {"bg_mask", "online_all", "online_bg.srd", "mask_000", N{24, 0, 24, 0}, false},
        {"tab_off", "online_all", "match_tab.srd", "pl_000", N{70, 0, 70, 0}, false},
        {"tab_off_alt", "online_all", "match_tab.srd", "pl_001", N{70, 0, 70, 0}, false},
        {"tab_on", "online_all", "match_tab.srd", "pl_002", N{70, 0, 70, 0}, false},
        {"tab_on_alt", "online_all", "match_tab.srd", "pl_003", N{70, 0, 70, 0}, false},
        {"title_bar", "online_us", "online_title_US.srd", "main_title_bar_000", N{40, 0, 120, 0}, false},
        {"strip", "online_us", "match_setumei_US.srd", "pl_000", kNone, false},
        {"ping_frame", "online_us", "player_info_US.srd", "denpa_pl_000", kNone, false},
        {"ping_bar_0", "online_us", "player_info_US.srd", "denpa_memori_000", kNone, false},
        {"ping_bar_1", "online_us", "player_info_US.srd", "denpa_memori_001", kNone, false},
        {"ping_bar_2", "online_us", "player_info_US.srd", "denpa_memori_002", kNone, false},
        {"ping_bar_3", "online_us", "player_info_US.srd", "denpa_memori_003", kNone, false},
        {"ping_bar_4", "online_us", "player_info_US.srd", "denpa_memori_004", kNone, false},
        {"panel", "battle_us", "online_room_create_US.srd", "table_000", N{40, 60, 40, 30}, false},
        {"panel_s", "battle_us", "online_room_create_US.srd", "table_s_000", N{40, 60, 40, 30}, false},
        {"panel_ss", "battle_us", "online_room_create_US.srd", "table_ss", N{40, 60, 40, 30}, false},
        {"sel_white", "battle_us", "online_room_create_US.srd", "ar_000", N{60, 0, 40, 0}, false},
        {"sel_yellow", "battle_us", "online_room_create_US.srd", "ar_001", N{60, 0, 40, 0}, false},
        {"line", "battle_us", "online_room_create_US.srd", "line_000", kNone, false},
        {"arrow_left", "battle_us", "online_room_create_US.srd", "yazirusi_000", kNone, false},
        {"info", "battle_us", "online_kensaku_kekka_US.srd", "info_pl_000", N{40, 60, 40, 30}, false},
        {"info_alt", "battle_us", "online_kensaku_kekka_US.srd", "info_pl_001", N{40, 60, 40, 30}, false},
        {"pager", "battle_us", "online_kensaku_kekka_US.srd", "page_pl_000", N{40, 0, 40, 0}, false},
        {"side_tab", "battle_us", "online_kensaku_kekka_US.srd", "tab_000", kNone, false},
        {"side_tab_light", "battle_us", "online_kensaku_kekka_US.srd", "tab_light_000", kNone, false},
        {"row", "option_all", "option_screen.srd", "grade_ar_000", N{48, 0, 24, 0}, false},
        {"row_focus", "option_all", "option_screen.srd", "grade_ar_001", N{48, 0, 24, 0}, false},
        {"row_cap", "option_all", "option_screen.srd", "grade_000", kNone, false},
        {"row_cap_alt", "option_all", "option_screen.srd", "grade_001", kNone, false},
        {"arrow_right", "option_all", "option_screen.srd", "yazirusi_000", kNone, false},
        {"room_plate_gold", "room_all", "online_room_pl.srd", "pl_000", kNone, false},
        {"room_plate_red", "room_all", "online_room_pl.srd", "pl_001", kNone, false},
        {"room_plate_blue", "room_all", "online_room_pl.srd", "pl_002", kNone, false},
        {"dlg_left", "resident_all", "hanyou_window.srd", "window_000", N{0, 40, 0, 40}, false},
        {"dlg_right", "resident_all", "hanyou_window.srd", "window_001", N{0, 40, 0, 40}, false},
        {"dlg_mid", "resident_all", "hanyou_window.srd", "window_002", N{0, 40, 0, 40}, false},
        {"btn", "resident_all", "hanyou_window.srd", "botton_000", kNone, false},
        {"btn_focus", "resident_all", "hanyou_window.srd", "carsol_000", kNone, true},
        {"dim", "resident_all", "hanyou_window.srd", "black_000", kNone, false},
        {"halftone", "resident_all", "hanyou_window.srd", "ef_000", kNone, true},
        {"smoke", "resident_all", "hanyou_window.srd", "fire_000", kNone, true},
        {"guide_left", "resident_all", "guide.srd", "main_guide_000", kNone, false},
        {"guide_mid", "resident_all", "guide.srd", "main_guide_001", kNone, false},
        {"guide_right", "resident_all", "guide.srd", "main_guide_002", kNone, false},
        {"guide_gold_left", "resident_all", "guide.srd", "ja_guide_000", kNone, false},
        {"guide_gold_mid", "resident_all", "guide.srd", "ja_guide_001", kNone, false},
        {"guide_gold_right", "resident_all", "guide.srd", "ja_guide_002", kNone, false},
        {"conn_left", "resident_all", "connect_window.srd", "save_load_pl_000", N{0, 40, 0, 40}, false},
        {"conn_mid", "resident_all", "connect_window.srd", "save_load_pl_001", N{0, 40, 0, 40}, false},
        {"conn_right", "resident_all", "connect_window.srd", "save_load_pl_002", N{0, 40, 0, 40}, false},
        {"conn_line", "resident_all", "connect_window.srd", "line_000", kNone, false},
        {"spinner", "resident_all", "connect_anime.srd", "load_icon_000", kNone, false},
        {"spinner_glow", "resident_all", "connect_anime.srd", "load_icon_001", kNone, true},
        {"pad_options", "resident_all", "pad_texture.srd", "01_sys_options", kNone, false},
        {"pad_circle", "resident_all", "pad_texture.srd", "02_sys_circle", kNone, false},
        {"pad_square", "resident_all", "pad_texture.srd", "03_sys_square", kNone, false},
        {"pad_triangle", "resident_all", "pad_texture.srd", "04_sys_triangle", kNone, false},
        {"pad_cross", "resident_all", "pad_texture.srd", "05_sys_cross", kNone, false},
        {"pad_l1", "resident_all", "pad_texture.srd", "06_sys_l1", kNone, false},
        {"pad_r1", "resident_all", "pad_texture.srd", "09_sys_r1", kNone, false},
        {"pad_up", "resident_all", "pad_texture.srd", "20_sys_plus_up", kNone, false},
        {"pad_down", "resident_all", "pad_texture.srd", "21_sys_plus_dn", kNone, false},
        {"pad_right", "resident_all", "pad_texture.srd", "22_sys_plus_right", kNone, false},
        {"pad_left", "resident_all", "pad_texture.srd", "23_sys_plus_left", kNone, false},
    };
    return s;
}

std::string_view HubLayoutJson() {
    return kHubLayoutJson;
}

std::string HubLayoutHash() {
    std::uint64_t h = 0xcbf29ce484222325ull; // FNV-1a
    for (const char c : kHubLayoutJson) {
        h = (h ^ static_cast<std::uint8_t>(c)) * 0x100000001b3ull;
    }
    char buf[20];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
    return buf;
}

std::optional<fs::path> FindGameData(const fs::path& game) {
    for (const fs::path& cand : {game / "data" / "PS4", game / "PS4", game}) {
        std::error_code ec;
        if (fs::is_regular_file(cand / kOp, ec) || fs::is_regular_file(cand / kOg, ec)) {
            return cand;
        }
    }
    return std::nullopt;
}

bool NeedsBuild(const fs::path& art_dir) {
    std::ifstream in(art_dir / "manifest.json", std::ios::binary);
    if (!in) {
        return true;
    }
    try {
        const auto j = nlohmann::json::parse(in);
        return j.value("extractor", 0) < kExtractorVersion ||
               j.value("layout_hash", std::string()) != HubLayoutHash() ||
               !j.contains("sprites") || j.at("sprites").empty();
    } catch (const std::exception&) {
        return true;
    }
}

std::string Stem(std::string_view name) {
    // os.path.splitext: the extension starts at the last dot of the last path component, unless
    // everything before that dot in the component is dots
    const std::size_t sep = name.find_last_of("/\\");
    const std::size_t base = sep == std::string_view::npos ? 0 : sep + 1;
    const std::size_t dot = name.rfind('.');
    if (dot == std::string_view::npos || dot < base) {
        return std::string(name);
    }
    for (std::size_t i = base; i < dot; ++i) {
        if (name[i] != '.') {
            return std::string(name.substr(0, dot));
        }
    }
    return std::string(name);
}

void WritePng(const fs::path& path, const Image& img) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) {
        throw std::runtime_error("cannot write " + path.filename().string());
    }
    const auto sink = [](void* ctx, void* data, int size) {
        static_cast<std::ofstream*>(ctx)->write(static_cast<const char*>(data), size);
    };
    if (img.w <= 0 || img.h <= 0 ||
        !stbi_write_png_to_func(sink, &f, img.w, img.h, 4, img.rgba.data(), img.w * 4) || !f) {
        throw std::runtime_error("cannot write " + path.filename().string());
    }
}

FontInfo ParseSpft(ByteView blob) {
    if (!StartsWith(blob, "SpFt")) {
        throw FormatError("not an SpFt glyph table");
    }
    const auto sb = [](std::uint8_t v) { return v > 127 ? static_cast<int>(v) - 256 : static_cast<int>(v); };
    FontInfo info;
    info.version = LE32(blob, 4);
    const std::uint32_t name_off = LE32(blob, 0x10);
    info.glyph_count = LE32(blob, 0x14);
    const std::uint32_t rec_off = LE32(blob, 0x18);
    info.size = LE32(blob, 0x1C);
    info.line_height = LE16(blob, 0x24);
    info.ascent = LE16(blob, 0x26);
    info.source_font = Utf16ToUtf8(blob, name_off);
    constexpr std::int64_t bitmap = 0x2C;
    const std::int64_t ranks = LE32(blob, 0x20);
    std::int64_t nwords = ranks - bitmap;
    nwords = nwords >= 0 ? nwords / 4 : -((-nwords + 3) / 4); // floor division
    for (std::int64_t w = 0; w < nwords; ++w) {
        const std::uint32_t word = LE32(blob, static_cast<std::size_t>(bitmap + 4 * w));
        if (!word) {
            continue;
        }
        const std::uint32_t base = LE32(blob, static_cast<std::size_t>(ranks + 4 * w));
        std::uint32_t n = 0;
        for (int b = 0; b < 32; ++b) {
            if (!((word >> b) & 1)) {
                continue;
            }
            const std::uint64_t idx = std::uint64_t{base} + n;
            ++n;
            if (idx >= info.glyph_count) {
                continue;
            }
            const std::size_t r = rec_off + 8 * static_cast<std::size_t>(idx);
            Need(blob, r, 8);
            const std::uint32_t v = blob[r] | (blob[r + 1] << 8) | (blob[r + 2] << 16);
            FontGlyph g{v & 0xFFF, v >> 12, blob[r + 3], blob[r + 4], sb(blob[r + 5]),
                        sb(blob[r + 6]), blob[r + 7], 0};
            g.advance = g.left + static_cast<int>(g.w) + g.right;
            info.glyphs.emplace_back(static_cast<std::uint32_t>(w * 32 + b), g);
        }
    }
    return info;
}

BuildResult BuildHubArt(const fs::path& data_dir, const fs::path& out, std::string_view source) {
    BuildResult res;
    PackCache packs(data_dir);
    // (pack, srd file) -> the first matching SRD and its texture data
    std::map<std::string, std::optional<std::pair<const Bytes*, const Bytes*>>> srd_cache;
    nlohmann::json manifest;
    manifest["version"] = 1;
    manifest["extractor"] = kExtractorVersion;
    manifest["layout_hash"] = HubLayoutHash();
    manifest["source"] = std::string(source);
    manifest["sprites"] = nlohmann::json::object();
    fs::create_directories(out / "sprites");

    for (const auto& sp : HubSprites()) {
        const PackSpec* pk = FindPack(sp.pack);
        const PackData* data = pk ? packs.Get(*pk, res.notes) : nullptr;
        std::optional<std::pair<TextureRec, const Bytes*>> rec;
        if (data != nullptr) {
            try {
                const std::string key = std::string(sp.pack) + "|" + std::string(sp.srd_file);
                if (!srd_cache.contains(key)) {
                    std::optional<std::pair<const Bytes*, const Bytes*>> found;
                    for (const auto& pr : SrdPairs(data->m, data->v)) {
                        if (SrdMatches(pr.path, std::string(sp.srd_file))) {
                            found = std::make_pair(pr.srd, pr.srdv);
                            break;
                        }
                    }
                    srd_cache[key] = found;
                }
                if (const auto& found = srd_cache[key]) {
                    const auto [srd, srdv] = *found;
                    for (const auto& t : SrdTextures(*srd)) {
                        if (Stem(t.name) == sp.texture && srdv != nullptr && !t.pieces.empty()) {
                            rec.emplace(t, srdv);
                            break;
                        }
                    }
                }
            } catch (const std::exception& e) {
                res.notes.push_back(std::string(sp.name) + ": " + e.what());
            }
        }
        if (!rec) {
            res.missing.emplace_back(sp.name);
            res.notes.push_back("missing " + std::string(sp.name) + " (" + std::string(sp.srd_file) +
                                " > " + std::string(sp.texture) + ")");
            continue;
        }
        Image img;
        try {
            img = DecodeTexture(rec->first, *rec->second);
        } catch (const std::exception& e) {
            res.missing.emplace_back(sp.name);
            res.notes.push_back("bad " + std::string(sp.name) + ": " + e.what());
            continue;
        }
        if (sp.additive) {
            AdditiveToAlpha(img.rgba);
        }
        const std::string rel = "sprites/" + std::string(sp.name) + ".png";
        WritePng(out / "sprites" / (std::string(sp.name) + ".png"), img);
        nlohmann::json ent{{"file", rel}, {"size", {img.w, img.h}}};
        if (sp.nine != kNone) {
            ent["nine"] = sp.nine;
        }
        manifest["sprites"][std::string(sp.name)] = std::move(ent);
        ++res.sprites;
    }

    // the game's font
    const PackSpec* fpk = FindPack(kHubFontPack);
    const PackData* fdata = fpk ? packs.Get(*fpk, res.notes) : nullptr;
    if (fdata != nullptr) {
        try {
            const std::size_t n = ExportFont(*fdata, out / "font");
            manifest["font"] = {{"atlas", "font/font_atlas.png"},
                                {"metrics", "font/font_metrics.json"},
                                {"glyphs", n}};
            res.font = true;
        } catch (const std::exception& e) {
            res.missing.emplace_back("font");
            res.notes.push_back(std::string("font: ") + e.what());
        }
    } else {
        res.missing.emplace_back("font");
    }
    WriteText(out / "hub_layout.json", kHubLayoutJson);
    manifest["layout"] = "hub_layout.json";
    WriteText(out / "manifest.json", manifest.dump(1, ' ', true));
    return res;
}

BuildResult PrepareHubArt(const fs::path& data_dir, const fs::path& art_dir) {
    fs::path stage = art_dir;
    stage += ".new";
    fs::remove_all(stage);
    BuildResult res = BuildHubArt(data_dir, stage);
    if (res.sprites == 0 && !res.font) {
        fs::remove_all(stage);
        std::string why = "nothing could be extracted";
        if (!res.notes.empty()) {
            why += " (" + res.notes.front() + ")";
        }
        throw std::runtime_error(why);
    }
    fs::create_directories(art_dir);
    fs::remove(art_dir / "manifest.json");
    for (const auto& e : fs::directory_iterator(stage)) {
        const fs::path name = e.path().filename();
        if (name == "manifest.json") {
            continue;
        }
        fs::remove_all(art_dir / name);
        fs::rename(e.path(), art_dir / name);
    }
    fs::rename(stage / "manifest.json", art_dir / "manifest.json");
    fs::remove_all(stage);
    return res;
}

} // namespace JStars::Assets
