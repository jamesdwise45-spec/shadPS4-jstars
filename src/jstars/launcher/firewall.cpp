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

std::filesystem::path NormalPath(const std::filesystem::path& exe) {
    std::error_code ec;
    std::filesystem::path p = std::filesystem::weakly_canonical(exe, ec);
    if (!ec && !p.empty()) {
        return p.make_preferred();
    }
    p = std::filesystem::absolute(exe, ec);
    std::filesystem::path out = (!ec && !p.empty()) ? p : exe;
    out.make_preferred();
    return out;
}

std::string Utf8(const std::filesystem::path& p) {
    const auto u8 = p.u8string();
    return std::string(u8.begin(), u8.end());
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

// Walks every firewall rule (COM must be initialised); stops when `fn` returns false.
template <typename Fn>
void ForEachRule(INetFwRules* rules, Fn&& fn) {
    IUnknown* unk = nullptr;
    if (FAILED(rules->get__NewEnum(&unk)) || unk == nullptr) {
        return;
    }
    IEnumVARIANT* en = nullptr;
    if (SUCCEEDED(unk->QueryInterface(__uuidof(IEnumVARIANT), reinterpret_cast<void**>(&en))) && en != nullptr) {
        VARIANT v;
        VariantInit(&v);
        ULONG got = 0;
        bool go = true;
        while (go && en->Next(1, &v, &got) == S_OK && got == 1) {
            if (v.vt == VT_DISPATCH && v.pdispVal != nullptr) {
                INetFwRule* r = nullptr;
                if (SUCCEEDED(v.pdispVal->QueryInterface(__uuidof(INetFwRule), reinterpret_cast<void**>(&r))) &&
                    r != nullptr) {
                    go = fn(r);
                    r->Release();
                }
            }
            VariantClear(&v);
        }
        en->Release();
    }
    unk->Release();
}

std::wstring Bstr(BSTR b) {
    return b != nullptr ? std::wstring(b, SysStringLen(b)) : std::wstring();
}

} // namespace

bool RuleExists(const std::filesystem::path& exe) {
    std::wstring cmd = L"\"" + SystemExe(L"netsh.exe") + L"\" advfirewall firewall show rule name=\"" +
                       Wide(RuleNameFor(Utf8(NormalPath(exe)))) + L"\" dir=in";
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
        // the rule's path is written in this same form (NormalPath); the path as launched is accepted too (a rule
        // Windows' own prompt made)
        const std::wstring want = NormalPath(exe).wstring(), raw = exe.wstring();
        INetFwRules* rules = nullptr;
        if (SUCCEEDED(pol->get_Rules(&rules)) && rules != nullptr) {
            st.known = true;
            ForEachRule(rules, [&](INetFwRule* r) {
                BSTR app = nullptr;
                if (FAILED(r->get_ApplicationName(&app)) || app == nullptr) {
                    return true;
                }
                const bool mine = _wcsicmp(app, want.c_str()) == 0 || _wcsicmp(app, raw.c_str()) == 0;
                SysFreeString(app);
                if (!mine) {
                    return true;
                }
                VARIANT_BOOL on = VARIANT_FALSE;
                NET_FW_RULE_DIRECTION dir = NET_FW_RULE_DIR_OUT;
                NET_FW_ACTION act = NET_FW_ACTION_ALLOW;
                long proto = 0;
                if (SUCCEEDED(r->get_Enabled(&on)) && on == VARIANT_TRUE && SUCCEEDED(r->get_Direction(&dir)) &&
                    dir == NET_FW_RULE_DIR_IN && SUCCEEDED(r->get_Action(&act))) {
                    if (act == NET_FW_ACTION_BLOCK) {
                        st.blocked = true;
                        st.rule = true; // answered before (with a block)
                    } else if (SUCCEEDED(r->get_Protocol(&proto)) && (proto == 17 || proto == 256)) {
                        st.rule = true; // an enabled inbound allow rule for UDP (or any protocol)
                    }
                }
                return true;
            });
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

enum class Own { Done, Declined, NotStarted, Failed, TimedOut };

// Elevated: our own exe with kHelperArg (the UAC prompt names this program).
Own RunOwnHelper() {
    const std::wstring self = SelfExe().wstring();
    const std::wstring arg = Wide(kHelperArg);
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof sei;
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NO_CONSOLE;
    sei.lpVerb = L"runas";
    sei.lpFile = self.c_str();
    sei.lpParameters = arg.c_str();
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei) || sei.hProcess == nullptr) {
        return GetLastError() == ERROR_CANCELLED ? Own::Declined : Own::NotStarted;
    }
    DWORD code = 1;
    const bool ended = WaitForSingleObject(sei.hProcess, 60000) == WAIT_OBJECT_0;
    if (ended) {
        GetExitCodeProcess(sei.hProcess, &code);
    }
    CloseHandle(sei.hProcess);
    if (!ended) {
        return Own::TimedOut; // it may still be working: no second prompt over it
    }
    return code == 0 ? Own::Done : Own::Failed;
}

