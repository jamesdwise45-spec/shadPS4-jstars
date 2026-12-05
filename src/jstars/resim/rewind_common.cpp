// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>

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
#include "jstars/net/readable_cache.h"
#include "jstars/net/perf_steps.h"
#include "jstars/net/native_local.h"
#include "jstars/m0/fight_root.h"
#include "jstars/m0/m0_internal.h"
#include "jstars/m0/safe_copy.h"
#include "jstars/net/state_sync.h"
#include "jstars/resim/battle_camera.h"
#include "jstars/resim/rewind_common.h"
#include "jstars/resim/fighter_reader.h"
#include "jstars/resim/map_epoch.h"
#include "jstars/net/audio_probe.h"
#include "jstars/resim/synctest_regions.h"
#include "jstars/snapshot/hash64.h"

namespace JStars::Resim::Rewind {

namespace SR = SynctestRegions;

bool MainStack(u64 rsp, u64* addr, u64* size) {
    auto* t = Libraries::Kernel::g_curthread;
    if (t == nullptr || t->attr.stackaddr_attr == nullptr) {
        return false;
    }
    const u64 top = reinterpret_cast<u64>(t->attr.stackaddr_attr) + t->attr.stacksize_attr;
    if (rsp >= top || top - rsp >= (64ull << 20)) {
        return false;
    }
    *addr = rsp;
    *size = top - rsp;
    return true;
}

bool ModuleBase(std::string_view mod, u64* out) {
    const Net::PerfSteps::Scope ps(Net::PerfSteps::kModuleBase);
    auto* linker = Common::Singleton<Core::Linker>::Instance();
    for (s32 i = 0;; ++i) {
        Core::Module* m = linker->GetModule(i);
        if (m == nullptr) {
            return false;
        }
        if (m->name == mod || m->file.stem().string() == mod ||
            m->file.filename().string() == mod) {
            *out = m->GetBaseAddress();
            return true;
        }
    }
}

bool Executable(u32 prot) {
    return (prot & 4u) != 0; // MemoryProt::CpuExec
}

namespace {

// Fault-free guest read (zeros where nothing is readable, which a chain treats as unresolved).
bool ReadU64(u64 addr, u64* out) {
    if (addr == 0) {
        return false;
    }
    M0::ReadGuest(addr, reinterpret_cast<u8*>(out), sizeof(*out));
    return true;
}

bool ResolveChain(const SR::Chain& c, u64* out, std::string* why) {
    if (M0::FightRoot::HasPrefix(c.module, c.base, c.hops)) {
        // The fight-clock chains: the owner object comes from the validated finder, not the
        // history-dependent fixed path (stale in fight 2).
        VAddr owner = 0;
        if (!M0::FightOwner(&owner)) {
            if (why) {
                *why = "fight clock owner not found";
            }
            return false;
        }
        u64 cur = owner + c.hops[4];
        for (size_t i = 5; i < c.hops.size(); ++i) {
            u64 ptr = 0;
            if (!ReadU64(cur, &ptr) || ptr == 0) {
                if (why) {
                    *why = fmt::format("zero or unreadable pointer at hop {} ({:#x})", i + 1, cur);
                }
                return false;
            }
            cur = ptr + c.hops[i];
        }
        *out = cur + static_cast<u64>(c.adjust);
    } else if (!SR::Resolve(c, &ModuleBase, &ReadU64, out, why)) {
        return false;
    }
    // The last hop's pointer is not read through: a stale one must not count as resolved (a region
    // over host memory, or a require entry met by garbage).
    if (!M0::InGuestSpace(*out, 1)) {
        if (why) {
            *why = fmt::format("resolves outside the guest address space ({:#x})", *out);
        }
        return false;
    }
    return true;
}

// Host-readable runs of [start, end): committed, not guard / no-access. Never touches the pages.
std::vector<SR::Range> ReadableRuns(u64 start, u64 end) {
    std::vector<SR::Range> out;
#ifdef _WIN32
    u64 a = start;
    while (a < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi)) == 0) {
            break;
        }
        const u64 rend =
            std::min<u64>(reinterpret_cast<u64>(mbi.BaseAddress) + mbi.RegionSize, end);
        const DWORD p = mbi.Protect & 0xFF;
        const bool ok = mbi.State == MEM_COMMIT && (mbi.Protect & PAGE_GUARD) == 0 &&
                        p != PAGE_NOACCESS && p != 0;
        if (ok) {
            if (!out.empty() && out.back().end == a) {
                out.back().end = rend;
            } else {
                out.push_back({a, rend});
            }
        }
        if (rend <= a) {
            break;
        }
        a = rend;
    }
