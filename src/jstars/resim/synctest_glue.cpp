#include <atomic>
// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <sstream>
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
#include "jstars/net/det_time.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "core/libraries/kernel/threads/thread_state.h"
#include "core/libraries/libs.h"
#include "core/libraries/pad/pad.h"
#include "core/linker.h"
#include "core/tls.h"
#include "jstars/frame_clock.h"
#include "jstars/m0/m0_internal.h"
#include "jstars/net/state_sync.h"
#include "jstars/resim/park.h"
#include "jstars/resim/synctest_glue.h"
#include "jstars/resim/synctest_regions.h"
#include "jstars/snapshot/boundary.h"
#include "jstars/snapshot/gpu_cow.h"
#include "jstars/snapshot/hash64.h"
#include "jstars/snapshot/snapshot.h"
#include "jstars/snapshot/verify.h"
#include "jstars/snapshot/worker_pool.h"
#include "video_core/amdgpu/liverpool.h"

extern std::unique_ptr<AmdGpu::Liverpool> liverpool;

namespace JStars::Resim {

namespace {

using Snapshot::Status;
namespace SR = SynctestRegions;

struct Options {
    bool on = false;
    u64 every = 90;
    u64 depth = 8;
    u64 start = 600;
    u64 max_windows = 0; // 0 = no limit
    u64 chunk = 0;       // engine chunk size (0 = engine default)
    bool detail = true;  // per-4 KiB digests on the first pass: mismatch offsets and words
    u64 probe_us = 2000; // other-thread write probe: dwell after each first-pass save (0 = off)
    bool quiesce = true; // park the other guest threads at every save and at the rewind
    u64 park_ms = 50;    // bounded wait for them to park (and settle at a window start)
    u32 stackcheck = 1;  // parked threads' stacks at the rewind vs the window start: 0/1 log/2 refuse/3 restore
    bool gpu = false;        // gpu=1: rewind GPU-mapped CPU-writable memory (copy-on-first-write)
    bool gpu_other = false;  // gpuw=1: also put back pages the GPU thread wrote first
    u64 gpu_max_mb = 1024;   // gpumax=<MiB>: pre-image store; a window that needs more is refused
    u64 gpu_idle_ms = 200;   // gpuidle=<ms>: wait for the GPU queues to drain before the rewind
    // ignore=<region>+<offset>;...: 4 KiB blocks the replay check may differ in (still rewound),
    // for values other threads keep on real time (diagnostic clocks, vblank counters).
    std::vector<std::pair<std::string, u64>> ignore;
    bool fightcheck = false; // pass a replay frame whose memory differs if the fight state matches
    bool dettime = false; // frame-derived main-thread clock, rewound with the window (det_time.h)
    std::string regions_path;
};

// One pad read as the game saw it on the first pass.
struct PadRead {
    s32 result;
    s32 count;                    // samples requested (num for scePadRead, 1 for ReadState)
    Snapshot::BoundaryKind kind;  // which signature read it
    std::vector<u8> data;         // count * sizeof(OrbisPadData)
};

enum class Phase { Idle, Record, Replay, Off };

struct FrameRecord {
    u64 checksum = 0;
    std::vector<u64> regions;
    std::vector<PadRead> reads; // every pad read of this frame (after the boundary read)
    std::vector<u64> fight;     // fightcheck=1: hash of each fight-state item (0 = not resolvable)
};

// Mismatch localisation: block digests of every first-pass frame plus the bytes of the blocks
// the first pass changed, so a replayed frame that differs can name the first differing word.
struct Detail {
    static constexpr u64 kBlock = 4096;
    static constexpr u64 kMaxStored = 256ull << 20;
    std::unique_ptr<Snapshot::WorkerPool> pool;
    Snapshot::MemoryDigest digest;       // scratch; its block layout is the same every call
    std::vector<std::vector<u64>> pass1; // block hashes, index = frame - window_start
    // block -> (frame index, bytes) in frame order; frame 0 copies are taken at the rewind.
    std::unordered_map<u64, std::vector<std::pair<u32, std::vector<u8>>>> bytes;
    u64 stored = 0;
    bool full = false;

    void Clear() {
        pass1.clear();
        bytes.clear();
        stored = 0;
        full = false;
    }
};

enum class ConfigResult { Ok, Retry, Fail };

struct State {
    Options opt;
    Snapshot::RegionSet regions;
    std::vector<std::string> region_names;
    Snapshot::Session session;
    bool configured = false;

    thread_local static bool boundary_pending;

    Phase phase = Phase::Idle;
    u64 frame = 0;        // our frame number (boundaries seen, rewound on resume)
    u64 window_start = 0; // saved frame of the current window
    std::vector<FrameRecord> pass1; // index = frame - window_start
    size_t replay_read = 0;         // next recorded read of the current frame
    u64 windows = 0, passed = 0, failed = 0, refused = 0;
    u64 main_stack_top = 0;
    u64 boundary_rsp = 0;
    bool stack_from_list = false;

    // Region list resolution.
    std::string list_text;
    bool list_loaded = false;
    bool pending = false;      // a required chain did not resolve yet (fight not started)
    std::string resolve_note;  // why the last entry did not resolve
    u64 deferred = 0;          // windows skipped while pending

    // Memory other threads write. The rewind writes the regions while every other guest thread
    // keeps running; rewinding bytes such a thread uses (its globals in eboot .data, the libc
    // heap, its buffers) hands it state it never had and it crashes. While the main thread is
    // inside this hook it runs no guest code, so whatever changes in the regions between a save
    // and the probe after it was written by another thread. Those pages are reported, never
    // rewound, and left out of the region set from the next window on.
    std::vector<SR::Range> window_foreign; // chunks other threads wrote during this window
    std::vector<SR::Range> auto_exclude;   // pages left out of every later configuration
    std::vector<u32> drift;                // scratch
    u64 probes = 0;                        // probes of the current window
    u64 unsafe = 0;                        // windows not rewound because of other-thread writes
    bool first_save_logged = false;

    // Parking and the kernel-object check.
    Park::EventCounts ev_config{};               // kernel events at the last configuration
    Park::EventCounts ev_window{};               // ... at the window start
    std::vector<std::pair<int, u64>> stack_at_start; // (thread id, stack hash) at the window start
    bool want_stack = false;                     // the next save is a window start
    struct SavedStack {
        int id;
        u64 lo, hi, site;
        std::vector<u8> bytes;
    };
    std::vector<SavedStack> stack_copy; // stackcheck=3: guest part of each parked stack at the window start
    u64 stacks_restored = 0, stack_restore_refused = 0;
    u64 fight_only_frames = 0; // replay frames whose memory differed but the fight state matched
    u64 ignored_frames = 0; // replay frames that differed only in ignore= blocks
    Net::DetTime::MainState det_at_start{}; // dettime=1: the clock at the window start
    std::string stack_note;                      // threads whose stack differs at the rewind
    u64 park_refused = 0, site_refused = 0, kobj_refused = 0, raced = 0, stack_diffs = 0;
    u64 refusal_logs = 0;
    bool threads_logged = false;

    Detail detail;

