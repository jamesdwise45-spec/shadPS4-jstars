// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// Host test of the kernel-object journal with a fake object table: random frames of create /
// destroy / state changes with random restores and discards. After every restore to F the set of
// objects in use by the "guest" and their sync state (event-flag bits, semaphore counts) must equal
// what they were at boundary F; every object is destroyed exactly once by the end; asserted state
// (waiters, mutex owner) that differs is reported.

#include <map>
#include <set>
#include "jstars/snapshot/kobject_journal.h"
#include "jstars/snapshot/tests/check.h"

using namespace JStars::Snapshot;
using JStars::Snapshot::Test::Rng;

namespace {

struct FakeObj {
    KObjKind kind;
    u64 bits = 0;    // event flag pattern / semaphore count
    u64 waiters = 0; // asserted
    u64 owner = 0;   // mutex owner (asserted)
    int destroyed = 0;
};

struct Table : SyncObjectAccess {
    std::map<u64, FakeObj> objs; // every object ever created (allocated or not)
    u64 next = 0x1000;
    u64 double_destroys = 0;

    u64 Create(KObjKind k) {
        const u64 h = next;
        next += 0x40;
        objs[h] = FakeObj{k};
        return h;
    }
    static void Destroy(void* ctx, KObjKind, u64 h) {
        Table& t = *static_cast<Table*>(ctx);
        if (t.objs[h].destroyed++) {
            ++t.double_destroys;
        }
    }
    bool Capture(KObjKind kind, u64 h, SyncState* out) override {
        const FakeObj& o = objs.at(h);
        if (kind == KObjKind::Mapping) {
            return false;
        }
        out->restore[0] = o.bits;
        out->expect[0] = o.waiters;
        out->expect[1] = o.owner;
        return true;
    }
    void Restore(KObjKind, u64 h, const SyncState& s) override {
        objs.at(h).bits = s.restore[0];
    }
};

struct GuestView {
    std::set<u64> in_use;          // handles the guest holds
    std::map<u64, u64> bits;       // their sync state
};

} // namespace