#else
    out.push_back({start, end});
#endif
    return out;
}

// Every thread's guest stack (none of them is fight state; the main thread's live part is its own
// region, its host frames below the boundary rsp must never be restored).
std::vector<SR::Range> ThreadStacks() {
    std::vector<SR::Range> out;
    auto* ts = Libraries::Kernel::ThrState::Instance();
    {
        std::scoped_lock lk{ts->thread_list_lock};
        for (const Libraries::Kernel::Pthread* t : ts->threads) {
            if (t != nullptr && t->attr.stackaddr_attr != nullptr && t->attr.stacksize_attr != 0) {
                const u64 a = reinterpret_cast<u64>(t->attr.stackaddr_attr);
                out.push_back({a, a + t->attr.stacksize_attr});
            }
        }
    }
    if (auto* t = Libraries::Kernel::g_curthread; t != nullptr && t->attr.stackaddr_attr) {
        const u64 a = reinterpret_cast<u64>(t->attr.stackaddr_attr);
        out.push_back({a, a + t->attr.stacksize_attr});
    }
    return out;
}

// eboot.bin's writable, non-executable mapping (.data/.bss).
bool EbootData(const RegionLoad& rl, u64* addr, u64* size, std::string* why) {
    u64 base = 0;
    if (!ModuleBase("eboot.bin", &base) && !ModuleBase("eboot", &base)) {
        *why = "eboot.bin not loaded";
        return false;
    }
    const auto ranges = M0::WritableRanges();
    for (const auto& r : ranges) {
        if (r.name == "eboot.bin" && r.start >= base && !r.gpu && !Executable(r.prot)) {
            const u64 hint = *size;
            *addr = r.start;
            *size = r.end - r.start;
            if (hint != 0 && hint != *size) {
                LOG_WARNING(Lib_Pad,
                            "jstars {}: eboot_data is {:#x} bytes at eboot+{:#x} (list says "
                            "{:#x}); using the mapping",
                            rl.tag, *size, *addr - base, hint);
            }
            return true;
        }
    }
    *why = "no writable eboot.bin data mapping";
    return false;
}

// Adds one region per host-readable piece of every CPU-writable guest mapping, minus GPU-mapped
// memory, executable mappings and thread stacks. Overlaps with other entries are removed later.
void AddWritableMappings(RegionLoad& rl) {
    const auto ranges = M0::WritableRanges();
    const auto stacks = ThreadStacks();
    u64 added = 0, gpu = 0, exec = 0, unreadable = 0, stack = 0;
    u32 count = 0;
    for (const auto& r : ranges) {
        const u64 len = r.end - r.start;
        if (r.gpu) {
            gpu += len;
            continue;
        }
        if (Executable(r.prot)) {
            exec += len;
            continue;
        }
        if (r.stack) {
            // Every thread stack mapping, also the cached stacks of threads that already exited: a
            // thread that exits on one copy a few frames before the other otherwise turned its stack
            // into one more "heap" region on that copy only (run 20261204-165922: 45 vs 44 regions).
            stack += len;
            continue;
        }
        u64 kept = 0, readable = 0;
        // Hang diag: thread stacks that sit inside an ordinary (heap) mapping are left out of the
        // fight state; name them (a dead thread's stack the game reused as heap would be a hole).
        for (const SR::Range& st : stacks) {
            if (st.end > r.start && st.start < r.end) {
                std::string who = "?";
                auto* ts = Libraries::Kernel::ThrState::Instance();
                std::scoped_lock lk{ts->thread_list_lock};
                for (const Libraries::Kernel::Pthread* t : ts->threads) {
                    if (t != nullptr && reinterpret_cast<u64>(t->attr.stackaddr_attr) == st.start) {
                        who = fmt::format("'{}'{}", t->GetName(),
                                          t->state == Libraries::Kernel::PthreadState::Dead ? " DEAD" : "");
                    }
                }
                LOG_INFO(Lib_Pad, "jstars {}: thread stack {:#x}-{:#x} ({}) inside mapping {}:{} left out", rl.tag,
                         st.start, st.end, who, r.type, r.name);
            }
        }
        for (const SR::Range& p : SR::Subtract({r.start, r.end}, stacks)) {
            kept += p.end - p.start;
            for (const SR::Range& run : ReadableRuns(p.start, p.end)) {
                const u64 n = run.end - run.start;
                rl.regions.Add(fmt::format("{}:{}@{:#x}", r.type, r.name, run.start),
                               reinterpret_cast<void*>(run.start), n);
                readable += n;
                ++count;
            }
        }
        added += readable;
        stack += len - kept;
        unreadable += kept - readable;
    }
    LOG_INFO(Lib_Pad,
             "jstars {}: all_cpu_writable: {} pieces, {} MiB; skipped GPU-mapped {} MiB, "
             "executable {} MiB, thread stacks {} KiB, not host-readable {} KiB",
             rl.tag, count, added >> 20, gpu >> 20, exec >> 20, stack >> 10, unreadable >> 10);
}

} // namespace

