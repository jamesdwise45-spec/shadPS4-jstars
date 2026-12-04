// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <thread>
#include <cstdio>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <tlhelp32.h>
#endif

#include "jstars/resim/stall_watch.h"

#ifndef JSTARS_STALL_WATCH_HOST_TEST
#include <fmt/format.h>
#include "common/logging/log.h"
#include "common/singleton.h"
#include "core/linker.h"
#endif

namespace JStars::Resim::StallWatch {

namespace {

std::atomic<u64> g_last_beat_ms{0}; // 0 = not armed yet
std::atomic<u64> g_boundary{0};
std::atomic<ExtraFn> g_extra{nullptr};
std::atomic<void*> g_ctx{nullptr};
#ifndef JSTARS_STALL_WATCH_HOST_TEST
std::atomic<bool> g_started{false};
#endif

u64 NowMs() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count());
}

#ifdef _WIN32
std::string Narrow(const wchar_t* w) {
    std::string s;
    for (; w != nullptr && *w != 0; ++w) {
        s.push_back(*w < 128 ? static_cast<char>(*w) : '?');
    }
    return s;
}
#endif

#ifndef JSTARS_STALL_WATCH_HOST_TEST
std::string NameOf(u64 addr, bool* known) {
    *known = false;
    if (addr == 0) {
        return "0";
    }
    if (Core::Module* m = Common::Singleton<Core::Linker>::Instance()->FindByAddress(addr)) {
        *known = true;
        return fmt::format("{}+{:#x}", m->name, addr - m->GetBaseAddress());
    }
#ifdef _WIN32
    HMODULE mod = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(addr), &mod) &&
        mod != nullptr) {
        *known = true;
        if (mod == GetModuleHandleW(nullptr)) {
            return fmt::format("emulator+{:#x}", addr - reinterpret_cast<u64>(mod));
        }
        wchar_t path[MAX_PATH]{};
        GetModuleFileNameW(mod, path, MAX_PATH);
        std::string n = Narrow(path);
        const auto slash = n.find_last_of("\\/");
        return fmt::format("{}+{:#x}", slash == std::string::npos ? n : n.substr(slash + 1),
                           addr - reinterpret_cast<u64>(mod));
    }
#endif
    return fmt::format("{:#x}", addr);
}

void Dump(u64 silent_ms) {
    const u64 boundary = g_boundary.load(std::memory_order_relaxed);
    LOG_WARNING(Lib_Pad,
                "jstars stall watch: no frame boundary for {:.1f} s (last boundary {}); thread dump follows "
                "(rip, then guest / emulator return addresses found on the stack)",
                static_cast<double>(silent_ms) / 1000.0, boundary);
    if (const ExtraFn extra = g_extra.load(std::memory_order_acquire)) {
        LOG_WARNING(Lib_Pad, "jstars stall watch: {}", extra(g_ctx.load(std::memory_order_acquire)));
    }
    std::vector<ThreadSample> threads;
    if (!SampleThreads(&threads)) {
        LOG_WARNING(Lib_Pad, "jstars stall watch: cannot list the threads");
        return;
    }
    for (const ThreadSample& t : threads) {
        LOG_WARNING(Lib_Pad, "jstars stall watch: {}", FormatThread(t, &NameOf));
    }
    LOG_WARNING(Lib_Pad, "jstars stall watch: {} threads; end of dump", threads.size());
}

void Watch() {
    bool dumped = false;
    u64 dumped_boundary = 0;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        const u64 limit = static_cast<u64>(ThresholdSeconds()) * 1000;
        const u64 last = g_last_beat_ms.load(std::memory_order_relaxed);
        if (limit == 0 || last == 0) {
            continue;
        }
        const u64 boundary = g_boundary.load(std::memory_order_relaxed);
        if (dumped && boundary != dumped_boundary) {
            dumped = false; // frames came back: a later stall dumps again
        }
        const u64 now = NowMs();
        if (!dumped && now > last && now - last >= limit) {
            dumped = true;
            dumped_boundary = boundary;
            Dump(now - last);
        }
    }
}
#endif

} // namespace

