// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "jstars/launcher/firewall.h"

#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#include <oleauto.h>
#include <netfw.h>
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

// Adds (or replaces) only J-Stars' own Allow rule. The player's other rules, block rules included, are never touched
// (the dialog says nothing else changes; a block rule gets its own message, Firewall::Decide).
std::string RuleScript(const std::string& exe_utf8) {
    const std::string p = PsQuote(exe_utf8), n = PsQuote(kRuleName);
    return "$ErrorActionPreference = 'Stop'; $p = " + p + "; $n = " + n + "; "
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

std::filesystem::path SelfExe() {
    std::wstring buf(32768, wchar_t{0});
    const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    buf.resize(n);
    return std::filesystem::path(buf);
}

/// What Windows Firewall says about this program. Reading needs no admin rights; nothing is changed.
Status Query(const std::filesystem::path& exe) {
    Status st;
    const HRESULT ci = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool uninit = SUCCEEDED(ci);
    INetFwPolicy2* pol = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(NetFwPolicy2), nullptr, CLSCTX_INPROC_SERVER,
                                   __uuidof(INetFwPolicy2), reinterpret_cast<void**>(&pol))) &&
        pol != nullptr) {
        long types = 0;
        pol->get_CurrentProfileTypes(&types);
        bool any_on = false, any_notify = false;
        for (const NET_FW_PROFILE_TYPE2 p :
             {NET_FW_PROFILE2_DOMAIN, NET_FW_PROFILE2_PRIVATE, NET_FW_PROFILE2_PUBLIC}) {
            if ((types & p) == 0) {
                continue;
            }
            VARIANT_BOOL on = VARIANT_FALSE, off = VARIANT_TRUE;
            if (SUCCEEDED(pol->get_FirewallEnabled(p, &on)) && on == VARIANT_TRUE) {
                any_on = true;
                if (SUCCEEDED(pol->get_NotificationsDisabled(p, &off)) && off == VARIANT_FALSE) {
                    any_notify = true;
                }
            }
        }
        st.enabled = any_on;
        st.notifications = any_notify;
        std::error_code ec;
        const std::wstring want = std::filesystem::weakly_canonical(exe, ec).wstring();
        INetFwRules* rules = nullptr;
        if (SUCCEEDED(pol->get_Rules(&rules)) && rules != nullptr) {
            IUnknown* unk = nullptr;
            if (SUCCEEDED(rules->get__NewEnum(&unk)) && unk != nullptr) {
                IEnumVARIANT* en = nullptr;
                if (SUCCEEDED(unk->QueryInterface(__uuidof(IEnumVARIANT), reinterpret_cast<void**>(&en))) &&
                    en != nullptr) {
                    st.known = true;
                    VARIANT v;
                    VariantInit(&v);
                    ULONG got = 0;
                    while (en->Next(1, &v, &got) == S_OK && got == 1) {
                        if (v.vt == VT_DISPATCH && v.pdispVal != nullptr) {
                            INetFwRule* r = nullptr;
                            if (SUCCEEDED(v.pdispVal->QueryInterface(__uuidof(INetFwRule),
                                                                     reinterpret_cast<void**>(&r))) &&
                                r != nullptr) {
                                BSTR app = nullptr;
                                if (SUCCEEDED(r->get_ApplicationName(&app)) && app != nullptr) {
                                    if (_wcsicmp(app, want.c_str()) == 0) {
                                        st.rule = true;
                                        VARIANT_BOOL on = VARIANT_FALSE;
                                        NET_FW_RULE_DIRECTION dir = NET_FW_RULE_DIR_OUT;
                                        NET_FW_ACTION act = NET_FW_ACTION_ALLOW;
                                        if (SUCCEEDED(r->get_Enabled(&on)) && on == VARIANT_TRUE &&
                                            SUCCEEDED(r->get_Direction(&dir)) && dir == NET_FW_RULE_DIR_IN &&
                                            SUCCEEDED(r->get_Action(&act)) && act == NET_FW_ACTION_BLOCK) {
                                            st.blocked = true;
                                        }
                                    }
                                    SysFreeString(app);
                                }
                                r->Release();
                            }
                        }
                        VariantClear(&v);
                    }
                    en->Release();
                }
                unk->Release();
            }
            rules->Release();
        }
        pol->Release();
    }
    if (uninit) {
        CoUninitialize();
    }
    return st;
}

namespace {

// Elevated: our own exe with kHelperArg. -1: could not start (not the player's "No"); 0: the player said no;
// otherwise 1 + the helper's exit code.
int RunOwnHelper() {
    const std::wstring self = SelfExe().wstring();
    const std::wstring arg = Wide(kHelperArg);
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof sei;
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NO_CONSOLE;
    sei.lpVerb = L"runas"; // the UAC prompt, naming this program
    sei.lpFile = self.c_str();
    sei.lpParameters = arg.c_str();
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei) || sei.hProcess == nullptr) {
        return GetLastError() == ERROR_CANCELLED ? 0 : -1;
    }
    DWORD code = 1;
    if (WaitForSingleObject(sei.hProcess, 60000) == WAIT_OBJECT_0) {
        GetExitCodeProcess(sei.hProcess, &code);
    }
    CloseHandle(sei.hProcess);
    return 1 + static_cast<int>(code);
}

