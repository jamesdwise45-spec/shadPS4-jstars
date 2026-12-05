// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>
#include <xxhash.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <intrin.h>
#endif

#include "common/logging/log.h"
#include "common/singleton.h"
#include "common/thread.h"
#include "core/linker.h"
#include "jstars/frame_clock.h"
#include "jstars/m0/fight_root.h"
#include "jstars/m0/m0.h"
#include "jstars/m0/m0_internal.h"
#include "jstars/m0/safe_copy.h"
#include "jstars/pad_script.h"

namespace JStars::M0 {

namespace {

std::string Env(const char* name) {
    const char* v = std::getenv(name);
    return v != nullptr ? std::string(v) : std::string();
}

u32 EnvU32(const char* name, u32 fallback) {
    const std::string v = Env(name);
    if (v.empty()) {
        return fallback;
    }
    try {
        return static_cast<u32>(std::stoul(v));
    } catch (...) {
        return fallback;
    }
}

constexpr const char* kEvNames[] = {
    "mutex_c", "mutex_d", "cond_c",  "cond_d",    "sema_c",   "sema_d",       "evf_c",  "evf_d",
    "equeue_c", "equeue_d", "map", "unmap", "protect", "file_reads", "thread_c",
    "t_process", "t_tsc", "t_counter", "t_clock", "t_timeofday", "t_rtc", "host_math",
};
static_assert(std::size(kEvNames) == static_cast<size_t>(Ev::Count));

constexpr const char* kWaitNames[] = {"run", "mutex", "cond", "evf", "sema", "equeue", "sleep"};
static_assert(std::size(kWaitNames) == static_cast<size_t>(Wait::Count));

struct ThreadRec {
    std::atomic<bool> used{false};
    u32 host_tid = 0;
    char name[40]{};
    void* handle = nullptr;
    u64 stack_addr = 0;
    u64 stack_size = 0;
    std::atomic<u8> wait{0};
    char what[32]{};
    // Census bookkeeping (main thread only).
    u64 last_cycles = 0;
    u64 seen = 0;
    std::array<u64, static_cast<size_t>(Wait::Count)> at_boundary{};
    bool exited = false;
    // Per-thread time/maths counters (owner increments, main thread reads and diffs).
    std::array<std::atomic<u64>, static_cast<size_t>(Ev::Count) - kFirstPerThreadEv> per{};
    std::array<u64, static_cast<size_t>(Ev::Count) - kFirstPerThreadEv> per_seen{};
};

constexpr u32 kMaxThreads = 512;

struct FileReadRec {
    u64 frame;
    u32 thread;
    s32 fd;
    u64 bytes;
};

struct State {
    std::string probes_dir;
    std::string hash_file;
    u32 log_every = 300;
    std::array<std::atomic<u64>, static_cast<size_t>(Ev::Count)> counts{};
    std::atomic<u64> file_bytes{0};
    std::array<u64, static_cast<size_t>(Ev::Count)> window_counts{};
    u64 window_file_bytes = 0;
    u64 window_start = 0;
    std::array<ThreadRec, kMaxThreads> threads{};
    std::atomic<u32> thread_count{0};
    std::mutex files_mutex;
    std::vector<FileReadRec> file_reads;
    std::ofstream probes_csv;
    std::ofstream census_csv;
    std::ofstream files_csv;
    std::ofstream hash_csv;
    std::ofstream parts_bin; // JSTARS_M0_RAW=1: the hashed bytes too
    std::ofstream times_csv;
    bool started = false;
    double ticks_per_ms = 0.0;
    // Hashed ranges.
    struct HashRange {
        std::string name;
        std::string spec;
        u64 size = 0;
        VAddr addr = 0;
        bool resolved = false;
    };
    std::vector<HashRange> hash_ranges;
    std::vector<u8> hash_buf;
    // Pending mark actions (set by the pad script on the main thread, run at the boundary).
    std::mutex mark_mutex;
    std::vector<std::string> pending_dumps;
};

State* g_state = nullptr;

State* MakeState() {
    const std::string probes = Env("JSTARS_M0_PROBES");
    auto* s = new State();
    s->probes_dir = probes;
    s->hash_file = Env("JSTARS_M0_HASH");
    s->log_every = std::max<u32>(1, EnvU32("JSTARS_M0_LOG_EVERY", 300));
    return s;
}

// Built during static initialisation, before any guest code runs.
const bool g_init = [] {
    g_state = MakeState();
    const bool on = !g_state->probes_dir.empty();
    g_probes_on.store(on, std::memory_order_relaxed);
    return on;
}();

thread_local ThreadRec* t_rec = nullptr;

ThreadRec* Self() {
    if (t_rec != nullptr) {
        return t_rec;
    }
    State* s = g_state;
    const u32 idx = s->thread_count.fetch_add(1, std::memory_order_relaxed);
    if (idx >= kMaxThreads) {
        static ThreadRec overflow;
        t_rec = &overflow;
        return t_rec;
    }
    ThreadRec* rec = &s->threads[idx];
#ifdef _WIN32
    rec->host_tid = GetCurrentThreadId();
    rec->handle = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, rec->host_tid);
#endif
    const std::string name = Common::GetCurrentThreadName();
    std::snprintf(rec->name, sizeof(rec->name), "%s", name.c_str());
    for (char* c = rec->name; *c; ++c) {
        if (*c == ',') {
            *c = ' ';
        }
    }
    rec->used.store(true, std::memory_order_release);
    t_rec = rec;
    return rec;
}

double TicksPerMs() {
#ifdef _WIN32
    LARGE_INTEGER f, q0, q1;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&q0);
    const u64 t0 = __rdtsc();
    do {
        QueryPerformanceCounter(&q1);
    } while (static_cast<double>(q1.QuadPart - q0.QuadPart) * 1000.0 / f.QuadPart < 10.0);
    const u64 t1 = __rdtsc();
    const double ms = static_cast<double>(q1.QuadPart - q0.QuadPart) * 1000.0 / f.QuadPart;
    return static_cast<double>(t1 - t0) / ms;
#else
    return 1.0;
#endif
}

