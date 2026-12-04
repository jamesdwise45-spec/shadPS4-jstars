// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// udp_test.cpp -- the real UDP transport on 127.0.0.1 (loopback only: nothing here opens a port to the network), and two
// HostLoops in one process on two threads over it: a 10,000-frame match at delay 2 found through a join code, a forced
// desync, and a joiner holding a stale code.
//
// Time runs kScale x faster than the wall clock so 10,000 frames (5.5 minutes of play) take ~20 s; the network delay on
// loopback is then still well under a frame.

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>

#include "jstars/net/join_code.h"
#include "jstars/net/udp_transport.h"
#include "jstars/netcore/protocol.h"
#include "jstars/netcore/tests/check.h"
#include "pair.h"

using namespace JStars;
using Clock = std::chrono::steady_clock;

namespace {

constexpr double kScale = 16.0;

int64_t RealUs(Clock::time_point t0) {
    return std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t0).count();
}

void TransportUnit() {
    Net::UdpTransport a, b;
    std::string err;
    Net::UdpConfig ca;
    ca.port = 0;
    CHECK(a.Open(ca, &err), "open a: %s", err.c_str());
    CHECK(b.Open(ca, &err), "open b: %s", err.c_str());
    CHECK(a.BoundToLoopback() && b.BoundToLoopback(), "offline binds loopback");
    CHECK(a.BoundPort() != 0 && b.BoundPort() != 0 && a.BoundPort() != b.BoundPort(), "ports %u %u", a.BoundPort(),
          b.BoundPort());
    CHECK(Net::kDefaultPort == 31415 && Net::UdpConfig{}.port == 31415 && !Net::UdpConfig{}.online,
          "defaults: port 31415, offline");

    // b knows a (joiner), a learns b
    b.SetPeer(0, Net::NetAddress::Loopback4(a.BoundPort()));
    const uint8_t msg[5] = {1, 2, 3, 4, 5};
    b.Send(0, msg);
    uint8_t buf[2048];
    int from = -1, n = -1;
    for (int i = 0; i < 2000 && n < 0; ++i) {
        n = a.Receive(from, buf, sizeof buf);
        if (n < 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(n == 5 && std::memcmp(buf, msg, 5) == 0, "datagram arrives (%d)", n);
    CHECK(from >= Net::UdpTransport::kUnknownBase, "unknown sender gets an unknown index (%d)", from);
    CHECK(!a.PeerBound(1), "not adopted yet");
    CHECK(a.Adopt(from, 1) && a.PeerBound(1), "adopt");
    CHECK(!a.Adopt(from, 1), "adopt twice");
    a.Send(1, msg);
    n = -1;
    for (int i = 0; i < 2000 && n < 0; ++i) {
        n = b.Receive(from, buf, sizeof buf);
        if (n < 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(n == 5 && from == 0, "reply reaches the joiner from slot 0 (%d, from %d)", n, from);
    b.Send(0, msg);
    n = -1;
    for (int i = 0; i < 2000 && n < 0; ++i) {
        n = a.Receive(from, buf, sizeof buf);
        if (n < 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(n == 5 && from == 1, "after adoption the joiner is slot 1 (from %d)", from);

    // a datagram larger than the caller's buffer is dropped, never handed up truncated
    std::vector<uint8_t> big(1200, 0xAB);
    b.Send(0, big);
    b.Send(0, msg);
    n = -1;
    for (int i = 0; i < 2000 && n < 0; ++i) {
        n = a.Receive(from, buf, 100);
        if (n < 0)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(n == 5, "oversize dropped, next one delivered (%d)", n);
    CHECK(a.Stats().dropped_oversize == 1, "oversize counted %llu", (unsigned long long)a.Stats().dropped_oversize);
    std::vector<uint8_t> huge(1600, 1);
    b.Send(0, huge);
    CHECK(b.Stats().dropped_oversize == 1, "send of a too-big datagram refused");
    b.Send(5, msg);
    CHECK(b.Stats().dropped_no_slot == 1, "send to an empty slot dropped");
    CHECK(b.Stats().largest_sent == 1200 && b.Stats().over_vpn_size == 0,
          "largest datagram counted (%llu), 1200 is still VPN-safe", (unsigned long long)b.Stats().largest_sent);
    CHECK(Net::kVpnSafeDatagram == 1200 && Netcore::Proto::kMaxPacket <= Net::kVpnSafeDatagram,
          "netcore packets stay VPN-safe");
    CHECK(a.Receive(from, buf, sizeof buf) < 0, "nothing else pending");
    CHECK(std::strcmp(Net::UdpTransport::SlotName(0), "peer0") == 0 &&
              std::strcmp(Net::UdpTransport::SlotName(1), "peer1") == 0 &&
              std::strcmp(Net::UdpTransport::SlotName(1003), "unknown") == 0,
          "slot names");

    // online with a bind address: only that adapter (here loopback, so no firewall prompt); reachable on it
    {
        Net::UdpConfig oc;
        oc.port = 0;
        oc.online = true;
        oc.has_bind = true;
        oc.bind = Net::NetAddress::Loopback4(0);
        Net::UdpTransport o;
        CHECK(o.Open(oc, &err), "open online with a bind address: %s", err.c_str());
        Net::UdpTransport s;
        Net::UdpConfig sc;
        sc.port = 0;
        CHECK(s.Open(sc, &err), "open sender");
        s.SetPeer(0, Net::NetAddress::Loopback4(o.BoundPort()));
        s.Send(0, msg);
        n = -1;
        for (int i = 0; i < 2000 && n < 0; ++i) {
            n = o.Receive(from, buf, sizeof buf);
            if (n < 0)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        CHECK(n == 5, "bound adapter receives (%d)", n);
    }

    // a peer that is gone (ICMP port unreachable) must not break receiving
    Net::UdpTransport c;
    CHECK(c.Open(ca, &err), "open c");
    const uint16_t dead_port = b.BoundPort();
    b.Close();
    c.SetPeer(1, Net::NetAddress::Loopback4(dead_port));
    for (int i = 0; i < 5; ++i)
        c.Send(1, msg);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(c.Receive(from, buf, sizeof buf) < 0, "no error surfaces after sending to a closed port");
    CHECK(c.IsOpen(), "still open");

    // port fallback: a second socket on the same port moves up; without fallback it fails with a plain reason
    Net::UdpTransport p1, p2, p3;
    Net::UdpConfig cp;
    cp.port = Net::kDefaultPort;
    if (p1.Open(cp, &err)) {
        CHECK(p2.Open(cp, &err), "fallback open: %s", err.c_str());
        CHECK(p2.BoundPort() > p1.BoundPort() && p2.BoundPort() <= Net::kDefaultPort + 16, "fallback port %u after %u",
              p2.BoundPort(), p1.BoundPort());
        Net::UdpConfig nf = cp;
        nf.port = p1.BoundPort();
        nf.allow_fallback = false;
        CHECK(!p3.Open(nf, &err) && err.find("in use") != std::string::npos, "no fallback: '%s'", err.c_str());
    } else {
        std::printf("  note: default port busy on this PC (%s); fallback test skipped\n", err.c_str());
    }
}

struct UdpPairResult {
    std::unique_ptr<Pair::Side> s0, s1;
    bool finished = false;
    double seconds = 0;
    Net::EndInfo e0, e1;
};

UdpPairResult RunUdpPair(Netcore::Frame frames, Netcore::Frame flip_frame, uint64_t seed) {
    UdpPairResult res;
    Net::UdpTransport ht, jt;
    std::string err;
    Net::UdpConfig uc;
    uc.port = 0;
    CHECK(ht.Open(uc, &err) && jt.Open(uc, &err), "open pair sockets: %s", err.c_str());

    // the host makes a code; the joiner reads it
    const uint64_t nonce = 0xC0DE0000ULL + seed;
    Net::JoinInfo ji;
    ji.host = Net::NetAddress::Loopback4(ht.BoundPort());
    ji.nonce = nonce;
    const std::string code = Net::EncodeJoinCode(ji);
    Net::JoinInfo got;
    CHECK(Net::DecodeJoinCode(code, got) == Net::JoinCodeError::Ok, "join code");
    jt.SetPeer(0, got.host);

    res.s0 = std::make_unique<Pair::Side>(0, seed * 7 + 1);
    res.s1 = std::make_unique<Pair::Side>(1, seed * 7 + 2);
    res.s1->flip_frame = flip_frame;
    const auto t0 = Clock::now();
    auto vclock = [t0] { return int64_t(double(RealUs(t0)) * kScale); };
    for (int i = 0; i < 2; ++i) {
        Pair::Side& s = i == 0 ? *res.s0 : *res.s1;
        Net::HostLoopConfig hc;
        hc.info = Pair::BaseInfo(i == 0 ? Net::Role::Host : Net::Role::Join, i == 0 ? nonce : got.nonce, 2);
        hc.peer_address = i == 0 ? 1 : 0;
        hc.process_nonce = 0x9000ULL + uint64_t(i);
        hc.adaptive_delay = false;
        hc.min_delay = hc.max_delay = 2;
        hc.interrupt_ms = 4000;   // virtual ms: the OS may pause a busy test thread
        hc.disconnect_ms = 60000;
        hc.handshake_timeout_ms = 60000;
        Net::HostLoopHooks hooks = s.Hooks();
        if (i == 0)
            hooks.adopter = &ht;
        s.loop = std::make_unique<Net::HostLoop>(hc, i == 0 ? static_cast<Netcore::Transport&>(ht) : jt, hooks);
    }

    std::atomic<int> done{0};
    const int64_t real_limit_us = int64_t(double(frames) * Netcore::kTickUs / kScale * 3) + 30'000'000;
    auto body = [&](Pair::Side& s, int64_t start_delay_us) {
        int64_t next = start_delay_us;
        bool marked = false;
        while (RealUs(t0) < real_limit_us) {
            s.now = vclock();
            if (s.loop->Ended() || s.reached >= frames) {
                if (!marked) {
                    marked = true;
                    done.fetch_add(1);
                }
                s.loop->Poll(); // keep answering until both are done
                if (done.load() >= 2)
                    break;
                std::this_thread::yield();
                continue;
            }
            if (s.now < next) {
                std::this_thread::yield();
                continue;
            }
            const Net::TickKind k = s.Step();
            if (k == Net::TickKind::Run) {
                const int64_t period = int64_t(double(Netcore::kTickUs) / s.loop->RateMultiplier());
                next = std::max(next + period, s.now - period);
            } else if (k == Net::TickKind::Handshaking) {
                next = s.now + 2000;
            }
        }
        if (!marked)
            done.fetch_add(1);
    };
    std::thread th0([&] { body(*res.s0, 0); });
    std::thread th1([&] { body(*res.s1, 250'000); }); // the joiner starts a quarter second later
    th0.join();
    th1.join();
    // drain late end notices (single thread now)
    const int64_t until = RealUs(t0) + 300'000;
    while (RealUs(t0) < until) {
        res.s0->now = res.s1->now = vclock();
        res.s0->loop->Poll();
        res.s1->loop->Poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    res.finished = res.s0->reached >= frames && res.s1->reached >= frames;
    res.seconds = double(RealUs(t0)) / 1e6;
    res.e0 = res.s0->loop->End();
    res.e1 = res.s1->loop->End();
    res.s0->loop.reset(); // loops before transports
    res.s1->loop.reset();
    return res;
}

// The joiner holds a code from an earlier session: the host answers with a short "wrong session" note (it never adopts
// the sender), the joiner shows the plain reason, and the host keeps waiting for the right joiner.
void StaleCode() {
    Net::UdpTransport ht, jt;
    std::string err;
    Net::UdpConfig uc;
    uc.port = 0;
    CHECK(ht.Open(uc, &err) && jt.Open(uc, &err), "open: %s", err.c_str());
    jt.SetPeer(0, Net::NetAddress::Loopback4(ht.BoundPort()));
    Pair::Side h(0, 1), j(1, 2);
    const auto t0 = Clock::now();
    for (int i = 0; i < 2; ++i) {
        Pair::Side& s = i == 0 ? h : j;
        Net::HostLoopConfig hc;
        hc.info = Pair::BaseInfo(i == 0 ? Net::Role::Host : Net::Role::Join, i == 0 ? 111 : 222);
        hc.peer_address = i == 0 ? 1 : 0;
        hc.handshake_timeout_ms = i == 0 ? 0 : 5000;
        Net::HostLoopHooks hooks = s.Hooks();
        if (i == 0)
            hooks.adopter = &ht;
        s.loop = std::make_unique<Net::HostLoop>(hc, i == 0 ? static_cast<Netcore::Transport&>(ht) : jt, hooks);
    }
    while (RealUs(t0) < 3'000'000 && !j.loop->Ended()) {
        h.now = j.now = RealUs(t0);
        h.Step();
        j.Step();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    CHECK(j.loop->End().kind == Net::EndKind::Refused && j.loop->End().refusal == Net::Refusal::Session,
          "stale code: joiner %s", Net::EndKindName(j.loop->End().kind));
    CHECK(j.loop->End().message.find("earlier session") != std::string::npos, "stale code text: %s",
          j.loop->End().message.c_str());
    CHECK(!h.loop->Ended() && !ht.PeerBound(1), "host keeps waiting, stranger not adopted");
    CHECK(h.loop->StatusLine() == "Delay-based - connecting", "host status '%s'", h.loop->StatusLine().c_str());
    h.loop.reset();
    j.loop.reset();
}

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    TransportUnit();

    { // 10,000 frames at delay 2 over real UDP, two threads
        const Netcore::Frame N = 10000;
        const auto r = RunUdpPair(N, -1, 1);
        const auto o = Pair::Compare(*r.s0, *r.s1);
        CHECK(r.finished, "udp match did not finish: reached %d / %d", r.s0->reached, r.s1->reached);
        CHECK(o.compared >= N, "compared %d", o.compared);
        CHECK(o.same_inputs && o.same_checksums && o.ownership, "udp match: %s", o.why.c_str());
        std::string why;
        CHECK(Pair::ExactDelayOwnership(*r.s0, *r.s1, 2, why), "%s", why.c_str());
        CHECK(Pair::ExactDelayOwnership(*r.s1, *r.s0, 2, why), "%s", why.c_str());
        CHECK(r.s0->failures.empty() && r.s1->failures.empty(), "frame order");
        RESULT("udp_10000_frames_real_seconds", "%.1f", r.seconds);
        RESULT("udp_wait_calls_total", "%llu", (unsigned long long)(r.s0->waits + r.s1->waits));
    }
    { // forced desync over real UDP
        const auto r = RunUdpPair(1500, 400, 2);
        CHECK(!r.finished, "desync run should not finish");
        CHECK(r.e0.kind == Net::EndKind::Desync && r.e1.kind == Net::EndKind::Desync, "udp desync ends: %s / %s",
              Net::EndKindName(r.e0.kind), Net::EndKindName(r.e1.kind));
        CHECK(r.e0.frame == 400 && r.e1.frame == 400, "udp desync frames %d / %d", r.e0.frame, r.e1.frame);
        CHECK(r.s0->reached < 600 && r.s1->reached < 600, "desync stopped both (%d, %d)", r.s0->reached, r.s1->reached);
    }
    StaleCode();
    return Check::Finish("udp_test");
}