namespace {
std::atomic<bool> g_clock_proven{false};
std::atomic<bool> g_clock_hinted{false}; // never set (synctest): the require entries work as before
} // namespace

void SetFightClockHint(bool proven) {
    g_clock_proven.store(proven, std::memory_order_relaxed);
    g_clock_hinted.store(true, std::memory_order_relaxed);
}

bool ResolveRegion(void* ctx, std::string_view name, std::string_view kind, u64* addr, u64* size) {
    auto* s = static_cast<RegionLoad*>(ctx);
    SR::Kind k;
    std::string why;
    if (!SR::ParseKind(kind, &k, &why)) {
        s->note = std::string(name) + ": " + why;
        return false;
    }
    if (s->check_only && k.type != SR::KindType::Require &&
        k.type != SR::KindType::RequireNonzero) {
        *size = 0;
        return true;
    }
    switch (k.type) {
    case SR::KindType::MainStack:
        if (MainStack(s->boundary_rsp, addr, size)) {
            s->stack_from_list = true;
            s->main_stack_top = *addr + *size;
            return true;
        }
        s->note = std::string(name) + ": main thread stack not found";
        return false;
    case SR::KindType::EbootData:
        if (EbootData(*s, addr, size, &why)) {
            return true;
        }
        s->note = std::string(name) + ": " + why;
        return false;
    case SR::KindType::AllCpuWritable:
        AddWritableMappings(*s);
        *size = 0;
        return true;
    case SR::KindType::Chain:
    case SR::KindType::OptionalChain:
        if (*size == 0) {
            s->note = std::string(name) + ": a chain entry needs \"size\"";
            return false;
        }
        if (ResolveChain(k.chain, addr, &why)) {
            return true;
        }
        if (k.type == SR::KindType::OptionalChain) {
            LOG_INFO(Lib_Pad, "jstars {}: optional region {} skipped: {}", s->tag, name, why);
            *size = 0;
            return true;
        }
        s->pending = true;
        s->note = std::string(name) + ": " + why;
        return false;
    case SR::KindType::Require:
    case SR::KindType::RequireNonzero: {
        const bool clock_chain = g_clock_hinted.load(std::memory_order_relaxed) &&
                                 M0::FightRoot::HasPrefix(k.chain.module, k.chain.base, k.chain.hops);
        const bool proven = g_clock_proven.load(std::memory_order_relaxed);
        u64 at = 0;
        // A fight-clock entry whose owner is not found stays unmet: that fight stays in lockstep on both PCs (no
        // stand-in by the fighters' motion any more; fight_clock.h).
        if (!ResolveChain(k.chain, &at, &why)) {
            s->pending = true;
            s->note = std::string(name) + ": " + why;
            return false;
        }
        if (k.type == SR::KindType::RequireNonzero) {
            u32 v = 0;
            M0::ReadGuest(at, reinterpret_cast<u8*>(&v), sizeof(v));
            if (v == 0) {
                s->pending = true;
                s->note = fmt::format("{}: u32 at {:#x} is 0", name, at);
                return false;
            }
        }
        if (clock_chain && !proven) {
            s->pending = true;
            s->note = std::string(name) + ": fight clock not counting yet";
            return false;
        }
        *size = 0;
        return true;
    }
    }
    return false;
}

