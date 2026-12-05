// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <thread>
#include <algorithm>
#include <cstdio>
#include <string_view>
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
std::atomic<DescribeFn> g_describe{nullptr};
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

bool ReadQword(u64 addr, u64* out) {
#ifdef _WIN32
    SIZE_T got = 0;
    return addr >= 0x10000 && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(addr), out,
                                                sizeof(*out), &got) &&
           got == sizeof(*out);
#else
    (void)addr;
    (void)out;
    return false;
#endif
}

u64 EbootBase() {
    auto* linker = Common::Singleton<Core::Linker>::Instance();
    for (s32 i = 0;; ++i) {
        Core::Module* m = linker->GetModule(i);
        if (m == nullptr) {
            return 0;
        }
        if (m->name == "eboot.bin" || m->name == "eboot") {
            return m->GetBaseAddress();
        }
    }
}

// J-Stars (CUSA01593) main thread inside eboot+0x6efa0, the per-object attachment update that walks
// [obj+0x1e8] through +0x8 links until NULL (hangs C2 / pf4): finds that frame on the rbp chain
// (return address eboot+0x6e6ba), takes the object from its saved r15 and walks the list.
void CheckAttachmentList(const ThreadSample& t) {
    constexpr u64 kRetIntoWalk = 0x6e6ba; // eboot+0x6e6b5 calls 0x6efa0
    constexpr u64 kHeadOff = 0x1e8, kNextOff = 0x8;
    const u64 base = EbootBase();
    if (base == 0 || t.rbp == 0) {
        return;
    }
    u64 bp = t.rbp;
    for (int depth = 0; depth < 64; ++depth) {
        u64 next_bp = 0, ret = 0;
        if (!ReadQword(bp, &next_bp) || !ReadQword(bp + 8, &ret)) {
            return;
        }
        if (ret == base + kRetIntoWalk) {
            // bp is 0x6efa0's frame: it pushed r15 (the object, the handler's rdi) first.
            u64 obj = 0, head = 0;
            if (!ReadQword(bp - 8, &obj) || !ReadQword(obj + kHeadOff, &head)) {
                LOG_WARNING(Lib_Pad, "jstars stall watch: main thread is in the attachment walk (eboot+0x6efa0); "
                                     "its object is not readable");
                return;
            }
            const ListWalk w = WalkList(head, kNextOff, &ReadQword);
            if (w.cycle) {
                // The cycle's nodes and pages (up to 16): compare with the last rewind's pages.
                std::string nodes;
                u64 n = w.entry;
                for (u64 i = 0; i < std::min<u64>(w.cycle_len, 16); ++i) {
                    nodes += fmt::format(" {:#x}", n);
                    if (!ReadQword(n + kNextOff, &n)) {
                        break;
                    }
                }
                LOG_WARNING(Lib_Pad,
                            "jstars stall watch: main thread walks a CYCLIC list (eboot+0x6efa0): object {:#x}, head "
                            "{:#x}, {} nodes before the cycle, cycle of {} entered at {:#x}; cycle nodes:{}",
                            obj, head, w.nodes, w.cycle_len, w.entry, nodes);
            } else {
                LOG_WARNING(Lib_Pad,
                            "jstars stall watch: main thread is in the attachment walk (eboot+0x6efa0): object {:#x}, "
                            "head {:#x}: {} nodes, {}",
                            obj, head, w.nodes,
                            w.unreadable ? fmt::format("node {:#x} not readable", w.bad)
                                         : (w.capped ? "no end within the step cap" : "ends (no cycle)"));
            }
            return;
        }
        if (next_bp <= bp) {
            return;
        }
        bp = next_bp;
    }
}

