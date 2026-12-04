// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// Guest memory dumps for finding the fight state (see m0.h for the switches).
//
// A dump folder holds one <base hex>-<size hex>.bin per run of resident, non-zero 64 KiB chunks
// of a writable guest mapping, regions.tsv (base, size, type, prot, name, gpu) and index.json
// (every writable mapping with its resident and written sizes, the modules and the threads).
// Pages are read through the backing alias of the guest address space, so reading never trips the
// GPU page tracker; pages that are not resident (never touched) are skipped without touching them.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <fmt/format.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#endif

#include "common/logging/log.h"
#include "core/linker.h"
#include "core/memory/kernel.h"
#include "jstars/m0/guest_space.h"
#include "jstars/m0/m0_internal.h"
#include "jstars/m0/safe_copy.h"

namespace JStars::M0 {

namespace {

constexpr u64 kSmall = 4_KB;
constexpr u64 kGuestPage = Core::GUEST_PAGE_SIZE; // 16 KiB
constexpr u64 kChunk = 64_KB;
constexpr u64 kSmallPerChunk = kChunk / kSmall;

const char* EntryType(const Core::VmMapEntry& e) {
    using Core::VmObjectType;
    if (!e.object) {
        return "Reserved";
    }
    if (e.IsBlockpool()) {
        return "Pooled";
    }
    if (e.IsDmem()) {
        return "Direct";
    }
    switch (e.object->type) {
    case VmObjectType::Default:
        return "Flexible";
    case VmObjectType::Self:
        return "Code";
    case VmObjectType::Vnode:
        return "File";
    case VmObjectType::Swap:
        return "Swap";
    case VmObjectType::Device:
        return "Device";
    case VmObjectType::Phys:
        return "Phys";
    default:
        return "Other";
    }
}

// The backing page table covers guest addresses below 2^ADDRESS_SPACE_BITS (40 bits) only, and its
// find() does not bound-check the top-level index: an address above that (a stale or garbage
// pointer read from freed game memory, e.g. while fight 2 loads) indexed past the table and
// faulted. No PS4 pointer is valid above it (the emulator's vm_map reaches higher, but nothing the
// game maps lands there), so such an address is "not mapped".
constexpr u64 kBackingLimit = u64{1} << Core::AddressSpace::Traits::ADDRESS_SPACE_BITS;
static_assert(kBackingLimit == GuestSpace::kLimit);

u8* BackingOf(VAddr addr) {
    if (addr >= kBackingLimit) {
        return nullptr;
    }
    const auto& pages = Core::Memory::Instance()->GetAddressSpace().BackingPages();
    if (auto* entry = pages.find(addr >> Core::GUEST_PAGE_BITS); entry && *entry) {
        return *entry + (addr % kGuestPage);
    }
    return nullptr;
}

#ifdef _WIN32
bool HostReadable(VAddr addr) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof(mbi)) == 0) {
        return false;
    }
    if (mbi.State != MEM_COMMIT) {
        return false;
    }
    const DWORD p = mbi.Protect & 0xFF;
    if ((mbi.Protect & PAGE_GUARD) != 0 || p == PAGE_NOACCESS || p == 0) {
        return false;
    }
    return true;
}
#endif

// One flag per 4 KiB page of [start, start + size): resident through the guest view or the
// backing alias. Never touches the pages themselves.
bool ResidencyCheckOn();
bool ReadViaGuest();

