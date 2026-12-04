// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cctype>
#include <cstring>

#include <nlohmann/json.hpp>

#include "jstars/extra_fighters/extra_fighters.h"

namespace JStars::ExtraFighters {

namespace {

using Bytes = std::vector<std::uint8_t>;

constexpr std::uint64_t kFnvOffset = 0xcbf29ce484222325ULL;
constexpr std::uint64_t kFnvPrime = 0x100000001b3ULL;

std::uint64_t Fnv(std::uint64_t h, std::string_view s) {
    for (const char c : s) {
        h ^= static_cast<unsigned char>(c);
        h *= kFnvPrime;
    }
    return h;
}

void PutU32(Bytes& b, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) {
        b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    }
}

void PutU64(Bytes& b, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        b.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    }
}

std::uint32_t GetU32(std::span<const std::uint8_t> image, std::uint64_t at) {
    std::uint32_t v = 0;
    std::memcpy(&v, image.data() + at, 4);
    return v;
}

/// rel32 of an instruction at `at` with length `len` that targets `target`.
std::uint32_t Rel32(std::uint64_t at, std::uint64_t len, std::uint64_t target) {
    return static_cast<std::uint32_t>(static_cast<std::int64_t>(target) -
                                      static_cast<std::int64_t>(at + len));
}

std::string Hex(std::uint64_t v) {
    char buf[24];
    std::snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(v));
    return buf;
}

std::string HexBytes(const Bytes& b) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string s;
    const std::size_t shown = std::min<std::size_t>(b.size(), 16);
    for (std::size_t i = 0; i < shown; ++i) {
        s += kDigits[b[i] >> 4];
        s += kDigits[b[i] & 15];
    }
    if (shown < b.size()) {
        s += "..(" + std::to_string(b.size()) + " bytes)";
    }
    return s;
}

// mov r64, imm32 (sign-extended): 49 c7 <modrm> imm32
Bytes MovImm(std::uint8_t modrm, std::int32_t imm) {
    Bytes b{0x49, 0xc7, modrm};
    PutU32(b, static_cast<std::uint32_t>(imm));
    return b;
}

// lea r64, [rip + disp32]: 4c 8d <modrm> disp32
Bytes LeaRip(std::uint64_t at, std::uint8_t modrm, std::uint64_t target) {
    Bytes b{0x4c, 0x8d, modrm};
    PutU32(b, Rel32(at, 7, target));
    return b;
}

// cmp rbx, imm32: 48 81 fb imm32
Bytes CmpRbx(std::uint32_t imm) {
    Bytes b{0x48, 0x81, 0xfb};
    PutU32(b, imm);
    return b;
}

// The availability reader as the stock game has it: `cmp esi,-1; je ret0` then the body.
const Bytes kReaderHead{0x83, 0xfe, 0xff, 0x74,
                        static_cast<std::uint8_t>(kReaderRet0 - (kReader + 5))};
const Bytes kReaderBodyHead{0x8d, 0x86, 0x78, 0xff, 0xff, 0xff,  // lea eax, [rsi - 0x88]
                            0x81, 0xfe, 0xc7, 0x00, 0x00, 0x00}; // cmp esi, 0xc7
const Bytes kReaderRet0Bytes{0x31, 0xc0, 0xc3};                  // xor eax, eax; ret

Bytes Stub(int unit, std::uint64_t host_hook) {
    Bytes b{0x83, 0xfe, static_cast<std::uint8_t>(unit), // cmp esi, unit
            0x75, 0x0c};                                 // jne +12 (stock path)
    if (host_hook != 0) {
        b.insert(b.end(), {0x48, 0xb8}); // mov rax, imm64
        PutU64(b, host_hook);
        b.insert(b.end(), {0xff, 0xe0}); // jmp rax (the host returns to our caller)
    } else {
        b.insert(b.end(), {0xb8, 0x01, 0x00, 0x00, 0x00, 0xc3}); // mov eax, 1; ret
        b.insert(b.end(), 6, 0xcc);
    }
    // stock path (at +0x11): cmp esi,-1; je ret0; jmp body
    b.insert(b.end(), {0x83, 0xfe, 0xff, 0x0f, 0x84});
    PutU32(b, Rel32(kStub + 0x14, 6, kReaderRet0));
    b.push_back(0xe9);
    PutU32(b, Rel32(kStub + 0x1a, 5, kReaderBody));
    b.push_back(0xcc);
    return b;
}

