// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// extra_fighters_test.cpp -- the patch planner against a synthetic image (stock instruction
// encodings written by hand at the v1.02 sites, a made-up offered-units list; no game bytes):
// byte checks, the relocation math (the loops are re-run from the patched bytes), refusal on any
// mismatch, the reader stub, plus the setting, the pack check and the netplay word.
//
// Build: clang++ -std=c++20 -I src -I externals/json/include
//        src/jstars/extra_fighters/tests/extra_fighters_test.cpp
//        src/jstars/extra_fighters/extra_fighters.cpp -o extra_fighters_test

#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "jstars/extra_fighters/extra_fighters.h"
#include "jstars/netcore/tests/check.h"

using namespace JStars::ExtraFighters;
using Bytes = std::vector<std::uint8_t>;

namespace {

constexpr std::size_t kImageSize = 0x734000 + 0x2000; // text (page-padded) + a bit of data

void Put(Bytes& img, std::uint64_t at, const Bytes& b) {
    std::memcpy(img.data() + at, b.data(), b.size());
}

void Put32(Bytes& img, std::uint64_t at, std::uint32_t v) {
    std::memcpy(img.data() + at, &v, 4);
}

std::uint32_t Get32(const Bytes& img, std::uint64_t at) {
    std::uint32_t v = 0;
    std::memcpy(&v, img.data() + at, 4);
    return v;
}

std::uint64_t Get64(const Bytes& img, std::uint64_t at) {
    std::uint64_t v = 0;
    std::memcpy(&v, img.data() + at, 8);
    return v;
}

std::uint64_t RelTarget(const Bytes& img, std::uint64_t disp_at, std::uint64_t next) {
    return next + static_cast<std::int64_t>(static_cast<std::int32_t>(Get32(img, disp_at)));
}

// A made-up list with the stock shape: 39 fighters (0..41 without 5, 21, 30), 13 supports.
std::vector<std::uint32_t> SyntheticList() {
    std::vector<std::uint32_t> l;
    for (std::uint32_t i = 0; i < 42; ++i) {
        if (i != 5 && i != 21 && i != 30) {
            l.push_back(i);
        }
    }
    for (std::uint32_t i = 200; i < 213; ++i) {
        l.push_back(i);
    }
    return l;
}

// The stock encodings at the v1.02 sites, written independently of the planner.
Bytes StockImage() {
    Bytes img(kImageSize, 0x90); // filler: anything not zero, so only the tail is empty
    std::memset(img.data() + 0x7300e4, 0, 0x734000 - 0x7300e4);
    struct Site {
        std::uint64_t mov, lea, split, cmp;
        Bytes mov_b, lea_op, split_b;
    };
    const Site sites[3] = {
        {0x275680,
         0x275687,
         0x27569a,
         0x2756db,
         {0x49, 0xc7, 0xc4},
         {0x4c, 0x8d, 0x2d},
         {0x49, 0x83, 0xfc, 0x0d}},
        {0x275aec,
         0x275af3,
         0x275b0a,
         0x275b4b,
         {0x49, 0xc7, 0xc7},
         {0x4c, 0x8d, 0x25},
         {0x49, 0x83, 0xff, 0x0d}},
        {0x275ccc,
         0x275cd3,
         0x275cea,
         0x275d2b,
         {0x49, 0xc7, 0xc7},
         {0x4c, 0x8d, 0x25},
         {0x49, 0x83, 0xff, 0x0d}},
    };
    for (const auto& s : sites) {
        Bytes mov = s.mov_b;
        mov.insert(mov.end(), {0xd9, 0xff, 0xff, 0xff}); // -39
        Put(img, s.mov, mov);
        Put(img, s.lea, s.lea_op);
        Put32(img, s.lea + 3, static_cast<std::uint32_t>(0x540260 - (s.lea + 7)));
        Put(img, s.split, s.split_b);
        Put(img, s.cmp, {0x48, 0x81, 0xfb, 0xd0, 0x00, 0x00, 0x00});
    }
    Put(img, 0x275e90, {0x83, 0xfe, 0xff, 0x74, 0x2f});
    Put(img, 0x275e95, {0x8d, 0x86, 0x78, 0xff, 0xff, 0xff, 0x81, 0xfe, 0xc7, 0x00, 0x00, 0x00});
    Put(img, 0x275ec4, {0x31, 0xc0, 0xc3});
    const auto list = SyntheticList();
    for (std::size_t i = 0; i < list.size(); ++i) {
        Put32(img, 0x540260 + 4 * i, list[i]);
    }
    return img;
}

// Re-runs one of the game's loops from the bytes in `img` (counter start, list address, support
// split and end all decoded from the instructions) and returns the bits it sets in the mask.
std::set<int> RunLoop(const Bytes& img, const LoopSite& l, bool* ended) {
    const std::int64_t start = static_cast<std::int32_t>(Get32(img, l.mov + 3));
    const std::uint64_t list = RelTarget(img, l.lea + 3, l.lea + 7);
    const std::uint64_t split = img[l.split + 3];
    const std::uint64_t end = Get32(img, l.cmp + 3);
    std::uint32_t mask[4] = {};
    std::uint64_t rbx = 0;
    std::int64_t counter = start;
    *ended = false;
    for (int guard = 0; guard < 256; ++guard) {
        const std::uint32_t eax = Get32(img, list + rbx);
        std::int32_t ecx = static_cast<std::int32_t>(eax) - 136;
        if (static_cast<std::uint64_t>(counter) >= split) {
            ecx = static_cast<std::int32_t>(eax);
        }
        if (ecx >= 0 && ecx < 128) {
            mask[ecx / 32] |= 1u << (ecx & 31);
        }
        rbx += 4;
        ++counter;
        if (rbx == end) {
            *ended = true;
            break;
        }
    }
    std::set<int> bits;
    for (int b = 0; b < 128; ++b) {
        if (mask[b / 32] & (1u << (b & 31))) {
            bits.insert(b);
        }
    }
    return bits;
}

std::set<int> ExpectedBits(bool with_unit) {
    std::set<int> bits;
    for (const auto v : SyntheticList()) {
        bits.insert(v >= 200 ? static_cast<int>(v) - 136 : static_cast<int>(v));
    }
    if (with_unit) {
        bits.insert(21);
    }
    return bits;
}

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    const Bytes stock = StockImage();
    constexpr std::uint64_t kHook = 0x00007ff612345678ULL;

