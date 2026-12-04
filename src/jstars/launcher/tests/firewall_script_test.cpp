// SPDX-FileCopyrightText: Copyright 2026 jamesdwise45-spec
// SPDX-License-Identifier: GPL-2.0-or-later
//
// Host test of launcher/firewall_script.h: the per-path rule name and the PowerShell fallback script, which never holds
// the path or the name as text (BRANCH_REVIEW 2: a folder named with ' or the typographic quotes U+2018-U+201B).
#include <string>
#include <vector>

#include "jstars/launcher/firewall_script.h"
#include "jstars/netcore/tests/check.h"

using namespace JStars::Launcher::Firewall;

static std::string Unbase64(const std::string& in)
{
    static const std::string k = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    uint32_t v = 0;
    int bits = 0;
    for (char c : in) {
        if (c == '=') break;
        const size_t p = k.find(c);
        if (p == std::string::npos) return "<bad>";
        v = (v << 6) | static_cast<uint32_t>(p), bits += 6;
        if (bits >= 8) { bits -= 8; out += static_cast<char>((v >> bits) & 0xFF); }
    }
    return out;
}

// The base64 values in the script, in order: each between "FromBase64String('" and "')".
static std::vector<std::string> Payloads(const std::string& script)
{
    std::vector<std::string> v;
    const std::string open = "FromBase64String('";
    for (size_t p = script.find(open); p != std::string::npos; p = script.find(open, p + 1)) {
        const size_t a = p + open.size(), b = script.find("')", a);
        v.push_back(script.substr(a, b - a));
    }
    return v;
}

int main(int argc, char** argv)
{
    Check::Init(argc, argv);
    // folder names with every quote PowerShell ends a single-quoted string on: ' and U+2018..U+201B
    const std::string paths[] = {
        "C:\\Games\\James\xE2\x80\x99s Games\\shadps4.exe",            // U+2019 (the usual typographic apostrophe)
        "C:\\Games\\\xE2\x80\x98quoted\xE2\x80\x99\\shadps4.exe",      // U+2018 U+2019
        "C:\\Games\\low\xE2\x80\x9A" "and\xE2\x80\x9Brev\\shadps4.exe",   // U+201A U+201B
        "C:\\Games\\O'Brien\\shadps4.exe",
        "D:\\J-Stars; Remove-NetFirewallRule -All #\\shadps4.exe",
    };
    for (const std::string& p : paths) {
        const std::string sc = RuleScript(p);
        CHECK(sc.find(p) == std::string::npos, "the path is not script text: %s", p.c_str());
        CHECK(sc.find("\xE2\x80") == std::string::npos, "no typographic quote byte in the script");
        size_t quotes = 0;
        for (char c : sc) quotes += c == '\'' ? 1 : 0;
        CHECK(quotes == 6, "only the script's own quotes ('Stop' and the two base64 values): %zu", quotes);
        const auto v = Payloads(sc);
        CHECK(v.size() == 2 && Unbase64(v[0]) == p && Unbase64(v[1]) == RuleNameFor(p), "path and name round trip");
        CHECK(!EncodeCommand(sc).empty(), "encodes");
    }
    // per-path names: two builds keep two rules; the same path in another case or with / is the same rule
    const std::string a = "C:\\J-Stars\\tb1\\shadps4.exe", b = "C:\\J-Stars\\tb2\\shadps4.exe";
    CHECK(RuleNameFor(a) != RuleNameFor(b), "two folders, two names");
    CHECK(RuleNameFor(a) == RuleNameFor("c:/j-stars/TB1/SHADPS4.EXE"), "case and slashes fold");
    CHECK(RuleNameFor(a).rfind(std::string(kRuleName) + " (", 0) == 0 && RuleNameFor(a).size() == std::string(kRuleName).size() + 11,
          "name: %s", RuleNameFor(a).c_str());
    // the script replaces only its own (per-path) name
    const std::string sc = RuleScript(a);
    CHECK(sc.find("-DisplayName $n -ErrorAction SilentlyContinue | Remove-NetFirewallRule") != std::string::npos &&
              sc.find("-Action Allow -Protocol UDP -Program $p") != std::string::npos && sc.find("Block") == std::string::npos,
          "own rule only, allow UDP");
    // base64 / UTF-16 basics
    CHECK(Base64("") == "" && Base64("f") == "Zg==" && Base64("fo") == "Zm8=" && Base64("foo") == "Zm9v", "base64");
    CHECK(EncodeCommand("A") == "QQA=", "UTF-16LE");
    CHECK(Utf16("\xE2\x80\x99").size() == 1 && Utf16("\xE2\x80\x99")[0] == u'\u2019', "UTF-16 of U+2019");
    return Check::Finish("firewall_script_test");
}
