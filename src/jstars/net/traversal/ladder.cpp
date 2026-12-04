// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "jstars/net/traversal/ladder.h"

#include <algorithm>
#include <cstring>

#include "jstars/net/traversal/port_map.h"

namespace JStars::Net::Traversal {

namespace {

constexpr size_t kMaxRemotes = 40;
constexpr uint16_t kBroadcastIndex = 0xFFFF;
constexpr int64_t kTieUs = 2'000; // two paths within 2 ms: the better kind wins
constexpr PathKind kAllKinds[] = {PathKind::Lan,    PathKind::Vpn,       PathKind::Ipv6, PathKind::Public,
                                  PathKind::Mapped, PathKind::Reflexive, PathKind::Peer, PathKind::Relay};

bool SameAddr(const NetAddress& a, const NetAddress& b) {
    return a == b;
}

bool Usable(const NetAddress& a) {
    return a.port != 0 && !a.IsUnspecified();
}

// A TURN relay (IPv4 allocation) can reach only internet IPv4 addresses.
bool RelayReachable(const NetAddress& a0) {
    const NetAddress a = a0.Normalized();
    return !a.v6 && Usable(a) && !IsNotInternetV4(a);
}

} // namespace

std::vector<Candidate> RankCandidates(std::vector<Candidate> c, size_t max) {
    std::stable_sort(c.begin(), c.end(),
                     [](const Candidate& a, const Candidate& b) { return uint8_t(a.kind) < uint8_t(b.kind); });
    std::vector<Candidate> out;
    for (const Candidate& x : c) {
        if (out.size() >= max || !Usable(x.addr)) {
            continue;
        }
        bool dup = false;
        for (const Candidate& y : out) {
            dup = dup || SameAddr(x.addr, y.addr);
        }
        if (!dup) {
            out.push_back(x);
        }
    }
    return out;
}

struct Ladder::Impl {
    struct Remote {
        Candidate c;
        bool via_relay = false;
        int sent = 0;
        int64_t next = 0;
        bool ok = false;
        int64_t rtt = -1;
    };

    LadderConfig cfg;
    SendFn send;
    SignalPort* sig = nullptr;
    int64_t start = 0;
    bool started = false;
    std::vector<Candidate> local;
    bool local_dirty = true;
    std::vector<Remote> remotes;
    uint16_t tag = 0;
    bool peer_seen = false;
    int64_t first_direct_ok = -1, first_relay_ok = -1;
    int64_t service_busy_since = -1; // the meeting server answers busy / unavailable since then (-1 = not now)
    int broadcast_sent = 0;
    int64_t broadcast_next = 0;
    // STUN: 0 = waiting for the servers, 1 = asking, 2 = done
    int stun_state = 0;
    std::vector<NetAddress> stun_servers;
    StunTxid stun_tx{};
    int stun_sends = 0;
    int64_t stun_next = 0, stun_began = -1;
    bool mapping_pending = false;
    // relay (joiner): 0 idle, 1 credentials asked, 2 allocating, 3 allocated, -1 unavailable, -2 not for join codes
    int relay_state = 0;
    int64_t turn_creds_us = 0;
    int turn_ttl_s = 0;
    std::unique_ptr<TurnClient> turn;
    NetAddress turn_server;
    // joiner nomination
    int chosen = -1;
    int64_t nominate_start = -1, nominate_next = 0;
    uint32_t nominate_tx = 0;
    bool nominate_acked = false;
    // host
    int64_t done_at = -1;
    LadderResult result;

    std::vector<uint8_t> Msg(MsgType t, uint32_t txid, uint64_t t_us, bool with_cands, const NetAddress* addr) const {
        Message m;
        m.h.type = t;
        m.h.joiner = cfg.joiner;
        m.h.session = cfg.session;
        m.h.txid = txid;
        m.t_us = uint64_t(t_us);
        if (with_cands) {
            for (const Candidate& c : local) {
                if (m.cands.size() < kMaxCandidates && c.kind != PathKind::Peer) {
                    m.cands.push_back(c);
                }
            }
        }
        if (addr != nullptr) {
            m.addr = *addr;
        }
        return Encode(m);
    }