void OpenOutputs(State* s) {
    std::error_code ec;
    std::filesystem::create_directories(s->probes_dir, ec);
    const std::filesystem::path dir(s->probes_dir);
    s->probes_csv.open(dir / "probes.csv", std::ios::out | std::ios::trunc);
    s->census_csv.open(dir / "census.csv", std::ios::out | std::ios::trunc);
    s->files_csv.open(dir / "files.csv", std::ios::out | std::ios::trunc);
    s->probes_csv << "frame,script_frame";
    for (const char* n : kEvNames) {
        s->probes_csv << ',' << n;
    }
    s->probes_csv << ",file_bytes\n";
    s->census_csv << "frame,script_frame,host_tid,thread,state,what,cpu_ms\n";
    s->files_csv << "frame,script_frame,thread,fd,bytes\n";
    s->times_csv.open(dir / "times.csv", std::ios::out | std::ios::trunc);
    s->times_csv << "frame,script_frame,thread,source,count\n";
    s->ticks_per_ms = TicksPerMs();
    LOG_INFO(Lib_Pad, "jstars m0: probes on, writing {}", s->probes_dir);
    if (!JStars::FrameClock::Enabled()) {
        LOG_ERROR(Lib_Pad, "jstars m0: probes need JSTARS_FRAME_LOG (the frame clock)");
    }
}