bool Parse(RegionLoad& rl, const std::string& text, std::string* error) {
    const bool json = text.find('{') != std::string::npos;
    const bool ok = json ? rl.regions.ParseJson(text, error, &ResolveRegion, &rl)
                         : rl.regions.Parse(text, error);
    if (!ok) {
        return false;
    }
    if (!rl.stack_from_list && !rl.check_only) {
        u64 addr = 0, size = 0;
        if (MainStack(rl.boundary_rsp, &addr, &size)) {
            rl.main_stack_top = addr + size;
            rl.regions.Add("main_stack", reinterpret_cast<void*>(addr), size);
        }
    }
    return true;
}

bool RequirementsMet(const std::string& text, std::string* note) {
    if (text.find('{') == std::string::npos) {
        return true; // a plain text list has no require entries
    }
    RegionLoad rl;
    rl.check_only = true;
    std::string error;
    const bool ok = rl.regions.ParseJson(text, &error, &ResolveRegion, &rl);
    if (note != nullptr) {
        *note = rl.note.empty() ? error : rl.note;
    }
    return ok && !rl.pending;
}

std::vector<Snapshot::CowJournal::Range> GpuRanges(u64* bytes) {
    std::vector<Snapshot::CowJournal::Range> out;
    u64 total = 0;
    for (const auto& r : M0::WritableRanges()) {
        if (r.gpu && !Executable(r.prot) && r.end > r.start) {
            out.push_back({r.start, r.end});
            total += r.end - r.start;
        }
    }
    if (bytes != nullptr) {
        *bytes = total;
    }
    return out;
}

// ---- fight state: the items the netplay sync check compares ------------------------------------

namespace {

// The sync items plus the per-fighter battle cameras (battle_camera.h: simulation state, compared on both PCs).
const std::vector<Net::SyncItem>& FightItems() {
    static const std::vector<Net::SyncItem> items = [] {
        std::vector<Net::SyncItem> v = Net::DefaultItemsV102();
        for (int f = 0; BattleCamera::kInFightHash && f < BattleCamera::kFighters; ++f) {
            Net::SyncItem it;
            it.name = BattleCamera::ItemName(f);
            it.chain = BattleCamera::ItemChain(f);
            it.size = static_cast<u32>(BattleCamera::kTo - BattleCamera::kFrom);
            v.push_back(std::move(it));
        }
        return v;
    }();
    return items;
}

// Readable host ranges seen since the last BeginReads() (VirtualQuery is slow over the emulator's
// huge reservation; one batch of chain reads touches few distinct mappings).
struct ReadableRange {
    u64 lo, hi;
};
thread_local std::vector<ReadableRange> tl_readable;

bool FightRead(u64 addr, void* dst, size_t n) {
    if (addr == 0 || addr + n < addr) {
        return false;
    }
    // A stale chain (fight 1's objects freed while fight 2 loads) can point at host memory, which
    // differs between the two copies: only guest addresses count (M0::InGuestSpace, the reserved
    // regions themselves, not their bounding box), everything else is unresolved.
    if (!M0::InGuestSpace(addr, n)) {
        return false;
    }
#ifdef _WIN32
    bool known = false;
    if (Net::ReadableCache::On()) {
        // Readable ranges kept across frames, dropped by MapEpoch (net/readable_cache.h): the same answer as a fresh
        // VirtualQuery, without paying one per item per frame.
        if (!Net::ReadableCache::Readable(addr, n)) {
            return false;
        }
        known = true;
    }
    for (const auto& r : tl_readable) {
        if (known) {
            break;
        }
        if (addr >= r.lo && addr + n <= r.hi) {
            known = true;
            break;
        }
    }
    if (!known) {
        const Net::PerfSteps::Scope ps(Net::PerfSteps::kVQuery);
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof mbi) == 0 ||
            mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0 ||
            addr + n > reinterpret_cast<u64>(mbi.BaseAddress) + mbi.RegionSize) {
            return false;
        }
        if (tl_readable.size() >= 64) {
            tl_readable.erase(tl_readable.begin());
        }
        const u64 lo = reinterpret_cast<u64>(mbi.BaseAddress);
        tl_readable.push_back({lo, lo + mbi.RegionSize});
    }