    { // the stock loops, re-run from the synthetic bytes, set the list's bits (the emulation is
      // right)
        for (const auto& l : kLoops) {
            bool ended = false;
            const auto bits = RunLoop(stock, l, &ended);
            CHECK(ended, "stock loop at %#llx ends", (unsigned long long)l.mov);
            CHECK(bits == ExpectedBits(false), "stock loop bits (%zu)", bits.size());
        }
    }

    { // the default: reader hook only, the list is not relocated
        const Plan plan = BuildPlan(stock, Options{});
        CHECK(plan.ok && plan.list.empty() && plan.writes.size() == 2, "default plan: %zu writes",
              plan.writes.size());
        Bytes img = stock;
        ApplyPlan(img, plan);
        for (const auto& l : kLoops) {
            bool ended = false;
            CHECK(RunLoop(img, l, &ended) == ExpectedBits(false) && ended, "default: loops stock");
        }
        for (std::uint64_t a = kTail; a < kStub; ++a) {
            CHECK(img[a] == 0, "default: list slot empty at %#llx", (unsigned long long)a);
        }
    }

    { // the full plan on a stock image (list opt-in)
        Options opt;
        opt.relocate_list = true;
        opt.host_hook = kHook;
        const Plan plan = BuildPlan(stock, opt);
        CHECK(plan.ok, "plan refused: %s", plan.refusal.c_str());
        // 1 list + 3 x (start, address, end) + stub + reader entry
        CHECK(plan.writes.size() == 12, "writes %zu", plan.writes.size());
        CHECK(plan.list.size() == 53, "list %zu", plan.list.size());
        // every write's old bytes are what the image holds
        for (const auto& w : plan.writes) {
            CHECK(std::memcmp(stock.data() + w.offset, w.old_bytes.data(), w.old_bytes.size()) == 0,
                  "old bytes of %s", w.what.c_str());
            CHECK(w.old_bytes.size() == w.new_bytes.size(), "same length for %s", w.what.c_str());
        }

        Bytes img = stock;
        const std::size_t n = ApplyPlan(img, plan);
        CHECK(n == 212 + 9 * 7 + 32 + 5, "bytes written %zu", n);

        // only the planned ranges changed
        std::map<std::uint64_t, std::uint64_t> ranges;
        for (const auto& w : plan.writes) {
            ranges[w.offset] = w.offset + w.new_bytes.size();
        }
        std::size_t stray = 0;
        for (std::size_t i = 0; i < img.size(); ++i) {
            if (img[i] == stock[i]) {
                continue;
            }
            auto it = ranges.upper_bound(i);
            if (it == ranges.begin() || i >= std::prev(it)->second) {
                ++stray;
            }
        }
        CHECK(stray == 0, "%zu bytes changed outside the plan", stray);

        // the relocated list: the unit inserted in order among the fighters, supports last
        std::vector<std::uint32_t> want = SyntheticList();
        want.insert(want.begin() + 20, 21); // after 20 (0..20 without 5 = 20 entries)
        for (std::size_t i = 0; i < want.size(); ++i) {
            CHECK(Get32(img, kTail + 4 * i) == want[i], "list[%zu] = %u, want %u", i,
                  Get32(img, kTail + 4 * i), want[i]);
        }
        CHECK(plan.list == want, "plan.list");
        // the stock list stays where it was (unpatched)
        CHECK(std::memcmp(img.data() + kR2, stock.data() + kR2, 52 * 4) == 0, "stock list kept");

        // each loop: start -40, list at the copy, end 0xd4, split kept; re-run sets bit 21
        for (const auto& l : kLoops) {
            CHECK(static_cast<std::int32_t>(Get32(img, l.mov + 3)) == -40, "start counter");
            CHECK(img[l.mov] == 0x49 && img[l.mov + 1] == 0xc7 && img[l.mov + 2] == l.mov_modrm,
                  "mov opcode kept");
            CHECK(RelTarget(img, l.lea + 3, l.lea + 7) == kTail, "lea -> %#llx",
                  (unsigned long long)RelTarget(img, l.lea + 3, l.lea + 7));
            CHECK(img[l.lea] == 0x4c && img[l.lea + 1] == 0x8d && img[l.lea + 2] == l.lea_modrm,
                  "lea opcode kept");
            CHECK(Get32(img, l.cmp + 3) == 0xd4, "end %#x", Get32(img, l.cmp + 3));
            CHECK(img[l.split + 3] == 13, "split kept");
            bool ended = false;
            const auto bits = RunLoop(img, l, &ended);
            CHECK(ended, "patched loop ends");
            CHECK(bits == ExpectedBits(true), "patched loop bits (%zu)", bits.size());
            CHECK(bits.count(21) == 1 && bits.count(64) == 1 && bits.count(76) == 1,
                  "bit 21 and supports 64..76");
        }

        // the reader: entry jumps to the stub; the stub sends the unit to the host and everyone
        // else back to the stock code
        CHECK(img[kReader] == 0xe9 && RelTarget(img, kReader + 1, kReader + 5) == kStub,
              "reader entry -> stub");
        CHECK(img[kReaderBody] == 0x8d, "reader body untouched");
        const std::uint64_t s = kStub;
        CHECK(img[s] == 0x83 && img[s + 1] == 0xfe && img[s + 2] == 21, "stub cmp esi, 21");
        CHECK(img[s + 3] == 0x75 && s + 5 + img[s + 4] == s + 0x11, "stub jne -> stock path");
        CHECK(img[s + 5] == 0x48 && img[s + 6] == 0xb8 && Get64(img, s + 7) == kHook,
              "stub mov rax, hook");
        CHECK(img[s + 0xf] == 0xff && img[s + 0x10] == 0xe0, "stub jmp rax");
        CHECK(img[s + 0x11] == 0x83 && img[s + 0x12] == 0xfe && img[s + 0x13] == 0xff,
              "stub cmp esi, -1");
        CHECK(img[s + 0x14] == 0x0f && img[s + 0x15] == 0x84 &&
                  RelTarget(img, s + 0x16, s + 0x1a) == kReaderRet0,
              "stub je -> return 0");
        CHECK(img[s + 0x1a] == 0xe9 && RelTarget(img, s + 0x1b, s + 0x1f) == kReaderBody,
              "stub jmp -> reader body");
        CHECK(s + 0x20 <= kTailEnd && kTail + 53 * 4 <= kStub, "list and stub fit the tail");

        // one log line per table
        const auto lines = DescribeTables(plan);
        CHECK(lines.size() == 5, "tables %zu", lines.size());
        CHECK(lines.size() == 5 && lines[0].rfind("list: 0x730100 ", 0) == 0 &&
                  lines[1].rfind("loop 1: 0x275680 49c7c4d9ffffff -> 49c7c4d8ffffff; 0x275687 ",
                                 0) == 0 &&
                  lines[4].rfind("reader: 0x7301e0 ", 0) == 0 &&
                  lines[4].find("; 0x275e90 83feff742f -> e9") != std::string::npos,
              "table lines");

        // a second plan on the patched image refuses (sites no longer stock)
        const Plan again = BuildPlan(img, opt);
        CHECK(!again.ok && again.writes.empty(), "second plan refused");
    }