void Residency(VAddr start, u64 size, std::vector<u8>& out) {
    const u64 n = size / kSmall;
    out.assign(n, 0);
    if (!ResidencyCheckOn()) {
        // Read everything; untouched pages read as zero and are skipped by the zero test.
        std::fill(out.begin(), out.end(), 1);
        return;
    }
#ifdef _WIN32
    constexpr u64 kBatch = 16384;
    std::vector<PSAPI_WORKING_SET_EX_INFORMATION> q;
    HANDLE proc = GetCurrentProcess();
    for (int pass = 0; pass < 2; ++pass) {
        for (u64 i = 0; i < n; i += kBatch) {
            const u64 m = std::min(kBatch, n - i);
            q.resize(m);
            u64 used = 0;
            std::vector<u64> idx;
            idx.reserve(m);
            for (u64 j = 0; j < m; ++j) {
                if (out[i + j]) {
                    continue;
                }
                const VAddr a = start + (i + j) * kSmall;
                void* va = pass == 0 ? reinterpret_cast<void*>(a) : BackingOf(a);
                if (va == nullptr) {
                    continue;
                }
                q[used].VirtualAddress = va;
                q[used].VirtualAttributes.Flags = 0;
                idx.push_back(i + j);
                ++used;
            }
            if (used == 0) {
                continue;
            }
            if (!QueryWorkingSetEx(proc, q.data(), static_cast<DWORD>(used * sizeof(q[0])))) {
                continue;
            }
            for (u64 j = 0; j < used; ++j) {
                if (q[j].VirtualAttributes.Valid) {
                    out[idx[j]] = 1;
                }
            }
        }
    }
#else
    std::fill(out.begin(), out.end(), 1);
#endif
}

bool AllZero(const u8* p, u64 n) {
    const u64* w = reinterpret_cast<const u64*>(p);
    for (u64 i = 0; i < n / 8; ++i) {
        if (w[i] != 0) {
            return false;
        }
    }
    return true;
}

std::string JsonEscape(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (static_cast<unsigned char>(c) < 0x20) {
            out += ' ';
        } else {
            out += c;
        }
    }
    return out;
}

struct VmaStat {
    u64 resident = 0;
    u64 written = 0;
    u64 dirty4k = 0;
    u64 dirty16k = 0;
};

// Reads one chunk [addr, addr+len) (len <= 64 KiB, 4 KiB multiple) honouring residency.
// Returns false if no page of it is resident.
bool ReadChunk(VAddr addr, u64 len, const u8* resident, u8* buf, u64* resident_bytes) {
    bool any = false;
    for (u64 p = 0; p < len / kSmall; ++p) {
        u8* dst = buf + p * kSmall;
        if (!resident[p]) {
            std::memset(dst, 0, kSmall);
            continue;
        }
        any = true;
        *resident_bytes += kSmall;
        ReadGuest(addr + p * kSmall, dst, kSmall);
    }
    return any;
}

struct Config {
    std::string dir;
    u32 every = 1;
    u32 count = 30;
    bool window_data = true;
    bool residency = false;
    bool via_guest = false;
    bool verify = false;
    u32 budget_ms = 20000;
};

Config LoadConfig() {
    Config c;
    if (const char* v = std::getenv("JSTARS_MEMDUMP_DIR")) {
        c.dir = v;
    }
    if (const char* v = std::getenv("JSTARS_MEMDUMP_EVERY")) {
        c.every = std::max(1, std::atoi(v));
    }
    if (const char* v = std::getenv("JSTARS_MEMDUMP_COUNT")) {
        c.count = std::max(1, std::atoi(v));
    }
    if (const char* v = std::getenv("JSTARS_MEMDUMP_WINDOW_DATA")) {
        c.window_data = std::atoi(v) != 0;
    }
    // Skipping pages that are not in the working set looked attractive, but measured wrong:
    // dmem pages the game wrote during fight load were reported not resident. Off by default.
    if (const char* v = std::getenv("JSTARS_MEMDUMP_RESIDENCY")) {
        c.residency = std::atoi(v) != 0;
    }
    // JSTARS_MEMDUMP_VIA=guest reads through the guest view where it is readable.
    if (const char* v = std::getenv("JSTARS_MEMDUMP_VIA")) {
        c.via_guest = std::string(v) == "guest";
    }
    if (const char* v = std::getenv("JSTARS_MEMDUMP_VERIFY")) {
        c.verify = std::atoi(v) != 0;
    }
    if (const char* v = std::getenv("JSTARS_MEMDUMP_BUDGET_MS")) {
        c.budget_ms = static_cast<u32>(std::max(1000, std::atoi(v)));
    }
    return c;
}

const Config& Cfg() {
    static const Config c = LoadConfig();
    return c;
}

bool ResidencyCheckOn() {
    return Cfg().residency;
}

bool ReadViaGuest() {
    return Cfg().via_guest;
}