u32 ThresholdSeconds() {
    static const u32 s = [] {
        const char* v = std::getenv("JSTARS_STALL_DUMP_S");
        return v != nullptr && *v != '\0' ? static_cast<u32>(std::strtoul(v, nullptr, 10)) : 10u;
    }();
    return s;
}

void Start(ExtraFn extra, void* ctx) {
    g_ctx.store(ctx, std::memory_order_release);
    g_extra.store(extra, std::memory_order_release);
#if defined(_WIN32) && !defined(JSTARS_STALL_WATCH_HOST_TEST)
    if (ThresholdSeconds() == 0 || g_started.exchange(true)) {
        return;
    }
    std::thread(Watch).detach();
    LOG_INFO(Lib_Pad, "jstars stall watch: a thread dump is logged after {} s without a frame boundary "
                      "(JSTARS_STALL_DUMP_S, 0 = off)",
             ThresholdSeconds());
#endif
}

void Beat(u64 boundary) {
    g_boundary.store(boundary, std::memory_order_relaxed);
    g_last_beat_ms.store(NowMs(), std::memory_order_relaxed);
}

std::string FormatThread(const ThreadSample& t, NameFn name_of, u32 max_frames) {
    bool known = false;
    char buf[64];
    std::string line = "tid " + std::to_string(t.tid) + " \"" + t.name + "\" rip " + name_of(t.rip, &known);
    std::snprintf(buf, sizeof(buf), " rsp %#llx", static_cast<unsigned long long>(t.rsp));
    line += buf;
    u32 shown = 0;
    for (u32 i = 0; i < t.stack_words && shown < max_frames; ++i) {
        const u64 v = t.stack[i];
        if (v < 0x10000) {
            continue;
        }
        const std::string n = name_of(v, &known);
        if (!known) {
            continue;
        }
        std::snprintf(buf, sizeof(buf), " | [rsp+%#x] ", i * 8);
        line += buf;
        line += n;
        ++shown;
    }
    return line;
}

bool SampleThreads(std::vector<ThreadSample>* out) {
    out->clear();
#ifdef _WIN32
    const DWORD pid = GetCurrentProcessId();
    const DWORD self = GetCurrentThreadId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return false;
    }
    std::vector<DWORD> tids;
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID == pid && te.th32ThreadID != self) {
            tids.push_back(te.th32ThreadID);
        }
    }
    CloseHandle(snap);
    out->reserve(tids.size());
    for (const DWORD tid : tids) {
        HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION, FALSE,
                              tid);
        if (h == nullptr) {
            continue;
        }
        // Everything that allocates happens before the suspend: a suspended thread can hold the heap lock.
        out->emplace_back();
        ThreadSample& t = out->back();
        t.tid = tid;
        PWSTR desc = nullptr;
        if (SUCCEEDED(GetThreadDescription(h, &desc)) && desc != nullptr) {
            t.name = Narrow(desc);
            LocalFree(desc);
        }
        if (SuspendThread(h) != static_cast<DWORD>(-1)) {
            CONTEXT ctx{};
            ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
            if (GetThreadContext(h, &ctx)) {
                t.rip = ctx.Rip;
                t.rsp = ctx.Rsp;
                SIZE_T got = 0;
                if (ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(ctx.Rsp), t.stack,
                                      sizeof(t.stack), &got)) {
                    t.stack_words = static_cast<u32>(got / 8);
                } else if (ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(ctx.Rsp), t.stack,
                                             (0x1000 - (ctx.Rsp & 0xfff)) & ~size_t{7}, &got)) {
                    t.stack_words = static_cast<u32>(got / 8); // up to the end of the page
                }
            }
            ResumeThread(h);
        }
        CloseHandle(h);
    }
    return true;
#else
    return false;
#endif
}

} // namespace JStars::Resim::StallWatch
