// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "jstars/launcher/firewall.h"

#include <cstdint>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#endif

namespace JStars::Launcher::Firewall {

namespace {

std::string PsQuote(const std::string& s) {
    std::string o = "'";
    for (const char c : s) {
        o += c;
        if (c == '\'') {
            o += '\''; // '' inside a single-quoted PowerShell string
        }
    }
    return o + "'";
}

// UTF-8 -> UTF-16 code units (invalid bytes become U+FFFD).
std::vector<char16_t> Utf16(const std::string& s) {
    std::vector<char16_t> out;
    for (size_t i = 0; i < s.size();) {
        const auto b = static_cast<unsigned char>(s[i]);
        uint32_t cp = 0xFFFD;
        size_t n = 1;
        if (b < 0x80) {
            cp = b;
        } else if ((b & 0xE0) == 0xC0 && i + 1 < s.size()) {
            cp = ((b & 0x1Fu) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3Fu);
            n = 2;
        } else if ((b & 0xF0) == 0xE0 && i + 2 < s.size()) {
            cp = ((b & 0x0Fu) << 12) | ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 6) |
                 (static_cast<unsigned char>(s[i + 2]) & 0x3Fu);
            n = 3;
        } else if ((b & 0xF8) == 0xF0 && i + 3 < s.size()) {
            cp = ((b & 0x07u) << 18) | ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 12) |
                 ((static_cast<unsigned char>(s[i + 2]) & 0x3Fu) << 6) | (static_cast<unsigned char>(s[i + 3]) & 0x3Fu);
            n = 4;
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

} // namespace

std::string RuleScript(const std::string& exe_utf8) {
    const std::string p = PsQuote(exe_utf8), n = PsQuote(kRuleName);
    return "$ErrorActionPreference = 'Stop'; $p = " + p + "; $n = " + n + "; "
           "Get-NetFirewallApplicationFilter -Program $p -ErrorAction SilentlyContinue | Get-NetFirewallRule | "
           "Where-Object { $_.Direction -eq 'Inbound' -and $_.Action -eq 'Block' } | Remove-NetFirewallRule; "
           "Get-NetFirewallRule -DisplayName $n -ErrorAction SilentlyContinue | Remove-NetFirewallRule; "
           "New-NetFirewallRule -DisplayName $n -Direction Inbound -Action Allow -Protocol UDP -Program $p "
           "-Profile Private,Public | Out-Null; exit 0";
}

std::string EncodeCommand(const std::string& script_utf8) {
    static constexpr char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::vector<uint8_t> bytes;
    for (const char16_t u : Utf16(script_utf8)) {
        bytes.push_back(static_cast<uint8_t>(u & 0xFF));
        bytes.push_back(static_cast<uint8_t>(u >> 8));
    }
    std::string out;
    for (size_t i = 0; i < bytes.size(); i += 3) {
        const uint32_t v = (uint32_t(bytes[i]) << 16) | (i + 1 < bytes.size() ? uint32_t(bytes[i + 1]) << 8 : 0) |
                           (i + 2 < bytes.size() ? uint32_t(bytes[i + 2]) : 0);
        out += kB64[(v >> 18) & 63];
        out += kB64[(v >> 12) & 63];
        out += i + 1 < bytes.size() ? kB64[(v >> 6) & 63] : '=';
        out += i + 2 < bytes.size() ? kB64[v & 63] : '=';
    }
    return out;
}

#ifdef _WIN32

namespace {

std::wstring Wide(const std::string& s) {
    const std::vector<char16_t> u = Utf16(s);
    return std::wstring(u.begin(), u.end());
}

std::wstring SystemExe(const wchar_t* rel) {
    wchar_t dir[MAX_PATH] = {};
    const UINT n = GetSystemDirectoryW(dir, MAX_PATH);
    return std::wstring(dir, n) + L"\\" + rel;
}

} // namespace

bool RuleExists() {
    std::wstring cmd = L"\"" + SystemExe(L"netsh.exe") + L"\" advfirewall firewall show rule name=\"" +
                       Wide(kRuleName) + L"\" dir=in";
    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        return false;
    }
    DWORD code = 1;
    if (WaitForSingleObject(pi.hProcess, 5000) == WAIT_OBJECT_0) {
        GetExitCodeProcess(pi.hProcess, &code);
    } else {
        TerminateProcess(pi.hProcess, 1);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code == 0; // netsh exits 1 when no rule matches
}

bool AddRule(const std::string& exe_utf8) {
    const std::wstring exe = SystemExe(L"WindowsPowerShell\\v1.0\\powershell.exe");
    const std::wstring args = L"-NoProfile -NonInteractive -ExecutionPolicy Bypass -WindowStyle Hidden -EncodedCommand " +
                              Wide(EncodeCommand(RuleScript(exe_utf8)));
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof sei;
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NO_CONSOLE;
    sei.lpVerb = L"runas"; // the UAC prompt
    sei.lpFile = exe.c_str();
    sei.lpParameters = args.c_str();
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei) || sei.hProcess == nullptr) {
        return false; // the player said no (ERROR_CANCELLED) or it could not start
    }
    DWORD code = 1;
    if (WaitForSingleObject(sei.hProcess, 60000) == WAIT_OBJECT_0) {
        GetExitCodeProcess(sei.hProcess, &code);
    }
    CloseHandle(sei.hProcess);
    return code == 0 && RuleExists();
}

#else

bool RuleExists() {
    return true; // nothing to ask elsewhere
}

bool AddRule(const std::string&) {
    return false;
}

#endif

} // namespace JStars::Launcher::Firewall
