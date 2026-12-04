// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// traversal_ladder_test.cpp -- the connection ladder (ladder.h) between two simulated PCs over a simulated network:
// home routers with full-cone, address-restricted, port-restricted and symmetric NAT, a carrier-grade NAT in front of
// a home router, stateful IPv6 firewalls, a VPN overlay, a STUN server, a TURN server (traversal_fake_turn.h) and an
// in-memory meeting Worker. No sockets, no clock: simulated microseconds.
//
// Each case checks the path the ladder chose and then that the path really carries traffic both ways: a game-like
// datagram from the joiner reaches the host, and the host's answer (sent to the address it saw) reaches the joiner.

#include <cstdio>
#include <deque>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "jstars/net/tests/traversal_fake_turn.h"
#include "jstars/net/traversal/ladder.h"
#include "jstars/net/traversal/signal.h"
#include "jstars/net/traversal/wire.h"
#include "jstars/netcore/tests/check.h"

namespace {

using Bytes = std::vector<uint8_t>;

std::string Key(const NetAddress& a0, bool with_port = true) {
    const NetAddress a = a0.Normalized();
    std::string s(a.v6 ? "6:" : "4:");
    for (size_t i = 0; i < (a.v6 ? 16u : 4u); ++i) {
        s += std::to_string(a.ip[i]) + ".";
    }
    if (with_port) {
        s += ":" + std::to_string(a.port);
    }
    return s;
}

NetAddress V6(uint16_t a, uint16_t last, uint16_t port) {
    NetAddress n;
    n.v6 = true;
    n.ip[0] = uint8_t(a >> 8);
    n.ip[1] = uint8_t(a);
    n.ip[2] = 0x0d;
    n.ip[3] = 0xb8;
    n.ip[14] = uint8_t(last >> 8);
    n.ip[15] = uint8_t(last);
    n.port = port;
    return n;
}

enum class NatType { FullCone, Restricted, PortRestricted, Symmetric };

struct Mapping {
    NetAddress inner;
    std::set<std::string> allowed; // remote keys (ip, or ip:port) that may send in
};

struct Nat {
    NatType type = NatType::PortRestricted;
    int inner_realm = 0, outer_realm = 0;
    NetAddress pub;                            // outer IP (port unused)
    std::map<std::string, uint16_t> out;       // mapping key -> public port
    std::map<uint16_t, Mapping> by_port;
    std::map<uint16_t, NetAddress> forwards;   // static port forwards (a router port mapping)
    uint16_t next_port = 40000;
};

struct FakeWorker {
    std::vector<Candidate> lists[2];
    int versions[2] = {0, 0};
    bool turn_ok = true;
    bool present = true;
    NetAddress stun, turn;
};

class FakeSignal final : public SignalPort {
public:
    FakeSignal(FakeWorker& w, bool joiner) : w_(w), me_(joiner ? 1 : 0) {}
    void Publish(const std::vector<Candidate>& cands) override {
        w_.lists[me_] = cands;
        ++w_.versions[me_];
        ++publishes;
    }
    bool TakePeer(std::vector<Candidate>* cands) override {
        const int other = 1 - me_;
        if (w_.versions[other] == seen_) {
            return false;
        }
        seen_ = w_.versions[other];
        *cands = w_.lists[other];
        return true;
    }
    void RequestTurn() override { asked_turn = true; }
    int TakeTurn(TurnCreds* out) override {
        if (!asked_turn) {
            return -1;
        }
        if (!w_.turn_ok) {
            return -1;
        }
        out->username = "u-123";
        out->credential = "secret-pass";
        out->servers = {w_.turn};
        out->ttl_s = 1200;
        return 1;
    }
    int TakeStun(std::vector<NetAddress>* out) override {
        *out = {w_.stun};
        return 1;
    }
    std::string State() const override { return state; }
    bool ServerWaiting() const override { return waiting; }
    std::string state = "ok";
    bool waiting = false;
    void Bye() override { bye = true; }
    void Linked() override { linked = true; }
    PeerInfo Peer() const override { return peer; }
    PeerInfo peer;
    bool asked_turn = false, bye = false, linked = false;
    int publishes = 0;

private:
    FakeWorker& w_;
    int me_;
    int seen_ = 0;
};

constexpr uint16_t kHostPort = 31415, kJoinPort = 52000;
const NetAddress kStun = NetAddress::V4(192, 0, 2, 10, 3478);

struct Pc {
    int realm = 0;
    NetAddress v4;
    bool has_v6 = false;
    NetAddress v6;
    bool v6_firewall = true;
    std::set<std::string> v6_open;
    int vpn_realm = -1;
    NetAddress vpn;
    std::unique_ptr<Ladder> ladder;
    std::deque<std::pair<NetAddress, Bytes>> raw; // after the ladder: what "the game" receives
};

struct Event {
    int64_t at;
    int kind; // 0 = to a PC, 1 = to the STUN server, 2 = to the TURN server port, 3 = to the relay port
    int pc;
    NetAddress src, dst;
    Bytes data;
};

struct Sim {
    std::vector<Nat> nats;   // realm r (r >= 1) is nats[r-1]'s inside; realm 0 = the internet; VPN realms too
    std::vector<Pc> pcs;
    std::vector<Event> q;
    int64_t now = 0;
    FakeTurn turn;
    std::deque<Bytes> turn_out;
    NetAddress turn_client; // where the TURN server answers (the joiner's public address as it saw it)
    int64_t delivered = 0, dropped = 0;
    std::vector<int> vpn_realms;

    Sim() {
        turn.to_client = &turn_out;
        turn.stale_once = false;
    }