struct Checker {
    std::span<const std::uint8_t> image;
    std::string fail;

    bool Holds(std::uint64_t at, const Bytes& want, const char* what) {
        if (!fail.empty()) {
            return false;
        }
        if (at + want.size() > image.size()) {
            fail = std::string(what) + " at " + Hex(at) + " is outside the image";
            return false;
        }
        if (std::memcmp(image.data() + at, want.data(), want.size()) != 0) {
            fail = std::string(what) + " at " + Hex(at) + " is " +
                   HexBytes(Bytes(image.begin() + static_cast<std::ptrdiff_t>(at),
                                  image.begin() + static_cast<std::ptrdiff_t>(at + want.size()))) +
                   ", stock is " + HexBytes(want);
            return false;
        }
        return true;
    }
};

} // namespace

std::string CheckList(std::span<const std::uint32_t> list, int unit) {
    if (list.size() != static_cast<std::size_t>(kR2Count)) {
        return "the list has " + std::to_string(list.size()) + " entries, not " +
               std::to_string(kR2Count);
    }
    if (unit < 0 || static_cast<std::uint32_t>(unit) >= kFighterIds) {
        return "unit " + std::to_string(unit) + " is not a fighter id";
    }
    for (int i = 0; i < kR2Fighters; ++i) {
        const std::uint32_t v = list[static_cast<std::size_t>(i)];
        if (v >= kFighterIds) {
            return "list entry " + std::to_string(i) + " (" + std::to_string(v) +
                   ") is not a fighter id";
        }
        if (i > 0 && v <= list[static_cast<std::size_t>(i - 1)]) {
            return "list fighters are not ascending at entry " + std::to_string(i);
        }
        if (v == static_cast<std::uint32_t>(unit)) {
            return "unit " + std::to_string(unit) + " is already offered";
        }
    }
    for (int i = kR2Fighters; i < kR2Count; ++i) {
        const std::uint32_t v = list[static_cast<std::size_t>(i)];
        if (v < kSupportFirst || v >= kSupportFirst + 32) {
            return "list entry " + std::to_string(i) + " (" + std::to_string(v) +
                   ") is not a support id";
        }
        if (i > kR2Fighters && v <= list[static_cast<std::size_t>(i - 1)]) {
            return "list supports are not ascending at entry " + std::to_string(i);
        }
    }
    return {};
}

std::vector<std::uint32_t> InsertUnit(std::span<const std::uint32_t> list, int unit) {
    std::vector<std::uint32_t> out(list.begin(), list.end());
    const auto fighters_end = out.begin() + std::min<std::ptrdiff_t>(kR2Fighters, out.size());
    const auto at = std::lower_bound(out.begin(), fighters_end, static_cast<std::uint32_t>(unit));
    out.insert(at, static_cast<std::uint32_t>(unit));
    return out;
}

