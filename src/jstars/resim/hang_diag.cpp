// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

#include <fmt/format.h>
#include <xxhash.h>

#include "common/logging/log.h"
#include "core/memory/kernel.h"
#include "jstars/m0/m0_internal.h"
#include "jstars/resim/hang_diag.h"

namespace JStars::Resim::HangDiag {

namespace {

constexpr u64 kPage = 4096;
constexpr u64 kNone = ~u64{0};
constexpr u32 kMaxLines = 120;

struct Slot {
    u64 frame;
    std::vector<u64> hash;
    std::vector<uintptr_t> backing; // pages written through the backing alias in the epoch from `frame`
};

struct State {
    bool configured = false;
    std::vector<CpuRegion> cpu;                       // sorted by start
    std::vector<Snapshot::CowJournal::Range> gpu;     // journaled ranges
    Snapshot::CowJournal* journal = nullptr;
    std::vector<Snapshot::CowJournal::Range> win;     // watch window (inside gpu)
    u64 pages = 0;
    std::deque<Slot> ring;
    std::vector<u64> baseline;
    bool have_baseline = false;
    std::vector<Snapshot::CowJournal::PageNote> before; // what the restore will put back / skip
    u64 before_frame = kNone;
    // what the checks saw, per page (for Describe)
    std::unordered_map<uintptr_t, std::string> last_load; // page -> why it differed after the last rewind
    u64 last_load_frame = kNone;
    std::unordered_map<uintptr_t, u64> unjournaled;      // page -> save frame it was seen at
    // counters
    u64 saves = 0, loads = 0, unj_changes = 0, unj_saves = 0;
    u64 nr_other = 0, nr_backing = 0, nr_restored_differs = 0, nr_unknown = 0, loads_with_unknown = 0;
    u32 lines = 0;
    double hash_ms_max = 0;
};

State& S() {
    static State s;
    return s;
}
std::mutex g_mutex; // State (OnSave/Load on the main thread, Describe on the stall watch)
std::atomic<bool> g_active{false};
std::mutex g_backing_mutex;
std::vector<uintptr_t> g_backing; // noted since the last save / rewind

bool ParseWindow(u64* lo, u64* hi) {
    *lo = 0x20e000000ull;
    *hi = 0x214000000ull;
    if (const char* v = std::getenv("JSTARS_HANG_WATCH"); v != nullptr && *v != '\0') {
        char* end = nullptr;
        const u64 a = std::strtoull(v, &end, 16);
        if (end != nullptr && *end == '-') {
            const u64 b = std::strtoull(end + 1, nullptr, 16);
            if (b > a) {
                *lo = a;
                *hi = b;
            }
        }
    }
    return true;
}

const u8* BackingPage(uintptr_t addr) {
    if (addr >= (u64{1} << Core::AddressSpace::Traits::ADDRESS_SPACE_BITS)) {
        return nullptr;
    }
    const auto& pages = Core::Memory::Instance()->GetAddressSpace().BackingPages();
    if (auto* entry = pages.find(addr >> Core::GUEST_PAGE_BITS); entry && *entry) {
        return *entry + (addr & ((u64{1} << Core::GUEST_PAGE_BITS) - 1));
    }
    return nullptr;
}

void HashWindow(State& s, std::vector<u64>* out) {
    const auto t0 = std::chrono::steady_clock::now();
    out->resize(s.pages);
    u64 i = 0;
    for (const auto& r : s.win) {
        for (uintptr_t p = r.start; p < r.end; p += kPage) {
            const u8* b = BackingPage(p);
            (*out)[i++] = b != nullptr ? XXH3_64bits(b, kPage) : 0;
        }
    }
    s.hash_ms_max = std::max(
        s.hash_ms_max, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
}

uintptr_t PageAt(const State& s, u64 index) {
    for (const auto& r : s.win) {
        const u64 n = (r.end - r.start) / kPage;
        if (index < n) {
            return r.start + index * kPage;
        }
        index -= n;
    }
    return 0;
}

bool InWindow(const State& s, uintptr_t a) {
    for (const auto& r : s.win) {
        if (a >= r.start && a < r.end) {
            return true;
        }
    }
    return false;
}

std::vector<uintptr_t> TakeBacking() {
    std::scoped_lock lk{g_backing_mutex};
    std::vector<uintptr_t> v;
    v.swap(g_backing);
    std::sort(v.begin(), v.end());
    v.erase(std::unique(v.begin(), v.end()), v.end());
    return v;
}

std::string List(const std::vector<uintptr_t>& v) {
    std::string out;
    for (size_t i = 0; i < v.size() && i < 8; ++i) {
        out += fmt::format(" {:#x}", v[i]);
    }
    if (v.size() > 8) {
        out += fmt::format(" (+{})", v.size() - 8);
    }
    return out;
}

} // namespace

bool Enabled() {
    static const bool on = [] {
        const char* v = std::getenv("JSTARS_HANG_DIAG");
        return v == nullptr || *v != '0';
    }();
    return on;
}

void Configure(std::vector<CpuRegion> cpu, const std::vector<Snapshot::CowJournal::Range>& gpu,
               Snapshot::CowJournal* journal) {
    if (!Enabled()) {
        return;
    }
    std::scoped_lock lk{g_mutex};
    State& s = S();
    std::sort(cpu.begin(), cpu.end(), [](const CpuRegion& a, const CpuRegion& b) { return a.start < b.start; });
    s.cpu = std::move(cpu);
    s.gpu = gpu;
    s.journal = journal;
    u64 lo = 0, hi = 0;
    ParseWindow(&lo, &hi);
    s.win.clear();
    s.pages = 0;
    for (const auto& r : gpu) {
        const u64 a = std::max<u64>(r.start, lo) & ~(kPage - 1);
        const u64 b = (std::min<u64>(r.end, hi) + kPage - 1) & ~(kPage - 1);
        if (b > a) {
            s.win.push_back({a, b});
            s.pages += (b - a) / kPage;
        }
    }
    s.ring.clear();
    s.have_baseline = false;
    s.configured = true;
    {
        std::scoped_lock bl{g_backing_mutex};
        g_backing.clear();
    }
    g_active.store(s.pages != 0, std::memory_order_release);
    LOG_INFO(Lib_Pad,
             "jstars hang diag: watch window {:#x}-{:#x}: {} pages of journaled memory in {} piece(s); {} CPU regions "
             "(JSTARS_HANG_DIAG=0 turns this off)",
             lo, hi, s.pages, s.win.size(), s.cpu.size());
}

void NoteBacking(const void* addr, size_t size) {
    if (!g_active.load(std::memory_order_relaxed)) {
        return;
    }
    const uintptr_t a = reinterpret_cast<uintptr_t>(addr);
    std::scoped_lock lk{g_backing_mutex};
    if (g_backing.size() > (1u << 18)) {
        return;
    }
    for (uintptr_t p = a & ~(kPage - 1); p < a + size; p += kPage) {
        g_backing.push_back(p);
    }
}

void OnSave(u64 frame, u64 oldest) {
    if (!g_active.load(std::memory_order_acquire)) {
        return;
    }
    std::scoped_lock lk{g_mutex};
    State& s = S();
    ++s.saves;
    std::vector<u64> cur;
    HashWindow(s, &cur);
    std::vector<uintptr_t> backing = TakeBacking();
    if (s.have_baseline && s.journal != nullptr) {
        std::vector<Snapshot::CowJournal::PageNote> notes;
        s.journal->ListSince(Snapshot::CowJournal::kNewestEpoch, &notes);
        std::unordered_set<uintptr_t> journaled;
        for (const auto& n : notes) {
            journaled.insert(n.page);
        }
        std::vector<uintptr_t> bad;
        for (u64 i = 0; i < s.pages; ++i) {
            if (cur[i] == s.baseline[i]) {
                continue;
            }
            const uintptr_t pg = PageAt(s, i);
            if (journaled.count(pg) != 0 || std::binary_search(backing.begin(), backing.end(), pg)) {
                continue;
            }
            bad.push_back(pg);
            if (s.unjournaled.size() < 65536) {
                s.unjournaled[pg] = frame;
            }
        }
        if (!bad.empty()) {
            s.unj_changes += bad.size();
            ++s.unj_saves;
            if (s.lines < kMaxLines) {
                ++s.lines;
                LOG_WARNING(Lib_Pad,
                            "jstars hang diag: save of frame {}: {} page(s) of the watch window changed with no "
                            "pre-image and no noted backing write (a rewind cannot put them back):{}",
                            frame, bad.size(), List(bad));
            }
        }
    }
    // The epoch that ends here: its backing writes belong to the newest slot.
    if (!s.ring.empty()) {
        auto& b = s.ring.back().backing;
        b.insert(b.end(), backing.begin(), backing.end());
    }
    while (!s.ring.empty() && s.ring.back().frame >= frame) {
        s.ring.pop_back();
    }
    while (!s.ring.empty() && oldest != kNone && s.ring.front().frame < oldest) {
        s.ring.pop_front();
    }
    s.ring.push_back({frame, cur, {}});
    s.baseline = std::move(cur);
    s.have_baseline = true;
}

void BeforeRestore(u64 frame) {
    if (!g_active.load(std::memory_order_acquire)) {
        return;
    }
    std::scoped_lock lk{g_mutex};
    State& s = S();
    s.before.clear();
    s.before_frame = kNone;
    if (s.journal != nullptr && s.journal->ListSince(frame, &s.before)) {
        s.before_frame = frame;
    }
}

void AfterRestore(u64 frame) {
    if (!g_active.load(std::memory_order_acquire)) {
        return;
    }
    std::scoped_lock lk{g_mutex};
    State& s = S();
    ++s.loads;
    const Slot* slot = nullptr;
    for (const auto& x : s.ring) {
        if (x.frame == frame) {
            slot = &x;
        }
    }
    std::vector<u64> cur;
    HashWindow(s, &cur);
    std::vector<uintptr_t> backing = TakeBacking();
    s.last_load.clear();
    s.last_load_frame = frame;
    if (slot == nullptr) {
        if (s.lines < kMaxLines) {
            ++s.lines;
            LOG_WARNING(Lib_Pad, "jstars hang diag: rewind to frame {}: no window hashes for it", frame);
        }
    } else {
        std::unordered_map<uintptr_t, bool> put; // page -> other (skipped by the restore)
        if (s.before_frame == frame) {
            for (const auto& n : s.before) {
                auto it = put.find(n.page);
                if (it == put.end()) {
                    put[n.page] = n.other;
                } else {
                    it->second = it->second || n.other;
                }
            }
        }
        std::unordered_set<uintptr_t> noted(backing.begin(), backing.end());
        for (const auto& x : s.ring) {
            if (x.frame >= frame) {
                noted.insert(x.backing.begin(), x.backing.end());
            }
        }
        std::vector<uintptr_t> other, back, differs, unknown;
        for (u64 i = 0; i < s.pages; ++i) {
            if (cur[i] == slot->hash[i]) {
                continue;
            }
            const uintptr_t pg = PageAt(s, i);
            const auto it = put.find(pg);
            if (it != put.end() && it->second) {
                other.push_back(pg);
                s.last_load[pg] = "GPU-thread page the restore skipped";
            } else if (noted.count(pg) != 0) {
                back.push_back(pg);
                s.last_load[pg] = "backing write noted";
            } else if (it != put.end()) {
                differs.push_back(pg);
                s.last_load[pg] = "RESTORED FROM A PRE-IMAGE BUT DIFFERS";
            } else {
                unknown.push_back(pg);
                s.last_load[pg] = "NOT RESTORED (no pre-image, nothing noted)";
            }
        }
        s.nr_other += other.size();
        s.nr_backing += back.size();
        s.nr_restored_differs += differs.size();
        s.nr_unknown += unknown.size();
        if (!differs.empty() || !unknown.empty()) {
            ++s.loads_with_unknown;
        }
        if ((!other.empty() || !back.empty() || !differs.empty() || !unknown.empty()) && s.lines < kMaxLines) {
            ++s.lines;
            LOG_WARNING(Lib_Pad,
                        "jstars hang diag: rewind to frame {}: watch-window pages not back at the saved frame: "
                        "{} unexplained{}; {} restored from a pre-image but different{}; {} GPU-thread pages "
                        "skipped{}; {} with a noted backing write{}",
                        frame, unknown.size(), List(unknown), differs.size(), List(differs), other.size(),
                        List(other), back.size(), List(back));
        }
    }
    while (!s.ring.empty() && s.ring.back().frame > frame) {
        s.ring.pop_back();
    }
    if (!s.ring.empty() && s.ring.back().frame == frame) {
        s.ring.back().backing.clear();
    }
    s.baseline = std::move(cur);
    s.have_baseline = true;
    s.before.clear();
    s.before_frame = kNone;
}

std::string Describe(u64 addr) {
    std::string out;
    bool saved = false;
    std::unique_lock lk{g_mutex, std::try_to_lock};
    if (lk.owns_lock()) {
        State& s = S();
        auto it = std::upper_bound(s.cpu.begin(), s.cpu.end(), addr,
                                   [](u64 a, const CpuRegion& r) { return a < r.start; });
        if (it != s.cpu.begin()) {
            --it;
            if (addr < it->start + it->size) {
                out += fmt::format("CPU region {}", it->name);
                saved = true;
            }
        }
        bool in_gpu = false;
        for (const auto& r : s.gpu) {
            if (addr >= r.start && addr < r.end) {
                in_gpu = true;
            }
        }
        if (in_gpu && s.journal != nullptr) {
            out += (out.empty() ? "" : "; ") + s.journal->DescribePage(static_cast<uintptr_t>(addr));
            saved = true;
        }
        const uintptr_t pg = addr & ~(kPage - 1);
        if (InWindow(s, pg)) {
            const auto l = s.last_load.find(pg);
            out += fmt::format("; window: after the last rewind (frame {}) {}",
                               s.last_load_frame == kNone ? std::string("none") : std::to_string(s.last_load_frame),
                               l == s.last_load.end() ? std::string("back at the saved frame") : l->second);
            if (const auto u = s.unjournaled.find(pg); u != s.unjournaled.end()) {
                out += fmt::format("; UNJOURNALED CHANGE seen at the save of frame {}", u->second);
            }
        } else {
            out += "; outside the watch window";
        }
    } else {
        out += "(diag state busy)";
    }
    if (!saved) {
        out = "NOT IN ANY SAVED SET; " + out;
    }
    for (const auto& r : M0::WritableRanges()) {
        if (addr >= r.start && addr < r.end) {
            out += fmt::format("; mapping {}:{} {:#x}-{:#x} prot {:#x}{}{}", r.type, r.name, r.start, r.end, r.prot,
                               r.gpu ? " gpu" : "", r.stack ? " stack" : "");
            return out;
        }
    }
    return out + "; not in a writable guest mapping";
}

std::string Stats() {
    std::scoped_lock lk{g_mutex};
    const State& s = S();
    return fmt::format(
        "hang diag: {} saves, {} rewinds; unjournaled changes {} (in {} saves); after rewinds: unexplained {}, "
        "restored-but-different {} ({} rewinds with either), GPU-thread skipped {}, backing-noted {}; hash max {:.2f} ms",
        s.saves, s.loads, s.unj_changes, s.unj_saves, s.nr_unknown, s.nr_restored_differs, s.loads_with_unknown,
        s.nr_other, s.nr_backing, s.hash_ms_max);
}

} // namespace JStars::Resim::HangDiag
