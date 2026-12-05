// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// fight_root.h -- finds the fight's timer/RNG owner object ("T") without trusting one fixed pointer path.
//
// Every fight-clock chain (the fight timer gate, the "timer" and "grng" fight-state items, pad-script fight gates,
// the autostart fight detection) starts with eboot+0x7f1bd0->0xf0->0x10->0x10->0x188 (FIGHT_STATE_MAP.md: the two
// +0x10 hops look like list links whose order may depend on history). After fight 1 that path is stale in fight 2
// (run 20261204-165922: the fight-2 timer gate never fired; one hop read 0x3f770010), so it is only one candidate:
//
//   T is accepted only when the objects it owns have their classes' vtables: [T+0x80] is the timer object
//   (vt eboot+0x7b99f0) and [T+0x28] the RNG object (vt eboot+0x7ad480). Candidates, first valid wins:
//     1. scene: the scene manager's current scene object ([eboot+0x7e7060]+0x218, menu_probe.h) +0x188
//     2. path:  the documented path eboot+0x7f1bd0->0xf0->0x10->0x10 then +0x188
//     3. q:     the path's second node Q = [[eboot+0x7f1bd0]+0xf0], through the fixed routes kQRoutes ([Q+a]+b is T).
//               Lobby gate 6de5bf7, fight 2 (both PCs, both games): scene object 0, path R = [Q+0x10] = 0, and the
//               valid owner 0x20f4fd430 hung off Q through all seven kQRoutes (fight 1: 0x20f4fd340 via the path).
//     4. list:  from [[eboot+0x7f1bd0]+0xf0]+0x10, up to kListSteps further nodes through their +0x0 links (and the
//               same through +0x8), each node's +0x10 object +0x188
//   The order is fixed and every read is a guest read, so both netplay copies pick the same T for the same guest
//   bytes. A stale path whose freed objects no longer carry the two vtables is never used.
//
// Run 20261204-1816 (fight 2 by Pause -> Re-select): no candidate validated in fight 2 on either PC (owner "not
// found (none)" from the end of fight 1 on; fight 1 itself was found through the path, never the scene object).
// When nothing validates, resim stays in lockstep for that fight on both PCs (rewind_common.cpp, resim_link.cpp).
// Explore() is a one-time diagnostic for that case: it searches the scene object, the battle object and the path's
// nodes two pointer levels deep for any object that validates and reports where it hangs, so a later run shows
// the place to add as a candidate. It never feeds a decision.
//
// Pure (reads through a callback) so the resim host tests drive it with fake memory (resim/tests/fight_root_test.cpp).

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace JStars::M0::FightRoot {

/// The chain text every fight-clock chain starts with; ResolvePrefixed replaces it by the validated T.
constexpr std::string_view kPrefix = "eboot+0x7f1bd0->0xf0->0x10->0x10->0x188";

constexpr uint64_t kPathBase = 0x7f1bd0;     // eboot offset of the object the documented path starts at
constexpr uint64_t kSceneManager = 0x7e7060; // eboot offset of the scene manager pointer
constexpr uint64_t kSceneObject = 0x218;     // scene manager: current scene object
constexpr uint64_t kSceneId = 0x214;         // scene manager: current scene id (u32)
constexpr uint64_t kOwner = 0x188;           // scene / list object: the owner T
constexpr uint64_t kTimer = 0x80;            // T: timer object
constexpr uint64_t kRng = 0x28;              // T: RNG object
constexpr uint64_t kTimerVt = 0x7b99f0;      // eboot offset of the timer object's vtable
constexpr uint64_t kRngVt = 0x7ad480;        // eboot offset of the RNG object's vtable
constexpr int kListSteps = 16;
constexpr uint64_t kBattle = 0x7e5bb8;       // eboot offset of the battle object pointer (FIGHT_STATE_MAP.md)

enum class Source : int { None = 0, Scene, Path, List, Q };

/// Candidate 3: [Q+first]+second is T. Every route seen pointing at fight 2's owner in the lobby gate, in Q's field
/// order; the first valid one wins (Result::step = route index).
struct QRoute {
    uint64_t first, second;
};
constexpr QRoute kQRoutes[] = {{0xf8, 0x88},  {0x100, 0x208}, {0x108, 0x3e8}, {0x110, 0x88},
                               {0x138, 0x3e8}, {0x140, 0x378}, {0x148, 0x308}};
constexpr int kQRouteCount = int(sizeof(kQRoutes) / sizeof(kQRoutes[0]));

inline const char* SourceName(Source s) {
    switch (s) {
    case Source::Scene:
        return "scene";
    case Source::Path:
        return "path";
    case Source::List:
        return "list";
    case Source::Q:
        return "path Q";
    default:
        return "none";
    }
}

struct Result {
    uint64_t owner = 0; // T
    Source source = Source::None;
    int step = 0; // list candidate: node index (link +0x0: 0..15, link +0x8: 16..31); Q candidate: route index
};

/// `read(addr, &value) -> bool` reads a guest u64 (false or 0: nothing there). `eboot` is the eboot base.
template <class Read>
bool Valid(Read&& read, uint64_t eboot, uint64_t t) {
    if (t == 0) {
        return false;
    }
    uint64_t timer = 0, rng = 0, vt = 0;
    if (!read(t + kTimer, &timer) || timer == 0 || !read(timer, &vt) || vt != eboot + kTimerVt) {
        return false;
    }
    if (!read(t + kRng, &rng) || rng == 0 || !read(rng, &vt) || vt != eboot + kRngVt) {
        return false;
    }
    return true;
}

template <class Read>
uint64_t Ptr(Read&& read, uint64_t addr) {
    uint64_t v = 0;
    if (addr == 0 || !read(addr, &v)) {
        return 0;
    }
    return v;
}

template <class Read>
bool Find(Read&& read, uint64_t eboot, Result* out) {
    *out = Result{};
    // 1. the current scene object
    if (const uint64_t mgr = Ptr(read, eboot + kSceneManager); mgr != 0) {
        if (const uint64_t scene = Ptr(read, mgr + kSceneObject); scene != 0) {
            const uint64_t t = Ptr(read, scene + kOwner);
            if (Valid(read, eboot, t)) {
                *out = {t, Source::Scene, 0};
                return true;
            }
        }
    }
    // 2. the documented path
    const uint64_t p = Ptr(read, eboot + kPathBase);
    const uint64_t q = p != 0 ? Ptr(read, p + 0xf0) : 0;
    const uint64_t r = q != 0 ? Ptr(read, q + 0x10) : 0;
    if (r != 0) {
        const uint64_t s = Ptr(read, r + 0x10);
        const uint64_t t = s != 0 ? Ptr(read, s + kOwner) : 0;
        if (Valid(read, eboot, t)) {
            *out = {t, Source::Path, 0};
            return true;
        }
    }
    // 3. fixed routes from the path's node Q (fight 2 after a lobby relaunch: Q's +0x10 is 0)
    for (int i = 0; i < kQRouteCount && q != 0; ++i) {
        const uint64_t mid = Ptr(read, q + kQRoutes[i].first);
        const uint64_t t = mid != 0 ? Ptr(read, mid + kQRoutes[i].second) : 0;
        if (Valid(read, eboot, t)) {
            *out = {t, Source::Q, i};
            return true;
        }
    }
    // 4. the list the path's two +0x10 hops walk, other positions
    for (int link = 0; link < 2 && r != 0; ++link) {
        uint64_t node = r;
        for (int i = 0; i < kListSteps; ++i) {
            node = Ptr(read, node + uint64_t(link) * 8);
            if (node == 0 || node == r) {
                break;
            }
            const uint64_t s = Ptr(read, node + 0x10);
            const uint64_t t = s != 0 ? Ptr(read, s + kOwner) : 0;
            if (Valid(read, eboot, t)) {
                *out = {t, Source::List, link * kListSteps + i};
                return true;
            }
        }
    }
    return false;
}

/// Explore(): one place where a valid owner hangs: root object, then [root+off1] is T (off2 < 0) or
/// [[root+off1]+off2] is T.
struct Hit {
    int root = 0; // index into RootName()
    uint64_t base = 0;
    uint64_t off1 = 0;
    int64_t off2 = -1;
    uint64_t owner = 0;
};

inline const char* RootName(int root) {
    static const char* const names[] = {"scene object", "battle object", "path P", "path Q", "path R", "path S"};
    return root >= 0 && root < 6 ? names[root] : "?";
}

/// Diagnostic only (log once when Find fails in a fight): every valid owner reachable from the scene object, the
/// battle object ([eboot+0x7e5bb8]) and the documented path's nodes P, Q, R, S through one or two pointer hops of
/// up to `span` bytes each. Returns the hits found (at most `max_hits`).
template <class Read>
int Explore(Read&& read, uint64_t eboot, Hit* hits, int max_hits, uint64_t span = 0x400) {
    uint64_t roots[6] = {};
    if (const uint64_t mgr = Ptr(read, eboot + kSceneManager); mgr != 0) {
        roots[0] = Ptr(read, mgr + kSceneObject);
    }
    roots[1] = Ptr(read, eboot + kBattle);
    roots[2] = Ptr(read, eboot + kPathBase);
    roots[3] = roots[2] != 0 ? Ptr(read, roots[2] + 0xf0) : 0;
    roots[4] = roots[3] != 0 ? Ptr(read, roots[3] + 0x10) : 0;
    roots[5] = roots[4] != 0 ? Ptr(read, roots[4] + 0x10) : 0;
    // a plausible heap pointer: 8-aligned, above 4 GiB, below 2^40 (guest space)
    const auto plausible = [](uint64_t v) { return v != 0 && (v & 7) == 0 && v >= (1ull << 32) && v < (1ull << 40); };
    int n = 0;
    for (int ri = 0; ri < 6 && n < max_hits; ++ri) {
        const uint64_t root = roots[ri];
        if (!plausible(root)) {
            continue;
        }
        for (uint64_t o1 = 0; o1 < span && n < max_hits; o1 += 8) {
            const uint64_t v = Ptr(read, root + o1);
            if (!plausible(v)) {
                continue;
            }
            if (Valid(read, eboot, v)) {
                hits[n++] = {ri, root, o1, -1, v};
                continue;
            }
            for (uint64_t o2 = 0; o2 < span && n < max_hits; o2 += 8) {
                const uint64_t t = Ptr(read, v + o2);
                if (plausible(t) && Valid(read, eboot, t)) {
                    hits[n++] = {ri, root, o1, int64_t(o2), t};
                }
            }
        }
    }
    return n;
}

/// For a chain text starting with kPrefix: true and the rest of the text (the hops after ->0x188, e.g.
/// "->0x80->0x30"). The caller resolves T with Find and walks the rest itself.
inline bool SplitPrefixed(std::string_view chain, std::string_view* rest) {
    while (!chain.empty() && (chain.front() == ' ' || chain.front() == '\t')) {
        chain.remove_prefix(1);
    }
    if (chain.substr(0, kPrefix.size()) != kPrefix) {
        return false;
    }
    const std::string_view r = chain.substr(kPrefix.size());
    // the prefix must end at a hop boundary ("->0x188" not "->0x1880")
    if (!r.empty() && r.substr(0, 2) != "->" && r.front() != '+' && r.front() != '-') {
        return false;
    }
    *rest = r;
    return true;
}

/// The same test on a parsed chain (module, base, hops): the four hops of the prefix and at least one more (the
/// hop that reads the owner). The owner then stands for the first four reads: cur = owner + hops[4].
template <class Hops>
bool HasPrefix(std::string_view module, uint64_t base, const Hops& hops) {
    return (module == "eboot" || module == "eboot.bin") && base == kPathBase && hops.size() >= 5 &&
           hops[0] == 0xf0 && hops[1] == 0x10 && hops[2] == 0x10 && hops[3] == kOwner;
}

} // namespace JStars::M0::FightRoot