// "name addr size" per line; addr is 0x<hex> (absolute) or <module>+0x<hex>.
void LoadHashRanges(State* s) {
    if (s->hash_file.empty()) {
        return;
    }
    std::ifstream in(s->hash_file);
    if (!in) {
        LOG_ERROR(Lib_Pad, "jstars m0: cannot open hash list {}", s->hash_file);
        return;
    }
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') {
            continue;
        }
        std::istringstream ls(line);
        State::HashRange r;
        std::string size_text;
        if (!(ls >> r.name >> r.spec >> size_text)) {
            continue;
        }
        try {
            r.size = std::stoull(size_text, nullptr, 0);
        } catch (...) {
            continue;
        }
        s->hash_ranges.push_back(r);
    }
    const std::filesystem::path dir(s->probes_dir);
    s->hash_csv.open(dir / "hash.csv", std::ios::out | std::ios::trunc);
    s->hash_csv << "frame,script_frame,part,hash\n";
    if (Env("JSTARS_M0_RAW") == "1") {
        // Records: u64 frame, s64 script_frame, u32 part index (hash list order), u32 size, bytes.
        s->parts_bin.open(dir / "parts.bin", std::ios::out | std::ios::trunc | std::ios::binary);
    }
    LOG_INFO(Lib_Pad, "jstars m0: hashing {} ranges from {}", s->hash_ranges.size(),
             s->hash_file);
}

bool ResolveBase(const std::string& spec, VAddr* out);
bool FindFightOwner(VAddr* owner);

// "<base>[->off]..." : each "->off" reads a u64 pointer at the current address and adds off.
// A spec starting with the fight-clock prefix (fight_root.h) reads its owner object through
// FightOwner (validated, not the history-dependent fixed path).
bool ResolveSpec(const std::string& spec, VAddr* out) {
    if (std::string_view rest; FightRoot::SplitPrefixed(spec, &rest)) {
        // The prefix leaves the address holding the owner; the next hop reads it: owner + offset.
        if (rest.substr(0, 2) != "->") {
            return false;
        }
        const size_t next = rest.find("->", 2);
        u64 off = 0;
        try {
            off = std::stoull(std::string(rest.substr(2, next == std::string_view::npos ? std::string_view::npos
                                                                                        : next - 2)),
                              nullptr, 0);
        } catch (...) {
            return false;
        }
        VAddr owner = 0;
        if (!FindFightOwner(&owner)) {
            return false;
        }
        const std::string tail = next == std::string_view::npos ? std::string() : std::string(rest.substr(next));
        return ResolveSpec(fmt::format("{:#x}", owner + off) + tail, out);
    }
    size_t pos = spec.find("->");
    if (!ResolveBase(spec.substr(0, pos), out)) {
        return false;
    }
    while (pos != std::string::npos) {
        const size_t next = spec.find("->", pos + 2);
        const std::string off_text = spec.substr(pos + 2, next == std::string::npos
                                                               ? std::string::npos
                                                               : next - pos - 2);
        u64 ptr = 0;
        ReadGuest(*out, reinterpret_cast<u8*>(&ptr), sizeof(ptr));
        if (ptr == 0) {
            return false;
        }
        try {
            *out = ptr + std::stoull(off_text, nullptr, 0);
        } catch (...) {
            return false;
        }
        pos = next;
    }
    return true;
}

bool FindFightOwner(VAddr* owner) {
    VAddr eboot = 0;
    if (!ResolveBase("eboot+0", &eboot)) {
        return false;
    }
    const auto read = [](u64 addr, u64* v) {
        *v = 0;
        ReadGuest(addr, reinterpret_cast<u8*>(v), sizeof(*v));
        return true;
    };
    FightRoot::Result r;
    const bool ok = FightRoot::Find(read, eboot, &r);
    // Log every change of the owner (fight start, fight end, a new fight): the same on both copies.
    static std::atomic<u64> last_owner{~u64{0}};
    static std::atomic<int> last_source{-1};
    static std::atomic<u64> changes{0};
    // both exchanges first (a short-circuit would skip the source update and log a spurious change next time)
    const bool owner_changed = last_owner.exchange(r.owner, std::memory_order_relaxed) != r.owner;
    const bool source_changed = last_source.exchange(int(r.source), std::memory_order_relaxed) != int(r.source);
    if (owner_changed || source_changed) {
        const u64 n = changes.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 64) {
            LOG_INFO(Lib_Pad, "jstars m0: fight clock owner {} ({}{}), change {}",
                     ok ? fmt::format("{:#x}", r.owner) : std::string("not found"), FightRoot::SourceName(r.source),
                     r.source == FightRoot::Source::List ? fmt::format(" step {}", r.step)
                     : r.source == FightRoot::Source::Q
                         ? fmt::format(" +{:#x}->+{:#x}", FightRoot::kQRoutes[r.step].first,
                                       FightRoot::kQRoutes[r.step].second)
                         : std::string(),
                     n);
        }
    }
    *owner = r.owner;
    return ok;
}