    { // guest-only stub (no host call)
        Options opt;
        const Plan plan = BuildPlan(stock, opt);
        CHECK(plan.ok, "guest-only plan");
        Bytes img = stock;
        ApplyPlan(img, plan);
        const std::uint64_t s = kStub;
        CHECK(img[s + 5] == 0xb8 && Get32(img, s + 6) == 1 && img[s + 10] == 0xc3,
              "stub mov eax, 1; ret");
        CHECK(img[s + 0x11] == 0x83, "stock path at the same place");
    }

    { // reader hook only / list only
        Options a;
        a.relocate_list = false;
        const Plan pa = BuildPlan(stock, a);
        CHECK(pa.ok && pa.writes.size() == 2 && pa.list.empty(), "reader only: %zu",
              pa.writes.size());
        Options b;
        b.relocate_list = true;
        b.reader_hook = false;
        const Plan pb = BuildPlan(stock, b);
        CHECK(pb.ok && pb.writes.size() == 10, "list only: %zu", pb.writes.size());
        Options c;
        c.relocate_list = false;
        c.reader_hook = false;
        CHECK(!BuildPlan(stock, c).ok, "nothing to do refuses");
    }

    { // refusal on any mismatch: one changed byte anywhere the plan relies on
        std::vector<std::pair<std::uint64_t, const char*>> pokes;
        for (const auto& l : kLoops) {
            for (std::uint64_t k = 0; k < 7; ++k) {
                pokes.push_back({l.mov + k, "mov"});
                pokes.push_back({l.lea + k, "lea"});
                pokes.push_back({l.cmp + k, "cmp"});
            }
            for (std::uint64_t k = 0; k < 4; ++k) {
                pokes.push_back({l.split + k, "split"});
            }
        }
        for (std::uint64_t k = 0; k < 5; ++k) {
            pokes.push_back({kReader + k, "reader head"});
        }
        for (std::uint64_t k = 0; k < 12; ++k) {
            pokes.push_back({kReaderBody + k, "reader body"});
        }
        for (std::uint64_t k = 0; k < 3; ++k) {
            pokes.push_back({kReaderRet0 + k, "reader ret0"});
        }
        pokes.push_back({kTextEnd, "tail start"});
        pokes.push_back({kTail, "list slot"});
        pokes.push_back({kStub + 7, "stub slot"});
        pokes.push_back({kTailEnd - 1, "tail end"});
        int refused = 0;
        for (const auto& [at, what] : pokes) {
            Bytes img = stock;
            img[at] ^= 0x01;
            const Bytes before = img;
            Options opt;
            opt.host_hook = kHook;
            const Plan p = BuildPlan(img, opt);
            if (!p.ok && p.writes.empty() && !p.refusal.empty()) {
                ++refused;
            } else {
                CHECK(false, "not refused: %s at %#llx", what, (unsigned long long)at);
            }
            CHECK(ApplyPlan(img, p) == 0 && img == before, "refused plan writes nothing (%s)",
                  what);
        }
        CHECK(refused == static_cast<int>(pokes.size()), "refused %d of %zu", refused,
              pokes.size());
    }