Plan BuildPlan(std::span<const std::uint8_t> image, const Options& opt) {
    Plan plan;
    const auto refuse = [&](std::string why) {
        plan = Plan{};
        plan.refusal = std::move(why);
        return plan;
    };
    if (!opt.relocate_list && !opt.reader_hook) {
        return refuse("nothing to patch");
    }
    if (image.size() < kTailEnd) {
        return refuse("the image is " + Hex(image.size()) + " bytes, smaller than the v1.02 eboot");
    }
    if (opt.unit < 0 || static_cast<std::uint32_t>(opt.unit) >= kFighterIds) {
        return refuse("unit " + std::to_string(opt.unit) + " is not a fighter id");
    }

    Checker c{image, {}};

    // The zero tail after the text segment's bytes (where the copy and the stub go).
    for (std::uint64_t a = kTextEnd; a < kTailEnd; ++a) {
        if (image[a] != 0) {
            return refuse("the text segment tail is not empty at " + Hex(a));
        }
    }

    // The three loops: every byte the plan reads or relies on is the stock one.
    const std::int32_t stock_start = -kR2Fighters;
    const std::uint32_t stock_end = kR2Count * 4;
    for (const auto& l : kLoops) {
        c.Holds(l.mov, MovImm(l.mov_modrm, stock_start), "loop start counter");
        c.Holds(l.lea, LeaRip(l.lea, l.lea_modrm, kR2), "loop list address");
        c.Holds(l.split, Bytes{0x49, 0x83, l.split_modrm, kR2Supports}, "loop support split");
        c.Holds(l.cmp, CmpRbx(stock_end), "loop end");
    }
    if (opt.reader_hook) {
        c.Holds(kReader, kReaderHead, "reader entry");
        c.Holds(kReaderBody, kReaderBodyHead, "reader body");
        c.Holds(kReaderRet0, kReaderRet0Bytes, "reader return 0");
    }
    if (!c.fail.empty()) {
        return refuse(c.fail);
    }

    // The list itself.
    std::vector<std::uint32_t> stock(kR2Count);
    for (int i = 0; i < kR2Count; ++i) {
        stock[static_cast<std::size_t>(i)] = GetU32(image, kR2 + 4ull * static_cast<unsigned>(i));
    }
    if (const auto why = CheckList(stock, opt.unit); !why.empty()) {
        return refuse(why);
    }

    if (opt.relocate_list) {
        plan.list = InsertUnit(stock, opt.unit);
        Write w;
        w.offset = kTail;
        w.what = "list";
        w.table = "list";
        w.old_bytes.assign(plan.list.size() * 4, 0);
        for (const auto v : plan.list) {
            PutU32(w.new_bytes, v);
        }
        plan.writes.push_back(std::move(w));
        const std::int32_t new_start = -(kR2Fighters + 1);
        const std::uint32_t new_end = static_cast<std::uint32_t>(plan.list.size() * 4);
        int n = 0;
        for (const auto& l : kLoops) {
            ++n;
            const std::string tag = "loop " + std::to_string(n);
            plan.writes.push_back({l.mov, MovImm(l.mov_modrm, stock_start),
                                   MovImm(l.mov_modrm, new_start), tag + " start counter", tag});
            plan.writes.push_back({l.lea, LeaRip(l.lea, l.lea_modrm, kR2),
                                   LeaRip(l.lea, l.lea_modrm, kTail), tag + " list address", tag});
            plan.writes.push_back({l.cmp, CmpRbx(stock_end), CmpRbx(new_end), tag + " end", tag});
        }
    }
    if (opt.reader_hook) {
        Write stub;
        stub.offset = kStub;
        stub.what = "reader stub";
        stub.table = "reader";
        stub.new_bytes = Stub(opt.unit, opt.host_hook);
        stub.old_bytes.assign(stub.new_bytes.size(), 0);
        plan.writes.push_back(std::move(stub));
        Bytes jmp{0xe9};
        PutU32(jmp, Rel32(kReader, 5, kStub));
        plan.writes.push_back({kReader, kReaderHead, jmp, "reader entry", "reader"});
    }
    // The stub must fit its slot (both variants are kStubSize bytes).
    for (const auto& w : plan.writes) {
        if (w.offset == kStub && w.new_bytes.size() > kStubSize) {
            return refuse("internal: the stub does not fit");
        }
    }
    plan.ok = true;
    return plan;
}

std::size_t ApplyPlan(std::span<std::uint8_t> image, const Plan& plan) {
    if (!plan.ok) {
        return 0;
    }
    std::size_t n = 0;
    for (const auto& w : plan.writes) {
        if (w.offset + w.new_bytes.size() > image.size()) {
            continue; // BuildPlan already refused such an image
        }
        std::memcpy(image.data() + w.offset, w.new_bytes.data(), w.new_bytes.size());
        n += w.new_bytes.size();
    }
    return n;
}

std::string Describe(const Write& w) {
    return Hex(w.offset) + " " + HexBytes(w.old_bytes) + " -> " + HexBytes(w.new_bytes);
}

std::vector<std::string> DescribeTables(const Plan& plan) {
    std::vector<std::string> lines;
    std::string table;
    for (const auto& w : plan.writes) {
        if (lines.empty() || w.table != table) {
            table = w.table;
            lines.push_back(table + ": " + Describe(w));
        } else {
            lines.back() += "; " + Describe(w);
        }
    }
    return lines;
}

// ---- settings -----------------------------------------------------------------------------------

std::optional<bool> ParseBool(std::string_view text) {
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) {
        text.remove_prefix(1);
    }
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) {
        text.remove_suffix(1);
    }
    std::string low(text);
    for (auto& ch : low) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    if (low == "1" || low == "on" || low == "true" || low == "yes") {
        return true;
    }
    if (low == "0" || low == "off" || low == "false" || low == "no") {
        return false;
    }
    return std::nullopt;
}