// Every memory walk logs progress every 2 s and gives up after JSTARS_MEMDUMP_BUDGET_MS
// (default 20000), so a stall shows in the log within seconds instead of freezing the game.
class Budget {
public:
    explicit Budget(const char* what) : what_(what), t0_(Clock::now()), last_(t0_) {}

    /// False once the budget is spent (logged once).
    bool Tick(VAddr at) {
        const auto now = Clock::now();
        if (now - last_ >= std::chrono::seconds(2)) {
            last_ = now;
            // Warning level: the log flushes at warnings, so a stall is visible at once.
            LOG_WARNING(Lib_Pad, "jstars m0: {} in progress, {:.1f} s, at {:#x}", what_, Seconds(now),
                     at);
        }
        if (Seconds(now) * 1000.0 > static_cast<double>(Cfg().budget_ms)) {
            if (!expired_) {
                expired_ = true;
                LOG_ERROR(Lib_Pad, "jstars m0: {} aborted after {:.1f} s at {:#x} (budget {} ms)",
                          what_, Seconds(now), at, Cfg().budget_ms);
            }
            return false;
        }
        return true;
    }

    bool Expired() const {
        return expired_;
    }

private:
    using Clock = std::chrono::steady_clock;
    double Seconds(Clock::time_point now) const {
        return std::chrono::duration<double>(now - t0_).count();
    }
    const char* what_;
    Clock::time_point t0_;
    Clock::time_point last_;
    bool expired_ = false;
};

// Compares the backing alias with the guest view for every readable 16 KiB page of the writable
// mappings and logs the pages that differ (they must not; this checks the dump reader).
void VerifyBacking(const std::vector<GuestRange>& ranges) {
    u64 compared = 0, differ = 0, unreadable = 0, gpu_skipped = 0;
    VAddr first_bad = 0;
    Budget budget("backing check");
    for (const auto& r : ranges) {
        if (r.gpu) {
            gpu_skipped += r.end - r.start;
            continue;
        }
        for (VAddr a = r.start; a < r.end && !budget.Expired(); a += kGuestPage) {
            if (!budget.Tick(a)) {
                break;
            }
            u8* b = BackingOf(a);
            if (b == nullptr) {
                continue;
            }
            if (!HostReadable(a)) {
                ++unreadable;
                continue;
            }
            ++compared;
            if (std::memcmp(b, reinterpret_cast<const void*>(a), kGuestPage) != 0) {
                if (differ == 0) {
                    first_bad = a;
                }
                ++differ;
            }
        }
    }
    LOG_INFO(Lib_Pad,
             "jstars m0: backing check: {} pages compared, {} differ (first {:#x}), {} not "
             "readable through the guest view, {} MiB of GPU mappings skipped{}",
             compared, differ, first_bad, unreadable, gpu_skipped >> 20,
             budget.Expired() ? " (incomplete: budget spent)" : "");
}

std::filesystem::path FreshDir(const std::string& name, u64 frame) {
    std::filesystem::path p = std::filesystem::path(Cfg().dir) / name;
    if (std::filesystem::exists(p)) {
        p = std::filesystem::path(Cfg().dir) / fmt::format("{}_{}", name, frame);
    }
    std::error_code ec;
    std::filesystem::create_directories(p, ec);
    return p;
}

// Writes runs of non-zero chunks as <base>-<size>.bin. Used by full dumps and window baselines.
class RunWriter {
public:
    RunWriter(std::filesystem::path dir, std::ofstream& tsv) : dir_(std::move(dir)), tsv_(tsv) {}
    ~RunWriter() {
        Close();
    }

    void Add(VAddr addr, const u8* data, u64 len, const GuestRange& r) {
        if (file_ != nullptr && addr != run_end_) {
            Close();
        }
        if (file_ == nullptr) {
            run_start_ = addr;
            run_end_ = addr;
            range_ = &r;
            tmp_ = dir_ / fmt::format("{:x}.part", addr);
            file_ = std::fopen(tmp_.string().c_str(), "wb");
            if (file_ != nullptr) {
                std::setvbuf(file_, nullptr, _IOFBF, 1 << 20);
            }
        }
        if (file_ != nullptr) {
            std::fwrite(data, 1, len, file_);
        }
        run_end_ += len;
        written += len;
    }

