// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <fmt/format.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "common/logging/log.h"
#include "common/singleton.h"
#include "core/linker.h"
#include "jstars/main_sampler.h"

namespace JStars::MainSampler {

namespace {

struct Key {
    u64 rip;    // guest RIP, or host RIP bucketed to 16 bytes
    u64 caller; // for host RIPs: first guest return address on the stack (0 if none)
    bool operator==(const Key& o) const { return rip == o.rip && caller == o.caller; }
};
struct KeyHash {
    size_t operator()(const Key& k) const { return std::hash<u64>()(k.rip * 31 + k.caller); }
};

std::mutex g_mutex;
std::unordered_map<Key, u64, KeyHash> g_hist;
u64 g_samples = 0;
std::atomic<bool> g_started{false};

bool Enabled() {
    static const bool on = [] {
        const char* v = std::getenv("JSTARS_PROFILE_MAIN");
        return v != nullptr && v[0] == '1';
    }();
    return on;
}

Core::Module* Guest(u64 addr) {
    return addr == 0 ? nullptr : Common::Singleton<Core::Linker>::Instance()->FindByAddress(addr);
}

std::string Name(u64 addr) {
    if (Core::Module* m = Guest(addr)) {
        return fmt::format("{}+{:#x}", m->name, addr - m->GetBaseAddress());
    }
#ifdef _WIN32
    const u64 exe = reinterpret_cast<u64>(GetModuleHandleW(nullptr));
    HMODULE mod = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(addr), &mod) &&
        mod != nullptr) {
        if (reinterpret_cast<u64>(mod) == exe) {
            return fmt::format("emulator+{:#x}", addr - exe);
        }
        char path[MAX_PATH]{};
        GetModuleFileNameA(mod, path, MAX_PATH);
        std::string n(path);
        const auto slash = n.find_last_of("\/");
        return fmt::format("{}+{:#x}", slash == std::string::npos ? n : n.substr(slash + 1),
                           addr - reinterpret_cast<u64>(mod));
    }
#endif
    return fmt::format("{:#x}", addr);
}

#ifdef _WIN32
void Run(DWORD tid) {
    HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                          FALSE, tid);
    if (h == nullptr) {
        LOG_ERROR(Lib_Pad, "jstars profile: cannot open the main thread");
        return;
    }
    std::vector<u64> stack(512);
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (SuspendThread(h) == static_cast<DWORD>(-1)) {
            break;
        }
        CONTEXT ctx{};
        ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        const bool ok = GetThreadContext(h, &ctx) != 0;
        Key k{0, 0};
        if (ok) {
            if (Guest(ctx.Rip) != nullptr) {
                k.rip = ctx.Rip;
            } else {
                k.rip = ctx.Rip & ~0xfull;
                // First guest return address on the stack (the stack is readable while suspended).
                SIZE_T got = 0;
                if (ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(ctx.Rsp),
                                      stack.data(), stack.size() * 8, &got)) {
                    for (size_t i = 0; i < got / 8; ++i) {
                        if (Guest(stack[i]) != nullptr) {
                            k.caller = stack[i];
                            break;
                        }
                    }
                }
            }
        }
        ResumeThread(h);
        if (ok) {
            std::scoped_lock lk{g_mutex};
            ++g_hist[k];
            ++g_samples;
        }
    }
}
#endif

} // namespace

void OnMainThread(u64 os_tid) {
    if (!Enabled() || g_started.exchange(true)) {
        return;
    }
#ifdef _WIN32
    std::thread(Run, static_cast<DWORD>(os_tid)).detach();
    LOG_INFO(Lib_Pad, "jstars profile: sampling the main thread every 1 ms");
#endif
}

void OnFrame(u64 frame) {
    if (!Enabled() || frame % 1800 != 0) {
        return;
    }
    std::vector<std::pair<Key, u64>> top;
    u64 total = 0;
    {
        std::scoped_lock lk{g_mutex};
        top.assign(g_hist.begin(), g_hist.end());
        total = g_samples;
        g_hist.clear();
        g_samples = 0;
    }
    if (total == 0) {
        return;
    }
    std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    std::string out;
    for (size_t i = 0; i < std::min<size_t>(top.size(), 15); ++i) {
        const auto& [k, n] = top[i];
        out += fmt::format("\n  {:5.1f}%  {}{}", 100.0 * n / total, Name(k.rip),
                           k.caller ? " from " + Name(k.caller) : std::string());
    }
    LOG_INFO(Lib_Pad, "jstars profile: frames up to {}: {} samples{}", frame, total, out);
}

} // namespace JStars::MainSampler
