// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// udp_wait_test.cpp -- how fast a frame that waits for the other PC's input wakes up once the datagram arrives
// (real UDP on 127.0.0.1, two threads):
//   before: Receive + std::this_thread::sleep_for(1 ms) polling (the old wait loop)
//   after:  UdpTransport::WaitReadable (socket event + high-resolution timer), with and without the receive thread
// Wake latency = time from the sender's send to the waiter holding the datagram. Also: the receive thread's arrival
// stamps stay exact when the reader is busy (reads only every 20 ms), and the timeout of an idle wait is honoured.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <thread>
#include <vector>

#include "jstars/net/udp_transport.h"
#include "jstars/netcore/tests/check.h"

using namespace JStars;

namespace {

using Clock = std::chrono::steady_clock;
int64_t NowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
}

struct Pairing {
    Net::UdpTransport rx, tx;
    bool ok = false;
    Pairing() {
        Net::UdpConfig c;
        c.port = 0;
        std::string err;
        ok = rx.Open(c, &err) && tx.Open(c, &err);
        tx.SetPeer(0, Net::NetAddress::Loopback4(rx.BoundPort()));
    }
};

enum class Mode { Sleep1ms, Event, Thread };

struct Lat {
    std::vector<double> us;
    double Pct(double p) const {
        if (us.empty())
            return 0;
        std::vector<double> v = us;
        std::sort(v.begin(), v.end());
        return v[std::min(v.size() - 1, size_t(p / 100.0 * double(v.size())))];
    }
};

// The sender sends `n` datagrams at random 3-9 ms gaps, each carrying its send time; the waiter waits the way `mode`
// says and records send -> held.
Lat Measure(Mode mode, int n) {
    Lat lat;
    Pairing p;
    CHECK(p.ok, "sockets open");
    if (!p.ok)
        return lat;
    if (mode == Mode::Thread)
        CHECK(p.rx.StartReceiveThread(), "receive thread starts");
    std::atomic<bool> done{false};
    std::thread sender([&] {
        std::mt19937 rng(5);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        for (int i = 0; i < n; ++i) {
            const auto gap = std::chrono::microseconds(3000 + int(rng() % 6000));
            const auto until = Clock::now() + gap;
            while (Clock::now() < until)
                std::this_thread::yield(); // precise send times, independent of the timer resolution
            int64_t t = NowUs();
            uint8_t b[8];
            std::memcpy(b, &t, 8);
            p.tx.Send(0, b);
        }
        done = true;
    });
    uint8_t buf[2048];
    int from = 0;
    const int64_t deadline = NowUs() + 30'000'000;
    while (int(lat.us.size()) < n && NowUs() < deadline) {
        const int got = p.rx.Receive(from, buf, sizeof buf);
        if (got == 8) {
            int64_t t;
            std::memcpy(&t, buf, 8);
            lat.us.push_back(double(NowUs() - t));
            continue;
        }
        switch (mode) {
        case Mode::Sleep1ms: std::this_thread::sleep_for(std::chrono::milliseconds(1)); break;
        case Mode::Event:
        case Mode::Thread: p.rx.WaitReadable(2000); break;
        }
    }
    sender.join();
    return lat;
}

void WakeLatency() {
    const int n = Check::g_long ? 1000 : 300;
    std::printf("-- wake-up latency, %d datagrams at 3-9 ms gaps on 127.0.0.1\n", n);
    const Lat a = Measure(Mode::Sleep1ms, n);
    const Lat b = Measure(Mode::Event, n);
    const Lat c = Measure(Mode::Thread, n);
    std::printf("  before (1 ms sleeps):        p50 %7.0f us  p90 %7.0f us  p99 %7.0f us\n", a.Pct(50), a.Pct(90),
                a.Pct(99));
    std::printf("  after (socket event):        p50 %7.0f us  p90 %7.0f us  p99 %7.0f us\n", b.Pct(50), b.Pct(90),
                b.Pct(99));
    std::printf("  after (receive thread):      p50 %7.0f us  p90 %7.0f us  p99 %7.0f us\n", c.Pct(50), c.Pct(90),
                c.Pct(99));
    CHECK(int(a.us.size()) == n && int(b.us.size()) == n && int(c.us.size()) == n, "every datagram arrived");
    CHECK(b.Pct(50) < a.Pct(50), "event wait wakes sooner than 1 ms sleeps (p50 %.0f vs %.0f us)", b.Pct(50),
          a.Pct(50));
    CHECK(b.Pct(50) < 300 && c.Pct(50) < 300, "event wakes within 0.3 ms at p50 (%.0f, %.0f us)", b.Pct(50), c.Pct(50));
    RESULT("wait_wake_us_p50_sleep_event_thread", "%.0f %.0f %.0f", a.Pct(50), b.Pct(50), c.Pct(50));
    RESULT("wait_wake_us_p99_sleep_event_thread", "%.0f %.0f %.0f", a.Pct(99), b.Pct(99), c.Pct(99));
}