    int AddNat(NatType t, int outer_realm, NetAddress pub) {
        Nat n;
        n.type = t;
        n.outer_realm = outer_realm;
        n.pub = pub;
        n.inner_realm = int(nats.size()) + 1;
        nats.push_back(n);
        return n.inner_realm;
    }
    int AddVpnRealm() {
        nats.push_back(Nat{}); // a realm with no NAT behind it: the overlay network
        const int r = int(nats.size());
        nats.back().inner_realm = r;
        nats.back().outer_realm = -1;
        vpn_realms.push_back(r);
        return r;
    }
    int AddPc(int realm, NetAddress v4) {
        Pc p;
        p.realm = realm;
        p.v4 = v4;
        pcs.push_back(std::move(p));
        return int(pcs.size()) - 1;
    }

    void Enqueue(int64_t delay, int kind, int pc, const NetAddress& src, const NetAddress& dst, Bytes data) {
        q.push_back(Event{now + delay, kind, pc, src.Normalized(), dst.Normalized(), std::move(data)});
    }

    // Routes a datagram that appears in `realm` with source `src`. `delay` grows on the way.
    void Route(int realm, NetAddress src, NetAddress dst, Bytes data, int64_t delay) {
        src = src.Normalized();
        dst = dst.Normalized();
        if (dst.v6) {
            RouteV6(src, dst, std::move(data), delay);
            return;
        }
        if (dst.ip[0] == 255 && dst.ip[1] == 255 && dst.ip[2] == 255 && dst.ip[3] == 255) {
            for (size_t i = 0; i < pcs.size(); ++i) {
                if (pcs[i].realm == realm && !(Key(pcs[i].v4, false) == Key(src, false)) && dst.port == PortOf(int(i))) {
                    Enqueue(delay + 1000, 0, int(i), src, NetAddress::V4(255, 255, 255, 255, dst.port), data);
                }
            }
            return;
        }
        // someone in this realm owns the address?
        for (size_t i = 0; i < pcs.size(); ++i) {
            if (pcs[i].realm == realm && Key(pcs[i].v4, false) == Key(dst, false) && dst.port == PortOf(int(i))) {
                Enqueue(delay + 1000, 0, int(i), src, dst, std::move(data));
                return;
            }
            if (pcs[i].vpn_realm == realm && Key(pcs[i].vpn, false) == Key(dst, false) && dst.port == PortOf(int(i))) {
                Enqueue(delay + 5000, 0, int(i), src, dst, std::move(data));
                return;
            }
        }
        if (realm == 0) {
            if (dst == kStun) {
                Enqueue(delay + 10000, 1, -1, src, dst, std::move(data));
                return;
            }
            if (dst == kServer) {
                Enqueue(delay + 10000, 2, -1, src, dst, std::move(data));
                return;
            }
            if (dst == turn.relay) {
                Enqueue(delay + 10000, 3, -1, src, dst, std::move(data));
                return;
            }
        }
        for (Nat& n : nats) {
            if (n.outer_realm == realm && Key(n.pub, false) == Key(dst, false)) {
                Inbound(n, src, dst, std::move(data), delay + (realm == 0 ? 10000 : 2000));
                return;
            }
        }
        if (realm >= 1 && nats[size_t(realm - 1)].outer_realm >= 0) {
            Outbound(nats[size_t(realm - 1)], src, dst, std::move(data), delay + 1000);
            return;
        }
        ++dropped;
    }

    void Outbound(Nat& n, const NetAddress& src, const NetAddress& dst, Bytes data, int64_t delay) {
        const std::string mk = n.type == NatType::Symmetric ? Key(src) + ">" + Key(dst) : Key(src);
        uint16_t port = 0;
        for (const auto& f : n.forwards) {
            if (f.second == src) {
                port = f.first; // a forwarded port answers from the same public port
            }
        }
        if (port != 0) {
            NetAddress out = n.pub;
            out.port = port;
            Route(n.outer_realm, out, dst, std::move(data), delay);
            return;
        }
        if (auto it = n.out.find(mk); it != n.out.end()) {
            port = it->second;
        } else {
            port = n.next_port++;
            n.out[mk] = port;
            n.by_port[port].inner = src;
        }
        Mapping& m = n.by_port[port];
        switch (n.type) {
        case NatType::FullCone: m.allowed.insert("*"); break;
        case NatType::Restricted: m.allowed.insert(Key(dst, false)); break;
        default: m.allowed.insert(Key(dst)); break;
        }
        NetAddress out = n.pub;
        out.port = port;
        Route(n.outer_realm, out, dst, std::move(data), delay);
    }

    void Inbound(Nat& n, const NetAddress& src, const NetAddress& dst, Bytes data, int64_t delay) {
        if (auto f = n.forwards.find(dst.port); f != n.forwards.end()) {
            Route(n.inner_realm, src, f->second, std::move(data), delay);
            return;
        }
        auto it = n.by_port.find(dst.port);
        if (it == n.by_port.end()) {
            ++dropped;
            return;
        }
        const Mapping& m = it->second;
        if (!m.allowed.count("*") && !m.allowed.count(Key(src, false)) && !m.allowed.count(Key(src))) {
            ++dropped;
            return;
        }
        Route(n.inner_realm, src, m.inner, std::move(data), delay);
    }

    void RouteV6(const NetAddress& src, const NetAddress& dst, Bytes data, int64_t delay) {
        for (size_t i = 0; i < pcs.size(); ++i) {
            Pc& p = pcs[i];
            if (p.has_v6 && Key(p.v6, false) == Key(dst, false) && dst.port == PortOf(int(i))) {
                if (p.v6_firewall && !p.v6_open.count(Key(src))) {
                    ++dropped;
                    return;
                }
                Enqueue(delay + 12000, 0, int(i), src, dst, std::move(data));
                return;
            }
        }
        ++dropped;
    }