    { // refusal on the list's shape
        auto with_list = [&](std::vector<std::uint32_t> l) {
            Bytes img = stock;
            for (std::size_t i = 0; i < l.size(); ++i) {
                Put32(img, kR2 + 4 * i, l[i]);
            }
            return BuildPlan(img, Options{});
        };
        auto l = SyntheticList();
        l[19] = 21; // unit already offered (replaces 22, still ascending)
        CHECK(!with_list(l).ok, "unit already offered");
        l = SyntheticList();
        std::swap(l[3], l[4]);
        CHECK(!with_list(l).ok, "fighters out of order");
        l = SyntheticList();
        l[38] = 42; // not a fighter id
        CHECK(!with_list(l).ok, "fighter id out of range");
        l = SyntheticList();
        l[40] = 150; // not a support id
        CHECK(!with_list(l).ok, "support id out of range");
        l = SyntheticList();
        l[51] = 300;
        CHECK(!with_list(l).ok, "support id too high");
        CHECK(with_list(SyntheticList()).ok, "synthetic list accepted");
        CHECK(!CheckList(std::vector<std::uint32_t>(51, 0), 21).empty(), "wrong count");
    }

    { // other refusals
        CHECK(!BuildPlan(Bytes(0x1000, 0), Options{}).ok, "small image");
        Options o;
        o.unit = 42;
        CHECK(!BuildPlan(stock, o).ok, "unit 42 is not a fighter id");
        o.unit = -1;
        CHECK(!BuildPlan(stock, o).ok, "unit -1");
        o.relocate_list = true;
        o.unit = 30; // another free slot of the synthetic list works the same way
        const Plan p = BuildPlan(stock, o);
        CHECK(p.ok && p.list.size() == 53 && p.list[28] == 30 && p.list[27] == 29,
              "unit 30 inserted");
    }