#endif
    // The range was readable when cached; a loader thread can unmap it before the copy.
    if (!M0::SafeCopy(dst, reinterpret_cast<const void*>(addr), n)) {
        tl_readable.clear();
#ifdef _WIN32
        Net::ReadableCache::Forget();
#endif
        return false;
    }
    return true;
}

bool FightModuleBase(const std::string& mod, u64& base) {
    return ModuleBase(mod, &base);
}

bool ItemAddress(const Net::SyncItem& it, u64* a) {
    if (const int f = BattleCamera::ParseChain(it.chain); f >= 0) {
        u64 eboot = 0;
        if (!ModuleBase("eboot.bin", &eboot) && !ModuleBase("eboot", &eboot)) {
            return false;
        }
        const u64 cam = BattleCamera::Find([](uint64_t p, void* d, size_t n) { return FightRead(p, d, n); }, eboot, f);
        if (cam == 0) {
            return false;
        }
        *a = cam + BattleCamera::kFrom;
        return true;
    }
    Net::GuestAccess g;
    g.module_base = &FightModuleBase;
    g.read = &FightRead;
    Net::Chain c;
    if (!Net::ParseChain(it.chain, c)) {
        return false;
    }
    if (M0::FightRoot::HasPrefix(c.module, c.base, c.offsets)) {
        // "timer" / "grng": through the validated fight-clock owner (fight_root.h).
        VAddr owner = 0;
        if (!M0::FightOwner(&owner)) {
            return false;
        }
        Net::Chain rest;
        rest.base = owner + c.offsets[4];
        rest.offsets.assign(c.offsets.begin() + 5, c.offsets.end());
        return Net::ResolveChain(rest, g, *a);
    }
    return Net::ResolveChain(c, g, *a);
}

} // namespace

size_t FightItemCount() {
    return FightItems().size();
}

std::string FightPartNames(int part, int parts) {
    const auto& items = FightItems();
    std::string out;
    for (size_t i = 0; i < items.size(); ++i) {
        const int p = std::min(static_cast<int>(i), parts - 1);
        if (p == part) {
            out += out.empty() ? items[i].name : "," + items[i].name;
        }
    }
    return out;
}