    uint16_t PortOf(int pc) const { return pc == 0 ? kHostPort : kJoinPort; }

    // A PC sends from its one socket.
    void Send(int pc, const NetAddress& to0, const uint8_t* p, size_t n) {
        Pc& me = pcs[size_t(pc)];
        const NetAddress to = to0.Normalized();
        Bytes data(p, p + n);
        if (to.v6) {
            if (!me.has_v6) {
                return;
            }
            me.v6_open.insert(Key(to));
            NetAddress src = me.v6;
            src.port = PortOf(pc);
            RouteV6(src, to, std::move(data), 0);
            return;
        }
        if (me.vpn_realm >= 0 && to.ip[0] == 100 && (to.ip[1] & 0xC0) == 64) {
            NetAddress src = me.vpn;
            src.port = PortOf(pc);
            Route(me.vpn_realm, src, to, std::move(data), 0);
            return;
        }
        NetAddress src = me.v4;
        src.port = PortOf(pc);
        Route(me.realm, src, to, std::move(data), 0);
    }

    void Deliver(const Event& e) {
        ++delivered;
        if (e.kind == 1) { // STUN Binding: answer with what we saw
            if (e.data.size() >= 20) {
                StunTxid tx;
                std::memcpy(tx.data(), &e.data[8], 12);
                T::Build b(0x0101, tx);
                b.X(0x0020, e.src);
                b.Fp();
                Route(0, kStun, e.src, b.b, 0);
            }
            return;
        }
        if (e.kind == 2) {
            turn_client = e.src;
            turn.mapped = e.src;
            turn.FromClient(e.data, now);
            FlushTurn();
            return;
        }
        if (e.kind == 3) {
            turn.FromPeer(e.src, e.data, now);
            FlushTurn();
            return;
        }
        Pc& p = pcs[size_t(e.pc)];
        if (p.ladder && !p.ladder->Done()) {
            p.ladder->OnDatagram(e.src, e.data.data(), e.data.size(), now);
        } else {
            p.raw.push_back({e.src, e.data});
        }
    }

    void FlushTurn() {
        while (!turn_out.empty()) {
            Route(0, kServer, turn_client, std::move(turn_out.front()), 0);
            turn_out.pop_front();
        }
        for (auto& tp : turn.to_peer) {
            Route(0, turn.relay, tp.first, tp.second, 0);
        }
        turn.to_peer.clear();
    }

