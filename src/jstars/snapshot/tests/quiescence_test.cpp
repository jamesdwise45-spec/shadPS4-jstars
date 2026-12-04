// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

// Host test of the worker quiescence rule: parked / not parked, bounded wait (fake clock, and a
// real thread that parks during the wait), race detection, site/rsp match at restore, history.

#include <atomic>
#include <thread>
#include "jstars/snapshot/quiescence.h"
#include "jstars/snapshot/tests/check.h"

using namespace JStars::Snapshot;

namespace {

struct FakeClock {
    u64 now = 0;
    u64 step = 100;
    int pauses = 0;
    Quiescence* q = nullptr;
    int park_after = -1; // park worker 1 after this many pauses
};

u64 Now(void* c) {
    return static_cast<FakeClock*>(c)->now;
}
void Pause(void* c) {
    FakeClock& fc = *static_cast<FakeClock*>(c);
    fc.now += fc.step;
    if (++fc.pauses == fc.park_after) {
        fc.q->Park(1, 0x500, 0x9000);
    }
}

} // namespace

int main() {
    Quiescence q;
    FakeClock fc;
    fc.q = &q;
    q.SetClock({&Now, &Pause, &fc});

    // No workers: always quiescent.
    Quiescence::Token tok;
    CHECK(q.Begin(0, &tok) == Status::Ok);
    CHECK(q.End(tok) == Status::Ok);

    const int w0 = q.Register("job0");
    const int w1 = q.Register("job1");
    CHECK(w0 == 0 && w1 == 1 && q.WorkerCount() == 2);

    // Not parked: bounded wait then refusal naming the worker.
    int off = -1;
    fc.pauses = 0;
    CHECK(q.Begin(1000, &tok, &off) == Status::WorkerNotParked);
    CHECK(off == 0);
    CHECK(fc.pauses == 10); // 1000 us / 100 us steps

    q.Park(w0, 0x400, 0x8000);
    off = -1;
    CHECK(q.Begin(1000, &tok, &off) == Status::WorkerNotParked);
    CHECK(off == 1);

    // Worker 1 parks during the wait: success within the bound.
    fc.pauses = 0;
    fc.park_after = 3;
    CHECK(q.Begin(1000, &tok) == Status::Ok);
    CHECK(fc.pauses == 3);
    CHECK(tok.site[0].call_site == 0x400 && tok.site[1].rsp == 0x9000);
    CHECK(q.End(tok) == Status::Ok);
    q.RecordFrame(10, tok);

    // Race: a worker leaves its wait during the copy.
    CHECK(q.Begin(0, &tok) == Status::Ok);
    q.Unpark(w1);
    q.Park(w1, 0x500, 0x9000); // back at the same site, but it ran in between
    off = -1;
    CHECK(q.End(tok, &off) == Status::WorkerRaced);
    CHECK(off == 1);

    // Restore checks.
    Quiescence::Token rt;
    CHECK(q.CheckRestore(10, 0, &rt) == Status::Ok);
    CHECK(q.CheckRestore(11, 0, &rt) == Status::FrameNotSaved);
    q.Unpark(w0);
    q.Park(w0, 0x400, 0x8010); // same site, different rsp
    off = -1;
    CHECK(q.CheckRestore(10, 0, &rt, &off) == Status::WorkerSiteMismatch);
    CHECK(off == 0);
    q.Unpark(w0);
    q.Park(w0, 0x404, 0x8000); // different site
    CHECK(q.CheckRestore(10, 0, &rt) == Status::WorkerSiteMismatch);
    q.Unpark(w0);
    CHECK(q.CheckRestore(10, 500, &rt) == Status::WorkerNotParked);
    q.Park(w0, 0x400, 0x8000);
    CHECK(q.CheckRestore(10, 0, &rt) == Status::Ok);

    // Unregistered workers are ignored; a slot is reused.
    q.Unregister(w1);
    CHECK(q.WorkerCount() == 1);
    CHECK(q.Begin(0, &tok) == Status::Ok);
    const int w2 = q.Register("job2");
    CHECK(w2 == 1);
    CHECK(q.Begin(0, &tok) == Status::WorkerNotParked);
    q.Park(w2, 0x500, 0x9000);

    // History: DropAfter / DiscardBefore.
    for (Frame f = 11; f <= 15; ++f) {
        CHECK(q.Begin(0, &tok) == Status::Ok);
        q.RecordFrame(f, tok);
    }
    q.DropAfter(13);
    CHECK(q.CheckRestore(14, 0, &rt) == Status::FrameNotSaved);
    CHECK(q.CheckRestore(13, 0, &rt) == Status::Ok);
    q.DiscardBefore(12);
    CHECK(q.CheckRestore(11, 0, &rt) == Status::FrameNotSaved);
    CHECK(q.CheckRestore(12, 0, &rt) == Status::Ok);

    // Real threads and the real clock: a worker that parks 2 ms later passes a 200 ms bound;
    // one that never parks is refused after about 5 ms.
    Quiescence rq;
    const int a = rq.Register("a");
    std::thread t([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        rq.Park(a, 1, 2);
    });
    Quiescence::Token tt;
    CHECK(rq.Begin(200000, &tt) == Status::Ok);
    t.join();
    rq.Unpark(a);
    const auto t0 = std::chrono::steady_clock::now();
    CHECK(rq.Begin(5000, &tt) == Status::WorkerNotParked);
    const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    CHECK(ms >= 4.9 && ms < 100);
    return JStars::Snapshot::Test::Finish("quiescence_test");
}