    void SendTo(const NetAddress& to, bool via_relay, const std::vector<uint8_t>& b, int64_t now) {
        if (via_relay) {
            if (turn && turn->Allocated()) {
                turn->SendTo(to, b.data(), b.size(), now);
            }
            return;
        }
        if (to.Normalized().v6 && !cfg.ipv6_socket) {
            return;
        }
        send(to, b.data(), b.size());
    }

    void AddLocal(const Candidate& c) {
        if (!Usable(c.addr)) {
            return;
        }
        for (const Candidate& l : local) {
            if (SameAddr(l.addr, c.addr)) {
                return;
            }
        }
        local.push_back(c);
        local_dirty = true;
    }

    bool IsLocal(const NetAddress& a) const {
        for (const Candidate& l : local) {
            if (SameAddr(l.addr, a)) {
                return true;
            }
        }
        return false;
    }

    int Find(const NetAddress& a, bool via_relay) const {
        for (size_t i = 0; i < remotes.size(); ++i) {
            if (remotes[i].via_relay == via_relay && SameAddr(remotes[i].c.addr, a)) {
                return int(i);
            }
        }
        return -1;
    }

    int AddRemote(const Candidate& c0, bool via_relay, int64_t now) {
        Candidate c = c0;
        c.addr = c.addr.Normalized();
        if (!Usable(c.addr) || IsLocal(c.addr) || (via_relay && !RelayReachable(c.addr))) {
            return -1;
        }
        if (const int i = Find(c.addr, via_relay); i >= 0) {
            // a better word for the same address (a probe taught us "peer", the list says "lan")
            if (remotes[size_t(i)].c.kind == PathKind::Peer && c.kind != PathKind::Peer) {
                remotes[size_t(i)].c.kind = c.kind;
            }
            return i;
        }
        if (remotes.size() >= kMaxRemotes) {
            return -1;
        }
        Remote r;
        r.c = c;
        r.via_relay = via_relay;
        r.next = now;
        remotes.push_back(r);
        const int idx = int(remotes.size()) - 1;
        if (!via_relay && relay_state == 3 && RelayReachable(c.addr)) {
            AddTwin(c, now);
        }
        return idx;
    }

    // The same remote address, reached through this PC's TURN allocation.
    void AddTwin(const Candidate& c, int64_t now) {
        if (Find(c.addr, true) >= 0 || remotes.size() >= kMaxRemotes) {
            return;
        }
        turn->Permit(c.addr, now);
        Remote r;
        r.c = c;
        r.via_relay = true;
        r.next = now;
        remotes.push_back(r);
    }

    void HandleLadder(const NetAddress& from, const uint8_t* p, size_t n, bool via_relay, int64_t now) {
        Message m;
        if (!Decode(p, n, m) || m.h.session != cfg.session || m.h.joiner == cfg.joiner) {
            return;
        }
        switch (m.h.type) {
        case MsgType::Probe: {
            peer_seen = true;
            SendTo(from, via_relay, Msg(MsgType::ProbeReply, m.h.txid, int64_t(m.t_us), false, &from), now);
            Candidate learned;
            learned.kind = PathKind::Peer;
            learned.addr = from;
            if (via_relay && Find(from, true) < 0 && turn) {
                turn->Permit(from, now);
            }
            AddRemote(learned, via_relay, now);
            for (const Candidate& c : m.cands) {
                AddRemote(c, false, now);
            }
            break;
        }
        case MsgType::ProbeReply: {
            if ((m.h.txid >> 16) != tag) {
                return;
            }
            const uint16_t idx = uint16_t(m.h.txid & 0xFFFF);
            int i = -1;
            if (idx == kBroadcastIndex) {
                Candidate c;
                c.kind = PathKind::Lan;
                c.addr = from;
                i = AddRemote(c, false, now);
            } else if (idx >= 1 && size_t(idx) <= remotes.size() && remotes[idx - 1u].via_relay == via_relay) {
                i = int(idx) - 1;
            }
            if (i < 0 || int64_t(m.t_us) > now) {
                return;
            }
            Remote& r = remotes[size_t(i)];
            const int64_t rtt = now - int64_t(m.t_us);
            r.ok = true;
            r.rtt = r.rtt < 0 ? rtt : std::min(r.rtt, rtt);
            int64_t& first = r.via_relay ? first_relay_ok : first_direct_ok;
            if (first < 0) {
                first = now;
            }
            break;
        }
        case MsgType::Nominate: {
            if (cfg.joiner) {
                return;
            }
            SendTo(from, via_relay, Msg(MsgType::NominateReply, m.h.txid, int64_t(m.t_us), false, nullptr), now);
            if (done_at < 0) {
                done_at = now + cfg.linger_us;
                result.ok = true;
                result.peer = from;
                const int i = Find(from, false);
                result.kind = i >= 0 ? remotes[size_t(i)].c.kind : PathKind::Peer;
                result.rtt_us = i >= 0 ? remotes[size_t(i)].rtt : -1;
                result.via_relay = false;
            }
            break;
        }
        case MsgType::NominateReply:
            if (cfg.joiner && chosen >= 0 && m.h.txid == nominate_tx) {
                nominate_acked = true;
            }
            break;
        default:
            break;
        }
    }