#ifdef _WIN32
DWORD FindThread(const char* name) {
    const DWORD pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        return 0;
    }
    DWORD found = 0;
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    for (BOOL ok = Thread32First(snap, &te); ok && found == 0; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid) {
            continue;
        }
        HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
        if (h == nullptr) {
            continue;
        }
        PWSTR desc = nullptr;
        if (SUCCEEDED(GetThreadDescription(h, &desc)) && desc != nullptr) {
            if (Narrow(desc) == name) {
                found = te.th32ThreadID;
            }
            LocalFree(desc);
        }
        CloseHandle(h);
    }
    CloseHandle(snap);
    return found;
}
#endif

std::string Describe(u64 addr) {
    const DescribeFn fn = g_describe.load(std::memory_order_acquire);
    return fn != nullptr ? fn(addr) : std::string("(no describe)");
}

// Hang diag (proposal 4): the main thread stopped beating for a second. Samples it until its rip is
// inside the attachment walk eboot+0x6efa0..0x6f530 itself (not a callee), where r14 is the object
// and r12 the current node, then walks [r14+0x1e8] and says for each node which saved set covers it.
// Returns true when the main thread was found in the walk.
bool CheckWalkLive() {
#ifdef _WIN32
    constexpr u64 kLo = 0x6efa0, kHi = 0x6f530, kHeadOff = 0x1e8, kNextOff = 0x8;
    const u64 base = EbootBase();
    const DWORD tid = FindThread("Game:Main");
    if (base == 0 || tid == 0) {
        return false;
    }
    HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, tid);
    if (h == nullptr) {
        return false;
    }
    bool got = false;
    u64 rip = 0, r14 = 0, r12 = 0, in_callee = 0;
    for (int i = 0; i < 4000 && !got; ++i) {
        if (SuspendThread(h) == static_cast<DWORD>(-1)) {
            break;
        }
        CONTEXT ctx{};
        ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        if (GetThreadContext(h, &ctx)) {
            if (ctx.Rip >= base + kLo && ctx.Rip < base + kHi) {
                got = true;
                rip = ctx.Rip;
                r14 = ctx.R14;
                r12 = ctx.R12;
            } else if (ctx.Rip >= base && ctx.Rip < base + 0x1000000) {
                ++in_callee;
            }
        }
        ResumeThread(h);
        if (!got) {
            SwitchToThread();
        }
    }
    CloseHandle(h);
    if (!got) {
        LOG_WARNING(Lib_Pad,
                    "jstars hang diag: main thread silent for 1 s; not seen inside the attachment walk in 4000 samples "
                    "({} in other eboot code)",
                    in_callee);
        return false;
    }
    u64 head = 0;
    const bool head_ok = ReadQword(r14 + kHeadOff, &head);
    const ListWalk w = WalkList(head, kNextOff, &ReadQword);
    LOG_WARNING(Lib_Pad,
                "jstars hang diag: main thread is inside the attachment walk (rip eboot+{:#x}): object r14 {:#x}, "
                "node r12 {:#x}, head {}; walk from the head: {}",
                rip - base, r14, r12, head_ok ? fmt::format("{:#x}", head) : std::string("NOT READABLE"),
                w.cycle ? fmt::format("CYCLE of {} entered at {:#x} after {} nodes", w.cycle_len, w.entry, w.nodes)
                        : (w.unreadable ? fmt::format("node {:#x} not readable", w.bad)
                                        : fmt::format("{} nodes, ends{}", w.nodes, w.capped ? " (capped)" : "")));
    LOG_WARNING(Lib_Pad, "jstars hang diag: object {:#x}: {}", r14, Describe(r14));
    LOG_WARNING(Lib_Pad, "jstars hang diag: head slot {:#x}: {}", r14 + kHeadOff, Describe(r14 + kHeadOff));
    LOG_WARNING(Lib_Pad, "jstars hang diag: node r12 {:#x}: {}", r12, Describe(r12));
    // Every node from the head until NULL, a repeat (the cycle closes) or 64 nodes.
    std::vector<u64> seen;
    u64 n = head;
    for (int i = 0; i < 64 && n != 0; ++i) {
        const bool repeat = std::find(seen.begin(), seen.end(), n) != seen.end();
        u64 next = 0, w10 = 0;
        const bool ok = ReadQword(n + kNextOff, &next) && ReadQword(n + 0x10, &w10);
        LOG_WARNING(Lib_Pad, "jstars hang diag: node {} {:#x}{}: next {:#x}, type {:#x}, [+0x14] {:#x}; {}", i, n,
                    repeat ? " (SEEN BEFORE: the cycle closes here)" : "", ok ? next : 0, w10 & 0xffffffff,
                    w10 >> 32, Describe(n));
        if (repeat || !ok) {
            break;
        }
        seen.push_back(n);
        n = next;
    }
    return true;
