// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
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
#include "core/libraries/kernel/threads/pthread.h"
#include "core/libraries/kernel/threads/thread_state.h"
#include "core/linker.h"
#include "core/tls.h"
#include "jstars/resim/park.h"
#include "jstars/snapshot/hash64.h"
#include "jstars/snapshot/quiescence.h"

namespace JStars::Park {

std::atomic<bool> g_on{false};

namespace {

using Snapshot::Quiescence;

constexpr u32 kSlots = Quiescence::kMaxWorkers;

struct Info {
    std::atomic<bool> used{false};
    std::string name;
    const void* pthread = nullptr; // Libraries::Kernel::Pthread*
    u32 os_tid = 0;
    void* handle = nullptr;
    u64 stack_lo = 0, stack_hi = 0;
    std::atomic<u64> frame{0};
    std::atomic<u64> call_site{0};
    std::atomic<u8> kind{0};
    char what[32]{};
};

std::atomic<Quiescence*> g_q{nullptr};
std::array<Info, kSlots> g_info;
std::array<std::atomic<u64>, static_cast<size_t>(KEvent::Count)> g_events{};

thread_local int t_id = -1;

constexpr const char* kKindNames[] = {"run",    "mutex", "cond",  "evf",  "sema",
                                      "equeue", "sleep", "yield", "audio"};
constexpr const char* kEventNames[] = {"kernel object create", "kernel object destroy", "map",
                                       "unmap",                "protect",
                                       "thread create",        "file read"};
static_assert(std::size(kEventNames) == static_cast<size_t>(KEvent::Count));

bool GuestCode(u64 addr) {
    if (addr == 0) {
        return false;
    }
    return Common::Singleton<Core::Linker>::Instance()->FindByAddress(addr) != nullptr;
}

// Code of the emulator itself or of a DLL it loaded (HLE service threads start there). Guest code
// (game modules, and anything else in guest memory) is not.
bool HostCode(u64 addr) {
#ifdef _WIN32
    HMODULE mod = nullptr;
    return addr != 0 &&
           GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                  GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                              reinterpret_cast<LPCWSTR>(addr), &mod) != 0 &&
           mod != nullptr;
#else
    return addr != 0 && !GuestCode(addr);
#endif
}

// Threads that start guest code but could not be registered (no free slot): resim must not run
// while one lives (Link::Configure refuses, a running session drains).
std::atomic<u64> g_unparked_starts{0};

// "eboot.bin+0x4f6f80", "emulator+0x1234" or the plain address.
std::string Where(u64 addr) {
    if (addr == 0) {
        return "?";
    }
    if (Core::Module* m = Common::Singleton<Core::Linker>::Instance()->FindByAddress(addr)) {
        return fmt::format("{}+{:#x}", m->name, addr - m->GetBaseAddress());
    }
#ifdef _WIN32
    HMODULE mod = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(addr), &mod) &&
        mod != nullptr) {
        const bool exe = mod == GetModuleHandleW(nullptr);
        wchar_t path[MAX_PATH]{};
        std::string name = "module";
        if (!exe && GetModuleFileNameW(mod, path, MAX_PATH) != 0) {
            std::wstring w(path);
            const auto slash = w.find_last_of(L"\\/");
            w = slash == std::wstring::npos ? w : w.substr(slash + 1);
            name.assign(w.begin(), w.end()); // ASCII DLL names
        }
        return fmt::format("{}+{:#x} (emulator code)", exe ? std::string("shadPS4") : name,
                           addr - reinterpret_cast<u64>(mod));
    }
#endif
    return fmt::format("{:#x}", addr);
}

// Instruction pointer of a thread that is not parked: suspended for the read only.
u64 SampleRip(const Info& info) {
#ifdef _WIN32
    if (info.handle == nullptr || info.os_tid == GetCurrentThreadId()) {
        return 0;
    }
    HANDLE h = static_cast<HANDLE>(info.handle);
    if (SuspendThread(h) == static_cast<DWORD>(-1)) {
        return 0;
    }
    CONTEXT ctx{};
    ctx.ContextFlags = CONTEXT_CONTROL;
    const bool ok = GetThreadContext(h, &ctx) != 0;
    ResumeThread(h);
    return ok ? ctx.Rip : 0;
#else
    (void)info;
    return 0;
#endif
}

const char* StateName(Quiescence::SlotState s) {
    switch (s) {
    case Quiescence::SlotState::Free:
        return "gone";
    case Quiescence::SlotState::Running:
        return "running";
    case Quiescence::SlotState::Parked:
        return "parked in a wait";
    case Quiescence::SlotState::Leaving:
        return "leaving a wait";
    case Quiescence::SlotState::Held:
        return "held at the gate";
    }
    return "?";
}

} // namespace