    void Finish(bool ok, int64_t now, std::string reason) {
        result.done = true;
        result.ok = ok;
        result.elapsed_us = now - start;
        result.reason = std::move(reason);
        result.paths.clear();
        for (PathKind k : kAllKinds) {
            PathReport pr;
            pr.kind = k;
            for (const Remote& r : remotes) {
                const PathKind rk = r.via_relay ? PathKind::Relay : r.c.kind;
                if (rk != k || r.sent == 0) {
                    continue;
                }
                pr.tried = true;
                if (r.ok) {
                    pr.ok = true;
                    pr.rtt_us = pr.rtt_us < 0 ? r.rtt : std::min(pr.rtt_us, r.rtt);
                }
            }
            result.paths.push_back(pr);
        }
    }

    bool Better(const Remote& a, const Remote& b) const {
        if (a.rtt + kTieUs < b.rtt) {
            return true;
        }
        if (b.rtt + kTieUs < a.rtt) {
            return false;
        }
        return uint8_t(a.c.kind) < uint8_t(b.c.kind);
    }

    void Choose(int64_t now) {
        int best_direct = -1, best_relay = -1;
        bool all_direct_settled = true;
        for (size_t i = 0; i < remotes.size(); ++i) {
            const Remote& r = remotes[i];
            if (r.via_relay) {
                if (r.ok && (best_relay < 0 || Better(r, remotes[size_t(best_relay)]))) {
                    best_relay = int(i);
                }
                continue;
            }
            if (r.ok) {
                if (best_direct < 0 || Better(r, remotes[size_t(best_direct)])) {
                    best_direct = int(i);
                }
            } else if (r.sent < 6 && !(r.c.addr.Normalized().v6 && !cfg.ipv6_socket)) {
                all_direct_settled = false;
            }
        }
        int pick = -1;
        if (best_direct >= 0 && (now - first_direct_ok >= cfg.settle_us || all_direct_settled)) {
            pick = best_direct;
        } else if (best_direct < 0 && best_relay >= 0 && now - first_relay_ok >= cfg.settle_us) {
            pick = best_relay;
        }
        if (pick < 0) {
            return;
        }
        chosen = pick;
        nominate_start = now;
        nominate_next = now;
        nominate_tx = (uint32_t(tag) << 16) | 0xFFFEu;
    }