bool ResolveBase(const std::string& spec, VAddr* out) {
    try {
        const auto plus = spec.find('+');
        if (plus == std::string::npos) {
            *out = std::stoull(spec, nullptr, 0);
            return true;
        }
        const std::string mod = spec.substr(0, plus);
        const u64 off = std::stoull(spec.substr(plus + 1), nullptr, 0);
        auto* linker = Common::Singleton<Core::Linker>::Instance();
        for (s32 i = 0;; ++i) {
            Core::Module* m = linker->GetModule(i);
            if (m == nullptr) {
                break;
            }
            const std::string stem = m->file.stem().string();
            if (m->name == mod || stem == mod || m->file.filename().string() == mod) {
                *out = m->GetBaseAddress() + off;
                return true;
            }
        }
    } catch (...) {
    }
    return false;
}

void HashRanges(State* s, u64 frame, s64 script_frame) {
    for (auto& r : s->hash_ranges) {
        // Resolved every frame: pointer chains move when a fight ends and a new one starts.
        VAddr addr = 0;
        if (!ResolveSpec(r.spec, &addr)) {
            r.resolved = false;
            continue;
        }
        if (!r.resolved || addr != r.addr) {
            r.resolved = true;
            r.addr = addr;
            LOG_WARNING(Lib_Pad, "jstars m0: hash part {} = {:#x} size {:#x}", r.name, r.addr,
                        r.size);
        }
        if (s->hash_buf.size() < r.size) {
            s->hash_buf.resize(r.size);
        }
        ReadGuest(r.addr, s->hash_buf.data(), r.size);
        const u64 h = XXH3_64bits(s->hash_buf.data(), r.size);
        s->hash_csv << frame << ',' << script_frame << ',' << r.name << ','
                    << fmt::format("{:016x}", h) << '\n';
        if (s->parts_bin.is_open() && r.size <= 0x10000) { // big parts: hash only
            const u32 index = static_cast<u32>(&r - s->hash_ranges.data());
            const u32 size = static_cast<u32>(r.size);
            s->parts_bin.write(reinterpret_cast<const char*>(&frame), sizeof(frame));
            s->parts_bin.write(reinterpret_cast<const char*>(&script_frame), sizeof(script_frame));
            s->parts_bin.write(reinterpret_cast<const char*>(&index), sizeof(index));
            s->parts_bin.write(reinterpret_cast<const char*>(&size), sizeof(size));
            s->parts_bin.write(reinterpret_cast<const char*>(s->hash_buf.data()), size);
        }
    }
}

// JSTARS_ZERO_WATCH="<spec> <u8|u16|u32|s32|f32> <==|!=|<|>|<=|>=> <value>": while the pad
// script's FRAMEZERO is armed, frame 0 becomes the frame after the first boundary where the
// watched value matches.
struct ZeroWatch {
    std::string spec, type, op;
    double value = 0;
    bool valid = false;
};

const ZeroWatch& Watch() {
    static const ZeroWatch w = [] {
        ZeroWatch z;
        const std::string text = Env("JSTARS_ZERO_WATCH");
        std::istringstream ls(text);
        std::string v;
        if (ls >> z.spec >> z.type >> z.op >> v) {
            try {
                z.value = std::stod(v);
                z.valid = true;
            } catch (...) {
            }
        }
        if (!text.empty() && !z.valid) {
            LOG_ERROR(Lib_Pad, "jstars m0: bad JSTARS_ZERO_WATCH '{}'", text);
        }
        return z;
    }();
    return w;
}