void Bind(Snapshot::Quiescence* q) {
    g_q.store(q, std::memory_order_release);
    g_on.store(q != nullptr, std::memory_order_release);
}

Snapshot::Quiescence* Bound() {
    return g_q.load(std::memory_order_acquire);
}

void ThreadStartSlow(const char* name, u64 start_routine, u64 stack_addr, u64 stack_size) {
    Quiescence* q = Bound();
    if (q == nullptr || t_id >= 0) {
        return;
    }
    // HLE service threads (start routine in the emulator) run host code; they are not parked.
    // Every other thread runs guest code and is parked, also when its start routine lies outside
    // every loaded module (review of 35282a3, H1: a game thread missed here would write during the
    // save and load copies and never follow a rewind).
    const bool in_module = GuestCode(start_routine);
    if (!in_module && HostCode(start_routine)) {
        LOG_INFO(Lib_Pad, "jstars park: thread \"{}\" starts in emulator code ({}): an HLE service thread, not parked",
                 name != nullptr ? name : "", Where(start_routine));
        return;
    }
    if (!in_module) {
        LOG_WARNING(Lib_Pad,
                    "jstars park: thread \"{}\" starts outside every loaded module ({:#x}); parked as a game thread",
                    name != nullptr ? name : "", start_routine);
    }
    const int id = q->Register(name != nullptr ? name : "");
    if (id < 0) {
        g_unparked_starts.fetch_add(1, std::memory_order_relaxed);
        LOG_ERROR(Lib_Pad, "jstars park: no free parking slot for game thread \"{}\" ({}); resim stays off while it runs",
                  name != nullptr ? name : "", Where(start_routine));
        return;
    }
    Info& info = g_info[static_cast<u32>(id)];
    info.name = name != nullptr ? name : "";
    info.pthread = Libraries::Kernel::g_curthread;
    info.stack_lo = stack_addr;
    info.stack_hi = stack_addr + stack_size;
    info.frame.store(0, std::memory_order_relaxed);
    info.call_site.store(0, std::memory_order_relaxed);
    info.kind.store(0, std::memory_order_relaxed);
    info.what[0] = '\0';
#ifdef _WIN32
    if (info.handle != nullptr) {
        CloseHandle(static_cast<HANDLE>(info.handle));
    }
    info.os_tid = GetCurrentThreadId();
    info.handle = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT |
                                 THREAD_QUERY_LIMITED_INFORMATION,
                             FALSE, info.os_tid);
#endif
    info.used.store(true, std::memory_order_release);
    t_id = id;
    // A thread that starts while the boundary holds the gate closed waits here, before its first
    // guest instruction (the boundary may have looked at the thread list before it registered).
    q->Park(id, 0, 0);
    q->Unpark(id);
}

void ThreadExitSlow() {
    Quiescence* q = Bound();
    if (q == nullptr || t_id < 0) {
        return;
    }
    g_info[static_cast<u32>(t_id)].used.store(false, std::memory_order_release);
    q->Unregister(t_id);
    t_id = -1;
}

bool EnterSlow(u8 kind, const char* what, u64 frame, u64 out0, u64 len0, u64 out1, u64 len1) {
    if (t_id < 0) {
        return false;
    }
    Quiescence* q = Bound();
    if (q == nullptr) {
        return false;
    }
    if (q->Depth(t_id) > 0) {
        q->Park(t_id, 0, 0); // nested wait inside a wait: parked once, at the outermost one
        return true;
    }
    Info& info = g_info[static_cast<u32>(t_id)];
    const u64 site = Core::g_guest_caller_address;
    info.frame.store(frame, std::memory_order_relaxed);
    info.call_site.store(site, std::memory_order_relaxed);
    info.kind.store(kind, std::memory_order_relaxed);
    if (what != nullptr) {
        std::strncpy(info.what, what, sizeof(info.what) - 1);
        info.what[sizeof(info.what) - 1] = '\0';
    } else {
        info.what[0] = '\0';
    }
    Snapshot::OutRange outs[2] = {{out0, len0}, {out1, len1}};
    q->Park(t_id, site, frame, outs, 2);
    return true;
}

void LeaveSlow() {
    if (t_id < 0) {
        return;
    }
    if (Quiescence* q = Bound()) {
        q->Unpark(t_id); // outermost wait: blocks here while the boundary holds the gate closed
    }
}

void NoteSlow(KEvent ev) {
    g_events[static_cast<size_t>(ev)].fetch_add(1, std::memory_order_relaxed);
}

EventCounts Events() {
    EventCounts c;
    for (size_t i = 0; i < g_events.size(); ++i) {
        c.n[i] = g_events[i].load(std::memory_order_relaxed);
    }
    return c;
}