    void Close() {
        if (file_ == nullptr) {
            return;
        }
        std::fclose(file_);
        file_ = nullptr;
        const u64 size = run_end_ - run_start_;
        std::error_code ec;
        std::filesystem::rename(tmp_, dir_ / fmt::format("{:x}-{:x}.bin", run_start_, size), ec);
        tsv_ << fmt::format("{:x}\t{:x}\t{}\t{:#x}\t{}\t{}\n", run_start_, size, range_->type,
                            range_->prot, range_->name.empty() ? "-" : range_->name,
                            range_->gpu ? "gpu" : "-");
        ++files;
    }

    u64 written = 0;
    u64 files = 0;

private:
    std::filesystem::path dir_;
    std::ofstream& tsv_;
    std::FILE* file_ = nullptr;
    std::filesystem::path tmp_;
    VAddr run_start_ = 0;
    VAddr run_end_ = 0;
    const GuestRange* range_ = nullptr;
};

void WriteIndex(const std::filesystem::path& dir, const std::string& name, u64 frame,
                s64 script_frame, double ms, const std::vector<GuestRange>& ranges,
                const std::vector<VmaStat>& stats, u64 written, u64 files) {
    std::ofstream j(dir / "index.json", std::ios::out | std::ios::trunc);
    u64 writable = 0, resident = 0;
    for (size_t i = 0; i < ranges.size(); ++i) {
        writable += ranges[i].end - ranges[i].start;
        resident += stats[i].resident;
    }
    j << "{\n";
    j << fmt::format("  \"name\": \"{}\",\n  \"frame\": {},\n  \"script_frame\": {},\n",
                     JsonEscape(name), frame, script_frame);
    j << fmt::format("  \"dump_ms\": {:.1f},\n  \"writable_bytes\": {},\n  \"resident_bytes\": "
                     "{},\n  \"written_bytes\": {},\n  \"files\": {},\n",
                     ms, writable, resident, written, files);
    j << "  \"vmas\": [\n";
    for (size_t i = 0; i < ranges.size(); ++i) {
        const auto& r = ranges[i];
        j << fmt::format("    {{\"start\": \"{:#x}\", \"size\": \"{:#x}\", \"prot\": \"{:#x}\", "
                         "\"type\": \"{}\", \"name\": \"{}\", \"gpu\": {}, \"resident\": {}, "
                         "\"written\": {}}}{}\n",
                         r.start, r.end - r.start, r.prot, r.type, JsonEscape(r.name),
                         r.gpu ? "true" : "false", stats[i].resident, stats[i].written,
                         i + 1 < ranges.size() ? "," : "");
    }
    j << "  ],\n  \"modules\": [\n";
    auto* linker = Common::Singleton<Core::Linker>::Instance();
    std::vector<std::string> mods;
    for (s32 i = 0;; ++i) {
        Core::Module* m = linker->GetModule(i);
        if (m == nullptr) {
            break;
        }
        mods.push_back(fmt::format("    {{\"name\": \"{}\", \"file\": \"{}\", \"base\": \"{:#x}\", "
                                   "\"size\": \"{:#x}\"}}",
                                   JsonEscape(m->name), JsonEscape(m->file.filename().string()),
                                   m->GetBaseAddress(), m->aligned_base_size));
    }
    for (size_t i = 0; i < mods.size(); ++i) {
        j << mods[i] << (i + 1 < mods.size() ? ",\n" : "\n");
    }
    j << "  ],\n  \"threads\": [\n";
    const auto threads = ThreadList();
    for (size_t i = 0; i < threads.size(); ++i) {
        const auto& t = threads[i];
        j << fmt::format("    {{\"tid\": {}, \"name\": \"{}\", \"stack\": \"{:#x}\", "
                         "\"stack_size\": \"{:#x}\"}}{}\n",
                         t.host_tid, JsonEscape(t.name), t.stack_addr, t.stack_size,
                         i + 1 < threads.size() ? "," : "");
    }
    j << "  ]\n}\n";
}