bool WatchMatches(const ZeroWatch& w, double* seen) {
    double v = 0;
    if (!ReadWatchValue(w.spec, w.type, &v)) {
        return false;
    }
    *seen = v;
    if (w.op == "==") return v == w.value;
    if (w.op == "!=") return v != w.value;
    if (w.op == "<") return v < w.value;
    if (w.op == ">") return v > w.value;
    if (w.op == "<=") return v <= w.value;
    if (w.op == ">=") return v >= w.value;
    return false;
}

void Census(State* s, u64 frame, s64 script_frame) {
    const u32 n = std::min(s->thread_count.load(std::memory_order_acquire), kMaxThreads);
    for (u32 i = 0; i < n; ++i) {
        ThreadRec& r = s->threads[i];
        if (!r.used.load(std::memory_order_acquire) || r.exited) {
            continue;
        }
        double cpu_ms = 0.0;
#ifdef _WIN32
        if (r.handle != nullptr) {
            DWORD code = 0;
            if (GetExitCodeThread(r.handle, &code) && code != STILL_ACTIVE) {
                r.exited = true;
                s->census_csv << frame << ',' << script_frame << ',' << r.host_tid << ','
                              << r.name << ",exited,,0\n";
                continue;
            }
            ULONG64 cycles = 0;
            if (QueryThreadCycleTime(r.handle, &cycles)) {
                if (r.last_cycles != 0) {
                    cpu_ms = static_cast<double>(cycles - r.last_cycles) / s->ticks_per_ms;
                }
                r.last_cycles = cycles;
            }
        }
#endif
        const u8 w = r.wait.load(std::memory_order_acquire);
        const size_t wi = w < static_cast<u8>(Wait::Count) ? w : 0;
        char what[33];
        std::memcpy(what, r.what, 32);
        what[32] = '\0';
        for (char* c = what; *c; ++c) {
            if (*c == ',' || *c == '\n' || *c == '\r') {
                *c = ' ';
            }
        }
        for (size_t k = 0; k < r.per.size(); ++k) {
            const u64 now = r.per[k].load(std::memory_order_relaxed);
            if (now != r.per_seen[k]) {
                s->times_csv << frame << ',' << script_frame << ',' << r.name << ','
                             << kEvNames[kFirstPerThreadEv + k] << ',' << (now - r.per_seen[k])
                             << '\n';
                r.per_seen[k] = now;
            }
        }
        const bool is_self = (&r == t_rec);
        s->census_csv << frame << ',' << script_frame << ',' << r.host_tid << ',' << r.name
                      << ',' << (is_self ? "boundary" : kWaitNames[wi]) << ','
                      << (wi != 0 ? what : "") << ',' << fmt::format("{:.3f}", cpu_ms) << '\n';
        ++r.seen;
        if (!is_self) {
            ++r.at_boundary[wi];
        }
    }
}

void LogSummary(State* s, u64 frame) {
    std::string kobj;
    for (size_t i = 0; i < static_cast<size_t>(Ev::Count); ++i) {
        kobj += fmt::format(" {}={}", kEvNames[i], s->window_counts[i]);
    }
    LOG_INFO(Lib_Pad, "jstars m0: frames {}-{}:{} file_bytes={}", s->window_start + 1, frame, kobj,
             s->window_file_bytes);
    std::string census;
    const u32 n = std::min(s->thread_count.load(std::memory_order_acquire), kMaxThreads);
    for (u32 i = 0; i < n; ++i) {
        ThreadRec& r = s->threads[i];
        if (!r.used.load(std::memory_order_acquire) || r.seen == 0 || &r == t_rec) {
            continue;
        }
        u64 waiting = 0;
        for (size_t k = 1; k < r.at_boundary.size(); ++k) {
            waiting += r.at_boundary[k];
        }
        census += fmt::format(" {}:{}/{}", r.name, r.at_boundary[0], waiting + r.at_boundary[0]);
        r.at_boundary.fill(0);
    }
    LOG_INFO(Lib_Pad, "jstars m0: census frames {}-{} (thread:running/seen at boundary):{}",
             s->window_start + 1, frame, census);
    s->window_counts.fill(0);
    s->window_file_bytes = 0;
    s->window_start = frame;
    s->probes_csv.flush();
    s->census_csv.flush();
    s->files_csv.flush();
    s->times_csv.flush();
    if (s->hash_csv.is_open()) {
        s->hash_csv.flush();
    }
    if (s->parts_bin.is_open()) {
        s->parts_bin.flush();
    }
}

} // namespace

