// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "jstars/net/traversal/connect.h"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <thread>

#include "jstars/net/traversal/ladder.h"
#include "jstars/net/traversal/ladder_code.h"
#include "jstars/net/traversal/port_map.h"
#include "jstars/net/traversal/signal.h"
#include "jstars/net/traversal/status.h"
#include "jstars/net/traversal/stun.h"
#include "jstars/net/traversal/sys_net.h"

namespace JStars::Net::Traversal {

namespace {

int64_t NowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void WriteFileAtomic(const std::string& path, const std::string& text) {
    if (path.empty()) {
        return;
    }
    std::error_code ec;
    const std::filesystem::path p(path);
    if (p.has_parent_path()) {
        std::filesystem::create_directories(p.parent_path(), ec);
    }
    const std::filesystem::path tmp = p.string() + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) {
            return;
        }
        out << text;
    }
    std::filesystem::rename(tmp, p, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
    }
}

std::string JsonEscape(const std::string& s) {
    std::string o;
    for (const char c : s) {
        if (c == '"' || c == '\\') {
            o += '\\';
            o += c;
        } else if (static_cast<unsigned char>(c) < 0x20) {
            o += ' ';
        } else {
            o += c;
        }
    }
    return o;
}

// The relay proxy (joiner, relay path): the game's socket talks to `game_side` on 127.0.0.1; this thread carries its
// datagrams through the TURN allocation on the ladder socket, and the other PC's answers back. It also renews the
// relay credentials before they end (API v1.3: 20 minutes) while the match runs.
class RelayProxy {
public:
    RelayProxy(std::unique_ptr<LadderSocket> wan, std::unique_ptr<TurnClient> turn, NetAddress peer,
               RelayRenewer renew)
        : wan_(std::move(wan)), turn_(std::move(turn)), peer_(peer), renew_(renew) {}
    ~RelayProxy() { Stop(); }

    bool Start(std::string* err) {
        if (!game_side_.Open(0, true, err)) {
            return false;
        }
        // The game's own port, chosen here (a free loopback port, released right away for the game to open): the
        // proxy then accepts only 127.0.0.1:<that port>, so no other local program can take the game's place.
        LadderSocket probe;
        if (!probe.Open(0, true, err)) {
            game_side_.Close();
            return false;
        }
        game_port_ = probe.Port();
        probe.Close();
        thread_ = std::thread([this] { Run(); });
        return true;
    }
    NetAddress GameSideAddress() const { return NetAddress::Loopback4(game_side_.Port()); }
    uint16_t GamePort() const { return game_port_; }
    // After Stop: the datagrams dropped from senders other than the TURN server / the game's own socket.
    uint64_t DroppedRelay() const { return turn_->DroppedForeign(); }
    uint64_t DroppedLocal() const { return dropped_game_side_; }
    void Stop() {
        if (!thread_.joinable()) {
            return;
        }
        stop_ = true;
        thread_.join();
        turn_->Close(NowUs()); // frees the allocation on the server (best effort)
        wan_->Close();
        game_side_.Close();
    }

private:
    void Run() {
        std::vector<uint8_t> buf(2048), payload;
        NetAddress from, from_peer;
        bool have_game = false;
        NetAddress game;
        while (!stop_) {
            LadderSocket::WaitAny(*wan_, game_side_, 5);
            const int64_t now = NowUs();
            for (int k = 0; k < 64; ++k) {
                const size_t n = wan_->Receive(buf.data(), buf.size(), &from, 0);
                if (n == 0) {
                    break;
                }
                bool has_data = false;
                // Only the TURN server's datagrams (anyone may send to this port): the rest is dropped and counted.
                if (turn_->OnDatagramFrom(from, buf.data(), n, now, &from_peer, &payload, &has_data) && has_data &&
                    have_game && from_peer == peer_) {
                    game_side_.Send(game, payload.data(), payload.size());
                }
            }
            for (int k = 0; k < 64; ++k) {
                const size_t n = game_side_.Receive(buf.data(), buf.size(), &from, 0);
                if (n == 0) {
                    break;
                }
                // The game's own socket only: 127.0.0.1:<the port the game was given>.
                if (!AcceptGameSide(from, game_port_, have_game, game)) {
                    ++dropped_game_side_;
                    continue;
                }
                game = from;
                have_game = true;
                turn_->SendTo(peer_, buf.data(), n, now);
            }
            turn_->Tick(now);
            renew_.Tick(now, turn_.get());
        }
    }

    std::unique_ptr<LadderSocket> wan_;
    std::unique_ptr<TurnClient> turn_;
    NetAddress peer_;
    RelayRenewer renew_;
    uint64_t dropped_game_side_ = 0;
    uint16_t game_port_ = 0;
    LadderSocket game_side_;
    std::thread thread_;
    std::atomic<bool> stop_{false};
};

