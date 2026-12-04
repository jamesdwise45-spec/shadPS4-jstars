// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "jstars/crash_report.h"

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace JStars::CrashReport {

size_t FormatModuleOffset(char* out, size_t cap, const char* module_name, uint64_t base, uint64_t addr) {
    if (out == nullptr || cap == 0) {
        return 0;
    }
    int n;
    if (module_name != nullptr && *module_name != '\0' && addr >= base) {
        n = std::snprintf(out, cap, "%s+0x%llx", module_name, static_cast<unsigned long long>(addr - base));
    } else {
        n = std::snprintf(out, cap, "0x%llx", static_cast<unsigned long long>(addr));
    }
    if (n < 0) {
        out[0] = '\0';
        return 0;
    }
    return static_cast<size_t>(n) < cap ? static_cast<size_t>(n) : cap - 1;
}

#ifdef _WIN32

namespace {

wchar_t g_path[1024];      // <session>\crash_report.txt, made at install time (no allocation in the handler)
char g_buf[16384];         // the report text
volatile LONG g_entered = 0;

size_t g_len = 0;

void Put(const char* fmt, ...) {
    if (g_len >= sizeof g_buf - 1) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    const int n = std::vsnprintf(g_buf + g_len, sizeof g_buf - g_len, fmt, ap);
    va_end(ap);
    if (n > 0) {
        g_len += static_cast<size_t>(n) < sizeof g_buf - g_len ? static_cast<size_t>(n) : sizeof g_buf - g_len - 1;
    }
}

// The module (file name only) holding `addr`, as "name+0xoffset".
void Where(char* out, size_t cap, DWORD64 addr) {
    HMODULE mod = nullptr;
    char name[MAX_PATH] = {};
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(addr), &mod) &&
        mod != nullptr) {
        char full[MAX_PATH] = {};
        const DWORD n = GetModuleFileNameA(mod, full, MAX_PATH);
        if (n > 0 && n < MAX_PATH) {
            const char* leaf = full;
            for (const char* p = full; *p != '\0'; ++p) {
                if (*p == '\\' || *p == '/') {
                    leaf = p + 1;
                }
            }
            strncpy_s(name, leaf, _TRUNCATE);
        }
    }
    FormatModuleOffset(out, cap, name[0] != '\0' ? name : nullptr, reinterpret_cast<uint64_t>(mod),
                       static_cast<uint64_t>(addr));
}

void Write() {
    const HANDLE h = CreateFileW(g_path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return;
    }
    DWORD written = 0;
    WriteFile(h, g_buf, static_cast<DWORD>(g_len), &written, nullptr);
    FlushFileBuffers(h);
    CloseHandle(h);
}

LONG WINAPI Handler(EXCEPTION_POINTERS* ep) {
    if (InterlockedExchange(&g_entered, 1) != 0 || ep == nullptr || ep->ExceptionRecord == nullptr) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    const EXCEPTION_RECORD* er = ep->ExceptionRecord;
    char at[MAX_PATH + 32];
    Where(at, sizeof at, reinterpret_cast<DWORD64>(er->ExceptionAddress));
    SYSTEMTIME st;
    GetLocalTime(&st);
    Put("# jstars crash report 1\n");
    Put("time: %04u-%02u-%02u %02u:%02u:%02u\n", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    Put("exception: 0x%08lX flags 0x%lX\n", static_cast<unsigned long>(er->ExceptionCode),
        static_cast<unsigned long>(er->ExceptionFlags));
    Put("at: %s\n", at);
    if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2) {
        const ULONG_PTR kind = er->ExceptionInformation[0];
        Put("access: %s 0x%llx\n", kind == 0 ? "read" : kind == 1 ? "write" : kind == 8 ? "execute" : "other",
            static_cast<unsigned long long>(er->ExceptionInformation[1]));
    }
    Put("thread: %lu", static_cast<unsigned long>(GetCurrentThreadId()));
    PWSTR desc = nullptr;
    if (SUCCEEDED(GetThreadDescription(GetCurrentThread(), &desc)) && desc != nullptr) {
        char nb[128] = {};
        WideCharToMultiByte(CP_UTF8, 0, desc, -1, nb, sizeof nb - 1, nullptr, nullptr);
        LocalFree(desc);
        for (char* p = nb; *p != '\0'; ++p) {
            if (*p == '\r' || *p == '\n') {
                *p = ' ';
            }
        }
        Put(" %s", nb);
    }
    Put("\nstack:\n");
#if defined(_M_X64) || defined(__x86_64__)
    if (ep->ContextRecord != nullptr) {
        CONTEXT ctx = *ep->ContextRecord;
        for (int i = 0; i < kMaxFrames && ctx.Rip != 0; ++i) {
            char w[MAX_PATH + 32];
            Where(w, sizeof w, ctx.Rip);
            Put("  %2d %s\n", i, w);
            DWORD64 image = 0;
            PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(ctx.Rip, &image, nullptr);
            if (fn == nullptr) {
                // a leaf or code without unwind data (guest code): take the return address at the stack pointer
                if (ctx.Rsp == 0 || IsBadReadPtr(reinterpret_cast<const void*>(ctx.Rsp), sizeof(DWORD64))) {
                    break;
                }
                ctx.Rip = *reinterpret_cast<const DWORD64*>(ctx.Rsp);
                ctx.Rsp += sizeof(DWORD64);
                continue;
            }
            PVOID handler_data = nullptr;
            DWORD64 frame = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, ctx.Rip, fn, &ctx, &handler_data, &frame, nullptr);
        }
    }
#endif
    Put("# end\n");
    Write();
    return EXCEPTION_CONTINUE_SEARCH;
}

} // namespace

bool InstallIfRequested() {
    const char* on = std::getenv("JSTARS_CRASH_REPORT");
    const char* dir = std::getenv("JSTARS_SESSION_DIR");
    if (on == nullptr || on[0] != '1' || dir == nullptr || *dir == '\0') {
        return false;
    }
    std::string p(dir);
    if (p.back() != '\\' && p.back() != '/') {
        p += '\\';
    }
    p += "crash_report.txt";
    const int n = MultiByteToWideChar(CP_UTF8, 0, p.c_str(), -1, g_path, static_cast<int>(std::size(g_path)));
    if (n <= 0) {
        return false;
    }
    SetUnhandledExceptionFilter(&Handler);
    return true;
}

#else

bool InstallIfRequested() {
    return false;
}

#endif

} // namespace JStars::CrashReport