bool FightOwner(VAddr* owner) {
    return FindFightOwner(owner);
}

void LogFightOwnerSearch(u64 boundary) {
    VAddr eboot = 0;
    if (!ResolveBase("eboot+0", &eboot)) {
        return;
    }
    const auto read = [](u64 addr, u64* v) {
        *v = 0;
        ReadGuest(addr, reinterpret_cast<u8*>(v), sizeof(*v));
        return true;
    };
    const auto ptr = [&](u64 a) { return FightRoot::Ptr(read, a); };
    const u64 mgr = ptr(eboot + FightRoot::kSceneManager);
    const u64 scene = mgr != 0 ? ptr(mgr + FightRoot::kSceneObject) : 0;
    const u64 p = ptr(eboot + FightRoot::kPathBase);
    const u64 q = p != 0 ? ptr(p + 0xf0) : 0;
    const u64 r = q != 0 ? ptr(q + 0x10) : 0;
    const u64 s = r != 0 ? ptr(r + 0x10) : 0;
    LOG_WARNING(Lib_Pad,
                "jstars m0: boundary {}: fight clock owner search: scene object {:#x} (+0x188 {:#x}), battle object "
                "{:#x}, path P {:#x} Q {:#x} R {:#x} S {:#x} (S+0x188 {:#x})",
                boundary, scene, scene != 0 ? ptr(scene + FightRoot::kOwner) : 0,
                ptr(eboot + FightRoot::kBattle), p, q, r, s, s != 0 ? ptr(s + FightRoot::kOwner) : 0);
    FightRoot::Hit hits[8];
    const int n = FightRoot::Explore(read, eboot, hits, 8);
    if (n == 0) {
        LOG_WARNING(Lib_Pad, "jstars m0: boundary {}: no valid fight clock owner within two hops of those objects",
                    boundary);
    }
    for (int i = 0; i < n; ++i) {
        const auto& h = hits[i];
        LOG_WARNING(Lib_Pad, "jstars m0: boundary {}: valid fight clock owner {:#x} at {} {:#x} +{:#x}{}", boundary,
                    h.owner, FightRoot::RootName(h.root), h.base, h.off1,
                    h.off2 < 0 ? std::string() : fmt::format(" ->+{:#x}", u64(h.off2)));
    }
}

std::atomic<bool> g_probes_on{false};
std::atomic<u64> g_file_reads{0};

bool ReadWatchValue(const std::string& spec, const std::string& type, double* out) {
    VAddr addr = 0;
    if (!ResolveSpec(spec, &addr)) {
        return false;
    }
    u8 raw[8]{};
    ReadGuest(addr, raw, 8);
    if (type == "u8") {
        *out = raw[0];
    } else if (type == "u16") {
        u16 x;
        std::memcpy(&x, raw, 2);
        *out = x;
    } else if (type == "s32") {
        s32 x;
        std::memcpy(&x, raw, 4);
        *out = x;
    } else if (type == "f32") {
        float x;
        std::memcpy(&x, raw, 4);
        *out = x;
    } else if (type == "eoff") {
        // A u64 pointer as an offset into eboot.bin (vtables: the same in every run although the base moves);
        // -1 when it points elsewhere.
        u64 p;
        std::memcpy(&p, raw, 8);
        VAddr base = 0;
        *out = ResolveBase("eboot+0", &base) && p >= base && p - base < 0x1000000 ? static_cast<double>(p - base)
                                                                                    : -1.0;
    } else {
        u32 x;
        std::memcpy(&x, raw, 4);
        *out = x;
    }
    return true;
}