struct Window {
    std::mutex mutex;
    bool armed = false;
    bool active = false;
    std::string name;
    u32 done = 0;
    u32 since_last = 0;
    std::filesystem::path dir;
    std::unordered_map<VAddr, std::unique_ptr<u8[]>> shadow;
    std::FILE* pages = nullptr;
    std::ofstream dirty;
    std::vector<u64> d4k;
    std::vector<u64> d16k;
};

Window& Win() {
    static Window w;
    return w;
}

} // namespace

std::vector<GuestRange> WritableRanges() {
    std::vector<GuestRange> out;
    auto& vm = Core::Memory::Instance()->GetVmMap();
    std::shared_lock lk{vm.lock};
    const auto& tree = vm.GetTree();
    for (auto it = tree.begin(); it != tree.end(); ++it) {
        const auto& e = *it;
        if (!e.object || False(e.protection & Core::MemoryProt::CpuWrite)) {
            continue;
        }
        if (True(e.ext_flags & Core::VmExtFlags::GpuOnly)) {
            continue;
        }
        GuestRange r;
        r.start = e.start;
        r.end = e.end;
        r.prot = static_cast<u32>(e.protection);
        r.gpu = e.IsGpuMapping();
        r.stack = True(e.eflags & Core::VmEntryFlags::GrowsDown);
        r.type = EntryType(e);
        r.name = e.name;
        for (char& c : r.name) {
            if (c == '\t' || c == '\n' || c == ',' || c == ' ') {
                c = '_';
            }
        }
        out.push_back(std::move(r));
    }
    return out;
}