int main() {
    // Basic semantics.
    {
        Table t;
        KObjectJournal j;
        j.SetDestroyer(&Table::Destroy, &t);
        CHECK(!j.OnDestroy(KObjKind::Mutex, 1)); // inactive: destroy immediately
        j.SetActive(true);
        j.BeginFrame(5);
        const u64 a = t.Create(KObjKind::Semaphore);
        j.OnCreate(KObjKind::Semaphore, a);
        j.BeginFrame(6);
        const u64 b = t.Create(KObjKind::EventFlag);
        j.OnCreate(KObjKind::EventFlag, b);
        CHECK(j.OnDestroy(KObjKind::Semaphore, a)); // deferred
        CHECK(t.objs[a].destroyed == 0);
        j.Restore(6); // undo frame 6: b destroyed, a revived
        CHECK(t.objs[b].destroyed == 1);
        CHECK(t.objs[a].destroyed == 0);
        CHECK(j.Stats().revived == 1 && j.Stats().undo_destroys == 1);
        j.BeginFrame(7);
        CHECK(j.OnDestroy(KObjKind::Semaphore, a));
        j.DiscardBefore(7);
        CHECK(t.objs[a].destroyed == 0); // frame 7 still restorable
        j.DiscardBefore(8);
        CHECK(t.objs[a].destroyed == 1);
        CHECK(j.PendingEvents() == 0);
        j.SetActive(false);
        CHECK(t.double_destroys == 0);
    }

    // Sync state: restorable bits come back, asserted waiters are reported.
    {
        Table t;
        KObjectJournal j;
        j.SetDestroyer(&Table::Destroy, &t);
        j.SetSyncAccess(&t);
        j.SetActive(true);
        const u64 ef = t.Create(KObjKind::EventFlag);
        const u64 mp = t.Create(KObjKind::Mapping);
        j.Track(KObjKind::EventFlag, ef);
        j.Track(KObjKind::Mapping, mp);
        t.objs[ef].bits = 0x5;
        j.BeginFrame(1);
        j.CaptureSync(1);
        t.objs[ef].bits = 0xff;
        j.Restore(1);
        CHECK(j.RestoreSync(1) == Status::Ok);
        CHECK(t.objs[ef].bits == 0x5);
        t.objs[ef].waiters = 1; // a worker is waiting now but was not at frame 1
        u64 off = 0;
        CHECK(j.RestoreSync(1, &off) == Status::SyncStateMismatch);
        CHECK(off == ef);
        CHECK(j.RestoreSync(2) == Status::FrameNotSaved);
        CHECK(j.Stats().sync_mismatches == 1);
    }

    // Fuzz.
    Table t;
    KObjectJournal j;
    j.SetDestroyer(&Table::Destroy, &t);
    j.SetSyncAccess(&t);
    j.SetActive(true);
    GuestView guest;
    std::map<Frame, GuestView> at; // guest view at each saved boundary
    Rng rng(42);
    Frame frame = 0;
    j.BeginFrame(frame);
    j.CaptureSync(frame);
    at[frame] = guest;
    u64 restores = 0;
    for (int step = 0; step < 40000; ++step) {
        const u64 r = rng.Below(100);
        if (r < 25) {
            const KObjKind k = static_cast<KObjKind>(rng.Below(5));
            const u64 h = t.Create(k);
            j.OnCreate(k, h);
            guest.in_use.insert(h);
            guest.bits[h] = 0;
        } else if (r < 40 && !guest.in_use.empty()) {
            auto it = guest.in_use.begin();
            std::advance(it, rng.Below(guest.in_use.size()));
            const u64 h = *it;
            if (!j.OnDestroy(t.objs[h].kind, h)) {
                Table::Destroy(&t, t.objs[h].kind, h);
            }
            guest.in_use.erase(h);
            guest.bits.erase(h);
        } else if (r < 60 && !guest.in_use.empty()) {
            auto it = guest.in_use.begin();
            std::advance(it, rng.Below(guest.in_use.size()));
            if (t.objs[*it].kind != KObjKind::Mapping) {
                t.objs[*it].bits = rng.Next();
                guest.bits[*it] = t.objs[*it].bits;
            }
        } else if (r < 85) {
            // Boundary: save.
            ++frame;
            j.BeginFrame(frame);
            j.CaptureSync(frame);
            at[frame] = guest;
        } else if (r < 95) {
            // Restore to a random retained frame (the guest memory view comes back with it).
            auto it = at.begin();
            std::advance(it, rng.Below(at.size()));
            const Frame f = it->first;
            j.Restore(f);
            CHECK(j.RestoreSync(f) == Status::Ok);
            guest = it->second;
            ++restores;
            for (auto e = at.begin(); e != at.end();) {
                e = e->first > f ? at.erase(e) : std::next(e);
            }
            frame = f;
            // Every object the guest holds is alive and has its frame-F state.
            bool alive = true, state = true;
            for (const u64 h : guest.in_use) {
                alive &= t.objs[h].destroyed == 0;
                if (t.objs[h].kind != KObjKind::Mapping) {
                    state &= t.objs[h].bits == guest.bits[h];
                }
            }
            CHECK(alive);
            CHECK(state);
        } else {
            // Discard: frames older than (frame - k) are final.
            const Frame cut = frame - static_cast<Frame>(rng.Below(6));
            j.DiscardBefore(cut);
            for (auto e = at.begin(); e != at.end();) {
                e = (e->first < cut && std::next(e) != at.end()) ? at.erase(e) : std::next(e);
            }
        }
    }
    j.SetActive(false); // flush deferred destroys
    // Destroy what the guest still holds (end of match), then: every object destroyed exactly once.
    for (const u64 h : guest.in_use) {
        Table::Destroy(&t, t.objs[h].kind, h);
    }
    u64 leaked = 0;
    for (const auto& [h, o] : t.objs) {
        leaked += o.destroyed == 0;
    }
    CHECK(leaked == 0);
    CHECK(t.double_destroys == 0);
    CHECK(restores > 1000);
    std::printf("  objects=%zu restores=%llu undo_destroys=%llu revived=%llu sync_restored=%llu\n",
                t.objs.size(), (unsigned long long)restores,
                (unsigned long long)j.Stats().undo_destroys,
                (unsigned long long)j.Stats().revived, (unsigned long long)j.Stats().sync_restored);
    return JStars::Snapshot::Test::Finish("kobject_journal_test");
}