void CountSlow(Ev ev, u64 bytes, s32 fd) {
    State* s = g_state;
    s->counts[static_cast<size_t>(ev)].fetch_add(1, std::memory_order_relaxed);
    if (static_cast<u32>(ev) >= kFirstPerThreadEv) {
        Self()->per[static_cast<u32>(ev) - kFirstPerThreadEv].fetch_add(1,
                                                                       std::memory_order_relaxed);
        return;
    }
    if (ev == Ev::FileRead) {
        s->file_bytes.fetch_add(bytes, std::memory_order_relaxed);
        ThreadRec* rec = Self();
        std::scoped_lock lock{s->files_mutex};
        s->file_reads.push_back(
            {JStars::FrameClock::Frame(), static_cast<u32>(rec - s->threads.data()), fd, bytes});
    }
}

void WaitBegin(Wait kind, const char* what, Wait* prev) {
    ThreadRec* rec = Self();
    *prev = static_cast<Wait>(rec->wait.load(std::memory_order_relaxed));
    if (what != nullptr) {
        std::strncpy(rec->what, what, sizeof(rec->what) - 1);
    } else {
        rec->what[0] = '\0';
    }
    rec->wait.store(static_cast<u8>(kind), std::memory_order_release);
}

void WaitEnd(Wait prev) {
    ThreadRec* rec = Self();
    rec->wait.store(static_cast<u8>(prev), std::memory_order_release);
}

void OnThreadStart(const char* name, u64 stack_addr, u64 stack_size) {
    if (!g_probes_on.load(std::memory_order_relaxed)) {
        return;
    }
    ThreadRec* rec = Self();
    rec->stack_addr = stack_addr;
    rec->stack_size = stack_size;
    (void)name;
}

std::vector<ThreadInfo> ThreadList() {
    std::vector<ThreadInfo> out;
    State* s = g_state;
    const u32 n = std::min(s->thread_count.load(std::memory_order_acquire), kMaxThreads);
    for (u32 i = 0; i < n; ++i) {
        const ThreadRec& r = s->threads[i];
        if (r.used.load(std::memory_order_acquire)) {
            out.push_back({r.host_tid, r.name, r.stack_addr, r.stack_size});
        }
    }
    return out;
}

void OnScriptMark(const char* name, bool dump, bool window) {
    if (!Dump::Enabled()) {
        if (dump || window) {
            LOG_ERROR(Lib_Pad, "jstars m0: mark {} asks for a dump but JSTARS_MEMDUMP_DIR is unset",
                      name);
        }
        return;
    }
    if (dump) {
        std::scoped_lock lock{g_state->mark_mutex};
        g_state->pending_dumps.emplace_back(name);
    }
    if (window) {
        Dump::WindowArm(name);
    }
}