    void RunUntil(int64_t t) {
        while (now < t) {
            // deliver everything due
            for (bool any = true; any;) {
                any = false;
                for (size_t i = 0; i < q.size(); ++i) {
                    if (q[i].at <= now) {
                        Event e = std::move(q[i]);
                        q.erase(q.begin() + long(i));
                        Deliver(e);
                        any = true;
                        break;
                    }
                }
            }
            for (Pc& p : pcs) {
                if (p.ladder) {
                    p.ladder->Step(now);
                }
            }
            now += 5000;
        }
    }
};

struct Case {
    const char* name;
    bool server = true;
    bool turn_ok = true;
    // what is expected
    bool ok = true;
    PathKind kind = PathKind::Lan;
    bool relay_allowed = true; // false: a join-code session (API v1.3: no relay)
    const char* server_state = "ok"; // what the meeting server says (FakeSignal::State)
};

struct Outcome {
    bool joiner_ok = false, host_ok = false, traffic = false;
    bool asked_turn = false;
    int64_t turn_creds_us = 0;
    int turn_ttl_s = 0;
    PathKind kind{};
    int64_t ms = 0;
    std::string detail, reason;
};

// Runs both ladders to the end, then sends one game-like datagram each way over the chosen path.
Outcome Run(Sim& s, const Case& c, std::vector<Candidate> host_local, std::vector<Candidate> join_local,
            bool host_mapping = false, const Candidate* mapped = nullptr) {
    FakeWorker w;
    w.stun = kStun;
    w.turn = kServer;
    w.turn_ok = c.turn_ok;
    FakeSignal hs(w, false), js(w, true);
    hs.state = js.state = c.server_state;
    LadderConfig hc;
    hc.joiner = false;
    hc.session = 0x1122334455667788ull;
    hc.local = host_local;
    hc.timeout_us = 0;
    hc.expect_mapping = host_mapping;
    Pc& host = s.pcs[0];
    host.ladder = std::make_unique<Ladder>(
        hc, [&s](const NetAddress& to, const uint8_t* p, size_t n) { s.Send(0, to, p, n); },
        c.server ? &hs : nullptr);
    host.ladder->Start(s.now);
    if (host_mapping) {
        host.ladder->MappingDone(mapped, s.now);
    }
    // the host writes its code when ready
    while (!host.ladder->CodeReady() && s.now < 3'000'000) {
        s.RunUntil(s.now + 5000);
    }
    LadderConfig jc;
    jc.joiner = true;
    jc.session = hc.session;
    jc.local = join_local;
    jc.remote = host.ladder->CodeCandidates(8);
    jc.broadcast_port = kHostPort;
    jc.relay_after_us = 2'000'000;
    jc.relay_allowed = c.relay_allowed;
    Pc& join = s.pcs[1];
    join.ladder = std::make_unique<Ladder>(
        jc, [&s](const NetAddress& to, const uint8_t* p, size_t n) { s.Send(1, to, p, n); },
        c.server ? &js : nullptr);
    const int64_t t0 = s.now;
    join.ladder->Start(s.now);
    while (!(join.ladder->Done() && host.ladder->Done()) && s.now - t0 < 40'000'000) {
        s.RunUntil(s.now + 5000);
        if (join.ladder->Done() && !join.ladder->Result().ok) {
            break;
        }
    }
    Outcome o;
    const LadderResult& jr = join.ladder->Result();
    o.joiner_ok = jr.ok;
    o.host_ok = host.ladder->Done() && host.ladder->Result().ok;
    o.kind = jr.kind;
    o.ms = jr.elapsed_us / 1000;
    o.detail = join.ladder->Detail();
    o.reason = jr.reason;
    o.asked_turn = js.asked_turn;
    o.turn_creds_us = join.ladder->TurnCredsAtUs();
    o.turn_ttl_s = join.ladder->TurnTtlS();
    if (o.joiner_ok && o.host_ok) {
        // the game: joiner -> host, host answers to whatever address it saw
        std::unique_ptr<TurnClient> turn = join.ladder->TakeTurn();
        const Bytes hello = {'J', 'N', 1, 2, 3};
        if (jr.via_relay) {
            CHECK(turn != nullptr, "%s: relay path hands over the TURN client", c.name);
            if (turn) {
                turn->SendTo(jr.peer, hello.data(), hello.size(), s.now);
            }
        } else {
            s.Send(1, jr.peer, hello.data(), hello.size());
        }
        // TURN answers for the joiner go through its client after the ladder
        s.RunUntil(s.now + 200'000);
        bool host_got = false;
        NetAddress seen;
        for (auto& r : host.raw) {
            if (r.second == hello) {
                host_got = true;
                seen = r.first;
            }
        }
        if (host_got) {
            const Bytes reply = {'J', 'N', 9, 9};
            s.Send(0, seen, reply.data(), reply.size());
            s.RunUntil(s.now + 200'000);
            for (auto& r : join.raw) {
                if (jr.via_relay && turn) {
                    NetAddress from;
                    Bytes payload;
                    bool has = false;
                    if (turn->OnDatagram(r.second.data(), r.second.size(), s.now, &from, &payload, &has) && has &&
                        payload == reply && from == jr.peer) {
                        o.traffic = true;
                    }
                } else if (r.second == reply && r.first == jr.peer) {
                    o.traffic = true;
                }
            }
        }
    }
    return o;
}

void Expect(const Case& c, const Outcome& o) {
    std::printf("  %-44s %-4s %-7s %5lld ms  %s\n", c.name, o.joiner_ok ? "ok" : "FAIL",
                o.joiner_ok ? PathKindName(o.kind) : "-", (long long)o.ms, o.detail.c_str());
    CHECK(o.joiner_ok == c.ok, "%s: joiner ok %d (expected %d) %s", c.name, o.joiner_ok, c.ok, o.reason.c_str());
    if (c.ok) {
        CHECK(o.host_ok, "%s: host finished too", c.name);
        CHECK(o.kind == c.kind, "%s: path %s (expected %s)", c.name, PathKindName(o.kind), PathKindName(c.kind));
        CHECK(o.traffic, "%s: a game datagram went both ways on the chosen path", c.name);
    } else {
        CHECK(!o.reason.empty(), "%s: a plain reason", c.name);
        CHECK(o.reason.find('.') != std::string::npos && o.reason.find("192.") == std::string::npos,
              "%s: reason has no address", c.name);
    }
}

Candidate C(PathKind k, NetAddress a) {
    Candidate c;
    c.kind = k;
    c.addr = a;
    return c;
}

// Two homes on the internet with the given NATs; returns {host lan cand, joiner lan cand}.
void TwoHomes(Sim& s, NatType h, NatType j) {
    const int rh = s.AddNat(h, 0, NetAddress::V4(198, 51, 100, 1, 0));
    const int rj = s.AddNat(j, 0, NetAddress::V4(203, 0, 113, 50, 0));
    s.AddPc(rh, NetAddress::V4(192, 168, 1, 10, 0));
    s.AddPc(rj, NetAddress::V4(192, 168, 0, 20, 0));
}

std::vector<Candidate> Lan(const Sim& s, int pc) {
    NetAddress a = s.pcs[size_t(pc)].v4;
    a.port = s.PortOf(pc);
    return {C(PathKind::Lan, a)};
}

void TestSameLan() {
    Sim s;
    const int r = s.AddNat(NatType::PortRestricted, 0, NetAddress::V4(198, 51, 100, 1, 0));
    s.AddPc(r, NetAddress::V4(192, 168, 1, 10, 0));
    s.AddPc(r, NetAddress::V4(192, 168, 1, 11, 0));
    Case c{"same LAN, no server", false, false, true, PathKind::Lan};
    Expect(c, Run(s, c, Lan(s, 0), Lan(s, 1)));
}

void TestSameLanServerClosed() {
    // the meeting server is closed for today: a join code's home network address still links
    Sim s;
    const int r = s.AddNat(NatType::PortRestricted, 0, NetAddress::V4(198, 51, 100, 1, 0));
    s.AddPc(r, NetAddress::V4(192, 168, 1, 10, 0));
    s.AddPc(r, NetAddress::V4(192, 168, 1, 11, 0));
    Case c{"same LAN, server closed today", true, false, true, PathKind::Lan};
    c.server_state = "closed today";
    Expect(c, Run(s, c, Lan(s, 0), Lan(s, 1)));
}

void TestBroadcastFindsHost() {
    // the code holds only an address the joiner cannot use; the LAN broadcast finds the host anyway
    Sim s;
    const int r = s.AddNat(NatType::PortRestricted, 0, NetAddress::V4(198, 51, 100, 1, 0));
    s.AddPc(r, NetAddress::V4(192, 168, 1, 10, 0));
    s.AddPc(r, NetAddress::V4(192, 168, 1, 11, 0));
    Case c{"same LAN via broadcast only", false, false, true, PathKind::Lan};
    Expect(c, Run(s, c, {C(PathKind::Vpn, NetAddress::V4(100, 99, 1, 1, kHostPort))}, Lan(s, 1)));
}

void TestVpn() {
    Sim s;
    TwoHomes(s, NatType::Symmetric, NatType::Symmetric);
    const int vr = s.AddVpnRealm();
    s.pcs[0].vpn_realm = vr;
    s.pcs[0].vpn = NetAddress::V4(100, 101, 1, 1, 0);
    s.pcs[1].vpn_realm = vr;
    s.pcs[1].vpn = NetAddress::V4(100, 101, 1, 2, 0);
    auto hl = Lan(s, 0);
    hl.push_back(C(PathKind::Vpn, NetAddress::V4(100, 101, 1, 1, kHostPort)));
    auto jl = Lan(s, 1);
    jl.push_back(C(PathKind::Vpn, NetAddress::V4(100, 101, 1, 2, kJoinPort)));
    Case c{"VPN app, symmetric NATs, no server", false, false, true, PathKind::Vpn};
    Expect(c, Run(s, c, hl, jl));
}

void SetV6(Sim& s) {
    s.pcs[0].has_v6 = true;
    s.pcs[0].v6 = V6(0x2001, 0x10, 0);
    s.pcs[1].has_v6 = true;
    s.pcs[1].v6 = V6(0x2001, 0x20, 0);
}

void TestIpv6SimultaneousOpen() {
    Sim s;
    TwoHomes(s, NatType::Symmetric, NatType::Symmetric);
    SetV6(s);
    auto hl = Lan(s, 0);
    hl.push_back(C(PathKind::Ipv6, V6(0x2001, 0x10, kHostPort)));
    auto jl = Lan(s, 1);
    jl.push_back(C(PathKind::Ipv6, V6(0x2001, 0x20, kJoinPort)));
    Case c{"IPv6 behind firewalls, with server", true, true, true, PathKind::Ipv6};
    Expect(c, Run(s, c, hl, jl));
}

void TestIpv6NeedsServer() {
    Sim s;
    TwoHomes(s, NatType::Symmetric, NatType::Symmetric);
    SetV6(s);
    auto hl = Lan(s, 0);
    hl.push_back(C(PathKind::Ipv6, V6(0x2001, 0x10, kHostPort)));
    auto jl = Lan(s, 1);
    jl.push_back(C(PathKind::Ipv6, V6(0x2001, 0x20, kJoinPort)));
    Case c{"IPv6 behind firewalls, no server", false, false, false, PathKind::Ipv6};
    Expect(c, Run(s, c, hl, jl));
}

void TestIpv6OpenFirewall() {
    Sim s;
    TwoHomes(s, NatType::Symmetric, NatType::Symmetric);
    SetV6(s);
    s.pcs[0].v6_firewall = false;
    auto hl = Lan(s, 0);
    hl.push_back(C(PathKind::Ipv6, V6(0x2001, 0x10, kHostPort)));
    Case c{"IPv6, host firewall open, no server", false, false, true, PathKind::Ipv6};
    Expect(c, Run(s, c, hl, Lan(s, 1)));
}

void TestRouterMapping() {
    Sim s;
    TwoHomes(s, NatType::PortRestricted, NatType::Symmetric);
    // UPnP / NAT-PMP / PCP opened 31415 on the host's router
    s.nats[0].forwards[kHostPort] = NetAddress::V4(192, 168, 1, 10, kHostPort);
    const Candidate mapped = C(PathKind::Mapped, NetAddress::V4(198, 51, 100, 1, kHostPort));
    Case c{"router port mapping, no server", false, false, true, PathKind::Mapped};
    Expect(c, Run(s, c, Lan(s, 0), Lan(s, 1), true, &mapped));
}

void TestPunch(NatType h, NatType j, const char* name, bool ok, PathKind kind) {
    Sim s;
    TwoHomes(s, h, j);
    Case c{name, true, true, ok, kind};
    Expect(c, Run(s, c, Lan(s, 0), Lan(s, 1)));
}

void TestCgnat(NatType outer, NatType joiner, const char* name, PathKind kind) {
    Sim s;
    const int cg = s.AddNat(outer, 0, NetAddress::V4(198, 51, 100, 77, 0));          // the provider's NAT
    const int home = s.AddNat(NatType::PortRestricted, cg, NetAddress::V4(100, 64, 9, 9, 0)); // the home router
    const int rj = s.AddNat(joiner, 0, NetAddress::V4(203, 0, 113, 50, 0));
    s.AddPc(home, NetAddress::V4(192, 168, 1, 10, 0));
    s.AddPc(rj, NetAddress::V4(192, 168, 0, 20, 0));
    Case c{name, true, true, true, kind};
    Expect(c, Run(s, c, Lan(s, 0), Lan(s, 1)));
}

void TestNoServerFails() {
    Sim s;
    TwoHomes(s, NatType::PortRestricted, NatType::PortRestricted);
    Case c{"two routers, no forward, no server", false, false, false, PathKind::Lan};
    Expect(c, Run(s, c, Lan(s, 0), Lan(s, 1)));
}

void TestRelayUnavailable() {
    Sim s;
    TwoHomes(s, NatType::Symmetric, NatType::Symmetric);
    Case c{"symmetric both, relay unavailable", true, false, false, PathKind::Relay};
    const auto o = Run(s, c, Lan(s, 0), Lan(s, 1));
    Expect(c, o);
    // a lobby match that found no path: plain words, the connection type named, no relay word
    CHECK(o.reason.rfind("Could not reach the other player. ", 0) == 0 &&
              o.reason.find("mobile and shared internet connections") != std::string::npos &&
              o.reason.find("relay") == std::string::npos,
          "no-path reason: %s", o.reason.c_str());
}

// API v1.3: a join-code session gets no relay. Two symmetric NATs then cannot meet: the ladder never asks for TURN,
// fails with a plain reason that says the relay is for lobby matches, and the support line says so too. The same pair in
// a lobby session goes through the relay, and the ladder reports when its credentials came and how long they last.
void TestJoinCodeNoRelay() {
    {
        Sim s;
        TwoHomes(s, NatType::Symmetric, NatType::Symmetric);
        Case c{"symmetric both, join code (no relay)", true, true, false, PathKind::Relay};
        c.relay_allowed = false;
        const Outcome o = Run(s, c, Lan(s, 0), Lan(s, 1));
        Expect(c, o);
        CHECK(!o.asked_turn, "join code: no relay credentials asked");
        CHECK(o.reason.find("lobby") != std::string::npos, "the reason names the lobby: %s", o.reason.c_str());
        CHECK(o.detail.find("relay lobby matches only") != std::string::npos, "detail: %s", o.detail.c_str());
    }
    {
        Sim s;
        TwoHomes(s, NatType::Symmetric, NatType::Symmetric);
        Case c{"symmetric both, lobby (relay)", true, true, true, PathKind::Relay};
        const Outcome o = Run(s, c, Lan(s, 0), Lan(s, 1));
        Expect(c, o);
        CHECK(o.asked_turn && o.turn_creds_us > 0 && o.turn_ttl_s == 1200, "relay creds time %lld, ttl %d",
              (long long)o.turn_creds_us, o.turn_ttl_s);
    }
}

void TestCodeCandidates() {
    LadderConfig cfg;
    cfg.local = {C(PathKind::Ipv6, V6(0x2001, 1, 5)), C(PathKind::Lan, NetAddress::V4(192, 168, 1, 2, 5)),
                 C(PathKind::Lan, NetAddress::V4(192, 168, 1, 2, 5)), C(PathKind::Vpn, NetAddress::V4(100, 64, 1, 1, 5)),
                 C(PathKind::Lan, NetAddress::V4(0, 0, 0, 0, 5))};
    Ladder l(cfg, [](const NetAddress&, const uint8_t*, size_t) {}, nullptr);
    l.Start(0);
    CHECK(l.CodeReady(), "no server, no mapping: the code is ready at once");
    const auto c = l.CodeCandidates(8);
    CHECK(c.size() == 3, "duplicates and unusable dropped (%zu)", c.size());
    CHECK(c.size() == 3 && c[0].kind == PathKind::Lan && c[1].kind == PathKind::Vpn && c[2].kind == PathKind::Ipv6,
          "ranked lan, vpn, ipv6");
    LadderConfig m = cfg;
    m.expect_mapping = true;
    Ladder l2(m, [](const NetAddress&, const uint8_t*, size_t) {}, nullptr);
    l2.Start(0);
    CHECK(!l2.CodeReady(), "waits for the router mapping");
    const Candidate mapped = C(PathKind::Mapped, NetAddress::V4(198, 51, 100, 1, 5));
    l2.MappingDone(&mapped, 10);
    CHECK(l2.CodeReady() && l2.CodeCandidates(8).size() == 4, "mapping joins the code");
}

void TestWrongSessionIgnored() {
    // a probe of another session gets no answer and teaches nothing
    std::vector<std::pair<NetAddress, Bytes>> sent;
    LadderConfig cfg;
    cfg.session = 7;
    cfg.timeout_us = 0;
    Ladder host(cfg, [&](const NetAddress& to, const uint8_t* p, size_t n) { sent.push_back({to, Bytes(p, p + n)}); },
                 nullptr);
    host.Start(0);
    Message m;
    m.h.type = MsgType::Probe;
    m.h.joiner = true;
    m.h.session = 8;
    const Bytes b = Encode(m);
    host.OnDatagram(NetAddress::V4(203, 0, 113, 9, 1000), b.data(), b.size(), 10);
    host.Step(100'000);
    CHECK(sent.empty() && !host.PeerSeen(), "wrong session: silence");
    m.h.session = 7;
    const Bytes b2 = Encode(m);
    host.OnDatagram(NetAddress::V4(203, 0, 113, 9, 1000), b2.data(), b2.size(), 200'000);
    CHECK(host.PeerSeen() && !sent.empty(), "right session: answered");
    Message r;
    CHECK(!sent.empty() && Decode(sent[0].second.data(), sent[0].second.size(), r) &&
              r.h.type == MsgType::ProbeReply && r.addr == NetAddress::V4(203, 0, 113, 9, 1000),
          "the answer tells the joiner the address the host saw");
}

void TestPeerLoss() {
    FakeWorker w;
    w.stun = kStun;
    FakeSignal sig(w, true);
    LadderConfig cfg;
    cfg.joiner = true;
    cfg.session = 5;
    cfg.give_up_on_peer_loss = true;
    cfg.remote = {C(PathKind::Lan, NetAddress::V4(192, 168, 1, 9, 31415))};
    Ladder l(cfg, [](const NetAddress&, const uint8_t*, size_t) {}, &sig);
    l.Start(0);
    l.Step(500'000);
    CHECK(!l.Done(), "still trying");
    sig.peer.known = true;
    sig.peer.bye = true;
    l.Step(600'000);
    CHECK(l.Done() && !l.Result().ok && l.Result().reason.find("left") != std::string::npos, "peer bye: gives up");
    FakeSignal sig2(w, false);
    LadderConfig hc;
    hc.session = 6;
    hc.timeout_us = 0;
    hc.give_up_on_peer_loss = true;
    hc.hard_cap_us = 240'000'000;
    Ladder h(hc, [](const NetAddress&, const uint8_t*, size_t) {}, &sig2);
    h.Start(0);
    sig2.peer.known = true;
    sig2.peer.age_s = 30;
    h.Step(1'000'000);
    CHECK(!h.Done(), "lobby host: peer fresh enough");
    sig2.peer.age_s = 46;
    h.Step(2'000'000);
    CHECK(h.Done() && !h.Result().ok, "lobby host: peer silent for 46 s, gives up");
    FakeSignal sig3(w, false);
    hc.give_up_on_peer_loss = false;
    hc.hard_cap_us = 0;
    Ladder jh(hc, [](const NetAddress&, const uint8_t*, size_t) {}, &sig3);
    jh.Start(0);
    sig3.peer.known = true;
    sig3.peer.bye = true;
    jh.Step(600'000'000);
    CHECK(!jh.Done(), "join-code host keeps waiting after a joiner gave up");
    hc.hard_cap_us = 240'000'000;
    Ladder capped(hc, [](const NetAddress&, const uint8_t*, size_t) {}, nullptr);
    capped.Start(0);
    capped.Step(239'000'000);
    CHECK(!capped.Done(), "before the cap");
    capped.Step(240'000'000);
    CHECK(capped.Done() && !capped.Result().ok, "lobby: 4-minute cap");
}

// The meeting server refuses / is closed for today / stays busy: lobby sessions end at once with the service's words,
// a joiner after its first direct seconds, a join-code host keeps waiting for direct paths.
void TestServiceTrouble() {
    auto none = [](const NetAddress&, const uint8_t*, size_t) {};
    for (const char* st : {"closed today", "refused"}) {
        FakeWorker w;
        w.stun = kStun;
        const bool closed = std::string(st) == "closed today";
        const char* word = closed ? "closed for today" : "refused";
        // lobby host
        FakeSignal hs(w, false);
        LadderConfig hc;
        hc.session = 11;
        hc.timeout_us = 0;
        hc.lobby = true;
        hc.give_up_on_peer_loss = true;
        hc.hard_cap_us = 240'000'000;
        Ladder h(hc, none, &hs);
        h.Start(0);
        h.Step(100'000);
        CHECK(!h.Done(), "%s: lobby host still going while the server is fine", st);
        hs.state = st;
        h.Step(200'000);
        CHECK(h.Done() && !h.Result().ok && h.Result().reason.find(word) != std::string::npos,
              "%s: lobby host ends at once: %s", st, h.Result().reason.c_str());
        // closed today: the lobby's own words, no promise of a path outside the lobby
        CHECK(h.Result().reason.find(closed ? "online lobby" : "online service") != std::string::npos &&
                  h.Result().reason.find("VPN") == std::string::npos &&
                  h.Result().reason.find("home network") == std::string::npos,
              "%s: names the online service: %s", st, h.Result().reason.c_str());
        // lobby joiner
        FakeSignal js(w, true);
        LadderConfig jc;
        jc.joiner = true;
        jc.session = 12;
        jc.lobby = true;
        jc.give_up_on_peer_loss = true;
        Ladder j(jc, none, &js);
        j.Start(0);
        js.state = st;
        j.Step(100'000);
        CHECK(j.Done() && j.Result().reason.find(word) != std::string::npos, "%s: lobby joiner ends at once", st);
        // join-code joiner: gives the direct paths their first seconds, then the service's words (no firewall advice)
        FakeSignal cs(w, true);
        LadderConfig cc;
        cc.joiner = true;
        cc.session = 13;
        cc.give_up_on_peer_loss = true;
        cc.remote = {C(PathKind::Lan, NetAddress::V4(192, 168, 1, 9, 31415))};
        Ladder c(cc, none, &cs);
        c.Start(0);
        cs.state = st;
        c.Step(1'000'000);
        CHECK(!c.Done(), "%s: join-code joiner still probes the code's addresses", st);
        c.Step(3'000'000);
        CHECK(c.Done() && c.Result().reason.find(word) != std::string::npos &&
                  c.Result().reason.find("Firewall") == std::string::npos,
              "%s: join-code joiner: %s", st, c.Result().reason.c_str());
        // join-code host keeps waiting: the code's direct paths still work without the server
        FakeSignal ks(w, false);
        LadderConfig kc;
        kc.session = 14;
        kc.timeout_us = 0;
        Ladder k(kc, none, &ks);
        k.Start(0);
        ks.state = st;
        k.Step(600'000'000);
        CHECK(!k.Done(), "%s: join-code host keeps waiting", st);
    }
    // busy / unavailable: only after it lasted service_busy_us; an ok answer in between resets the clock
    FakeWorker w;
    w.stun = kStun;
    FakeSignal bs(w, false);
    LadderConfig bc;
    bc.session = 15;
    bc.timeout_us = 0;
    bc.lobby = true;
    bc.give_up_on_peer_loss = true;
    Ladder b(bc, none, &bs);
    b.Start(0);
    bs.state = "busy";
    b.Step(1'000'000);
    b.Step(20'000'000);
    CHECK(!b.Done(), "busy for 19 s: still waiting");
    bs.state = "ok";
    b.Step(21'000'000);
    bs.state = "unavailable";
    b.Step(22'000'000);
    b.Step(51'000'000);
    CHECK(!b.Done(), "the clock restarted after an ok answer");
    b.Step(52'000'000);
    CHECK(b.Done() && b.Result().reason.find("busy") != std::string::npos, "busy for 30 s: %s",
          b.Result().reason.c_str());
    // a direct path that answered wins over the server's trouble (the end-to-end runs cover this: AnyAnswer)

    // A 429 / busy with a long retry_after_s: the 30 s rule waits for that wait to end (the hard cap still holds).
    FakeSignal ws(w, false);
    LadderConfig wc = bc;
    wc.session = 16;
    wc.hard_cap_us = 240'000'000;
    Ladder r(wc, none, &ws);
    r.Start(0);
    ws.state = "busy";
    ws.waiting = true; // the server asked for 60 s
    r.Step(1'000'000);
    r.Step(45'000'000);
    CHECK(!r.Done(), "busy 44 s inside the server's 60 s wait: still waiting");
    ws.waiting = false; // asked again, still busy
    r.Step(62'000'000);
    CHECK(r.Done() && r.Result().reason.find("busy") != std::string::npos, "busy after the server's wait: %s",
          r.Result().reason.c_str());
    FakeSignal xs(w, false);
    LadderConfig xc = wc;
    xc.session = 17;
    Ladder x(xc, none, &xs);
    x.Start(0);
    xs.state = "busy";
    xs.waiting = true; // a server that keeps asking for more time
    x.Step(1'000'000);
    x.Step(239'000'000);
    CHECK(!x.Done(), "inside the hard cap");
    x.Step(241'000'000);
    CHECK(x.Done() && !x.Result().ok, "the hard cap still ends it: %s", x.Result().reason.c_str());
}

void TestWire() {
    Message m;
    m.h.type = MsgType::Probe;
    m.h.joiner = true;
    m.h.session = 0x0102030405060708ull;
    m.h.txid = 0xA1B2C3D4u;
    m.t_us = 99;
    m.cands = {C(PathKind::Lan, NetAddress::V4(192, 168, 1, 2, 31415)), C(PathKind::Ipv6, V6(0x2001, 5, 7))};
    const Bytes b = Encode(m);
    Message d;
    CHECK(Decode(b.data(), b.size(), d) && d.h.session == m.h.session && d.h.txid == m.h.txid && d.h.joiner &&
              d.cands.size() == 2 && d.cands[1].addr == m.cands[1].addr && d.t_us == 99,
          "probe round trip");
    for (size_t cut = 0; cut < b.size(); ++cut) {
        Message x;
        if (Decode(b.data(), cut, x)) {
            CHECK(false, "truncated probe (%zu bytes) decoded", cut);
        }
    }
    // the golden Echo vector shared with tools/jstars-lobby/test_meet.py
    Message e;
    e.h.type = MsgType::Echo;
    e.h.joiner = true;
    e.h.session = 0x0102030405060708ull;
    e.h.txid = 0xA1B2C3D4u;
    const Bytes eb = Encode(e);
    const Bytes head = {0x4A, 0x53, 0x4D, 0x31, 0x01, 0x01, 0x00, 0x00, 1, 2, 3, 4, 5, 6, 7, 8, 0xA1, 0xB2, 0xC3, 0xD4};
    CHECK(eb.size() == 64 && Bytes(eb.begin(), eb.begin() + 20) == head, "golden echo bytes");
    Message er;
    er.h = e.h;
    er.h.type = MsgType::EchoReply;
    er.addr = NetAddress::V4(203, 0, 113, 7, 40000);
    const Bytes rb = Encode(er);
    const Bytes tail = {0x04, 0x9C, 0x40, 0xCB, 0x00, 0x71, 0x07};
    CHECK(rb.size() == 27 && Bytes(rb.begin() + 20, rb.end()) == tail, "golden echo reply bytes");
    const Bytes game = {'J', 'N', 0, 0};
    CHECK(!IsLadderPacket(game.data(), game.size()), "a game packet is not a ladder packet");
}

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    TestWire();
    TestCodeCandidates();
    TestWrongSessionIgnored();
    TestPeerLoss();
    TestServiceTrouble();
    TestSameLan();
    TestSameLanServerClosed();
    TestBroadcastFindsHost();
    TestVpn();
    TestIpv6SimultaneousOpen();
    TestIpv6NeedsServer();
    TestIpv6OpenFirewall();
    TestRouterMapping();
    TestPunch(NatType::FullCone, NatType::FullCone, "punch: full cone / full cone", true, PathKind::Reflexive);
    TestPunch(NatType::Restricted, NatType::PortRestricted, "punch: restricted / port-restricted", true,
              PathKind::Reflexive);
    TestPunch(NatType::PortRestricted, NatType::PortRestricted, "punch: port-restricted both", true,
              PathKind::Reflexive);
    TestPunch(NatType::FullCone, NatType::Symmetric, "punch: full cone host / symmetric joiner", true,
              PathKind::Reflexive);
    TestPunch(NatType::PortRestricted, NatType::Symmetric, "port-restricted host / symmetric joiner", true,
              PathKind::Relay);
    TestPunch(NatType::Symmetric, NatType::Symmetric, "symmetric both", true, PathKind::Relay);
    TestCgnat(NatType::PortRestricted, NatType::PortRestricted, "CGNAT host (cone), port-restricted joiner",
              PathKind::Reflexive);
    TestCgnat(NatType::Symmetric, NatType::PortRestricted, "CGNAT host (symmetric), port-restricted joiner",
              PathKind::Relay);
    TestNoServerFails();
    TestRelayUnavailable();
    TestJoinCodeNoRelay();
    return Check::Finish("traversal_ladder_test");
}