    void StepStun(int64_t now) {
        if (stun_state == 0) {
            if (sig == nullptr) {
                stun_state = 2;
                return;
            }
            const int r = sig->TakeStun(&stun_servers);
            if (r < 0) {
                stun_state = 2;
            } else if (r > 0) {
                stun_state = stun_servers.empty() ? 2 : 1;
                stun_began = now;
                stun_next = now;
            }
            return;
        }
        if (stun_state != 1) {
            return;
        }
        if (now - stun_began >= 1'500'000) {
            stun_state = 2;
            return;
        }
        if (now >= stun_next && stun_sends < 4) {
            const std::vector<uint8_t> b = BuildBindingRequest(stun_tx);
            bool v4 = false, v6 = false;
            for (const NetAddress& s : stun_servers) {
                const bool is6 = s.Normalized().v6;
                if ((is6 && (v6 || !cfg.ipv6_socket)) || (!is6 && v4)) {
                    continue;
                }
                (is6 ? v6 : v4) = true;
                send(s, b.data(), b.size());
            }
            ++stun_sends;
            stun_next = now + 300'000;
        }
    }

    void StepRelay(int64_t now) {
        if (!cfg.joiner || sig == nullptr) {
            return;
        }
        if (relay_state == 0 && !cfg.relay_allowed) {
            relay_state = -2; // API v1.3: the relay is for lobby matches only
            return;
        }
        if (relay_state == 0 && first_direct_ok < 0 && now - start >= cfg.relay_after_us) {
            sig->RequestTurn();
            relay_state = 1;
        }
        if (relay_state == 1) {
            TurnCreds creds;
            const int r = sig->TakeTurn(&creds);
            if (r < 0 || (r > 0 && creds.servers.empty())) {
                relay_state = -1;
            } else if (r > 0) {
                turn_server = creds.servers[0];
                for (const NetAddress& s : creds.servers) {
                    if (!s.Normalized().v6) {
                        turn_server = s; // the allocation is IPv4: talk to the server over IPv4
                        break;
                    }
                }
                TurnClient::Config tc;
                tc.server = turn_server;
                tc.username = creds.username;
                tc.password = creds.credential;
                turn_creds_us = now;
                turn_ttl_s = creds.ttl_s;
                turn = std::make_unique<TurnClient>(
                    tc, [fn = send](const NetAddress& to, const uint8_t* p, size_t n) { fn(to, p, n); }); // outlives the ladder (TakeTurn)
                turn->Start(now);
                relay_state = 2;
            }
        }
        if (relay_state >= 2 && turn) {
            turn->Tick(now);
            if (turn->Failed()) {
                relay_state = -1;
            } else if (relay_state == 2 && turn->Allocated()) {
                relay_state = 3;
                Candidate rc;
                rc.kind = PathKind::Relay;
                rc.addr = turn->Relayed();
                AddLocal(rc);
                Candidate mc;
                mc.kind = PathKind::Reflexive;
                mc.addr = turn->Mapped();
                AddLocal(mc);
                const size_t n = remotes.size();
                for (size_t i = 0; i < n; ++i) {
                    if (!remotes[i].via_relay && RelayReachable(remotes[i].c.addr)) {
                        AddTwin(remotes[i].c, now);
                    }
                }
            }
        }
    }

    void StepProbes(int64_t now) {
        int budget = 32;
        for (size_t i = 0; i < remotes.size() && budget > 0; ++i) {
            Remote& r = remotes[i];
            if (now < r.next || (r.via_relay && relay_state != 3) ||
                (r.c.addr.Normalized().v6 && !cfg.ipv6_socket)) {
                continue;
            }
            const uint32_t txid = (uint32_t(tag) << 16) | uint32_t(i + 1);
            SendTo(r.c.addr, r.via_relay, Msg(MsgType::Probe, txid, now, true, nullptr), now);
            ++r.sent;
            --budget;
            r.next = now + (r.sent < 10 ? 100'000 : r.sent < 30 ? 250'000 : 1'000'000);
        }
        if (cfg.joiner && cfg.broadcast_port != 0 && broadcast_sent < 2 && now >= broadcast_next) {
            const uint32_t txid = (uint32_t(tag) << 16) | kBroadcastIndex;
            const NetAddress bc = NetAddress::V4(255, 255, 255, 255, cfg.broadcast_port);
            const auto b = Msg(MsgType::Probe, txid, now, true, nullptr);
            send(bc, b.data(), b.size());
            ++broadcast_sent;
            broadcast_next = now + 300'000;
        }
    }