Setting ResolveSetting(const char* env_value, const std::optional<std::string>& launcher_json) {
    Setting s;
    if (env_value != nullptr && *env_value != '\0') {
        if (const auto b = ParseBool(env_value)) {
            s.on = *b;
            s.source = Source::Env;
            return s;
        }
        s.note = std::string("JSTARS_EXTRA_FIGHTERS=") + env_value + " is not on or off";
    }
    if (launcher_json) {
        std::string_view text = *launcher_json;
        if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
            static_cast<unsigned char>(text[1]) == 0xBB &&
            static_cast<unsigned char>(text[2]) == 0xBF) {
            text.remove_prefix(3);
        }
        const auto j = nlohmann::json::parse(text.begin(), text.end(), nullptr, false);
        if (j.is_object()) {
            const auto it = j.find("extra_fighters");
            if (it != j.end() && it->is_boolean()) {
                s.on = it->get<bool>();
                s.source = Source::LauncherFile;
                return s;
            }
            if (it != j.end() && !it->is_null()) {
                s.note += std::string(s.note.empty() ? "" : "; ") +
                          "launcher.json extra_fighters is not true or false";
            }
        }
    }
    s.on = false;
    s.source = Source::Default;
    return s;
}

// ---- the generated pack -------------------------------------------------------------------------

std::uint64_t ManifestDigest(std::string_view text) {
    std::uint64_t h = Fnv(kFnvOffset, "jstars.extra_fighters.manifest/");
    for (const char ch : text) {
        if (ch == '\r') {
            continue;
        }
        h ^= static_cast<unsigned char>(ch);
        h *= kFnvPrime;
    }
    return h;
}

PackCheck CheckPack(std::string_view text, const SizeFn& size_of) {
    PackCheck r;
    const auto refuse = [&](std::string why) {
        r = PackCheck{};
        r.note = std::move(why);
        return r;
    };
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB &&
        static_cast<unsigned char>(text[2]) == 0xBF) {
        text.remove_prefix(3);
    }
    const auto j = nlohmann::json::parse(text.begin(), text.end(), nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        return refuse("manifest.json could not be read");
    }
    const auto id = j.find("id");
    if (id == j.end() || !id->is_string() || id->get<std::string>() != "021") {
        return refuse("manifest id is not 021");
    }
    const auto tpl = j.find("template");
    if (tpl == j.end() || !tpl->is_string() || tpl->get<std::string>() != "015") {
        return refuse("manifest template is not 015");
    }
    const auto cpk = j.find("cpk");
    if (cpk == j.end() || !cpk->is_array() || cpk->empty()) {
        return refuse("manifest lists no CPKs");
    }
    for (const auto& e : *cpk) {
        const auto name_it = e.is_object() ? e.find("cpk") : e.end();
        if (!e.is_object() || name_it == e.end() || !name_it->is_string()) {
            return refuse("manifest has a CPK entry without a name");
        }
        const std::string name = name_it->get<std::string>();
        const bool plain = !name.empty() && name.find('/') == std::string::npos &&
                           name.find('\\') == std::string::npos &&
                           name.find("..") == std::string::npos && name.size() > 4 &&
                           name.compare(name.size() - 4, 4, ".cpk") == 0;
        if (!plain) {
            return refuse("manifest CPK name '" + name + "' is not a plain .cpk name");
        }
        const auto size = size_of(std::string(kCpkDir) + "/" + name);
        if (!size) {
            return refuse(name + " is missing from " + kCpkDir);
        }
        if (*size == 0) {
            return refuse(name + " is empty");
        }
        r.cpks.push_back(name);
    }
    r.ok = true;
    r.unit = kDefaultUnit;
    r.manifest_digest = ManifestDigest(text);
    r.note = "unit 021 from template 015, " + std::to_string(r.cpks.size()) + " CPKs";
    return r;
}

// ---- netplay
// -------------------------------------------------------------------------------------

std::string ConfigWord(const State& s) {
    // What the game runs: without the pack mounted it is the stock game, whatever was asked for.
    if (!s.requested || !s.mounted) {
        return "extra_fighters=off";
    }
    char buf[96];
    std::snprintf(buf, sizeof(buf), "extra_fighters=on:p%d:l%d:%016llx", s.patched ? 1 : 0,
                  s.list ? 1 : 0, static_cast<unsigned long long>(s.manifest_digest));
    return buf;
}

std::uint64_t Digest(const State& s) {
    return Fnv(kFnvOffset, ConfigWord(s));
}

} // namespace JStars::ExtraFighters