// The rule itself, through the firewall's own COM API (elevated only): every rule named kRuleName goes, then one
// inbound UDP allow rule for `exe`, private and public networks. Other rules, block rules included, are never touched.
bool WriteRule(const std::wstring& exe) {
    const HRESULT ci = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool uninit = SUCCEEDED(ci);
    bool ok = false;
    INetFwPolicy2* pol = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(NetFwPolicy2), nullptr, CLSCTX_INPROC_SERVER, __uuidof(INetFwPolicy2),
                                   reinterpret_cast<void**>(&pol))) &&
        pol != nullptr) {
        INetFwRules* rules = nullptr;
        if (SUCCEEDED(pol->get_Rules(&rules)) && rules != nullptr) {
            BSTR name = SysAllocString(Wide(kRuleName).c_str());
            for (int i = 0; i < 64; ++i) { // Remove takes one rule of that name per call
                INetFwRule* old = nullptr;
                if (FAILED(rules->Item(name, &old)) || old == nullptr) {
                    break;
                }
                old->Release();
                if (FAILED(rules->Remove(name))) {
                    break;
                }
            }
            INetFwRule* r = nullptr;
            if (SUCCEEDED(CoCreateInstance(__uuidof(NetFwRule), nullptr, CLSCTX_INPROC_SERVER, __uuidof(INetFwRule),
                                           reinterpret_cast<void**>(&r))) &&
                r != nullptr) {
                BSTR app = SysAllocString(exe.c_str());
                const bool set = SUCCEEDED(r->put_Name(name)) && SUCCEEDED(r->put_ApplicationName(app)) &&
                                 SUCCEEDED(r->put_Protocol(17)) && // UDP
                                 SUCCEEDED(r->put_Direction(NET_FW_RULE_DIR_IN)) &&
                                 SUCCEEDED(r->put_Action(NET_FW_ACTION_ALLOW)) &&
                                 SUCCEEDED(r->put_Profiles(NET_FW_PROFILE2_PRIVATE | NET_FW_PROFILE2_PUBLIC)) &&
                                 SUCCEEDED(r->put_Enabled(VARIANT_TRUE));
                ok = set && SUCCEEDED(rules->Add(r));
                SysFreeString(app);
                r->Release();
            }
            SysFreeString(name);
            rules->Release();
        }
        pol->Release();
    }
    if (uninit) {
        CoUninitialize();
    }
    return ok;
}

} // namespace

int RunHelper() {
    return WriteRule(SelfExe().wstring()) ? 0 : 2;
}

bool AddRule(const std::string& exe_utf8) {
    std::error_code ec;
    if (std::filesystem::equivalent(SelfExe(), std::filesystem::path(Wide(exe_utf8)), ec)) {
        const int own = RunOwnHelper();
        if (own == 0) {
            return false; // "No" at the prompt: nothing more (never a second prompt)
        }
        if (own == 1) {
            return RuleExists(); // the helper finished with 0
        }
        // could not start, or the helper failed: the PowerShell script below is the fallback
    }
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

std::filesystem::path SelfExe() {
    std::error_code ec;
    return std::filesystem::read_symlink("/proc/self/exe", ec);
}

Status Query(const std::filesystem::path&) {
    Status st; // no firewall prompt outside Windows
    st.known = true;
    st.enabled = false;
    return st;
}

bool RuleExists() {
    return true; // nothing to ask elsewhere
}

bool AddRule(const std::string&) {
    return false;
}

int RunHelper() {
    return 3;
}

#endif

// One query at a time: a call while one runs shares it (the COM walk over every rule can take seconds). The thread
// holds only its own copies (the promise, the path), so nothing waits for it and nothing it uses goes away under it;
// at most one runs past a caller's timeout, and the next call takes its answer instead of starting another.
std::shared_future<Status> QueryAsync(const std::filesystem::path& exe) {
    static std::mutex m;
    static std::shared_future<Status> running;
    std::scoped_lock lock{m};
    if (running.valid() && running.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
        return running;
    }
    auto promise = std::make_shared<std::promise<Status>>();
    running = promise->get_future().share();
    std::thread([promise, exe] { promise->set_value(Query(exe)); }).detach();
    return running;
}

Status QueryWithin(const std::filesystem::path& exe, int ms) {
    const std::shared_future<Status> f = QueryAsync(exe);
    if (f.wait_for(std::chrono::milliseconds(ms)) == std::future_status::ready) {
        return f.get();
    }
    return Status{}; // unknown: Decide asks nothing and blocks nothing
}

} // namespace JStars::Launcher::Firewall