std::string EventDiff(const EventCounts& a, const EventCounts& b, bool include_file_reads) {
    std::string out;
    for (size_t i = 0; i < static_cast<size_t>(KEvent::Count); ++i) {
        if (!include_file_reads && i == static_cast<size_t>(KEvent::FileRead)) {
            continue;
        }
        if (a.n[i] != b.n[i]) {
            out += fmt::format("{}{} {}", out.empty() ? "" : ", ", kEventNames[i],
                               b.n[i] - a.n[i]);
        }
    }
    return out;
}

int SelfId() {
    return t_id;
}

std::string Describe(int id) {
    Quiescence* q = Bound();
    if (q == nullptr || id < 0 || static_cast<u32>(id) >= kSlots) {
        return fmt::format("thread #{}", id);
    }
    const Info& info = g_info[static_cast<u32>(id)];
    const auto state = q->State(id);
    const u8 kind = info.kind.load(std::memory_order_relaxed);
    std::string s = fmt::format("'{}' (tid {}): {}", info.name, info.os_tid, StateName(state));
    const char* kn = kind < std::size(kKindNames) ? kKindNames[kind] : "?";
    const bool parked = state == Quiescence::SlotState::Parked ||
                        state == Quiescence::SlotState::Held;
    s += fmt::format("; {} wait {}{}{} called from {}", parked ? "in" : "last", kn,
                     info.what[0] ? " on " : "", info.what,
                     Where(info.call_site.load(std::memory_order_relaxed)));
    if (!parked) {
        const u64 rip = SampleRip(info);
        if (rip != 0) {
            s += fmt::format("; now at {}", Where(rip));
        }
    }
    return s;
}

u64 StackHash(int id) {
    if (id < 0 || static_cast<u32>(id) >= kSlots) {
        return 0;
    }
    const Info& info = g_info[static_cast<u32>(id)];
    const u64 frame = info.frame.load(std::memory_order_relaxed);
    if (frame == 0 || frame < info.stack_lo || frame >= info.stack_hi ||
        info.stack_hi - frame > (4ull << 20)) {
        return 0;
    }
    return Snapshot::Hash64(reinterpret_cast<const void*>(frame), info.stack_hi - frame,
                            info.call_site.load(std::memory_order_relaxed));
}

bool GuestStack(int id, u64* lo, u64* hi, u64* site) {
    if (id < 0 || static_cast<u32>(id) >= kSlots) {
        return false;
    }
    const Info& info = g_info[static_cast<u32>(id)];
    const u64 frame = info.frame.load(std::memory_order_relaxed);
    const u64 call = info.call_site.load(std::memory_order_relaxed);
    if (frame == 0 || call == 0 || frame < info.stack_lo || frame >= info.stack_hi) {
        return false;
    }
    const u64 scan_end = std::min<u64>(info.stack_hi, frame + (64ull << 10));
    for (u64 a = (frame + 7) & ~7ull; a + 8 <= scan_end; a += 8) {
        if (*reinterpret_cast<const u64*>(a) == call) {
            if (info.stack_hi - a > (4ull << 20)) {
                return false;
            }
            *lo = a;
            *hi = info.stack_hi;
            *site = call;
            return true;
        }
    }
    return false;
}

std::vector<std::pair<int, std::string>> Registered() {
    std::vector<std::pair<int, std::string>> out;
    for (u32 i = 0; i < kSlots; ++i) {
        if (g_info[i].used.load(std::memory_order_acquire)) {
            out.emplace_back(static_cast<int>(i), g_info[i].name);
        }
    }
    return out;
}

std::vector<std::string> UnparkedGuest(std::vector<std::string>* hle) {
    std::vector<const void*> known;
    for (u32 i = 0; i < kSlots; ++i) {
        if (g_info[i].used.load(std::memory_order_acquire)) {
            known.push_back(g_info[i].pthread);
        }
    }
    std::vector<std::string> out;
    auto* ts = Libraries::Kernel::ThrState::Instance();
    std::scoped_lock lk{ts->thread_list_lock};
    for (const Libraries::Kernel::Pthread* t : ts->threads) {
        if (t == nullptr || t == Libraries::Kernel::g_curthread ||
            t->state == Libraries::Kernel::PthreadState::Dead ||
            std::find(known.begin(), known.end(), static_cast<const void*>(t)) != known.end()) {
            continue;
        }
        const u64 start = reinterpret_cast<u64>(t->start_routine);
        if (start == 0) {
            continue; // no start routine: never runs code of its own
        }
        const bool host = !GuestCode(start) && HostCode(start);
        auto* list = host ? hle : &out;
        if (list != nullptr) {
            list->push_back(fmt::format("{} ({})", t->GetName(), Where(start)));
        }
    }
    return out;
}

u64 UnparkedStarts() {
    return g_unparked_starts.load(std::memory_order_relaxed);
}