int FightItemIndex(std::string_view name) {
    const auto& items = FightItems();
    for (size_t i = 0; i < items.size(); ++i) {
        if (items[i].name == name) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

void BeginReads() {
    tl_readable.clear();
}

std::vector<u64> FightHashes() {
    BeginReads();
    std::vector<u64> out;
    std::vector<u8> bytes;
    for (const auto& it : FightItems()) {
        u64 a = 0;
        bytes.resize(it.size);
        const bool cam = BattleCamera::ParseChain(it.chain) >= 0;
        const s64 cam_t0 = cam && Net::PerfSteps::On() ? Net::PerfSteps::NowNs() : 0;
        struct CamTime {
            s64 t0;
            ~CamTime() {
                if (t0 != 0) {
                    Net::PerfSteps::Add(Net::PerfSteps::kCamItem, Net::PerfSteps::NowNs() - t0);
                }
            }
        } cam_time{cam_t0};
        if (!ItemAddress(it, &a) || !FightRead(a, bytes.data(), bytes.size())) {
            out.push_back(0);
            continue;
        }
        if (BattleCamera::ParseChain(it.chain) >= 0) {
            BattleCamera::Mask(bytes.data(), bytes.size(), [](uint64_t v) { return M0::InGuestSpace(v, 1); });
        }
        // native online: this PC's per-PC bytes (me, views, ...) never reach the cross-PC checksum (native_local.h)
        Net::NativeLocal::MaskCurrent(a, bytes.data(), bytes.size());
        out.push_back(Snapshot::Hash64(bytes.data(), bytes.size(), 0x5eed) | 1);
    }
    return out;
}

std::vector<ItemRange> FightItemRanges(u64 object_bytes) {
    BeginReads();
    std::vector<ItemRange> out;
    for (const auto& it : FightItems()) {
        if (BattleCamera::ParseChain(it.chain) >= 0) {
            u64 a = 0;
            if (ItemAddress(it, &a)) {
                out.push_back({it.name, a, it.size});
            }
            continue;
        }
        Net::Chain c;
        if (!Net::ParseChain(it.chain, c)) {
            continue;
        }
        u64 cur = c.base;
        if (!c.module.empty()) {
            u64 base = 0;
            if (!ModuleBase(c.module, &base)) {
                continue;
            }
            cur += base;
        }
        // Same walk as Net::ResolveChain: each hop reads a pointer at cur, then adds the offset.
        std::vector<ItemRange> hops;
        bool ok = true;
        for (size_t h = 0; h < c.offsets.size(); ++h) {
            u64 p = 0;
            if (!FightRead(cur, &p, sizeof p) || p == 0) {
                ok = false;
                break;
            }
            hops.push_back({it.name + ".o" + std::to_string(h), p, object_bytes});
            cur = p + c.offsets[h];
        }
        if (!ok) {
            continue;
        }
        out.insert(out.end(), hops.begin(), hops.end());
        out.push_back({it.name, cur, it.size});
    }
    return out;
}

std::string FightDiff(const std::vector<u64>& a, const std::vector<u64>& b) {
    std::string out;
    const auto& items = FightItems();
    for (size_t i = 0; i < items.size() && i < a.size() && i < b.size(); ++i) {
        if (a[i] != b[i]) {
            out += (out.empty() ? "" : ", ") + items[i].name;
        }
    }
    return out;
}

bool FighterXZ(int i, float* x, float* z) {
    const std::string name = "tf" + std::to_string(i);
    for (const auto& it : FightItems()) {
        if (it.name != name) {
            continue;
        }
        u64 a = 0;
        // Item tf<i> starts at transform component +0x58; x at +0x90, z at +0x98.
        return ItemAddress(it, &a) && FightRead(a + 0x38, x, 4) && FightRead(a + 0x40, z, 4);
    }
    return false;
}

namespace {

bool ReaderModuleBase(const std::string& mod, u64* base) {
    return ModuleBase(mod, base);
}

#ifdef _WIN32
bool ReaderQuery(u64 addr, u64* lo, u64* hi) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof mbi) == 0 || mbi.State != MEM_COMMIT ||
        (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) {
        return false;
    }
    *lo = reinterpret_cast<u64>(mbi.BaseAddress);
    *hi = *lo + mbi.RegionSize;
    return true;
}
#endif

u64 ReaderNow() {
    return MapEpoch::Now();
}

u64 ReaderLastChange(u64 addr, u64 n) {
    return MapEpoch::LastChange(addr, n);
}

FighterReader::Reader& ProbeReader() {
    FighterReader::Hooks h;
    h.module_base = &ReaderModuleBase;
#ifdef _WIN32
    h.query = &ReaderQuery;
#endif
    h.now = &ReaderNow;
    h.last_change = &ReaderLastChange;
    // One per thread (the probe reads on the game's main thread only): no lock on the cached ranges.
    thread_local FighterReader::Reader reader(FightItems(), h);
    return reader;
}

} // namespace

bool ReadFighterProbe(int i, FighterProbe* out) {
    FighterReader::Fields f;
    if (!ProbeReader().Read(i, &f)) {
        return false;
    }
    out->state = f.state;
    out->anim_t = f.anim_t;
    std::memcpy(out->pos, f.pos, sizeof out->pos);
    std::memcpy(out->vel, f.vel, sizeof out->vel);
    return true;
}