// Movement probe (temporary, branch movement-probe): JSTARS_MOVEPROBE_POKE="<from>-<to> <spec> f32 <value>;..."
// writes the f32 at <spec> at every boundary whose script frame is in [from, to], after the hash parts were
// recorded (so the write acts on the next game tick). Used to test forced fast fall (gravity +0x28/+0x30).
struct Poke {
    s64 from = 0, to = -1;
    std::string spec;
    float value = 0;
};
void MoveProbePokes(s64 script_frame) {
    static const std::vector<Poke> pokes = [] {
        std::vector<Poke> out;
        // "@<path>": the list is in that file (a long list does not fit in an environment variable)
        std::string text = Env("JSTARS_MOVEPROBE_POKE");
        if (!text.empty() && text[0] == '@') {
            std::ifstream in{text.substr(1)};
            text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
        std::stringstream all(text);
        std::string item;
        while (std::getline(all, item, ';')) {
            std::istringstream ls(item);
            std::string range, spec, type, value;
            if (!(ls >> range >> spec >> type >> value) || type != "f32") {
                continue;
            }
            Poke p;
            const auto dash = range.find('-');
            try {
                p.from = std::stoll(range.substr(0, dash));
                p.to = dash == std::string::npos ? p.from : std::stoll(range.substr(dash + 1));
                p.value = std::stof(value);
            } catch (...) {
                continue;
            }
            p.spec = spec;
            out.push_back(p);
        }
        LOG_INFO(Lib_Pad, "jstars moveprobe: {} pokes", out.size());
        return out;
    }();
    for (const auto& p : pokes) {
        if (script_frame < p.from || script_frame > p.to) {
            continue;
        }
        VAddr addr = 0;
        if (!ResolveSpec(p.spec, &addr) || !InGuestSpace(addr, 4)) {
            LOG_WARNING(Lib_Pad, "jstars moveprobe: poke {} did not resolve at script frame {}", p.spec, script_frame);
            continue;
        }
        const bool ok = SafeWrite(reinterpret_cast<void*>(addr), &p.value, sizeof(p.value));
        LOG_INFO(Lib_Pad, "jstars moveprobe: poke {} = {} at script frame {}: {}", p.spec, p.value, script_frame,
                 ok ? "ok" : "fault");
    }
}

void OnBoundary() {
    State* s = g_state;
    const bool probes = g_probes_on.load(std::memory_order_relaxed);
    const bool dumps = Dump::Enabled();
    const ZeroWatch& watch = Watch();
    if (watch.valid && JStars::PadScript::ZeroArmed()) {
        double seen = 0;
        if (WatchMatches(watch, &seen)) {
            LOG_INFO(Lib_Pad, "jstars m0: zero watch {} {} {} {} matched ({}) at frame {}",
                     watch.spec, watch.type, watch.op, watch.value, seen,
                     JStars::FrameClock::Frame());
            JStars::PadScript::ZeroAtNextFrame();
        }
    }
    if (!probes && !dumps) {
        return;
    }
    const u64 frame = JStars::FrameClock::Frame();
    const s64 script_frame = JStars::PadScript::FramesSinceZero();
    if (probes) {
        if (!s->started) {
            s->started = true;
            Self(); // registers the main thread
            OpenOutputs(s);
            LoadHashRanges(s);
            s->window_start = frame - 1;
        }
        s->probes_csv << frame << ',' << script_frame;
        for (size_t i = 0; i < static_cast<size_t>(Ev::Count); ++i) {
            const u64 v = s->counts[i].exchange(0, std::memory_order_relaxed);
            s->window_counts[i] += v;
            s->probes_csv << ',' << v;
        }
        const u64 fb = s->file_bytes.exchange(0, std::memory_order_relaxed);
        s->window_file_bytes += fb;
        s->probes_csv << ',' << fb << '\n';
        {
            std::vector<FileReadRec> reads;
            {
                std::scoped_lock lock{s->files_mutex};
                reads.swap(s->file_reads);
            }
            for (const auto& r : reads) {
                const char* tn = r.thread < kMaxThreads ? s->threads[r.thread].name : "?";
                s->files_csv << r.frame << ',' << script_frame << ',' << tn << ',' << r.fd << ','
                             << r.bytes << '\n';
            }
        }
        Census(s, frame, script_frame);
        if (!s->hash_ranges.empty()) {
            HashRanges(s, frame, script_frame);
        }
        MoveProbePokes(script_frame);
        if (frame - s->window_start >= s->log_every) {
            LogSummary(s, frame);
        }
    }
    if (dumps) {
        std::vector<std::string> names;
        {
            std::scoped_lock lock{s->mark_mutex};
            names.swap(s->pending_dumps);
        }
        for (const auto& n : names) {
            Dump::Full(n, frame, script_frame);
        }
        Dump::WindowStep(frame, script_frame);
    }
}

} // namespace JStars::M0