namespace {

std::atomic<u64> g_outside_reads{0};  // reads that hit no guest address (total)
std::atomic<u64> g_outside_logged{0}; // ... logged since the last ResetOutsideLog()
std::atomic<u64> g_copy_faults{0};    // host-view copies that faulted (unmapped mid-read)
constexpr u64 kOutsideLogLines = 8;

// vm_map's usable regions, copied once after the memory manager set them up (they never change
// afterwards). Lock-free for every later read.
const std::vector<GuestSpace::Interval>* UsableIntervals() {
    static std::atomic<const std::vector<GuestSpace::Interval>*> cached{nullptr};
    if (const auto* p = cached.load(std::memory_order_acquire)) {
        return p;
    }
    auto& vm = Core::Memory::Instance()->GetVmMap();
    if (vm.MaxOffset() == 0) {
        return nullptr; // not set up yet: nothing is guest memory
    }
    auto* v = new std::vector<GuestSpace::Interval>();
    for (const auto& iv : vm.UsableRegions()) {
        v->push_back({iv.lower(), iv.upper()});
    }
    const std::vector<GuestSpace::Interval>* expected = nullptr;
    if (!cached.compare_exchange_strong(expected, v, std::memory_order_acq_rel)) {
        delete v;
        return expected;
    }
    LOG_INFO(Lib_Pad, "jstars m0: guest address space: {} regions, first {:#x}-{:#x}", v->size(),
             v->empty() ? 0 : v->front().lo, v->empty() ? 0 : v->front().hi);
    return v;
}

#ifdef _WIN32
thread_local int t_safe_copy = 0;
// Called through a pointer so the fault happens inside a call made from the __try body (clang-cl
// catches those without asynchronous exception support).
using CopyFn = void* (*)(void*, const void*, size_t);
CopyFn volatile g_copy = static_cast<CopyFn>(&std::memcpy);

bool SehCopy(void* dst, const void* src, size_t n) {
    __try {
        g_copy(dst, src, n);
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER
                                                                  : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
    return true;
}
#endif

} // namespace

bool SafeCopyActive() noexcept {
#ifdef _WIN32
    return t_safe_copy != 0;
#else
    return false;
#endif
}

bool SafeCopy(void* dst, const void* src, size_t n) {
#ifdef _WIN32
    ++t_safe_copy;
    const bool ok = SehCopy(dst, src, n);
    --t_safe_copy;
    if (!ok) {
        std::memset(dst, 0, n);
        if (g_copy_faults.fetch_add(1, std::memory_order_relaxed) < kOutsideLogLines) {
            LOG_WARNING(Lib_Pad, "jstars m0: host-view read at {:#x} faulted (unmapped during the read); reads as zero",
                        reinterpret_cast<u64>(src));
        }
    }
    return ok;
#else
    std::memcpy(dst, src, n);
    return true;
#endif
}

bool SafeWrite(void* dst, const void* src, size_t n) {
#ifdef _WIN32
    ++t_safe_copy;
    const bool ok = SehCopy(dst, src, n);
    --t_safe_copy;
    if (!ok && g_copy_faults.fetch_add(1, std::memory_order_relaxed) < kOutsideLogLines) {
        LOG_WARNING(Lib_Pad, "jstars m0: host-view write at {:#x} faulted (unmapped during the write); not written",
                    reinterpret_cast<u64>(dst));
    }
    return ok;
#else
    std::memcpy(dst, src, n);
    return true;
#endif
}

bool InGuestSpace(VAddr addr, u64 size) {
    const auto* regions = UsableIntervals();
    return regions != nullptr && GuestSpace::Contains(*regions, addr, size, kBackingLimit);
}

u64 OutsideReads() {
    return g_outside_reads.load(std::memory_order_relaxed);
}

u64 CopyFaults() {
    return g_copy_faults.load(std::memory_order_relaxed);
}

void ResetOutsideLog() {
    g_outside_logged.store(0, std::memory_order_relaxed);
}

void ReadGuest(VAddr addr, u8* dst, u64 size) {
    while (size != 0) {
        const u64 in_page = addr % kGuestPage;
        const u64 n = std::min<u64>(kGuestPage - in_page, size);
        if (!InGuestSpace(addr, n)) {
            // Not guest memory (a stale pointer chain, e.g. fight 1's objects freed while fight 2
            // loads): reads as zero, which every chain walker treats as unresolved, and is never
            // read through the host view. Decided by the guest bytes and the fixed layout alone, so
            // both copies agree.
            g_outside_reads.fetch_add(1, std::memory_order_relaxed);
            if (g_outside_logged.fetch_add(1, std::memory_order_relaxed) < kOutsideLogLines) {
                LOG_WARNING(Lib_Pad,
                            "jstars m0: guest read at {:#x} is outside the guest address space; reads as zero",
                            addr);
            }
            if (addr >= kBackingLimit) {
                std::memset(dst, 0, size); // everything after it is above the limit too
                return;
            }
            std::memset(dst, 0, n);
            addr += n;
            dst += n;
            size -= n;
            continue;
        }
        if (u8* b = BackingOf(addr); b != nullptr && !ReadViaGuest()) {
            std::memcpy(dst, b, n); // the backing alias is never unmapped
        } else if (b != nullptr && !HostReadable(addr)) {
            std::memcpy(dst, b, n);
        } else {
#ifdef _WIN32
            if (!HostReadable(addr) || !SafeCopy(dst, reinterpret_cast<const void*>(addr), n)) {
                std::memset(dst, 0, n);
            }
#else
            std::memset(dst, 0, n);
#endif
        }
        addr += n;
        dst += n;
        size -= n;
    }
}

namespace Dump {

bool Enabled() {
    return !Cfg().dir.empty();
}

void Full(const std::string& name, u64 frame, s64 script_frame) {
    const auto t0 = std::chrono::steady_clock::now();
    const auto dir = FreshDir(name, frame);
    const auto ranges = WritableRanges();
    if (Cfg().verify) {
        VerifyBacking(ranges);
    }
    std::vector<VmaStat> stats(ranges.size());
    std::ofstream tsv(dir / "regions.tsv", std::ios::out | std::ios::trunc);
    tsv << "base\tsize\ttype\tprot\tname\tgpu\n";
    std::vector<u8> res;
    std::vector<u8> buf(kChunk);
    Budget budget("dump");
    RunWriter writer(dir, tsv);
    for (size_t i = 0; i < ranges.size(); ++i) {
        const auto& r = ranges[i];
        Residency(r.start, r.end - r.start, res);
        for (VAddr a = r.start; a < r.end && budget.Tick(a); a += kChunk) {
            const u64 len = std::min<u64>(kChunk, r.end - a);
            const u8* rflags = res.data() + (a - r.start) / kSmall;
            if (!ReadChunk(a, len, rflags, buf.data(), &stats[i].resident) ||
                AllZero(buf.data(), len)) {
                writer.Close();
                continue;
            }
            writer.Add(a, buf.data(), len, r);
            stats[i].written += len;
        }
        writer.Close();
    }
    const double ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    WriteIndex(dir, name, frame, script_frame, ms, ranges, stats, writer.written, writer.files);
    u64 writable = 0, resident = 0;
    for (size_t i = 0; i < ranges.size(); ++i) {
        writable += ranges[i].end - ranges[i].start;
        resident += stats[i].resident;
    }
    LOG_INFO(Lib_Pad,
             "jstars m0: dump {} at frame {} (script {}): {} writable mappings, {} MiB writable, "
             "{} MiB read, {} MiB written in {} files, {:.0f} ms{}",
             name, frame, script_frame, ranges.size(), writable >> 20, resident >> 20,
             writer.written >> 20, writer.files, ms, budget.Expired() ? " (INCOMPLETE)" : "");
}

void WindowArm(const std::string& name) {
    Window& w = Win();
    std::scoped_lock lock{w.mutex};
    if (w.active) {
        LOG_ERROR(Lib_Pad, "jstars m0: window {} ignored, window {} still running", name, w.name);
        return;
    }
    w.armed = true;
    w.name = name;
}

static u64 Percentile(std::vector<u64> v, double p) {
    if (v.empty()) {
        return 0;
    }
    std::sort(v.begin(), v.end());
    const size_t i = std::min(v.size() - 1, static_cast<size_t>(p * (v.size() - 1) + 0.5));
    return v[i];
}

void WindowStep(u64 frame, s64 script_frame) {
    Window& w = Win();
    std::scoped_lock lock{w.mutex};
    if (!w.armed && !w.active) {
        return;
    }
    const auto t0 = std::chrono::steady_clock::now();
    const auto ranges = WritableRanges();
    std::vector<u8> res;
    std::vector<u8> buf(kChunk);
    Budget budget("window step");
    if (w.armed) {
        // Baseline: shadow every resident non-zero chunk and write it as a full dump.
        w.armed = false;
        w.active = true;
        w.done = 0;
        w.since_last = 0;
        w.shadow.clear();
        w.d4k.clear();
        w.d16k.clear();
        w.dir = FreshDir(w.name, frame);
        const auto base_dir = w.dir / "base";
        std::error_code ec;
        std::filesystem::create_directories(base_dir, ec);
        std::vector<VmaStat> stats(ranges.size());
        std::ofstream tsv(base_dir / "regions.tsv", std::ios::out | std::ios::trunc);
        tsv << "base\tsize\ttype\tprot\tname\tgpu\n";
        RunWriter writer(base_dir, tsv);
        for (size_t i = 0; i < ranges.size(); ++i) {
            const auto& r = ranges[i];
            Residency(r.start, r.end - r.start, res);
            for (VAddr a = r.start; a < r.end && budget.Tick(a); a += kChunk) {
                const u64 len = std::min<u64>(kChunk, r.end - a);
                const u8* rflags = res.data() + (a - r.start) / kSmall;
                if (!ReadChunk(a, len, rflags, buf.data(), &stats[i].resident) ||
                    AllZero(buf.data(), len)) {
                    writer.Close();
                    continue;
                }
                auto copy = std::make_unique<u8[]>(kChunk);
                std::memcpy(copy.get(), buf.data(), len);
                w.shadow.emplace(a, std::move(copy));
                writer.Add(a, buf.data(), len, r);
                stats[i].written += len;
            }
            writer.Close();
        }
        const double ms = std::chrono::duration<double, std::milli>(
                              std::chrono::steady_clock::now() - t0)
                              .count();
        WriteIndex(base_dir, w.name + "_base", frame, script_frame, ms, ranges, stats,
                   writer.written, writer.files);
        if (Cfg().window_data) {
            w.pages = std::fopen((w.dir / "pages.bin").string().c_str(), "wb");
            if (w.pages != nullptr) {
                std::setvbuf(w.pages, nullptr, _IOFBF, 4 << 20);
            }
        }
        w.dirty.open(w.dir / "dirty.csv", std::ios::out | std::ios::trunc);
        w.dirty << "frame,script_frame,vma,type,name,dirty4k,dirty16k,scan_ms\n";
        LOG_INFO(Lib_Pad,
                 "jstars m0: window {} baseline at frame {} (script {}): {} MiB shadowed, "
                 "{:.0f} ms",
                 w.name, frame, script_frame, writer.written >> 20, ms);
        return;
    }
    if (++w.since_last < Cfg().every) {
        return;
    }
    w.since_last = 0;
    std::vector<VmaStat> stats(ranges.size());
    static const std::vector<u8> zeros(kChunk, 0);
    for (size_t i = 0; i < ranges.size(); ++i) {
        const auto& r = ranges[i];
        Residency(r.start, r.end - r.start, res);
        for (VAddr a = r.start; a < r.end && budget.Tick(a); a += kChunk) {
            const u64 len = std::min<u64>(kChunk, r.end - a);
            const u8* rflags = res.data() + (a - r.start) / kSmall;
            u64 resident_bytes = 0;
            ReadChunk(a, len, rflags, buf.data(), &resident_bytes);
            auto it = w.shadow.find(a);
            const u8* old = it != w.shadow.end() ? it->second.get() : zeros.data();
            if (std::memcmp(old, buf.data(), len) == 0) {
                continue;
            }
            // 16 KiB groups are aligned to guest pages.
            VAddr last16 = ~0ULL;
            for (u64 p = 0; p < len / kSmall; ++p) {
                const u64 off = p * kSmall;
                if (std::memcmp(old + off, buf.data() + off, kSmall) == 0) {
                    continue;
                }
                ++stats[i].dirty4k;
                const VAddr g = (a + off) & ~(kGuestPage - 1);
                if (g != last16) {
                    ++stats[i].dirty16k;
                    last16 = g;
                }
                if (w.pages != nullptr) {
                    const u64 hdr[2] = {frame, a + off};
                    std::fwrite(hdr, sizeof(hdr), 1, w.pages);
                    std::fwrite(buf.data() + off, 1, kSmall, w.pages);
                }
            }
            if (it == w.shadow.end()) {
                auto copy = std::make_unique<u8[]>(kChunk);
                std::memset(copy.get(), 0, kChunk);
                it = w.shadow.emplace(a, std::move(copy)).first;
            }
            std::memcpy(it->second.get(), buf.data(), len);
        }
    }
    const double ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    u64 t4 = 0, t16 = 0;
    for (size_t i = 0; i < ranges.size(); ++i) {
        if (stats[i].dirty4k == 0) {
            continue;
        }
        t4 += stats[i].dirty4k;
        t16 += stats[i].dirty16k;
        w.dirty << fmt::format("{},{},{:#x},{},{},{},{},\n", frame, script_frame, ranges[i].start,
                               ranges[i].type, ranges[i].name.empty() ? "-" : ranges[i].name,
                               stats[i].dirty4k, stats[i].dirty16k);
    }
    w.dirty << fmt::format("{},{},ALL,-,-,{},{},{:.1f}\n", frame, script_frame, t4, t16, ms);
    w.d4k.push_back(t4);
    w.d16k.push_back(t16);
    if (++w.done >= Cfg().count) {
        w.active = false;
        if (w.pages != nullptr) {
            std::fclose(w.pages);
            w.pages = nullptr;
        }
        w.dirty.close();
        w.shadow.clear();
        LOG_INFO(Lib_Pad,
                 "jstars m0: window {} done at frame {}: {} steps; dirty 4 KiB pages p50 {} p95 "
                 "{} max {}; dirty 16 KiB pages p50 {} p95 {} max {}",
                 w.name, frame, w.done, Percentile(w.d4k, 0.5), Percentile(w.d4k, 0.95),
                 Percentile(w.d4k, 1.0), Percentile(w.d16k, 0.5), Percentile(w.d16k, 0.95),
                 Percentile(w.d16k, 1.0));
    }
}

} // namespace Dump

} // namespace JStars::M0