    // gpu=1: GPU-mapped memory, journaled copy-on-first-write from each window start.
    std::unique_ptr<Snapshot::CowJournal> gpu_journal;
    std::vector<Snapshot::CowJournal::Range> gpu_ranges;
    u64 gpu_range_bytes = 0;
    double gpu_arm_ms = 0;
    std::vector<std::pair<u64, u64>> gpu_hash; // (page, hash) of the restored pages at the rewind
    u64 gpu_written = 0, gpu_restored = 0, gpu_other = 0, gpu_other_faults = 0,
        gpu_overflow = 0, gpu_replay_diff = 0, gpu_idle_timeouts = 0, gpu_peak_pages = 0;
    u32 gpu_logs = 0;
};
thread_local bool State::boundary_pending = false;

State& Get() {
    static State s;
    return s;
}

Options ParseOptions() {
    Options o;
    const char* v = std::getenv("JSTARS_SYNCTEST");
    if (v == nullptr || *v == '\0' || std::string_view(v) == "0") {
        return o;
    }
    o.on = true;
    std::stringstream ss(v);
    std::string item;
    while (std::getline(ss, item, ',')) {
        const auto eq = item.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        const std::string k = item.substr(0, eq);
        const u64 n = std::strtoull(item.c_str() + eq + 1, nullptr, 0);
        if (k == "every") {
            o.every = std::max<u64>(n, 2);
        } else if (k == "depth") {
            o.depth = std::clamp<u64>(n, 1, 12);
        } else if (k == "start") {
            o.start = n;
        } else if (k == "ignore") {
            std::stringstream is(item.substr(eq + 1));
            std::string one;
            while (std::getline(is, one, ';')) {
                const auto plus = one.rfind('+');
                if (plus != std::string::npos && plus > 0) {
                    o.ignore.emplace_back(one.substr(0, plus),
                                          std::strtoull(one.c_str() + plus + 1, nullptr, 0) & ~0xfffull);
                }
            }
        } else if (k == "fightcheck") {
            o.fightcheck = n != 0;
        } else if (k == "dettime") {
            o.dettime = n != 0;
        } else if (k == "windows") {
            o.max_windows = n;
        } else if (k == "chunk") {
            o.chunk = n;
        } else if (k == "detail") {
            o.detail = n != 0;
        } else if (k == "probe") {
            o.probe_us = std::min<u64>(n, 50000);
        } else if (k == "quiesce") {
            o.quiesce = n != 0;
        } else if (k == "parkms") {
            o.park_ms = std::clamp<u64>(n, 1, 2000);
        } else if (k == "stackcheck") {
            o.stackcheck = static_cast<u32>(std::min<u64>(n, 3));
        } else if (k == "gpu") {
            o.gpu = n != 0;
        } else if (k == "gpuw") {
            o.gpu_other = n != 0;
        } else if (k == "gpumax") {
            o.gpu_max_mb = std::clamp<u64>(n, 16, 8192);
        } else if (k == "gpuidle") {
            o.gpu_idle_ms = std::min<u64>(n, 5000);
        }
    }
    if (o.every <= o.depth) {
        o.every = o.depth + 1;
    }
    if (const char* r = std::getenv("JSTARS_FIGHTSTATE"); r != nullptr) {
        o.regions_path = r;
    }
    return o;
}

// Main stack: from the boundary rsp up to the main thread's stack top.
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

// ---- run-time kinds ---------------------------------------------------------------------------

// Module base by name ("eboot", "eboot.bin"), as the M0 hash list resolves "<module>+<off>".
bool ModuleBase(std::string_view mod, u64* out) {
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

// Fault-free guest read (zeros where nothing is readable, which a chain treats as unresolved).
bool ReadU64(u64 addr, u64* out) {
    if (addr == 0) {
        return false;
    }
    M0::ReadGuest(addr, reinterpret_cast<u8*>(out), sizeof(*out));
    return true;
}

bool ResolveChain(const SR::Chain& c, u64* out, std::string* why) {
    return SR::Resolve(c, &ModuleBase, &ReadU64, out, why);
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

bool Executable(u32 prot) {
    return (prot & 4u) != 0; // MemoryProt::CpuExec
}

// eboot.bin's writable, non-executable mapping (.data/.bss).
bool EbootData(u64* addr, u64* size, std::string* why) {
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
                            "jstars synctest: eboot_data is {:#x} bytes at eboot+{:#x} (list says "
                            "{:#x}); using the mapping",
                            *size, *addr - base, hint);
            }
            return true;
        }
    }
    *why = "no writable eboot.bin data mapping";
    return false;
}

