// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "jstars/gfx/tex_pack.h"

#include <charconv>
#include <cstdio>

namespace JStars::Gfx {

namespace {

std::string_view Trim(std::string_view s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == ' ' || s.back() == '\t')) {
        s.remove_suffix(1);
    }
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
        s.remove_prefix(1);
    }
    return s;
}

template <typename T>
bool ParseNum(std::string_view s, T& out) {
    s = Trim(s);
    if (s.empty()) {
        return false;
    }
    const auto r = std::from_chars(s.data(), s.data() + s.size(), out);
    return r.ec == std::errc{} && r.ptr == s.data() + s.size();
}

bool EndsWithDds(std::string_view name) {
    if (name.size() < 4) {
        return false;
    }
    const std::string_view ext = name.substr(name.size() - 4);
    return (ext[0] == '.') && (ext[1] == 'd' || ext[1] == 'D') && (ext[2] == 'd' || ext[2] == 'D') &&
           (ext[3] == 's' || ext[3] == 'S');
}

bool SafeRelative(std::string_view file) {
    // Pack files live directly in the pack folder or below it; no absolute paths, no parent references.
    if (file.empty() || file.front() == '/' || file.front() == '\\' || file.find(':') != std::string_view::npos) {
        return false;
    }
    return file.find("..") == std::string_view::npos;
}

} // namespace

std::size_t PackIndex::LoadTsv(std::string_view text, std::vector<std::string>* errors) {
    std::size_t added = 0;
    std::size_t line_no = 0;
    while (!text.empty()) {
        const std::size_t nl = text.find('\n');
        std::string_view line = Trim(text.substr(0, nl));
        text = nl == std::string_view::npos ? std::string_view{} : text.substr(nl + 1);
        ++line_no;
        if (line.empty() || line.front() == '#') {
            continue;
        }
        std::string_view cols[7];
        std::size_t n = 0;
        while (n < 7) {
            const std::size_t tab = line.find('\t');
            cols[n++] = line.substr(0, tab);
            if (tab == std::string_view::npos) {
                break;
            }
            line = line.substr(tab + 1);
        }
        PackEntry e;
        bool ok = n == 7 && ParseKeyHex(Trim(cols[0]), e.key) && SafeRelative(Trim(cols[1])) &&
                  EndsWithDds(Trim(cols[1])) && ParseNum(cols[2], e.width) && ParseNum(cols[3], e.height) &&
                  ParseNum(cols[4], e.mips) && ParseNum(cols[5], e.dxgi) && ParseNum(cols[6], e.bytes);
        if (!ok) {
            if (errors) {
                errors->push_back("index.tsv line " + std::to_string(line_no) + ": malformed");
            }
            continue;
        }
        e.file = std::string(Trim(cols[1]));
        if (const auto it = entries_.find(e.key); it != entries_.end()) {
            known_bytes_ -= it->second.bytes;
            if (errors) {
                errors->push_back("index.tsv line " + std::to_string(line_no) + ": duplicate key, last one wins");
            }
        } else {
            ++added;
        }
        known_bytes_ += e.bytes;
        entries_[e.key] = std::move(e);
    }
    return added;
}

bool PackIndex::AddFile(std::string_view name) {
    if (!EndsWithDds(name) || name.size() < 16 + 4 || !SafeRelative(name)) {
        return false;
    }
    const std::string_view stem = name.substr(0, name.size() - 4);
    if (stem.size() > 16 && stem[16] != '_') {
        return false;
    }
    PackEntry e;
    if (!ParseKeyHex(stem.substr(0, 16), e.key)) {
        return false;
    }
    if (entries_.count(e.key)) {
        return false; // first file for a key wins
    }
    e.file = std::string(name);
    entries_[e.key] = std::move(e);
    return true;
}

Fit CheckFit(const OrigTex& orig, const DdsInfo& repl) {
    Fit fit;
    if (!IsReplaceableSource(orig.family)) {
        fit.reason = "original format is not replaceable";
        return fit;
    }
    if (orig.width == 0 || orig.height == 0) {
        fit.reason = "original has no size";
        return fit;
    }
    const FormatInfo* f = FromDxgi(repl.dxgi);
    if (!f || !IsReplacementFormat(f->family)) {
        fit.reason = "replacement format not allowed";
        return fit;
    }
    if (repl.cube || repl.array_size != 1 || repl.depth != 1) {
        fit.reason = "replacement must be a single 2D image";
        return fit;
    }
    if (repl.width > kMaxReplacementDim || repl.height > kMaxReplacementDim) {
        fit.reason = "replacement too large";
        return fit;
    }
    if (repl.width % orig.width != 0) {
        fit.reason = "width is not an integer multiple";
        return fit;
    }
    const std::uint32_t s = repl.width / orig.width;
    if (s < 1 || s > kMaxScale) {
        fit.reason = "scale out of range";
        return fit;
    }
    if (static_cast<std::uint64_t>(orig.height) * s != repl.height) {
        fit.reason = "height does not match the width scale";
        return fit;
    }
    if (repl.mips < orig.levels) {
        fit.reason = "fewer mips than the original";
        return fit;
    }
    fit.ok = true;
    fit.scale = s;
    return fit;
}

std::string DumpJson(const DumpMeta& m) {
    char buf[1024];
    const auto& d = m.desc;
    std::snprintf(buf, sizeof(buf),
                  "{\n"
                  "  \"key\": \"%s\",\n"
                  "  \"key_version\": %u,\n"
                  "  \"width\": %u,\n"
                  "  \"height\": %u,\n"
                  "  \"depth\": %u,\n"
                  "  \"levels\": %u,\n"
                  "  \"layers\": %u,\n"
                  "  \"cube\": %s,\n"
                  "  \"image_type\": %u,\n"
                  "  \"vk_format\": %u,\n"
                  "  \"backing_vk_format\": %u,\n"
                  "  \"dxgi_format\": %u,\n"
                  "  \"srgb\": %s,\n"
                  "  \"tile_mode\": %u,\n"
                  "  \"pitch\": %u,\n"
                  "  \"num_bits\": %u,\n"
                  "  \"guest_size\": %u,\n"
                  "  \"bytes\": %llu,\n"
                  "  \"first_tick\": %llu\n"
                  "}\n",
                  KeyHex(m.key).c_str(), kKeyVersion, d.width, d.height, d.depth, d.levels, d.layers,
                  m.cube ? "true" : "false", d.type, d.vk_format, m.backing_vk_format, m.dxgi,
                  m.srgb ? "true" : "false", d.tile_mode, d.pitch, d.num_bits, d.guest_size,
                  static_cast<unsigned long long>(m.bytes), static_cast<unsigned long long>(m.first_tick));
    return buf;
}

} // namespace JStars::Gfx
