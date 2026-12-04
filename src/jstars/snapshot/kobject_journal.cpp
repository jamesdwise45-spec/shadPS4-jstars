// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "jstars/snapshot/kobject_journal.h"

namespace JStars::Snapshot {

void KObjectJournal::SetActive(bool on) {
    if (active && !on) {
        Flush();
    }
    active = on;
}

void KObjectJournal::Destroy(KObjKind kind, u64 handle) {
    live.erase(handle);
    if (destroy) {
        destroy(destroy_ctx, kind, handle);
    }
}

void KObjectJournal::Track(KObjKind kind, u64 handle) {
    live[handle] = kind;
}

void KObjectJournal::OnCreate(KObjKind kind, u64 handle) {
    if (!active) {
        return;
    }
    live[handle] = kind;
    ++counters.creates;
    events.push_back(Event{current, kind, true, handle});
}

bool KObjectJournal::OnDestroy(KObjKind kind, u64 handle) {
    if (!active) {
        return false;
    }
    ++counters.destroys;
    ++counters.deferred;
    events.push_back(Event{current, kind, false, handle});
    return true;
}

void KObjectJournal::Restore(Frame frame) {
    // Undo newest first: a deferred destroy is cancelled (the object is in use again in the
    // restored memory); a create is undone by destroying the object for real. An object created
    // and destroyed after `frame` meets both, in that order, and is destroyed exactly once.
    while (!events.empty() && events.back().frame >= frame) {
        const Event e = events.back();
        events.pop_back();
        if (e.create) {
            ++counters.undo_destroys;
            Destroy(e.kind, e.handle);
        } else {
            ++counters.revived;
        }
    }
    current = frame;
    while (!sync_frames.empty() && sync_frames.back().frame > frame) {
        sync_frames.pop_back();
    }
}

void KObjectJournal::DiscardBefore(Frame frame) {
    size_t n = 0;
    while (n < events.size() && events[n].frame < frame) {
        if (!events[n].create) {
            Destroy(events[n].kind, events[n].handle);
        }
        ++n;
    }
    events.erase(events.begin(), events.begin() + n);
    size_t k = 0;
    while (k + 1 < sync_frames.size() && sync_frames[k].frame < frame) {
        ++k;
    }
    sync_frames.erase(sync_frames.begin(), sync_frames.begin() + k);
}

void KObjectJournal::CaptureSync(Frame frame) {
    if (!sync) {
        return;
    }
    while (!sync_frames.empty() && sync_frames.back().frame >= frame) {
        sync_frames.pop_back();
    }
    SyncFrame sf{frame, {}};
    sf.entries.reserve(live.size());
    for (const auto& [handle, kind] : live) {
        SyncEntry e{handle, kind, {}};
        if (sync->Capture(kind, handle, &e.state)) {
            sf.entries.push_back(e);
        }
    }
    sync_frames.push_back(std::move(sf));
}

Status KObjectJournal::RestoreSync(Frame frame, u64* offender) {
    if (!sync) {
        return Status::Ok;
    }
    const SyncFrame* at = nullptr;
    for (const SyncFrame& sf : sync_frames) {
        if (sf.frame == frame) {
            at = &sf;
        }
    }
    if (!at) {
        return Status::FrameNotSaved;
    }
    Status result = Status::Ok;
    for (const SyncEntry& e : at->entries) {
        SyncState now;
        if (!sync->Capture(e.kind, e.handle, &now)) {
            continue;
        }
        if (now.expect[0] != e.state.expect[0] || now.expect[1] != e.state.expect[1]) {
            ++counters.sync_mismatches;
            if (result == Status::Ok) {
                result = Status::SyncStateMismatch;
                if (offender) {
                    *offender = e.handle;
                }
            }
        }
        if (now.restore[0] != e.state.restore[0] || now.restore[1] != e.state.restore[1]) {
            sync->Restore(e.kind, e.handle, e.state);
            ++counters.sync_restored;
        }
    }
    return result;
}

void KObjectJournal::Flush() {
    const std::vector<Event> pending = std::move(events);
    events.clear();
    for (const Event& e : pending) {
        if (!e.create) {
            Destroy(e.kind, e.handle);
        }
    }
    sync_frames.clear();
}

} // namespace JStars::Snapshot
