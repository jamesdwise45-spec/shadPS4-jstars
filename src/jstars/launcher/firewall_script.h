// SPDX-FileCopyrightText: Copyright 2026 jamesdwise45-spec
// SPDX-License-Identifier: GPL-2.0-or-later
//
// firewall_script.h -- the pure parts of the J-Stars firewall rule: its per-path name and the PowerShell fallback script.
// The rule is per exe path (BRANCH_REVIEW 4: two builds in two folders each keep their own rule), named
// "J-Stars VS+ online (<8 hex of the path>)". The script never holds the path or the name as text: both travel as base64
// of their UTF-8 and are decoded inside the script (BRANCH_REVIEW 2: no quote in a folder name, typographic ones
// included, can end a string early). Host test: tests/firewall_script_test.cpp.
#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace JStars::Launcher::Firewall {

inline constexpr const char* kRuleName = "J-Stars VS+ online";   // the base; each rule adds " (<path hash>)"

// FNV-1a over the path's UTF-8 with ASCII letters folded and '/' read as a backslash (Windows paths compare that way).
inline uint32_t PathHash(std::string_view normal_utf8)
{
    uint32_t h = 2166136261u;
    for (char c : normal_utf8) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        if (c == '/') c = '\\';
        h ^= static_cast<uint8_t>(c);
        h *= 16777619u;
    }
    return h;
}

// The rule's name for this exe (the normalised path, Firewall::NormalPath).
inline std::string RuleNameFor(std::string_view normal_utf8)
{
    char hex[9];
    std::snprintf(hex, sizeof hex, "%08x", PathHash(normal_utf8));
    return std::string(kRuleName) + " (" + hex + ")";
}

inline std::string Base64(std::string_view bytes)
{
    static constexpr char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (size_t i = 0; i < bytes.size(); i += 3) {
        const auto b = [&](size_t k) { return k < bytes.size() ? static_cast<uint32_t>(static_cast<uint8_t>(bytes[k])) : 0u; };
        const uint32_t v = (b(i) << 16) | (b(i + 1) << 8) | b(i + 2);
        out += kB64[(v >> 18) & 63];
        out += kB64[(v >> 12) & 63];
        out += i + 1 < bytes.size() ? kB64[(v >> 6) & 63] : '=';
        out += i + 2 < bytes.size() ? kB64[v & 63] : '=';
    }
    return out;
}

// UTF-8 -> UTF-16 code units (invalid bytes become U+FFFD).
inline std::vector<char16_t> Utf16(std::string_view s)
{
    std::vector<char16_t> out;
    for (size_t i = 0; i < s.size();) {
        const auto at = [&](size_t k) { return static_cast<uint32_t>(static_cast<uint8_t>(s[k])); };
        const uint32_t b = at(i);
        uint32_t cp = 0xFFFD;
        size_t n = 1;
        if (b < 0x80) {
            cp = b;
        } else if ((b & 0xE0) == 0xC0 && i + 1 < s.size()) {
            cp = ((b & 0x1Fu) << 6) | (at(i + 1) & 0x3Fu), n = 2;
        } else if ((b & 0xF0) == 0xE0 && i + 2 < s.size()) {
            cp = ((b & 0x0Fu) << 12) | ((at(i + 1) & 0x3Fu) << 6) | (at(i + 2) & 0x3Fu), n = 3;
        } else if ((b & 0xF8) == 0xF0 && i + 3 < s.size()) {
            cp = ((b & 0x07u) << 18) | ((at(i + 1) & 0x3Fu) << 12) | ((at(i + 2) & 0x3Fu) << 6) | (at(i + 3) & 0x3Fu), n = 4;
        }
        i += n;
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
        } else {
            out.push_back(static_cast<char16_t>(cp));
        }
    }
    return out;
}

// The fallback script (run elevated by powershell -EncodedCommand): replaces this exe's own rule by name (a per-path
// name, so no other program's rule and no block rule is touched), then adds it: UDP in, private and public networks,
// this exe only. The path and the name are base64 inside the script, never quoted text.
inline std::string RuleScript(const std::string& normal_exe_utf8)
{
    const auto dec = [](const std::string& v) {
        return "[Text.Encoding]::UTF8.GetString([Convert]::FromBase64String('" + Base64(v) + "'))";
    };
    return "$ErrorActionPreference = 'Stop'; $p = " + dec(normal_exe_utf8) + "; $n = " + dec(RuleNameFor(normal_exe_utf8)) +
           "; Get-NetFirewallRule -DisplayName $n -ErrorAction SilentlyContinue | Remove-NetFirewallRule; "
           "New-NetFirewallRule -DisplayName $n -Direction Inbound -Action Allow -Protocol UDP -Program $p "
           "-Profile Private,Public | Out-Null; exit 0";
}

// -EncodedCommand form: base64 of the UTF-16LE text.
inline std::string EncodeCommand(const std::string& script_utf8)
{
    std::string bytes;
    for (const char16_t u : Utf16(script_utf8)) {
        bytes += static_cast<char>(u & 0xFF);
        bytes += static_cast<char>(u >> 8);
    }
    return Base64(bytes);
}

} // namespace JStars::Launcher::Firewall