namespace {
struct SoundProbeState {
    bool parsed = false, scanned = false;
    u64 from = 0, to = 0;
    std::vector<u64> players;
    std::vector<std::pair<u32, u32>> last; // (game status, CRI status)
    std::array<u64, Net::AudioProbe::kPorts> outputs{};
};
SoundProbeState& Probe() {
    static SoundProbeState p;
    return p;
}

u32 ReadU32(u64 addr) {
    u32 v = 0xFFFFFFFFu;
    if (addr != 0) {
        M0::ReadGuest(addr, reinterpret_cast<u8*>(&v), sizeof(v));
    }
    return v;
}
} // namespace

void SoundProbe(u64 frame) {
    auto& p = Probe();
    if (!p.parsed) {
        p.parsed = true;
        const char* v = std::getenv("JSTARS_NETPLAY_SOUNDLOG");
        if (v == nullptr || *v == '\0') {
            return;
        }
        const std::string t(v);
        const size_t dash = t.find('-');
        p.from = std::strtoull(t.c_str(), nullptr, 10);
        p.to = dash == std::string::npos ? p.from : std::strtoull(t.c_str() + dash + 1, nullptr, 10);
        LOG_INFO(Lib_Pad, "jstars soundlog: sound players logged at boundaries {}-{}", p.from, p.to);
    }
    if (p.to == 0 || frame < p.from || frame > p.to) {
        return;
    }
    if (!p.scanned) {
        p.scanned = true;
        u64 base = 0;
        if (!ModuleBase("eboot", &base)) {
            LOG_WARNING(Lib_Pad, "jstars soundlog: no eboot base");
            return;
        }
        const u64 vt = base + 0x7d88b0;
        u64 scanned = 0;
        for (const auto& r : M0::WritableRanges()) {
            if (r.gpu || Executable(r.prot)) {
                continue;
            }
            for (const SR::Range& run : ReadableRuns(r.start, r.end)) {
                const u64* q = reinterpret_cast<const u64*>(run.start);
                const size_t n = size_t((run.end - run.start) / 8);
                for (size_t i = 0; i < n && p.players.size() < 64; ++i) {
                    if (q[i] == vt) {
                        p.players.push_back(run.start + i * 8);
                    }
                }
                scanned += run.end - run.start;
            }
        }
        p.last.assign(p.players.size(), {0xFFFFFFFEu, 0xFFFFFFFEu});
        std::string list;
        for (const u64 a : p.players) {
            list += fmt::format(" {:#x}", a);
        }
        LOG_INFO(Lib_Pad, "jstars soundlog: frame {}: {} sound players in {} MiB:{}", frame, p.players.size(),
                 scanned >> 20, list);
    }
    for (size_t i = 0; i < p.players.size(); ++i) {
        const u64 a = p.players[i];
        const u32 game = ReadU32(a + 0x90);
        u64 cri = 0;
        M0::ReadGuest(a + 0x28, reinterpret_cast<u8*>(&cri), sizeof(cri));
        const u32 cs = cri != 0 ? ReadU32(cri + 0x10) : 0xFFFFFFFFu;
        if (game != p.last[i].first || cs != p.last[i].second) {
            LOG_INFO(Lib_Pad, "jstars soundlog: frame {} player {} ({:#x}): game status {} -> {}, CRI status {} -> {}",
                     frame, i, a, s32(p.last[i].first), s32(game), s32(p.last[i].second), s32(cs));
            p.last[i] = {game, cs};
        }
    }
    std::string out;
    for (int k = 0; k < Net::AudioProbe::kPorts; ++k) {
        const u64 now = Net::AudioProbe::outputs[size_t(k)].load(std::memory_order_relaxed);
        if (now != p.outputs[size_t(k)]) {
            out += fmt::format(" port{} +{}", k, now - p.outputs[size_t(k)]);
            p.outputs[size_t(k)] = now;
        }
    }
    LOG_INFO(Lib_Pad, "jstars soundlog: frame {} audio buffers:{}", frame, out.empty() ? " none" : out);
}

} // namespace JStars::Resim::Rewind