// The router port mapping of a host: made on its own thread (up to 2.5 s), kept fresh at half the lease, removed at
// Shutdown.
class Mapper {
public:
    explicit Mapper(MapRequest req) : req_(std::move(req)) {
        thread_ = std::thread([this] { Run(); });
    }
    ~Mapper() { Stop(); }

    // 0 = still working, 1 = *out filled, -1 = no mapping.
    int Take(Candidate* out, std::string* detail) {
        std::lock_guard lk(mu_);
        if (!done_) {
            return 0;
        }
        *detail = res_.detail;
        if (!usable_) {
            return -1;
        }
        out->kind = PathKind::Mapped;
        out->addr = res_.external;
        return 1;
    }
    void Stop() {
        {
            std::lock_guard lk(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        if (thread_.joinable()) {
            thread_.join();
        }
    }

private:
    void Run() {
        MapResult r = MapUdpPort(req_);
        {
            std::lock_guard lk(mu_);
            res_ = r;
            // A router whose own internet address is private sits behind the provider's NAT (CGNAT): the mapping
            // opens nothing reachable from the internet.
            usable_ = r.ok && !IsNotInternetV4(r.external);
            if (r.ok && !usable_) {
                res_.detail += "; the router is behind the provider's network";
            }
            done_ = true;
        }
        if (!r.ok) {
            return;
        }
        std::unique_lock lk(mu_);
        for (;;) {
            const uint32_t lease = res_.lease_s;
            const auto wait = lease == 0 ? std::chrono::hours(24) : std::chrono::seconds(std::max<uint32_t>(lease / 2, 30));
            if (cv_.wait_for(lk, wait, [this] { return stop_; })) {
                break;
            }
            if (lease != 0) {
                MapResult copy = res_;
                lk.unlock();
                RefreshUdpPort(req_, copy);
                lk.lock();
                res_ = copy;
            }
        }
        MapResult copy = res_;
        lk.unlock();
        MapRequest q = req_;
        q.budget_ms = 1000;
        UnmapUdpPort(q, copy);
    }

    MapRequest req_;
    std::mutex mu_;
    std::condition_variable cv_;
    MapResult res_;
    bool done_ = false, usable_ = false, stop_ = false;
    std::thread thread_;
};

struct Session {
    std::mutex mu;
    std::atomic<bool> cancel{false};
    std::atomic<bool> running{false};
    std::unique_ptr<Mapper> mapper;
    std::unique_ptr<SignalPort> signal;
    std::unique_ptr<RelayProxy> proxy;
    std::string events_file;
};

Session& S() {
    static Session s;
    return s;
}

} // namespace

bool AcceptGameSide(const NetAddress& from, uint16_t game_port, bool have_game, const NetAddress& game) {
    const NetAddress f = from.Normalized();
    if (f.v6 || f.ip[0] != 127) {
        return false;
    }
    if (game_port != 0) {
        return f == NetAddress::Loopback4(game_port);
    }
    return !have_game || f == game; // port not known: the first loopback sender, then only that one
}

std::string RelayEndJson(uint64_t dropped_relay, uint64_t dropped_local) {
    return "{\"src\":\"net\",\"ev\":\"relay_end\",\"dropped_relay\":" + std::to_string(dropped_relay) +
           ",\"dropped_local\":" + std::to_string(dropped_local) + "}";
}

std::string EventJson(bool joiner, bool ok, const std::string& path, int rtt_ms, int64_t elapsed_ms,
                      const std::string& tried, bool server, const std::string& reason) {
    std::string j = "{\"src\":\"net\",\"ev\":\"path\",\"role\":\"";
    j += joiner ? "join" : "host";
    j += "\",\"ok\":";
    j += ok ? "true" : "false";
    if (ok) {
        j += ",\"path\":\"" + JsonEscape(path) + "\",\"rtt_ms\":" + std::to_string(rtt_ms);
    }
    j += ",\"ms\":" + std::to_string(elapsed_ms);
    j += ",\"tried\":{" + tried + "}";
    j += ",\"server\":";
    j += server ? "true" : "false";
    if (!ok) {
        j += ",\"reason\":\"" + JsonEscape(reason) + "\"";
    }
    j += "}";
    return j;
}

ConnectPlan Connect(const ConnectOptions& opt) {
    Session& ss = S();
    ss.cancel = false;
    ss.running = true;
    struct Running {
        Session& s;
        ~Running() { s.running = false; }
    } running{ss};
    ConnectPlan plan;
    NetStatus st;
    auto say = [&](const std::string& line) {
        if (opt.on_status) {
            opt.on_status(line);
        }
    };
    auto publish_status = [&] { WriteFileAtomic(opt.status_file, FormatNetStatus(st)); };

    // 1. The ladder socket, on the port the game will use.
    auto sock = std::make_unique<LadderSocket>();
    std::string err;
    bool opened = false;
    for (int t = 0; t < (opt.joiner || opt.port == 0 ? 1 : 17) && !opened; ++t) {
        opened = sock->Open(opt.joiner ? 0 : uint16_t(opt.port + t), opt.loopback_only, &err);
    }
    if (!opened) {
        plan.reason = err;
        st.state = "failed";
        st.reason = err;
        publish_status();
        return plan;
    }
    const uint16_t port = sock->Port();

    // 2. This PC's addresses.
    LocalNet ln;
    if (opt.loopback_only) {
        ln.cands.push_back({PathKind::Lan, NetAddress::Loopback4(0)});
    } else {
        ln = GatherLocal();
    }
    std::vector<Candidate> local;
    for (Candidate c : ln.cands) {
        if (c.addr.Normalized().v6 && !sock->HasV6()) {
            continue;
        }
        c.addr.port = port;
        local.push_back(c);
    }

    // 3. The router port (host), the Worker.
    {
        std::lock_guard lk(ss.mu);
        ss.proxy.reset(); // first: it may use the signal port (relay renewal)
        ss.mapper.reset();
        ss.signal.reset();
        if (!opt.joiner && opt.port_map && ln.have_gateway && !opt.loopback_only) {
            MapRequest req;
            req.internal_port = port;
            req.gateway = ln.gateway;
            req.local = ln.gateway_local;
            ss.mapper = std::make_unique<Mapper>(req);
        }
        if (!opt.signal_url.empty()) {
            WorkerSignalConfig wc;
            wc.base_url = opt.signal_url;
            if (!opt.stun_server.empty()) {
                wc.stun_server = opt.stun_server;
            }
            wc.nonce = opt.nonce;
            wc.joiner = opt.joiner;
            wc.token = opt.token;
            wc.key = opt.key;
            wc.lobby = opt.lobby;
            ss.signal = MakeWorkerSignal(wc, MakeSystemHttpClient());
        }
    }
    SignalPort* sig = ss.signal.get();
    Mapper* mapper = ss.mapper.get();

    LadderConfig lc;
    lc.joiner = opt.joiner;
    lc.session = opt.nonce;
    lc.local = local;
    lc.remote = opt.remote;
    lc.ipv6_socket = sock->HasV6();
    if (opt.joiner && !opt.loopback_only) {
        for (const Candidate& c : opt.remote) {
            if (c.kind == PathKind::Lan && !c.addr.Normalized().v6) {
                lc.broadcast_port = c.addr.port;
                break;
            }
        }
        if (lc.broadcast_port == 0 && !opt.lobby) {
            lc.broadcast_port = opt.remote.empty() ? 0 : opt.remote.front().addr.port;
        }
    }
    lc.expect_mapping = mapper != nullptr;
    lc.timeout_us = opt.joiner ? (sig != nullptr ? 20'000'000 : 12'000'000) : 0;
    lc.give_up_on_peer_loss = opt.lobby || opt.joiner;
    lc.hard_cap_us = opt.lobby ? 240'000'000 : 0;
    lc.lobby = opt.lobby;
    lc.relay_allowed = opt.lobby; // API v1.3: the Worker gives relay credentials to lobby sessions only
    LadderSocket* raw = sock.get();
    Ladder ladder(lc, [raw](const NetAddress& to, const uint8_t* p, size_t n) { raw->Send(to, p, n); }, sig);

    const int64_t t0 = NowUs();
    ladder.Start(t0);
    st.state = opt.joiner ? "connecting" : (opt.lobby ? "connecting" : "waiting");
    publish_status();
    say("Connecting...");
    bool mapping_reported = mapper == nullptr;
    bool code_written = opt.joiner || opt.lobby || opt.code_file.empty();
    int64_t last_status = 0;
    std::vector<uint8_t> buf(2048);
    std::string map_detail;
    while (!ladder.Done()) {
        if (ss.cancel) {
            plan.reason = "The game was closed.";
            break;
        }
        NetAddress from;
        size_t n = sock->Receive(buf.data(), buf.size(), &from, 10);
        for (int k = 0; n > 0 && k < 64; ++k) {
            ladder.OnDatagram(from, buf.data(), n, NowUs());
            n = sock->Receive(buf.data(), buf.size(), &from, 0);
        }
        const int64_t now = NowUs();
        if (!mapping_reported) {
            Candidate m;
            const int r = mapper->Take(&m, &map_detail);
            if (r != 0) {
                if (r > 0) {
                    m.addr.port = m.addr.port == 0 ? port : m.addr.port;
                }
                ladder.MappingDone(r > 0 ? &m : nullptr, now);
                mapping_reported = true;
            }
        }
        ladder.Step(now);
        if (!code_written && ladder.CodeReady()) {
            LadderCode code;
            code.nonce = opt.nonce;
            code.cands = ladder.CodeCandidates(kLadderCodeMaxCandidates);
            const std::string text = EncodeLadderCode(code);
            if (!text.empty()) {
                WriteFileAtomic(opt.code_file, text + "\n");
            }
            code_written = true;
            st.code_ready = !text.empty();
            if (text.empty()) {
                plan.reason = "This PC has no network address another PC could reach.";
                break;
            }
            publish_status();
        }
        if (now - last_status > 500'000) {
            last_status = now;
            st.peer_seen = ladder.PeerSeen();
            st.detail = ladder.Detail();
            publish_status();
        }
    }

    const LadderResult& r = ladder.Result();
    plan.detail = ladder.Detail();
    std::string tried;
    for (const PathReport& p : r.paths) {
        if (!tried.empty()) {
            tried += ',';
        }
        tried += std::string("\"") + PathKindName(p.kind) + "\":\"" + (p.ok ? "ok" : p.tried ? "no answer" : "none") + "\"";
    }
    const int64_t elapsed_ms = (NowUs() - t0) / 1000;
    if (r.done && r.ok && !ss.cancel) {
        plan.ok = true;
        plan.path = r.via_relay ? "relay" : PathKindName(r.kind);
        plan.rtt_ms = int(r.rtt_us / 1000);
        if (sig != nullptr) {
            sig->Linked();
        }
        if (r.via_relay) {
            std::unique_ptr<TurnClient> turn = ladder.TakeTurn();
            // The signal port lives in the session until Shutdown, which stops the proxy first.
            RelayRenewer renew(opt.lobby ? sig : nullptr, ladder.TurnCredsAtUs(), ladder.TurnTtlS());
            auto proxy = std::make_unique<RelayProxy>(std::move(sock), std::move(turn), r.peer, renew);
            if (proxy->Start(&err)) {
                plan.port = proxy->GamePort();
                plan.loopback = true;
                plan.peer = proxy->GameSideAddress();
                std::lock_guard lk(ss.mu);
                ss.proxy = std::move(proxy);
                ss.events_file = opt.events_file;
            } else {
                plan.ok = false;
                plan.reason = err;
            }
        } else {
            sock->Close(); // the game opens its own socket on the same port right away
            plan.port = port;
            plan.peer = r.peer.Normalized();
            plan.ipv6 = plan.peer.v6;
        }
    } else {
        if (plan.reason.empty()) {
            plan.reason = r.reason.empty() ? std::string("The connection could not be made.") : r.reason;
        }
        if (sig != nullptr) {
            sig->Bye();
        }
        sock->Close();
    }
    plan.event_json = EventJson(opt.joiner, plan.ok, plan.path, plan.rtt_ms, elapsed_ms, tried,
                                sig != nullptr && sig->State() != "not set", plan.reason);
    if (!opt.events_file.empty()) {
        std::error_code ec;
        const std::filesystem::path p(opt.events_file);
        if (p.has_parent_path()) {
            std::filesystem::create_directories(p.parent_path(), ec);
        }
        std::ofstream(opt.events_file, std::ios::app) << plan.event_json << "\n";
    }
    st.state = plan.ok ? "connected" : "failed";
    st.path = plan.path;
    st.rtt_ms = plan.rtt_ms;
    st.detail = plan.detail;
    st.reason = plan.ok ? std::string() : plan.reason;
    publish_status();
    say(plan.ok ? "Connected" : plan.reason);
    return plan;
}

void Shutdown() {
    Session& ss = S();
    ss.cancel = true;
    for (int k = 0; k < 100 && ss.running; ++k) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    std::unique_ptr<RelayProxy> proxy;
    std::unique_ptr<Mapper> mapper;
    std::unique_ptr<SignalPort> signal;
    std::string events_file;
    {
        std::lock_guard lk(ss.mu);
        proxy = std::move(ss.proxy);
        events_file = std::move(ss.events_file);
        ss.events_file.clear();
        mapper = std::move(ss.mapper);
        signal = std::move(ss.signal);
    }
    if (signal) {
        signal->Bye(); // ignored after Linked
    }
    if (proxy) {
        proxy->Stop(); // the counters are final once its thread has ended
        if (!events_file.empty()) {
            std::ofstream(events_file, std::ios::app) << RelayEndJson(proxy->DroppedRelay(), proxy->DroppedLocal())
                                                      << "\n";
        }
    }
    proxy.reset();
    mapper.reset();  // removes the router mapping
    signal.reset();  // waits (at most 2 s) for the bye
}

} // namespace JStars::Net::Traversal