std::vector<std::string> Unregistered() {
    std::vector<const void*> known;
    for (u32 i = 0; i < kSlots; ++i) {
        if (g_info[i].used.load(std::memory_order_acquire)) {
            known.push_back(g_info[i].pthread);
        }
    }
    std::vector<std::string> out;
    auto* ts = Libraries::Kernel::ThrState::Instance();
    std::scoped_lock lk{ts->thread_list_lock};
    for (const Libraries::Kernel::Pthread* t : ts->threads) {
        if (t == nullptr || t == Libraries::Kernel::g_curthread) {
            continue;
        }
        if (std::find(known.begin(), known.end(), static_cast<const void*>(t)) == known.end()) {
            out.push_back(t->GetName());
        }
    }
    return out;
}

// ---- wait-object state across rewinds -----------------------------------------------------------

namespace {

WakeLedger g_ledger;
std::mutex g_sync_mutex;
std::vector<SyncObject*> g_sync;
struct SyncFrame {
    s64 frame = 0;
    u64 tick = 0;
    std::vector<std::pair<SyncObject*, s64>> values;
};
std::deque<SyncFrame> g_sync_frames; // oldest first
constexpr size_t kMaxSyncFrames = 64;
std::atomic<u64> g_void_wakes{0};
u64 g_sync_loads = 0, g_sync_restored = 0;

} // namespace

void RegisterSync(SyncObject* obj) {
    if (obj == nullptr || !g_on.load(std::memory_order_relaxed)) {
        return;
    }
    std::scoped_lock lk{g_sync_mutex};
    g_sync.push_back(obj);
}

void UnregisterSync(SyncObject* obj) {
    if (obj == nullptr) {
        return;
    }
    std::scoped_lock lk{g_sync_mutex};
    const auto it = std::find(g_sync.begin(), g_sync.end(), obj);
    if (it == g_sync.end()) {
        return;
    }
    g_sync.erase(it);
    for (SyncFrame& f : g_sync_frames) {
        std::erase_if(f.values, [obj](const auto& v) { return v.first == obj; });
    }
}

WakeStamp StampWakeSlow() {
    return g_ledger.Grant();
}

void WakeReturnedSlow(WakeStamp& s) {
    g_ledger.Returned(s);
}

u64 WakesInFlight() {
    return g_ledger.InFlight();
}

bool SyncHas(s64 frame) {
    std::scoped_lock lk{g_sync_mutex};
    return std::any_of(g_sync_frames.begin(), g_sync_frames.end(),
                       [frame](const SyncFrame& f) { return f.frame == frame; });
}

bool WakeVoidSlow(const WakeStamp& s) {
    if (!g_ledger.Void(s)) {
        return false;
    }
    g_void_wakes.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void SyncSaved(s64 frame) {
    SyncFrame f;
    f.frame = frame;
    {
        std::scoped_lock lk{g_sync_mutex};
        f.values.reserve(g_sync.size());
        for (SyncObject* o : g_sync) {
            f.values.emplace_back(o, o->SaveSync());
        }
        while (!g_sync_frames.empty() && g_sync_frames.back().frame >= frame) {
            g_sync_frames.pop_back(); // a re-run frame saved again
        }
        f.tick = g_ledger.Saved();
        g_sync_frames.push_back(std::move(f));
        while (g_sync_frames.size() > kMaxSyncFrames) {
            g_sync_frames.pop_front();
        }
    }
}

bool SyncLoaded(s64 frame, u32* objects_restored) {
    std::scoped_lock lk{g_sync_mutex};
    const auto it = std::find_if(g_sync_frames.begin(), g_sync_frames.end(),
                                 [frame](const SyncFrame& f) { return f.frame == frame; });
    if (it == g_sync_frames.end()) {
        if (objects_restored != nullptr) {
            *objects_restored = 0;
        }
        return false;
    }
    // First the ledger: a waiter the restored values satisfy is woken after the load (not void).
    g_ledger.Loaded(it->tick);
    for (const auto& [obj, value] : it->values) {
        obj->LoadSync(value);
    }
    if (objects_restored != nullptr) {
        *objects_restored = static_cast<u32>(it->values.size());
    }
    ++g_sync_loads;
    g_sync_restored += it->values.size();
    g_sync_frames.erase(std::next(it), g_sync_frames.end());
    return true;
}

void SyncDiscardBefore(s64 frame) {
    std::scoped_lock lk{g_sync_mutex};
    while (g_sync_frames.size() > 1 && g_sync_frames.front().frame < frame) {
        g_sync_frames.pop_front();
    }
}

SyncStats GetSyncStats() {
    SyncStats st;
    std::scoped_lock lk{g_sync_mutex};
    st.objects = g_sync.size();
    st.loads = g_sync_loads;
    st.restored = g_sync_restored;
    st.void_wakes = g_void_wakes.load(std::memory_order_relaxed);
    return st;
}

} // namespace JStars::Park