    { // insertion helper
        const auto out = InsertUnit(SyntheticList(), 5);
        CHECK(out.size() == 53 && out[5] == 5 && out[4] == 4 && out[6] == 6, "insert 5");
        const auto first = InsertUnit(std::vector<std::uint32_t>{1, 2, 200}, 0);
        CHECK(first.size() == 4 && first[0] == 0, "insert at the front");
    }

    { // Describe
        Write w{0x275680,
                {0x49, 0xc7, 0xc4, 0xd9, 0xff, 0xff, 0xff},
                {0x49, 0xc7, 0xc4, 0xd8, 0xff, 0xff, 0xff},
                "x",
                "x"};
        CHECK(Describe(w) == "0x275680 49c7c4d9ffffff -> 49c7c4d8ffffff", "%s",
              Describe(w).c_str());
        Write big{kTail, Bytes(212, 0), Bytes(212, 1), "list", "list"};
        CHECK(Describe(big).find("(212 bytes)") != std::string::npos, "long write shortened");
    }

    { // the setting: environment, launcher.json, default (off)
        CHECK(ParseBool(" ON ") == true && ParseBool("0") == false && ParseBool("yes") == true &&
                  !ParseBool("2") && !ParseBool(""),
              "bool words");
        auto s = ResolveSetting(nullptr, std::nullopt);
        CHECK(!s.on && s.source == Source::Default && s.note.empty(), "default off");
        s = ResolveSetting("1", std::string(R"({"extra_fighters": false})"));
        CHECK(s.on && s.source == Source::Env, "env wins");
        s = ResolveSetting("0", std::string(R"({"extra_fighters": true})"));
        CHECK(!s.on && s.source == Source::Env, "env off wins");
        s = ResolveSetting(nullptr, std::string("\xEF\xBB\xBF{\"extra_fighters\": true}"));
        CHECK(s.on && s.source == Source::LauncherFile, "launcher.json (BOM)");
        s = ResolveSetting("maybe", std::string(R"({"extra_fighters": true})"));
        CHECK(s.on && s.source == Source::LauncherFile && !s.note.empty(), "bad env falls through");
        s = ResolveSetting(nullptr, std::string(R"({"extra_fighters": "yes"})"));
        CHECK(!s.on && s.source == Source::Default && !s.note.empty(), "non-bool json");
        s = ResolveSetting(nullptr, std::string("not json"));
        CHECK(!s.on && s.source == Source::Default, "bad json");
        s = ResolveSetting("", std::string(R"({"mode": "enhanced"})"));
        CHECK(!s.on && s.source == Source::Default, "empty env, no key");
    }