#else
    return false;
#endif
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
    for (const ThreadSample& t : threads) {
        if (t.name == "Game:Main") {
            CheckAttachmentList(t);
        }
    }
    LOG_WARNING(Lib_Pad, "jstars stall watch: {} threads; end of dump", threads.size());
}

void Watch() {
    bool dumped = false;
    u64 dumped_boundary = 0;
    bool walk_checked = false;
    u64 walk_boundary = 0;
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
        if (walk_checked && boundary != walk_boundary) {
            walk_checked = false;
        }
        if (!walk_checked && now > last && now - last >= 1000) {
            walk_checked = true;
            walk_boundary = boundary;
            CheckWalkLive();
        }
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
        if (v != nullptr && *v != '\0') {
            return static_cast<u32>(std::strtoul(v, nullptr, 10));
        }
        // Linked online matches: 2 s, so the multi-second freezes testers hit (both PCs waiting on one) leave a dump.
        // Offline (run-ahead) and the replay player keep 10 s.
        const char* np = std::getenv("JSTARS_NETPLAY");
        const std::string_view role = np != nullptr ? np : "";
        const bool linked = role.substr(0, 4) == "host" || role.substr(0, 5) == "join:";
        return linked ? 2u : 10u;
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

void SetDescribe(DescribeFn fn) {
    g_describe.store(fn, std::memory_order_release);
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

ListWalk WalkList(u64 head, u64 next_off, ReadQwordFn read, u64 max_steps) {
    ListWalk w;
    // Floyd: slow one step, fast two; the walk is read-only and bounded.
    const auto step = [&](u64 node, u64* out) -> bool {
        if (!read(node + next_off, out)) {
            w.unreadable = true;
            w.bad = node;
            return false;
        }
        return true;
    };
    u64 slow = head, fast = head;
    for (u64 i = 0; i < max_steps; ++i) {
        if (fast == 0) {
            break;
        }
        u64 f1 = 0;
        if (!step(fast, &f1)) {
            break;
        }
        if (f1 == 0) {
            fast = 0;
            break;
        }
        u64 f2 = 0;
        if (!step(f1, &f2)) {
            break;
        }
        fast = f2;
        u64 s1 = 0;
        if (!step(slow, &s1)) {
            break;
        }
        slow = s1;
        if (fast != 0 && slow == fast) {
            w.cycle = true;
            break;
        }
        if (i + 1 == max_steps) {
            w.capped = true;
        }
    }
    if (w.unreadable || w.capped) {
        return w;
    }
    if (!w.cycle) {
        for (u64 n = head; n != 0 && w.nodes < max_steps; ++w.nodes) {
            if (!step(n, &n)) {
                break;
            }
        }
        return w;
    }
    // Entry: walk from the head and from the meeting point in step.
    u64 a = head, b = slow;
    while (a != b && w.nodes < max_steps) {
        if (!step(a, &a) || !step(b, &b)) {
            return w;
        }
        ++w.nodes;
    }
    w.entry = a;
    u64 c = a;
    do {
        if (!step(c, &c)) {
            return w;
        }
        ++w.cycle_len;
    } while (c != a && w.cycle_len < max_steps);
    return w;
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
                t.rbp = ctx.Rbp;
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