// Adds one region per host-readable piece of every CPU-writable guest mapping, minus GPU-mapped
// memory, executable mappings and thread stacks. Overlaps with other entries are removed later.
void AddWritableMappings(State& s) {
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
        u64 kept = 0, readable = 0;
        for (const SR::Range& p : SR::Subtract({r.start, r.end}, stacks)) {
            kept += p.end - p.start;
            for (const SR::Range& run : ReadableRuns(p.start, p.end)) {
                const u64 n = run.end - run.start;
                s.regions.Add(fmt::format("{}:{}@{:#x}", r.type, r.name, run.start),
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
             "jstars synctest: all_cpu_writable: {} pieces, {} MiB; skipped GPU-mapped {} MiB, "
             "executable {} MiB, thread stacks {} KiB, not host-readable {} KiB",
             count, added >> 20, gpu >> 20, exec >> 20, stack >> 10, unreadable >> 10);
}

bool ResolveRegion(void* ctx, std::string_view name, std::string_view kind, u64* addr, u64* size) {
    auto* s = static_cast<State*>(ctx);
    SR::Kind k;
    std::string why;
    if (!SR::ParseKind(kind, &k, &why)) {
        s->resolve_note = std::string(name) + ": " + why;
        return false;
    }
    switch (k.type) {
    case SR::KindType::MainStack:
        if (MainStack(s->boundary_rsp, addr, size)) {
            s->stack_from_list = true;
            s->main_stack_top = *addr + *size;
            return true;
        }
        s->resolve_note = std::string(name) + ": main thread stack not found";
        return false;
    case SR::KindType::EbootData:
        if (EbootData(addr, size, &why)) {
            return true;
        }
        s->resolve_note = std::string(name) + ": " + why;
        return false;
    case SR::KindType::AllCpuWritable:
        AddWritableMappings(*s);
        *size = 0;
        return true;
    case SR::KindType::Chain:
    case SR::KindType::OptionalChain:
        if (*size == 0) {
            s->resolve_note = std::string(name) + ": a chain entry needs \"size\"";
            return false;
        }
        if (ResolveChain(k.chain, addr, &why)) {
            return true;
        }
        if (k.type == SR::KindType::OptionalChain) {
            LOG_INFO(Lib_Pad, "jstars synctest: optional region {} skipped: {}", name, why);
            *size = 0;
            return true;
        }
        s->pending = true;
        s->resolve_note = std::string(name) + ": " + why;
        return false;
    case SR::KindType::Require:
    case SR::KindType::RequireNonzero: {
        u64 at = 0;
        if (!ResolveChain(k.chain, &at, &why)) {
            s->pending = true;
            s->resolve_note = std::string(name) + ": " + why;
            return false;
        }
        if (k.type == SR::KindType::RequireNonzero) {
            u32 v = 0;
            M0::ReadGuest(at, reinterpret_cast<u8*>(&v), sizeof(v));
            if (v == 0) {
                s->pending = true;
                s->resolve_note = fmt::format("{}: u32 at {:#x} is 0", name, at);
                return false;
            }
        }
        *size = 0;
        return true;
    }
    }
    return false;
}

// ---- GPU-mapped memory (gpu=1) ---------------------------------------------------------------

// The game keeps live CPU data (its fight lists) in memory mapped for GPU access, which the region
// walk leaves out (4 GiB). Instead of a base copy, each window start write-protects it through the
// shared arbiter (gpu_cow.h); the first write to a page after the save keeps the page's pre-image,
// and the rewind puts back the pre-images of the pages written since. Writes of the GPU command
// processor thread are journaled but flagged and, unless gpuw=1, not put back (GPU output, e.g.
// fences/labels of work submitted before the window start; the replay writes its own again).
void GpuConfigure(State& s) {
    if (!s.opt.gpu) {
        return;
    }
    if (Snapshot::ActiveGuestArbiter() == nullptr) {
        LOG_ERROR(Lib_Pad, "jstars synctest: gpu=1 but the GPU page manager has no arbiter (not the "
                           "signal-based tracker?); GPU-mapped memory is NOT rewound");
        s.opt.gpu = false;
        return;
    }
    if (!s.gpu_journal) {
        s.gpu_journal = std::make_unique<Snapshot::CowJournal>(*Snapshot::ActiveGuestArbiter(),
                                                               s.opt.gpu_max_mb << 20);
        Snapshot::SetGuestJournal(s.gpu_journal.get());
    }
    s.gpu_journal->Disarm();
    s.gpu_ranges.clear();
    s.gpu_range_bytes = 0;
    for (const auto& r : M0::WritableRanges()) {
        if (r.gpu && !Executable(r.prot) && r.end > r.start) {
            s.gpu_ranges.push_back({r.start, r.end});
            s.gpu_range_bytes += r.end - r.start;
        }
    }
    LOG_INFO(Lib_Pad,
             "jstars synctest: gpu=1: {} GPU-mapped CPU-writable ranges, {} MiB, journaled "
             "copy-on-first-write from each window start (store {} MiB, GPU-thread pages {})",
             s.gpu_ranges.size(), s.gpu_range_bytes >> 20, s.opt.gpu_max_mb,
             s.opt.gpu_other ? "put back" : "kept");
}

// Window start, other threads parked: everything written from here on keeps its pre-image.
void GpuArm(State& s) {
    if (!s.gpu_journal || s.gpu_ranges.empty()) {
        return;
    }
    const auto t0 = std::chrono::steady_clock::now();
    s.gpu_journal->Arm(s.gpu_ranges);
    s.gpu_arm_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

void GpuDisarm(State& s) {
    if (s.gpu_journal) {
        s.gpu_journal->Disarm();
    }
}

// The rewind, other threads parked: the GPU queues drain first (the restored pages include command
// and constant memory the GPU may still read), then the pre-images go back.
void GpuRestore(State& s) {
    if (!s.gpu_journal || !s.gpu_journal->Armed()) {
        return;
    }
    Snapshot::CowJournal& j = *s.gpu_journal;
    const auto t0 = std::chrono::steady_clock::now();
    bool idle = liverpool == nullptr || liverpool->IsGpuIdle();
    while (!idle && std::chrono::steady_clock::now() - t0 <
                        std::chrono::milliseconds(s.opt.gpu_idle_ms)) {
        std::this_thread::yield();
        idle = liverpool->IsGpuIdle();
    }
    if (!idle) {
        ++s.gpu_idle_timeouts;
    }
    const auto t1 = std::chrono::steady_clock::now();
    // Hash of every page that is put back, as the first pass left it (the replay must match).
    s.gpu_hash.clear();
    for (size_t i = 0; i < j.Pages(); ++i) {
        if (j.PageByOther(i) && !s.opt.gpu_other) {
            continue;
        }
        const u64 a = j.PageAddr(i);
        s.gpu_hash.emplace_back(a, Snapshot::Hash64(reinterpret_cast<const void*>(a), j.PageSize()));
    }
    const u64 written = j.Pages();
    const auto res = j.Restore(s.opt.gpu_other);
    const auto t2 = std::chrono::steady_clock::now();
    s.gpu_written += written;
    s.gpu_restored += res.restored;
    s.gpu_other += j.other_pages;
    s.gpu_other_faults += j.other_faults;
    s.gpu_peak_pages = std::max<u64>(s.gpu_peak_pages, written);
    if (s.gpu_logs++ < 5 || s.windows % 10 == 0) {
        using ms = std::chrono::duration<double, std::milli>;
        LOG_INFO(Lib_Pad,
                 "jstars synctest: gpu: window at frame {}: {} GPU-mapped pages written since the "
                 "save ({} KiB), {} restored, {} first written by the GPU thread ({} GPU-thread "
                 "faults, {}), {} faults passed to the GPU handler; arm {:.2f} ms ({} pages), GPU "
                 "idle wait {:.2f} ms{}, restore {:.2f} ms",
                 s.window_start, written, (written * j.PageSize()) >> 10, res.restored,
                 j.other_pages, j.other_faults, s.opt.gpu_other ? "put back" : "kept",
                 j.passed_on, s.gpu_arm_ms, j.armed_pages, ms(t1 - t0).count(),
                 idle ? "" : " (NOT idle, timed out)", ms(t2 - t1).count());
    }
}

// End of the replay: the pages that were put back must hold what the first pass left there.
void GpuCompare(State& s) {
    if (s.gpu_hash.empty()) {
        return;
    }
    u64 diff = 0;
    std::string where;
    const size_t page = s.gpu_journal ? s.gpu_journal->PageSize() : 4096;
    for (const auto& [a, h] : s.gpu_hash) {
        if (Snapshot::Hash64(reinterpret_cast<const void*>(a), page) != h) {
            if (++diff <= 6) {
                where += fmt::format("{}{:#x}", where.empty() ? "" : ", ", a);
            }
        }
    }
    s.gpu_hash.clear();
    if (diff != 0) {
        s.gpu_replay_diff += diff;
        LOG_WARNING(Lib_Pad,
                    "jstars synctest: gpu: window at frame {}: {} restored GPU-mapped pages differ "
                    "after the replay from the first pass (not counted as a failure): {}{}",
                    s.window_start, diff, where, diff > 6 ? ", ..." : "");
    }
}

// ---- parking ----------------------------------------------------------------------------------

// Runs inside Session::Save/Load while every other registered thread is parked (gate closed): only
// reads memory. At a window start it records each parked thread's stack hash (from its wait up to
// the stack top); at the rewind it compares them. Those stacks are not rewound: a thread whose
// stack differs from the window start carries state from the later frames.
Status StackHook(void* user, bool load, Snapshot::Frame frame,
                 const Snapshot::Quiescence::Token& token) {
    auto& s = *static_cast<State*>(user);
    (void)frame;
    if (s.opt.stackcheck == 0) {
        return Status::Ok;
    }
    if (!load) {
        if (s.want_stack) {
            s.stack_at_start.clear();
            for (u32 i = 0; i < token.workers; ++i) {
                if (static_cast<int>(i) != token.self && (token.seq[i] & 1) != 0) {
                    s.stack_at_start.emplace_back(static_cast<int>(i), Park::StackHash(int(i)));
                }
            }
            s.stack_copy.clear();
            if (s.opt.stackcheck >= 3) {
                for (const auto& [id, hash] : s.stack_at_start) {
                    State::SavedStack c{id, 0, 0, 0, {}};
                    if (Park::GuestStack(id, &c.lo, &c.hi, &c.site)) {
                        c.bytes.assign(reinterpret_cast<const u8*>(c.lo),
                                       reinterpret_cast<const u8*>(c.hi));
                        s.stack_copy.push_back(std::move(c));
                    }
                }
            }
        }
        return Status::Ok;
    }
    s.stack_note.clear();
    u32 diffs = 0;
    for (const auto& [id, hash] : s.stack_at_start) {
        if (hash == 0 || Park::StackHash(id) == hash) {
            continue;
        }
        if (++diffs <= 6) {
            s.stack_note += (s.stack_note.empty() ? "" : ", ") + s.session.Workers().Name(id);
        }
    }
    if (diffs == 0) {
        return Status::Ok;
    }
    if (diffs > 6) {
        s.stack_note += fmt::format(" and {} more", diffs - 6);
    }
    ++s.stack_diffs;
    if (s.opt.stackcheck >= 3) {
        // Restore the guest part of every differing stack (same call site and same slot as at
        // the window start, else refuse before memory is touched). The HLE wait's own frames
        // below the slot stay as they are.
        std::vector<const State::SavedStack*> todo;
        for (const auto& [id, hash] : s.stack_at_start) {
            if (hash == 0 || Park::StackHash(id) == hash) {
                continue;
            }
            const State::SavedStack* c = nullptr;
            for (const auto& x : s.stack_copy) {
                if (x.id == id) {
                    c = &x;
                }
            }
            u64 lo = 0, hi = 0, site = 0;
            if (c == nullptr || !Park::GuestStack(id, &lo, &hi, &site) || lo != c->lo ||
                hi != c->hi || site != c->site) {
                ++s.stack_restore_refused;
                s.stack_note += fmt::format(" (cannot restore {}: guest stack {:#x} vs saved {:#x})",
                                            s.session.Workers().Name(id), lo, c ? c->lo : 0);
                return Status::WorkerSiteMismatch;
            }
            todo.push_back(c);
        }
        for (const State::SavedStack* c : todo) {
            std::memcpy(reinterpret_cast<void*>(c->lo), c->bytes.data(), c->bytes.size());
            ++s.stacks_restored;
        }
        return Status::Ok;
    }
    return s.opt.stackcheck >= 2 ? Status::WorkerSiteMismatch : Status::Ok;
}

// The parked hook: stacks (above) and, with gpu=1, arming / restoring the GPU-mapped journal.
Status ParkedHook(void* user, bool load, Snapshot::Frame frame,
                  const Snapshot::Quiescence::Token& token) {
    auto& s = *static_cast<State*>(user);
    if (!load && s.want_stack) {
        GpuArm(s);
    }
    const Status st = StackHook(user, load, frame, token);
    if (load && st == Status::Ok) {
        GpuRestore(s);
    }
    return st;
}

// Keeps the other threads parked after a successful save until the end of the scope (or
// Release()), so the verification digests read the same memory the save copied.
class ParkedScope {
public:
    explicit ParkedScope(State& s) : q(s.session.Workers()) {}
    ~ParkedScope() {
        Release();
    }
    void Release() {
        q.Release();
    }
    ParkedScope(const ParkedScope&) = delete;
    ParkedScope& operator=(const ParkedScope&) = delete;

private:
    Snapshot::Quiescence& q;
};

// One log line per refusal (the first 20, then every 50th): the reason and, for a thread that
// did not park / raced / sat elsewhere, that thread and where it runs now (gate already open).
void LogRefusal(State& s, const std::string& what, Status st) {
    switch (st) {
    case Status::WorkerNotParked:
        ++s.park_refused;
        break;
    case Status::WorkerSiteMismatch:
        ++s.site_refused;
        break;
    case Status::WorkerRaced:
        ++s.raced;
        break;
    default:
        break;
    }
    const u64 n = ++s.refusal_logs;
    if (n > 20 && n % 50 != 0) {
        return;
    }
    std::string who;
    const int off = s.session.LastOffender();
    if (off >= 0 && s.opt.quiesce) {
        who = ": " + Park::Describe(off);
        if (st == Status::WorkerSiteMismatch) {
            if (const auto* rec = s.session.Workers().Recorded(static_cast<Snapshot::Frame>(
                    s.window_start));
                rec != nullptr && static_cast<u32>(off) < rec->workers) {
                const auto now = s.session.Workers().Site(off);
                who += fmt::format(" (window start: call site {:#x}, stack {:#x}; now {:#x}, {:#x})",
                                   rec->site[off].call_site, rec->site[off].rsp, now.call_site,
                                   now.rsp);
            }
        }
    } else if (st == Status::WorkerSiteMismatch && !s.stack_note.empty()) {
        who = ": stack differs from the window start in " + s.stack_note;
    }
    LOG_WARNING(Lib_Pad, "jstars synctest: {} refused: {}{}{}", what, Snapshot::StatusName(st),
                who, n == 20 ? " (from now on every 50th refusal is logged)" : "");
}

void LogThreadsOnce(State& s) {
    if (s.threads_logged || !s.opt.quiesce) {
        return;
    }
    s.threads_logged = true;
    std::vector<std::pair<std::string, u32>> names;
    for (const auto& [id, name] : Park::Registered()) {
        auto it = std::find_if(names.begin(), names.end(),
                               [&](const auto& e) { return e.first == name; });
        if (it == names.end()) {
            names.emplace_back(name, 1);
        } else {
            ++it->second;
        }
    }
    std::string list;
    u32 total = 0;
    for (const auto& [name, count] : names) {
        list += fmt::format("{}{}{}", list.empty() ? "" : ", ", name,
                            count > 1 ? fmt::format(" x{}", count) : std::string());
        total += count;
    }
    std::string other;
    for (const auto& name : Park::Unregistered()) {
        other += (other.empty() ? "" : ", ") + name;
    }
    LOG_INFO(Lib_Pad, "jstars synctest: parking {} guest threads at every save and rewind: {}",
             total, list);
    LOG_INFO(Lib_Pad,
             "jstars synctest: guest threads not parked (HLE service threads, their start routine "
             "is emulator code): {}",
             other.empty() ? std::string("none") : other);
}

bool MappingsChanged(const Park::EventCounts& a, const Park::EventCounts& b) {
    using K = Park::KEvent;
    for (K k : {K::Map, K::Unmap, K::Protect}) {
        if (a.n[static_cast<size_t>(k)] != b.n[static_cast<size_t>(k)]) {
            return true;
        }
    }
    return false;
}

// ---- configuration ----------------------------------------------------------------------------

void ResetRegions(State& s) {
    s.regions = Snapshot::RegionSet{};
    s.region_names.clear();
    s.stack_from_list = false;
    s.pending = false;
    s.resolve_note.clear();
}

// Loads the region list (resolved now, at a frame boundary) and adds the main thread's guest
// stack above the boundary rsp. Retry: a required chain is not there yet (before the fight).
ConfigResult Configure(State& s, u64 boundary_rsp) {
    s.boundary_rsp = boundary_rsp;
    if (!s.list_loaded) {
        std::ifstream in(s.opt.regions_path, std::ios::binary);
        if (!in) {
            LOG_ERROR(Lib_Pad, "jstars synctest: no region list (JSTARS_FIGHTSTATE={})",
                      s.opt.regions_path);
            return ConfigResult::Fail;
        }
        std::stringstream buf;
        buf << in.rdbuf();
        s.list_text = buf.str();
        s.list_loaded = true;
    }
    ResetRegions(s);
    const std::string& text = s.list_text;
    std::string error;
    const bool json = text.find('{') != std::string::npos;
    const bool ok = json ? s.regions.ParseJson(text, &error, &ResolveRegion, &s)
                         : s.regions.Parse(text, &error);
    if (!ok) {
        if (s.pending) {
            if (s.deferred++ % 20 == 0) {
                LOG_INFO(Lib_Pad,
                         "jstars synctest: frame {}: fight state not there yet ({}); trying again "
                         "at the next window",
                         s.frame, s.resolve_note);
            }
            ResetRegions(s);
            return ConfigResult::Retry;
        }
        LOG_ERROR(Lib_Pad, "jstars synctest: bad region list: {}{}{}", error,
                  s.resolve_note.empty() ? "" : " - ", s.resolve_note);
        return ConfigResult::Fail;
    }
    // The main thread's guest stack above the pad-read call, if the list did not name it. The host
    // frames below rsp are never part of a snapshot.
    if (!s.stack_from_list) {
        u64 addr = 0, size = 0;
        if (MainStack(boundary_rsp, &addr, &size)) {
            s.main_stack_top = addr + size;
            s.regions.Add("main_stack", reinterpret_cast<void*>(addr), size);
        }
    }
    // Entries may overlap (a heap block holding an object listed on its own, the mapping walk
    // holding eboot .data): earlier entries keep the bytes.
    std::vector<std::string> notes;
    s.regions = SR::RemoveOverlaps(s.regions, &notes);
    for (const auto& n : notes) {
        LOG_INFO(Lib_Pad, "jstars synctest: overlap: {}", n);
    }
    if (!s.auto_exclude.empty()) {
        u64 bytes = 0;
        for (const SR::Range& r : s.auto_exclude) {
            s.regions.ExcludeRange(reinterpret_cast<const void*>(r.start), r.end - r.start);
            bytes += r.end - r.start;
        }
        LOG_INFO(Lib_Pad,
                 "jstars synctest: leaving out {} KiB in {} ranges that other threads write "
                 "(found by the probe)",
                 bytes >> 10, s.auto_exclude.size());
    }
    if (s.regions.Finalize() != Status::Ok) {
        LOG_ERROR(Lib_Pad, "jstars synctest: region list rejected");
        return ConfigResult::Fail;
    }
    const auto& regs = s.regions.Regions();
    for (size_t i = 0; i < regs.size(); ++i) {
        const auto& r = regs[i];
        u64 excluded = 0;
        for (const auto& e : r.exclude) {
            excluded += e.size;
        }
        s.region_names.push_back(r.name);
        LOG_INFO(Lib_Pad, "jstars synctest: region {} {} at {:#x} size {:#x}{}", i, r.name,
                 reinterpret_cast<u64>(r.base), r.size,
                 excluded ? fmt::format(" ({} bytes excluded)", excluded) : std::string());
    }
    Snapshot::SessionConfig cfg;
    if (s.opt.quiesce) {
        cfg.park_timeout_us = s.opt.park_ms * 1000;
        s.session.SetBoundaryWorker(Park::SelfId());
    }
    cfg.engine.max_frames = static_cast<u32>(s.opt.depth + 4);
    if (s.opt.chunk != 0) {
        cfg.engine.chunk_size = static_cast<u32>(s.opt.chunk);
    }
    const Status st = s.session.Configure(s.regions, cfg);
    if (st != Status::Ok) {
        LOG_ERROR(Lib_Pad, "jstars synctest: configure refused: {}", Snapshot::StatusName(st));
        return ConfigResult::Fail;
    }
    if (s.opt.detail && !s.detail.pool) {
        s.detail.pool = std::make_unique<Snapshot::WorkerPool>(4);
    }
    GpuConfigure(s);
    s.ev_config = Park::Events();
    LogThreadsOnce(s);
    LOG_INFO(Lib_Pad,
             "jstars synctest: {} regions, {} MiB ({} MiB included), main stack {:#x}-{:#x}, "
             "every {} frames, depth {}, configured at frame {} (start {}){}",
             regs.size(), s.regions.TotalBytes() >> 20, s.regions.IncludedBytes() >> 20,
             boundary_rsp, s.main_stack_top, s.opt.every, s.opt.depth, s.frame, s.opt.start,
             s.opt.detail ? ", mismatch detail on" : "");
    return ConfigResult::Ok;
}

// ---- mismatch detail --------------------------------------------------------------------------

void DetailRecord(State& s, u32 k) {
    if (!s.opt.detail) {
        return;
    }
    Detail& d = s.detail;
    Snapshot::DigestMemory(s.regions, Detail::kBlock, d.pool.get(), &d.digest);
    if (k > 0 && k - 1 < d.pass1.size() && !d.full) {
        const auto& prev = d.pass1[k - 1];
        const auto& regs = s.regions.Regions();
        for (u64 b = 0; b < d.digest.block_hash.size() && b < prev.size(); ++b) {
            if (d.digest.block_hash[b] == prev[b]) {
                continue;
            }
            const auto& blk = d.digest.blocks[b];
            if (d.stored + blk.len > Detail::kMaxStored) {
                d.full = true;
                break;
            }
            const u8* p = regs[blk.region].base + blk.offset;
            d.bytes[b].emplace_back(k, std::vector<u8>(p, p + blk.len));
            d.stored += blk.len;
        }
    }
    d.pass1.push_back(d.digest.block_hash);
}

// After the rewind (memory = window start): the start bytes of every block the first pass changed.
void DetailAtRewind(State& s) {
    if (!s.opt.detail) {
        return;
    }
    Detail& d = s.detail;
    const auto& regs = s.regions.Regions();
    for (auto& [b, copies] : d.bytes) {
        if (b >= d.digest.blocks.size() || d.stored > Detail::kMaxStored) {
            continue;
        }
        const auto& blk = d.digest.blocks[b];
        const u8* p = regs[blk.region].base + blk.offset;
        copies.insert(copies.begin(), {0u, std::vector<u8>(p, p + blk.len)});
        d.stored += blk.len;
    }
}

// Compares the live (replayed) frame k with the first pass block by block. Returns the first
// location ("<region>+<off> (guest <addr>)") and logs up to four differing words.
// ---- fight state (fightcheck=1): the items the netplay sync check compares ----

const std::vector<Net::SyncItem>& FightItems() {
    static const std::vector<Net::SyncItem> items = Net::DefaultItemsV102();
    return items;
}

bool FightRead(u64 addr, void* dst, size_t n) {
#ifdef _WIN32
    MEMORY_BASIC_INFORMATION mbi{};
    if (addr == 0 || VirtualQuery(reinterpret_cast<LPCVOID>(addr), &mbi, sizeof mbi) == 0 ||
        mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0 ||
        addr + n > reinterpret_cast<u64>(mbi.BaseAddress) + mbi.RegionSize) {
        return false;
    }
#endif
    std::memcpy(dst, reinterpret_cast<const void*>(addr), n);
    return true;
}

bool FightModuleBase(const std::string& mod, u64& base) {
    auto* linker = Common::Singleton<Core::Linker>::Instance();
    for (s32 i = 0;; ++i) {
        Core::Module* m = linker->GetModule(i);
        if (m == nullptr) {
            return false;
        }
        if (m->name == mod || m->file.stem().string() == mod || m->file.filename().string() == mod) {
            base = m->GetBaseAddress();
            return true;
        }
    }
}

std::vector<u64> FightHashes() {
    Net::GuestAccess g;
    g.module_base = &FightModuleBase;
    g.read = &FightRead;
    std::vector<u64> out;
    std::vector<u8> bytes;
    for (const auto& it : FightItems()) {
        Net::Chain c;
        u64 a = 0;
        bytes.resize(it.size);
        if (!Net::ParseChain(it.chain, c) || !Net::ResolveChain(c, g, a) ||
            !FightRead(a, bytes.data(), bytes.size())) {
            out.push_back(0);
            continue;
        }
        out.push_back(Snapshot::Hash64(bytes.data(), bytes.size(), 0x5eed) | 1);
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

bool Ignored(const State& s, const std::string& region, u64 offset) {
    for (const auto& [name, off] : s.opt.ignore) {
        if (name == region && off == (offset & ~0xfffull)) {
            return true;
        }
    }
    return false;
}

// With ignore= set: true when every 4 KiB block that differs from the first pass at frame k is an
// ignored one (needs the detail digests).
bool OnlyIgnoredDiffer(State& s, u32 k) {
    if (s.opt.ignore.empty() || !s.opt.detail || k >= s.detail.pass1.size()) {
        return false;
    }
    Detail& d = s.detail;
    Snapshot::DigestMemory(s.regions, Detail::kBlock, d.pool.get(), &d.digest);
    const auto& want = d.pass1[k];
    const auto& regs = s.regions.Regions();
    bool any = false;
    for (u64 b = 0; b < d.digest.block_hash.size() && b < want.size(); ++b) {
        if (d.digest.block_hash[b] != want[b]) {
            const auto& blk = d.digest.blocks[b];
            if (!Ignored(s, regs[blk.region].name, blk.offset)) {
                return false;
            }
            any = true;
        }
    }
    return any;
}

std::string DetailReport(State& s, u32 k) {
    if (!s.opt.detail || k >= s.detail.pass1.size()) {
        return {};
    }
    Detail& d = s.detail;
    Snapshot::DigestMemory(s.regions, Detail::kBlock, d.pool.get(), &d.digest);
    const auto& want = d.pass1[k];
    const auto& regs = s.regions.Regions();
    std::vector<u64> diff;
    std::vector<u64> per_region(regs.size(), 0);
    for (u64 b = 0; b < d.digest.block_hash.size() && b < want.size(); ++b) {
        if (d.digest.block_hash[b] != want[b] &&
            !Ignored(s, regs[d.digest.blocks[b].region].name, d.digest.blocks[b].offset)) {
            diff.push_back(b);
            ++per_region[d.digest.blocks[b].region];
        }
    }
    if (diff.empty()) {
        LOG_ERROR(Lib_Pad,
                  "jstars synctest:   no 4 KiB block differs at digest time (the bytes changed "
                  "between the save and the digest: another thread writes them)");
        return {};
    }
    std::string summary;
    u32 listed = 0;
    for (size_t r = 0; r < regs.size() && listed < 12; ++r) {
        if (per_region[r] != 0) {
            summary += fmt::format("{}{} x{}", listed ? ", " : "", regs[r].name, per_region[r]);
            ++listed;
        }
    }
    LOG_ERROR(Lib_Pad, "jstars synctest:   {} of {} blocks ({} KiB) differ: {}", diff.size(),
              want.size(), Detail::kBlock >> 10, summary);
    std::string first;
    for (size_t i = 0; i < diff.size() && i < 4; ++i) {
        const u64 b = diff[i];
        const auto& blk = d.digest.blocks[b];
        const auto& reg = regs[blk.region];
        const u8* live = reg.base + blk.offset;
        const std::vector<u8>* old = nullptr;
        if (auto it = d.bytes.find(b); it != d.bytes.end()) {
            for (const auto& [f, bytes] : it->second) {
                if (f <= k) {
                    old = &bytes;
                }
            }
        }
        std::string line;
        if (old != nullptr && old->size() == blk.len) {
            const u64 w = SR::FirstDiff8(old->data(), live, blk.len);
            const u64 off = blk.offset + w;
            line = fmt::format("{}+{:#x} (guest {:#x}): first pass {:#018x}, replay {:#018x}",
                               reg.name, off, reinterpret_cast<u64>(reg.base) + off,
                               SR::Word(old->data(), blk.len, w), SR::Word(live, blk.len, w));
            if (first.empty()) {
                first = fmt::format("{}+{:#x} (guest {:#x})", reg.name, off,
                                    reinterpret_cast<u64>(reg.base) + off);
            }
        } else {
            line = fmt::format("{}+{:#x} (guest {:#x}, {} bytes): block differs; first-pass "
                               "bytes not kept ({})",
                               reg.name, blk.offset, reinterpret_cast<u64>(reg.base) + blk.offset,
                               blk.len,
                               d.full ? "store full"
                                      : "the first pass left it at its window-start value");
            if (first.empty()) {
                first = fmt::format("{} block +{:#x} (guest {:#x})", reg.name, blk.offset,
                                    reinterpret_cast<u64>(reg.base) + blk.offset);
            }
        }
        LOG_ERROR(Lib_Pad, "jstars synctest:   {}", line);
    }
    return first;
}

// ---- other-thread write probe -----------------------------------------------------------------

// Right after a first-pass save, still inside the hook: wait probe_us, then list the chunks that
// changed since the save. The main thread ran no guest code in between, so another thread wrote
// them.
void Probe(State& s) {
    if (s.opt.probe_us == 0) {
        return;
    }
    const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(s.opt.probe_us);
    while (std::chrono::steady_clock::now() < until) {
        std::this_thread::yield();
    }
    Snapshot::Engine& e = s.session.GetEngine();
    if (const Status st = e.Drift(&s.drift); st != Status::Ok) {
        LOG_WARNING(Lib_Pad, "jstars synctest: other-thread probe skipped: {}",
                    Snapshot::StatusName(st));
        return;
    }
    ++s.probes;
    for (const u32 c : s.drift) {
        const u8* a = nullptr;
        u32 len = 0, region = 0;
        e.ChunkSpan(c, &a, &len, &region);
        const u64 start = reinterpret_cast<u64>(a);
        s.window_foreign.push_back({start, start + len});
    }
}

// Before the rewind: refuse it if other threads wrote the regions during the first pass.
bool RefuseSharedWrites(State& s) {
    if (s.window_foreign.empty()) {
        return false;
    }
    const std::vector<SR::Range> pages = SR::ToPages(s.window_foreign, 4096);
    u64 bytes = 0;
    for (const SR::Range& p : pages) {
        bytes += p.end - p.start;
    }
    std::string where;
    const auto& regs = s.regions.Regions();
    for (size_t i = 0; i < pages.size() && i < 6; ++i) {
        std::string name = "?";
        u64 off = 0;
        for (const auto& r : regs) {
            const u64 rb = reinterpret_cast<u64>(r.base);
            if (pages[i].end > rb && pages[i].start < rb + r.size) {
                name = r.name;
                off = pages[i].start > rb ? pages[i].start - rb : 0;
                break;
            }
        }
        where += fmt::format("{}{}+{:#x} ({} KiB)", i ? ", " : "", name, off,
                             (pages[i].end - pages[i].start) >> 10);
    }
    ++s.unsafe;
    LOG_WARNING(Lib_Pad,
                "jstars synctest: window at frame {} NOT rewound: other threads wrote {} KiB of "
                "the regions in {} ranges while the main thread waited in its pad read (a rewind "
                "would change their memory under them): {}{}",
                s.window_start, bytes >> 10, pages.size(), where, pages.size() > 6 ? ", ..." : "");
    LOG_WARNING(Lib_Pad,
                "jstars synctest: those pages are left out from the next window on (the region "
                "list should not name them; they are not fight state)");
    s.auto_exclude.insert(s.auto_exclude.end(), pages.begin(), pages.end());
    s.auto_exclude = SR::ToPages(s.auto_exclude, 4096);
    s.configured = false; // reconfigure with the exclusions at the next window
    return true;
}

// ---- the window -------------------------------------------------------------------------------

void RecordRead(State& s, const Snapshot::BoundaryFrame* f) {
    auto* data = reinterpret_cast<const u8*>(Snapshot::BoundaryPadData(f));
    const s32 count = Snapshot::BoundaryPadRequested(f);
    PadRead r{static_cast<s32>(f->result), count, f->kind, {}};
    if (data != nullptr && count > 0 && count <= 64) {
        r.data.assign(data, data + count * sizeof(Libraries::Pad::OrbisPadData));
    }
    s.pass1.back().reads.push_back(std::move(r));
}

bool ReplayRead(State& s, Snapshot::BoundaryFrame* f) {
    auto& rec = s.pass1[s.frame - s.window_start];
    if (s.replay_read >= rec.reads.size()) {
        return false; // more reads than on the first pass: the frames already differ
    }
    const auto& r = rec.reads[s.replay_read++];
    if (r.kind != f->kind) {
        return false; // another pad import than on the first pass: the frames already differ
    }
    // Same buffer layout for both kinds: `count` samples (1 for ReadState); the result is the
    // sample count (scePadRead) or ORBIS_OK / error (ReadState), replayed as recorded.
    auto* data = reinterpret_cast<u8*>(Snapshot::BoundaryPadData(f));
    if (data != nullptr && Snapshot::BoundaryPadRequested(f) == r.count && !r.data.empty()) {
        std::memcpy(data, r.data.data(), r.data.size());
    }
    f->result = static_cast<u64>(static_cast<s64>(r.result));
    return true;
}

void Fail(State& s, const std::string& why) {
    ++s.failed;
    LOG_ERROR(Lib_Pad, "jstars synctest: window at frame {} FAILED: {}", s.window_start, why);
}

void EndWindow(State& s) {
    GpuDisarm(s);
    s.gpu_hash.clear();
    s.phase = Phase::Idle;
    s.pass1.clear();
    s.detail.Clear();
    s.window_foreign.clear();
    s.probes = 0;
    s.session.DiscardBefore(s.frame);
    if (s.opt.max_windows != 0 && s.windows >= s.opt.max_windows) {
        s.phase = Phase::Off;
    }
    if (s.windows % 10 == 0 || s.phase == Phase::Off) {
        LOG_INFO(Lib_Pad,
                 "jstars synctest: {} windows, {} passed, {} failed, {} refused, {} not rewound "
                 "(other threads write the regions)",
                 s.windows, s.passed, s.failed, s.refused, s.unsafe);
        if (s.opt.dettime) {
            LOG_INFO(Lib_Pad, "jstars synctest: dettime: {} main-thread time reads answered from the frame clock",
                     Net::DetTime::DeterministicReads());
        }
        if (s.opt.fightcheck) {
            LOG_INFO(Lib_Pad, "jstars synctest: fightcheck: {} items; {} replay frames differed in memory but "
                              "matched in the fight state",
                     FightItems().size(), s.fight_only_frames);
        }
        if (!s.opt.ignore.empty()) {
            LOG_INFO(Lib_Pad, "jstars synctest: ignore: {} blocks listed; {} replay frames differed only in them",
                     s.opt.ignore.size(), s.ignored_frames);
        }
        if (s.opt.quiesce) {
            LOG_INFO(Lib_Pad,
                     "jstars synctest: parking: {} refusals for a thread not parked in time, {} "
                     "for a thread parked elsewhere than at the window start, {} for kernel "
                     "objects/mappings, {} raced; {} rewinds with a differing parked stack ({} "
                     "stacks restored, {} not restorable); {} wake-ups held at the gate",
                     s.park_refused, s.site_refused, s.kobj_refused, s.raced, s.stack_diffs,
                     s.stacks_restored, s.stack_restore_refused, s.session.Workers().Holds());
        }
        if (s.opt.gpu) {
            LOG_INFO(Lib_Pad,
                     "jstars synctest: gpu: {} GPU-mapped pages written in all windows, {} "
                     "restored, {} first written by the GPU thread ({} GPU-thread faults), peak "
                     "{} pages ({} MiB) in one window, {} windows refused (store full), {} GPU "
                     "idle timeouts, {} restored pages differing after a replay",
                     s.gpu_written, s.gpu_restored, s.gpu_other, s.gpu_other_faults,
                     s.gpu_peak_pages, (s.gpu_peak_pages * 4096) >> 20, s.gpu_overflow,
                     s.gpu_idle_timeouts, s.gpu_replay_diff);
        }
    }
}

// Runs at a frame boundary, after the real pad read.
void OnBoundary(State& s, Snapshot::BoundaryFrame* f) {
    ++s.frame;
    if (s.opt.dettime) {
        Net::DetTime::OnBoundary(s.frame);
    }
    if (s.frame == 1 || s.frame % 1800 == 0) {
        LOG_INFO(Lib_Pad, "jstars synctest: boundary frame {} (phase {})", s.frame,
                 static_cast<int>(s.phase));
    }
    switch (s.phase) {
    case Phase::Off:
        return;
    case Phase::Idle: {
        if (s.frame < s.opt.start || (s.frame - s.opt.start) % s.opt.every != 0) {
            return;
        }
        if (s.configured && s.opt.quiesce && MappingsChanged(s.ev_config, Park::Events())) {
            LOG_INFO(Lib_Pad,
                     "jstars synctest: frame {}: guest mappings changed since the region list "
                     "was resolved ({}); resolving it again",
                     s.frame, Park::EventDiff(s.ev_config, Park::Events(), false));
            s.configured = false;
        }
        if (!s.configured) {
            const ConfigResult cr = Configure(s, f->ctx.rsp);
            if (cr == ConfigResult::Retry) {
                return; // before the fight: the next window tries again
            }
            s.configured = cr == ConfigResult::Ok;
            if (!s.configured) {
                s.phase = Phase::Off;
                return;
            }
        }
        Snapshot::SaveResult res;
        const auto t0 = std::chrono::steady_clock::now();
        s.want_stack = true;
        // The frame a rewind returns to: wait until the parked threads sit still (idle waits).
        s.session.SettleNextSave(s.opt.quiesce);
        if (!s.opt.quiesce) {
            GpuArm(s); // no parked hook: arm right before the save
        }
        const Status st = s.session.Save(s.frame, &res, &f->ctx);
        s.want_stack = false;
        ParkedScope parked(s); // other threads stay parked for the first-pass digest
        const double ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0)
                .count();
        if (st != Status::Ok) {
            GpuDisarm(s);
            ++s.refused;
            LogRefusal(s, fmt::format("save at frame {}", s.frame), st);
            return;
        }
        s.ev_window = Park::Events();
        ++s.windows;
        LOG_INFO(Lib_Pad,
                 "jstars synctest: {} at frame {}: {} pages tracked, {} dirty, {:.2f} ms{}",
                 s.first_save_logged ? fmt::format("window {} save", s.windows)
                                     : std::string("first save"),
                 s.frame, res.tracked_pages, res.changed_pages, ms,
                 !s.opt.quiesce ? std::string()
                 : s.session.LastSettled()
                     ? fmt::format(", {} threads parked and settled",
                                   s.session.Workers().WorkerCount())
                     : fmt::format(", {} threads parked (not settled within {} ms)",
                                   s.session.Workers().WorkerCount(), s.opt.park_ms));
        s.first_save_logged = true;
        s.window_start = s.frame;
        if (s.opt.dettime) {
            s.det_at_start = Net::DetTime::SaveMain();
        }
        s.window_foreign.clear();
        s.probes = 0;
        s.pass1.assign(1, FrameRecord{res.checksum,
                                      {res.region_hashes, res.region_hashes + res.region_count},
                                      {},
                                      s.opt.fightcheck ? FightHashes() : std::vector<u64>{}});
        s.detail.Clear();
        DetailRecord(s, 0);
        parked.Release(); // the probe watches the other threads run
        Probe(s);
        s.phase = Phase::Record;
        return;
    }
    case Phase::Record: {
        if (s.opt.quiesce && MappingsChanged(s.ev_window, Park::Events())) {
            ++s.refused;
            ++s.kobj_refused;
            LOG_WARNING(Lib_Pad,
                        "jstars synctest: window at frame {} stopped at frame {}: guest mappings "
                        "changed ({}); the region list is resolved again at the next window",
                        s.window_start, s.frame,
                        Park::EventDiff(s.ev_window, Park::Events(), false));
            s.configured = false;
            EndWindow(s);
            return;
        }
        Snapshot::SaveResult res;
        const Status st = s.session.Save(s.frame, &res, &f->ctx);
        ParkedScope parked(s);
        if (st != Status::Ok) {
            ++s.refused;
            LogRefusal(s, fmt::format("save at frame {}", s.frame), st);
            EndWindow(s);
            return;
        }
        s.pass1.push_back(FrameRecord{res.checksum,
                                      {res.region_hashes, res.region_hashes + res.region_count},
                                      {},
                                      s.opt.fightcheck ? FightHashes() : std::vector<u64>{}});
        DetailRecord(s, static_cast<u32>(s.frame - s.window_start));
        parked.Release();
        Probe(s);
        if (s.frame - s.window_start < s.opt.depth) {
            return;
        }
        if (RefuseSharedWrites(s)) {
            EndWindow(s);
            return;
        }
        if (s.opt.quiesce) {
            // Kernel-object journal, synctest form: the rewind restores guest memory only, so a
            // kernel object created or destroyed (its host object lives on / is gone), a mapping
            // changed or a thread started during the window makes it unsafe. M0: none in fights.
            const std::string kev = Park::EventDiff(s.ev_window, Park::Events(), false);
            if (!kev.empty()) {
                ++s.refused;
                ++s.kobj_refused;
                LOG_WARNING(Lib_Pad,
                            "jstars synctest: window at frame {} NOT rewound: during the window: "
                            "{} (host-side state a memory rewind does not undo)",
                            s.window_start, kev);
                if (MappingsChanged(s.ev_window, Park::Events())) {
                    s.configured = false;
                }
                EndWindow(s);
                return;
            }
        }
        if (s.windows <= 3 && s.opt.probe_us != 0) {
            LOG_INFO(Lib_Pad,
                     "jstars synctest: window at frame {}: no other thread wrote the regions "
                     "({} probes of {} us); rewinding",
                     s.window_start, s.probes, s.opt.probe_us);
        }
        if (s.gpu_journal && s.gpu_journal->Armed() && s.gpu_journal->Overflow()) {
            ++s.refused;
            ++s.gpu_overflow;
            LOG_WARNING(Lib_Pad,
                        "jstars synctest: window at frame {} NOT rewound: {} GPU-mapped pages "
                        "written, more than the {} MiB pre-image store (gpumax=)",
                        s.window_start, s.gpu_journal->Pages() + s.gpu_journal->dropped,
                        s.opt.gpu_max_mb);
            EndWindow(s);
            return;
        }
        if (!s.opt.quiesce) {
            GpuRestore(s); // no parked hook: restore right before the load
        }
        // Rewind to the window start and play it again with the recorded pad data.
        const Snapshot::BoundaryContext* ctx = nullptr;
        const Status ls = s.session.Load(s.window_start, &ctx);
        if (ls != Status::Ok && ctx != nullptr) {
            // Memory already holds the window start: resume there (never continue with this
            // frame's registers on that memory), then stop checking this window.
            LogRefusal(s, fmt::format("load of frame {} (memory restored)", s.window_start), ls);
            const Status rs = Snapshot::RequestResume(f, ctx);
            Fail(s, fmt::format("the rewind raced another thread ({}); resumed at the window "
                                "start without a replay check{}",
                                Snapshot::StatusName(ls),
                                rs == Status::Ok ? "" : " - RESUME REFUSED, stopping the test"));
            s.frame = s.window_start;
            if (s.opt.dettime) {
                Net::DetTime::RestoreMain(s.det_at_start);
            }
            if (rs != Status::Ok) {
                s.phase = Phase::Off;
                return;
            }
            EndWindow(s);
            return;
        }
        if (ls != Status::Ok || ctx == nullptr) {
            ++s.refused;
            LogRefusal(s, fmt::format("rewind to frame {}", s.window_start), ls);
            EndWindow(s);
            return;
        }
        if (!s.stack_note.empty()) {
            LOG_INFO(Lib_Pad,
                     "jstars synctest: window at frame {}: parked threads whose stack differs from "
                     "the window start (not rewound; stackcheck=2 refuses): {}",
                     s.window_start, s.stack_note);
        }
        DetailAtRewind(s);
        const Status rs = Snapshot::RequestResume(f, ctx);
        if (rs != Status::Ok) {
            ++s.refused;
            LOG_ERROR(Lib_Pad, "jstars synctest: resume at frame {} refused: {}", s.window_start,
                      Snapshot::StatusName(rs));
            s.phase = Phase::Off; // memory was already restored; do not continue the test
            return;
        }
        // The guest continues from the window start's pad read: give it that read's data.
        s.frame = s.window_start;
        if (s.opt.dettime) {
            Net::DetTime::RestoreMain(s.det_at_start);
        }
        s.replay_read = 0;
        auto& first = s.pass1.front();
        if (!first.reads.empty()) {
            // The boundary read itself is the first recorded read of the start frame.
            ReplayRead(s, f);
        }
        s.phase = Phase::Replay;
        return;
    }
    case Phase::Replay: {
        s.replay_read = 0;
        const u64 k = s.frame - s.window_start;
        // The boundary read itself: give the guest the first pass's data before hashing (the real
        // read just wrote this moment's pad sample, timestamp included, into the guest's buffer;
        // the first pass hashed the sample it recorded).
        if (k < s.pass1.size() && !s.pass1[k].reads.empty() && !ReplayRead(s, f)) {
            Fail(s, "frame " + std::to_string(s.frame) + " read the pad through another import");
            EndWindow(s);
            return;
        }
        Snapshot::SaveResult res;
        const Status st = s.session.Save(s.frame, &res, &f->ctx);
        ParkedScope parked(s); // the mismatch detail reads the memory the save hashed
        if (st != Status::Ok) {
            ++s.refused;
            LogRefusal(s, fmt::format("replay save at frame {}", s.frame), st);
            EndWindow(s);
            return;
        }
        const auto& want = s.pass1[k];
        std::string fight_diff;
        bool fight_same = false;
        if (res.checksum != want.checksum && s.opt.fightcheck && !want.fight.empty()) {
            const auto now = FightHashes();
            fight_diff = FightDiff(want.fight, now);
            fight_same = fight_diff.empty();
        }
        if (res.checksum != want.checksum && OnlyIgnoredDiffer(s, static_cast<u32>(k))) {
            ++s.ignored_frames;
        } else if (fight_same) {
            ++s.fight_only_frames;
        } else if (res.checksum != want.checksum) {
            if (!fight_diff.empty()) {
                LOG_ERROR(Lib_Pad, "jstars synctest: frame {}: fight state differs in {}", s.frame,
                          fight_diff);
            }
            std::string which;
            for (u32 i = 0; i < res.region_count && i < want.regions.size(); ++i) {
                if (res.region_hashes[i] != want.regions[i]) {
                    which += (which.empty() ? "" : ", ") +
                             (i < s.region_names.size() ? s.region_names[i] : std::to_string(i));
                }
            }
            Fail(s, "frame " + std::to_string(s.frame) + " (+" + std::to_string(k) +
                        ") differs in " + which);
            const std::string at = DetailReport(s, static_cast<u32>(k));
            if (!at.empty()) {
                LOG_ERROR(Lib_Pad, "jstars synctest: window at frame {}: first difference at {}",
                          s.window_start, at);
            }
            EndWindow(s);
            return;
        }
        if (k >= s.opt.depth) {
            GpuCompare(s);
            if (s.opt.fightcheck && !s.pass1.empty() && !s.pass1.front().fight.empty()) {
                // Proof the check compared something live: the fight items that changed over the window.
                const std::string moved = FightDiff(s.pass1.front().fight, s.pass1[k].fight);
                LOG_INFO(Lib_Pad, "jstars synctest: window at frame {} passed; fight items that changed over "
                                  "the window: {}",
                         s.window_start, moved.empty() ? std::string("none") : moved);
            }
            ++s.passed;
            EndWindow(s);
        }
        return;
    }
    }
}

void Hook(Snapshot::BoundaryFrame* f, void* user) {
    auto& s = *static_cast<State*>(user);
    static std::atomic<u64> calls{0};
    if (const u64 n = ++calls; n == 1 || n % 3000 == 0) {
        LOG_INFO(Lib_Pad, "jstars synctest: pad read {} through the hook (boundary frames {})", n,
                 s.frame);
    }
    // What HOST_CALL does for every HLE function: the guest caller for logs and patches.
    const VAddr previous = Core::g_guest_caller_address;
    Core::g_guest_caller_address = f->ctx.rip;
    State::boundary_pending = false;
    f->result = Snapshot::CallBoundaryPassthrough(f); // this entry's import (Read or ReadState)
    Core::g_guest_caller_address = previous;

    const bool boundary = State::boundary_pending;
    State::boundary_pending = false;
    if (boundary) {
        OnBoundary(s, f);
        if (s.phase == Phase::Record && !s.pass1.empty()) {
            RecordRead(s, f);
        }
        return;
    }
    // Non-boundary reads of the main thread inside a window.
    if (s.phase == Phase::Record && !s.pass1.empty() &&
        Libraries::Kernel::g_curthread != nullptr) {
        RecordRead(s, f);
    } else if (s.phase == Phase::Replay) {
        if (!ReplayRead(s, f)) {
            Fail(s, "frame " + std::to_string(s.frame) + " read the pad more often");
            EndWindow(s);
        }
    }
}

} // namespace

bool Enabled() {
    static const bool on = [] {
        auto& s = Get();
        s.opt = ParseOptions();
        if (s.opt.on && s.opt.dettime) {
            Net::DetTime::Configure(true, Net::DetTime::kDefaultPeriodUs, Net::DetTime::kDefaultBaseUs);
        }
        return s.opt.on;
    }();
    return on;
}

int RegisterPadImports(Core::Loader::SymbolsResolver* sym, const PadReadFns& fns,
                       Snapshot::BoundaryHook hook, void* user) {
    struct Import {
        void* fn;
        const char* nid;
        Snapshot::BoundaryKind kind;
    };
    const Import imports[] = {
        {fns.read, "q1cHNfGycLI", Snapshot::BoundaryKind::PadRead},
        {fns.read_state, "YndgXqQVV7c", Snapshot::BoundaryKind::PadReadState},
        {fns.read_state_ext, "5Wf4q349s+Q", Snapshot::BoundaryKind::PadReadState},
    };
    static_assert(std::size(imports) <= Snapshot::kBoundaryEntries);
    Snapshot::SetBoundaryHook(hook, user);
    int linked = 0;
    for (u32 i = 0; i < std::size(imports); ++i) {
        const Import& im = imports[i];
        if (im.fn == nullptr) {
            continue;
        }
        Snapshot::SetBoundaryPassthrough(i, im.fn, im.kind);
        LinkSymbolImpl(sym, im.nid, "libScePad", 1, "libScePad",
                       reinterpret_cast<u64>(Snapshot::BoundaryThunk(i)),
                       Core::Loader::SymbolType::Function);
        ++linked;
    }
    return linked;
}

void RegisterPadRead(Core::Loader::SymbolsResolver* sym, const PadReadFns& fns) {
    auto& s = Get();
    if (s.opt.quiesce) {
        // Before any guest thread starts: every one registers itself for parking.
        s.session.Workers().EnableGate(true);
        s.session.SetParkedHook(&ParkedHook, &s);
        s.session.HoldAfterSave(true);
        Park::Bind(&s.session.Workers());
        LOG_INFO(Lib_Pad,
                 "jstars synctest: parking on (other guest threads park at every save and rewind, "
                 "bound {} ms, stackcheck {})",
                 s.opt.park_ms, s.opt.stackcheck);
    } else {
        LOG_WARNING(Lib_Pad, "jstars synctest: parking off (quiesce=0): other guest threads keep "
                             "running while memory is saved and rewound");
    }
    const int n = RegisterPadImports(sym, fns, &Hook, &s);
    LOG_INFO(Lib_Pad, "jstars synctest: pad read goes through the boundary thunk ({} imports)", n);
}

void RegisterPadRead(Core::Loader::SymbolsResolver* sym, void* pad_read_fn) {
    RegisterPadRead(sym, PadReadFns{pad_read_fn, nullptr, nullptr});
}

void NoteBoundary() {
    State::boundary_pending = true;
}

} // namespace JStars::Resim