    // The meeting server's own trouble, in plain words ("" = none). State words: signal.h SignalPort::State.
    std::string ServiceReason() const {
        if (sig == nullptr) {
            return {};
        }
        const std::string st = sig->State();
        if (st == "closed today") {
            // the same words as the lobby's own (lobby_wire.h Err::Unavailable); this build has no path outside the lobby
            return "The online lobby is closed for today. It opens again at 00:00 UTC.";
        }
        if (st == "refused") {
            return "The online service refused this match. Start it again from the lobby.";
        }
        if (st == "busy" || st == "unavailable") {
            return "The online service is busy. Try again in a few minutes.";
        }
        return {};
    }

    bool AnyAnswer() const {
        for (const Remote& r : remotes) {
            if (r.ok) {
                return true;
            }
        }
        return false;
    }

    std::string FailReason() const {
        if (!AnyAnswer()) {
            if (std::string why = ServiceReason(); !why.empty()) {
                return why; // a direct path did not answer either: the server is the news, not the firewall
            }
        }
        bool any = false;
        for (const Remote& r : remotes) {
            any = any || r.sent > 0;
        }
        if (!any && sig == nullptr) {
            return "The join code holds no address this PC can reach. Ask your friend for a new code.";
        }
        if (sig == nullptr) {
            return "Could not reach the other player. Check that your friend is still hosting and that you "
                   "pasted the newest code.";
        }
        if (relay_state == -2) {
            return "Could not reach the other player directly. The relay server is only for lobby matches, so join-code "
                   "games need a direct path: check that your friend is still hosting, and that Windows Firewall allows "
                   "J-Stars on both PCs, or meet in the online lobby instead.";
        }
        // Lobby match. The other PC's probes reached this one: this PC's firewall lets the game in, so the likely cause
        // is a connection type that can't take a direct path yet (mobile data, shared or carrier-grade networks).
        // Nothing reached this PC: a firewall is as likely as such a connection, so name both.
        if (peer_seen) {
            return "Could not reach the other player. Some mobile and shared internet connections can't connect yet.";
        }
        return "Could not reach the other player. Check that Windows Firewall allows J-Stars on both PCs. Some mobile "
               "and shared internet connections can't connect yet.";
    }
};

Ladder::Ladder(LadderConfig cfg, SendFn send, SignalPort* signal) : impl_(std::make_unique<Impl>()) {
    impl_->cfg = std::move(cfg);
    impl_->send = std::move(send);
    impl_->sig = signal;
    impl_->mapping_pending = impl_->cfg.expect_mapping;
    // per-run tag in every probe id: answers to an older run of the same session are ignored
    const uint64_t s = impl_->cfg.session * 0x9E3779B97F4A7C15ull + (impl_->cfg.joiner ? 0x51ull : 0x17ull);
    impl_->tag = uint16_t((s >> 40) ^ (s >> 13));
    for (int i = 0; i < 12; ++i) {
        impl_->stun_tx[size_t(i)] = uint8_t(s >> ((i % 8) * 8)) ^ uint8_t(0x5A + i);
    }
    for (const Candidate& c : impl_->cfg.local) {
        impl_->AddLocal(c);
    }
}

Ladder::~Ladder() = default;

void Ladder::Start(int64_t now_us) {
    Impl& d = *impl_;
    d.start = now_us;
    d.started = true;
    for (const Candidate& c : d.cfg.remote) {
        d.AddRemote(c, false, now_us);
    }
    d.broadcast_next = now_us;
    Step(now_us);
}

void Ladder::OnDatagram(const NetAddress& from0, const uint8_t* p, size_t n, int64_t now_us) {
    Impl& d = *impl_;
    if (!d.started || d.result.done || p == nullptr) {
        return;
    }
    const NetAddress from = from0.Normalized();
    if (d.turn && SameAddr(from, d.turn_server)) {
        NetAddress peer;
        std::vector<uint8_t> payload;
        bool has = false;
        if (d.turn->OnDatagram(p, n, now_us, &peer, &payload, &has)) {
            if (has && IsLadderPacket(payload.data(), payload.size())) {
                d.HandleLadder(peer.Normalized(), payload.data(), payload.size(), true, now_us);
            }
            return;
        }
    }
    if (IsStun(p, n)) {
        NetAddress mapped;
        if (d.stun_state == 1 && ParseBindingResponse(p, n, d.stun_tx, &mapped)) {
            Candidate c;
            c.kind = PathKind::Reflexive;
            c.addr = mapped;
            d.AddLocal(c);
            // one answer per family is enough; the other family may still answer within the window
            bool v4 = false, v6 = false;
            for (const Candidate& l : d.local) {
                if (l.kind == PathKind::Reflexive) {
                    (l.addr.Normalized().v6 ? v6 : v4) = true;
                }
            }
            bool want6 = false;
            for (const NetAddress& s : d.stun_servers) {
                want6 = want6 || (s.Normalized().v6 && d.cfg.ipv6_socket);
            }
            if (v4 && (v6 || !want6)) {
                d.stun_state = 2;
            }
        }
        return;
    }
    if (IsLadderPacket(p, n)) {
        d.HandleLadder(from, p, n, false, now_us);
    }
}

void Ladder::Step(int64_t now_us) {
    Impl& d = *impl_;
    if (!d.started || d.result.done) {
        return;
    }
    if (d.done_at >= 0) {
        if (now_us >= d.done_at) {
            const LadderResult keep = d.result;
            d.Finish(true, now_us, {});
            d.result.peer = keep.peer;
            d.result.kind = keep.kind;
            d.result.rtt_us = keep.rtt_us;
        }
        return;
    }
    if (d.chosen < 0 && d.cfg.hard_cap_us > 0 && now_us - d.start >= d.cfg.hard_cap_us) {
        d.Finish(false, now_us, "The other player could not start the match in time.");
        return;
    }
    if (d.sig != nullptr && d.chosen < 0 && !d.AnyAnswer()) {
        // The meeting server refused or closed: a lobby session (which meets only through it) ends at once; a joiner
        // ends once its direct probes had their first seconds; a join-code host keeps waiting for direct paths.
        const std::string st = d.sig->State();
        const bool final_no = st == "closed today" || st == "refused";
        const bool busy = st == "busy" || st == "unavailable";
        if (!busy) {
            d.service_busy_since = -1;
        } else if (d.service_busy_since < 0) {
            d.service_busy_since = now_us;
        }
        // Busy for service_busy_us, and not inside a wait the server asked for (a long Retry-After is honoured;
        // the hard cap still bounds it).
        const bool busy_long =
            busy && now_us - d.service_busy_since >= d.cfg.service_busy_us && !d.sig->ServerWaiting();
        const bool joiner_waited = d.cfg.joiner && now_us - d.start >= d.cfg.relay_after_us;
        if ((final_no && (d.cfg.lobby || joiner_waited)) || (busy_long && (d.cfg.lobby || d.cfg.joiner))) {
            d.Finish(false, now_us, d.ServiceReason());
            return;
        }
    }
    if (d.sig != nullptr && d.chosen < 0 && d.cfg.give_up_on_peer_loss) {
        const SignalPort::PeerInfo pi = d.sig->Peer();
        if (pi.bye) {
            d.Finish(false, now_us, "The other player left before the match started.");
            return;
        }
        if (pi.known && pi.age_s > 45) {
            d.Finish(false, now_us, "The other player's game stopped answering before the match started.");
            return;
        }
    }
    if (d.sig != nullptr) {
        std::vector<Candidate> peer;
        if (d.sig->TakePeer(&peer)) {
            for (const Candidate& c : peer) {
                d.AddRemote(c, false, now_us);
            }
        }
    }
    d.StepStun(now_us);
    d.StepRelay(now_us);
    if (d.sig != nullptr && d.local_dirty) {
        std::vector<Candidate> pub;
        for (const Candidate& c : d.local) {
            if (c.kind != PathKind::Peer) {
                pub.push_back(c);
            }
        }
        d.sig->Publish(RankCandidates(pub, kMaxCandidates));
        d.local_dirty = false;
    }
    if (d.cfg.joiner) {
        if (d.chosen < 0) {
            d.Choose(now_us);
        }
        if (d.chosen >= 0) {
            const Impl::Remote& r = d.remotes[size_t(d.chosen)];
            if (d.nominate_acked || now_us - d.nominate_start >= d.cfg.nominate_us) {
                d.Finish(true, now_us, {});
                d.result.peer = r.c.addr;
                d.result.kind = r.via_relay ? PathKind::Relay : r.c.kind;
                d.result.via_relay = r.via_relay;
                d.result.rtt_us = r.rtt;
                return;
            }
            if (now_us >= d.nominate_next) {
                d.SendTo(r.c.addr, r.via_relay, d.Msg(MsgType::Nominate, d.nominate_tx, now_us, false, nullptr),
                         now_us);
                d.nominate_next = now_us + 100'000;
            }
        }
    }
    d.StepProbes(now_us);
    if (d.cfg.joiner && d.chosen < 0 && d.cfg.timeout_us > 0) {
        int64_t limit = d.cfg.timeout_us;
        if (d.relay_state == 1 || d.relay_state == 2 || (d.relay_state == 3 && d.first_relay_ok >= 0)) {
            limit += 5'000'000; // the relay is on its way
        }
        if (now_us - d.start >= limit) {
            d.Finish(false, now_us, d.FailReason());
        }
    }
}

void Ladder::MappingDone(const Candidate* mapped, int64_t) {
    if (mapped != nullptr) {
        impl_->AddLocal(*mapped);
    }
    impl_->mapping_pending = false;
}

bool Ladder::CodeReady() const {
    return impl_->started && impl_->stun_state == 2 && !impl_->mapping_pending;
}

std::vector<Candidate> Ladder::CodeCandidates(size_t max) const {
    std::vector<Candidate> c;
    for (const Candidate& l : impl_->local) {
        if (l.kind != PathKind::Peer && l.kind != PathKind::Relay) {
            c.push_back(l);
        }
    }
    return RankCandidates(std::move(c), max);
}

bool Ladder::PeerSeen() const {
    return impl_->peer_seen;
}

bool Ladder::Done() const {
    return impl_->result.done;
}

const LadderResult& Ladder::Result() const {
    return impl_->result;
}

std::unique_ptr<TurnClient> Ladder::TakeTurn() {
    if (!impl_->result.ok || !impl_->result.via_relay) {
        return nullptr;
    }
    return std::move(impl_->turn);
}

int64_t Ladder::TurnCredsAtUs() const {
    return impl_->turn_creds_us;
}

int Ladder::TurnTtlS() const {
    return impl_->turn_ttl_s;
}

std::string Ladder::Detail() const {
    const Impl& d = *impl_;
    std::string s;
    for (PathKind k : kAllKinds) {
        bool tried = false, ok = false;
        int64_t rtt = -1;
        for (const Impl::Remote& r : d.remotes) {
            const PathKind rk = r.via_relay ? PathKind::Relay : r.c.kind;
            if (rk != k || r.sent == 0) {
                continue;
            }
            tried = true;
            if (r.ok) {
                ok = true;
                rtt = rtt < 0 ? r.rtt : std::min(rtt, r.rtt);
            }
        }
        std::string word;
        if (ok) {
            word = "ok " + std::to_string((rtt + 500) / 1000) + " ms";
        } else if (tried) {
            word = "no answer";
        } else if (k == PathKind::Relay) {
            word = d.sig == nullptr          ? "not set"
                   : d.relay_state == -2       ? "lobby matches only"
                   : d.relay_state < 0         ? "unavailable"
                                               : "not needed";
        } else if (k == PathKind::Reflexive && d.sig == nullptr) {
            word = "not set";
        } else {
            word = "none";
        }
        if (!s.empty()) {
            s += "; ";
        }
        s += std::string(PathKindName(k)) + " " + word;
    }
    return s;
}

} // namespace JStars::Net::Traversal