    { // the pack check
        const std::string good = R"({"id": "021", "template": "015",
            "cpk": [{"cpk": "partition_op_a_ps4.cpk", "replaced": 1}, {"cpk": "partition_op_b_ps4.cpk"}]})";
        std::map<std::string, std::uint64_t> files{{"data/PS4/partition_op_a_ps4.cpk", 100},
                                                   {"data/PS4/partition_op_b_ps4.cpk", 5}};
        auto size_of = [&](const std::string& rel) -> std::optional<std::uint64_t> {
            const auto it = files.find(rel);
            return it == files.end() ? std::nullopt : std::optional<std::uint64_t>(it->second);
        };
        auto r = CheckPack(good, size_of);
        CHECK(r.ok && r.unit == 21 && r.cpks.size() == 2 &&
                  r.manifest_digest == ManifestDigest(good),
              "good pack: %s", r.note.c_str());
        CHECK(!CheckPack(R"({"id": "022", "template": "015", "cpk": [{"cpk": "a.cpk"}]})", size_of)
                   .ok,
              "wrong id");
        CHECK(!CheckPack(R"({"id": "021", "template": "016", "cpk": [{"cpk": "a.cpk"}]})", size_of)
                   .ok,
              "wrong template");
        CHECK(!CheckPack(R"({"id": "021", "template": "015", "cpk": []})", size_of).ok, "no cpks");
        CHECK(
            !CheckPack(R"({"id": "021", "template": "015", "cpk": [{"cpk": "../x.cpk"}]})", size_of)
                 .ok,
            "path in name");
        CHECK(!CheckPack(R"({"id": "021", "template": "015", "cpk": [{"cpk": "sub/x.cpk"}]})",
                         size_of)
                   .ok,
              "folder in name");
        CHECK(!CheckPack(R"({"id": "021", "template": "015", "cpk": [{"cpk": "x.bin"}]})", size_of)
                   .ok,
              "not a cpk");
        CHECK(!CheckPack(R"({"id": "021", "template": "015", "cpk": [{"cpk": "missing.cpk"}]})",
                         size_of)
                   .ok,
              "missing cpk");
        files["data/PS4/partition_op_b_ps4.cpk"] = 0;
        CHECK(!CheckPack(good, size_of).ok, "empty cpk");
        CHECK(!CheckPack("{", size_of).ok, "bad json");
        CHECK(ManifestDigest("a\r\nb") == ManifestDigest("a\nb"), "CR ignored");
        CHECK(ManifestDigest("a\nb") != ManifestDigest("a\nc"), "content counts");
    }

    { // the netplay word: off on both PCs matches; any difference does not
        const State off{};
        State on;
        on.requested = on.mounted = on.patched = on.list = true;
        on.manifest_digest = 0x1122334455667788ULL;
        CHECK(ConfigWord(off) == "extra_fighters=off", "%s", ConfigWord(off).c_str());
        CHECK(ConfigWord(on) == "extra_fighters=on:p1:l1:1122334455667788", "%s",
              ConfigWord(on).c_str());
        CHECK(Digest(off) == Digest(State{}), "off stable");
        CHECK(Digest(on) != Digest(off), "on != off");
        State other = on;
        other.manifest_digest ^= 1;
        CHECK(Digest(other) != Digest(on), "another pack differs");
        other = on;
        other.patched = false;
        CHECK(Digest(other) != Digest(on), "unpatched differs");
        other = on;
        other.list = false;
        CHECK(Digest(other) != Digest(on), "list choice differs");
        State refused;
        refused.requested = true; // on, but the pack was refused: the game runs stock
        refused.manifest_digest = 7;
        CHECK(ConfigWord(refused) == "extra_fighters=off" && Digest(refused) == Digest(off), "%s",
              ConfigWord(refused).c_str());
    }

    return Check::Finish("extra_fighters_test");
}