// The rule itself, through the firewall's own COM API (elevated only). Removes this exe's own rule (by its per-path
// name), and J-Stars allow rules whose program no longer exists (an old build's folder that is gone; the old single
// name "J-Stars VS+ online" only when every rule of that name qualifies, since Remove takes a name). Then one inbound
// UDP allow rule for `exe` (NormalPath), private and public networks. Other programs' rules and block rules: untouched.
bool WriteRule(const std::filesystem::path& exe) {
    const std::wstring path = exe.wstring();
    const std::wstring name = Wide(RuleNameFor(Utf8(exe)));
    const std::wstring base = Wide(kRuleName);
    const HRESULT ci = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool uninit = SUCCEEDED(ci);
    bool ok = false;
    INetFwPolicy2* pol = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(NetFwPolicy2), nullptr, CLSCTX_INPROC_SERVER, __uuidof(INetFwPolicy2),
                                   reinterpret_cast<void**>(&pol))) &&
        pol != nullptr) {
        INetFwRules* rules = nullptr;
        if (SUCCEEDED(pol->get_Rules(&rules)) && rules != nullptr) {
            std::vector<std::wstring> drop;
            int plain = 0, plain_ok = 0;
            ForEachRule(rules, [&](INetFwRule* r) {
                BSTR bn = nullptr, ba = nullptr;
                r->get_Name(&bn);
                r->get_ApplicationName(&ba);
                const std::wstring n = Bstr(bn), app = Bstr(ba);
                SysFreeString(bn);
                SysFreeString(ba);
                if (n.rfind(base, 0) != 0) {
                    return true; // not ours
                }
                NET_FW_ACTION act = NET_FW_ACTION_BLOCK;
                const bool allow = SUCCEEDED(r->get_Action(&act)) && act == NET_FW_ACTION_ALLOW;
                std::error_code ec;
                const bool gone = !app.empty() && !std::filesystem::exists(std::filesystem::path(app), ec) && !ec;
                const bool qualifies = allow && (n == name || _wcsicmp(app.c_str(), path.c_str()) == 0 || gone);
                if (n == base) {
                    plain++;
                    plain_ok += qualifies ? 1 : 0;
                } else if (qualifies) {
                    drop.push_back(n);
                }
                return true;
            });
            if (plain > 0 && plain_ok == plain) {
                for (int i = 0; i < plain; ++i) {
                    drop.push_back(base);
                }
            }
            for (const auto& n : drop) {
                BSTR b = SysAllocString(n.c_str());
                rules->Remove(b);
                SysFreeString(b);
            }
            INetFwRule* r = nullptr;
            if (SUCCEEDED(CoCreateInstance(__uuidof(NetFwRule), nullptr, CLSCTX_INPROC_SERVER, __uuidof(INetFwRule),
                                           reinterpret_cast<void**>(&r))) &&
                r != nullptr) {
                BSTR bn = SysAllocString(name.c_str());
                BSTR app = SysAllocString(path.c_str());
                const bool set = SUCCEEDED(r->put_Name(bn)) && SUCCEEDED(r->put_ApplicationName(app)) &&
                                 SUCCEEDED(r->put_Protocol(17)) && // UDP
                                 SUCCEEDED(r->put_Direction(NET_FW_RULE_DIR_IN)) &&
                                 SUCCEEDED(r->put_Action(NET_FW_ACTION_ALLOW)) &&
                                 SUCCEEDED(r->put_Profiles(NET_FW_PROFILE2_PRIVATE | NET_FW_PROFILE2_PUBLIC)) &&
                                 SUCCEEDED(r->put_Enabled(VARIANT_TRUE));
                ok = set && SUCCEEDED(rules->Add(r));
                SysFreeString(app);
                SysFreeString(bn);
                r->Release();
            }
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
    return WriteRule(NormalPath(SelfExe())) ? 0 : 2;
}

bool AddRule(const std::string& exe_utf8) {
    const std::filesystem::path exe = NormalPath(std::filesystem::path(Wide(exe_utf8)));
    std::error_code ec;
    if (std::filesystem::equivalent(SelfExe(), exe, ec)) {
        switch (RunOwnHelper()) {
        case Own::Done:
            return RuleExists(exe);
        case Own::Declined:
        case Own::TimedOut:
            return false; // a "No", or a prompt that may still be open: never a second prompt
        case Own::NotStarted:
        case Own::Failed:
            break; // the PowerShell script below is the fallback
        }
    }
    const std::wstring ps = SystemExe(L"WindowsPowerShell\\v1.0\\powershell.exe");
    const std::wstring args = L"-NoProfile -NonInteractive -ExecutionPolicy Bypass -WindowStyle Hidden -EncodedCommand " +
                              Wide(EncodeCommand(RuleScript(Utf8(exe))));
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof sei;
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NO_CONSOLE;
    sei.lpVerb = L"runas"; // the UAC prompt
    sei.lpFile = ps.c_str();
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
    return code == 0 && RuleExists(exe);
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

bool RuleExists(const std::filesystem::path&) {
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