void ArrivalStamps() {
    std::printf("-- receive thread: arrival stamps while the reader is busy (reads every 20 ms)\n");
    Pairing p;
    CHECK(p.ok && p.rx.StartReceiveThread(), "open + thread");
    std::vector<double> err;
    std::vector<double> queued;
    std::thread sender([&] {
        for (int i = 0; i < 100; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            int64_t t = NowUs();
            uint8_t b[8];
            std::memcpy(b, &t, 8);
            p.tx.Send(0, b);
        }
    });
    uint8_t buf[2048];
    int from = 0;
    const int64_t deadline = NowUs() + 10'000'000;
    while (err.size() < 100 && NowUs() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20)); // the game is busy with a frame
        int got;
        while ((got = p.rx.Receive(from, buf, sizeof buf)) == 8) {
            int64_t t;
            std::memcpy(&t, buf, 8);
            err.push_back(double(p.rx.LastArrivalUs() - t));
            queued.push_back(double(NowUs() - t));
        }
    }
    sender.join();
    std::sort(err.begin(), err.end());
    std::sort(queued.begin(), queued.end());
    const double e50 = err.empty() ? 0 : err[err.size() / 2], e99 = err.empty() ? 0 : err[err.size() * 99 / 100];
    const double q50 = queued.empty() ? 0 : queued[queued.size() / 2];
    std::printf("  send -> arrival stamp p50 %.0f us p99 %.0f us; send -> read p50 %.0f us\n", e50, e99, q50);
    CHECK(err.size() == 100, "all 100 arrived (%zu)", err.size());
    CHECK(!err.empty() && err.front() >= 0, "stamps never before the send");
    CHECK(e99 < 2000, "stamps within 2 ms of the send at p99 (%.0f us)", e99);
    CHECK(q50 > 3 * e50, "the read time would have been far off (%.0f vs %.0f us)", q50, e50);
    RESULT("rx_thread_arrival_error_us_p50_p99", "%.0f %.0f", e50, e99);
}

void IdleTimeout() {
    std::printf("-- idle wait honours its timeout\n");
    Pairing p;
    CHECK(p.ok, "open");
    int64_t worst = 0;
    for (int i = 0; i < 50; ++i) {
        const int64_t t0 = NowUs();
        const bool got = p.rx.WaitReadable(2000);
        const int64_t w = NowUs() - t0;
        CHECK(!got, "nothing arrived");
        worst = std::max(worst, w);
    }
    std::printf("  2 ms waits: longest %.2f ms\n", worst / 1000.0);
    CHECK(worst < 8000, "a 2 ms wait never takes the 15.6 ms timer tick (%.2f ms)", worst / 1000.0);
    p.rx.StartReceiveThread();
    int64_t worst_t = 0;
    for (int i = 0; i < 20; ++i) {
        const int64_t t0 = NowUs();
        p.rx.WaitReadable(2000);
        worst_t = std::max(worst_t, NowUs() - t0);
    }
    CHECK(worst_t < 8000, "the same with the receive thread (%.2f ms)", worst_t / 1000.0);
    RESULT("wait_idle_2ms_longest_ms", "%.2f %.2f", worst / 1000.0, worst_t / 1000.0);
}

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    WakeLatency();
    ArrivalStamps();
    IdleTimeout();
    return Check::Finish("udp_wait_test");
}
