// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// traversal_signal_test.cpp -- signal.cpp: the session id vector, the JSON shapes of research/LOBBY_ROOMS_API.md,
// SplitHostPort / Resolve (localhost only), the Worker signal thread against an in-memory fake Worker (publish / poll
// both ways, cadence, 429, TURN), and the WinHTTP client against a tiny HTTP server on 127.0.0.1. No internet traffic.

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "jstars/net/traversal/signal.h"
#include "jstars/netcore/tests/check.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

using namespace JStars::Net;
using namespace JStars::Net::Traversal;
using json = nlohmann::json;
using Clock = std::chrono::steady_clock;

// Test hooks defined in signal.cpp (not in signal.h).
namespace JStars::Net::Traversal::Internal {
int PollIntervalMs(int64_t elapsed_ms);
std::unique_ptr<SignalPort> MakeWorkerSignalScaled(const WorkerSignalConfig& cfg, std::unique_ptr<HttpClient> http,
                                                   int ms_per_second);
} // namespace JStars::Net::Traversal::Internal

static int64_t MsSince(Clock::time_point t0) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - t0).count();
}
static void SleepMs(int ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}
template <class F>
static bool WaitFor(F&& f, int max_ms) {
    const auto t0 = Clock::now();
    while (MsSince(t0) < max_ms) {
        if (f())
            return true;
        SleepMs(2);
    }
    return f();
}

static NetAddress V6(std::initializer_list<uint8_t> bytes, uint16_t port) {
    NetAddress a;
    a.v6 = true;
    size_t i = 0;
    for (uint8_t b : bytes)
        a.ip[i++] = b;
    a.port = port;
    return a;
}

static bool SameCands(const std::vector<Candidate>& a, const std::vector<Candidate>& b) {
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (a[i].kind != b[i].kind || !(a[i].addr == b[i].addr))
            return false;
    return true;
}

// ------------------------------------------------------------------------------------------------ fake Worker

struct FakeWorker {
    struct Req {
        int64_t t_ms;
        bool post;
        std::string path, body;
    };
    std::mutex mu;
    Clock::time_point t0 = Clock::now();
    std::map<std::string, std::string> lists; // "<sid>/<role>" -> cands JSON array text
    std::vector<Req> log;
    int force_429 = 0;       // the next N requests answer 429
    int retry_after_s = 0;
    int turn_status = 200;
    std::string turn_body;
    bool drop_sessions = false; // GET answers 404 (session expired) once, then clears

    HttpResponse Handle(const std::string& url, const std::string& body) {
        std::lock_guard lk(mu);
        HttpResponse r;
        const std::string base = "https://worker.test";
        if (url.rfind(base, 0) != 0) {
            r.error = "unexpected host";
            return r;
        }
        const std::string path = url.substr(base.size());
        log.push_back({MsSince(t0), !body.empty(), path, body});
        if (force_429 > 0) {
            --force_429;
            r.status = 429;
            r.body = json{{"error", "rate_limited"}, {"message", "slow down"}, {"retry_after_s", retry_after_s}}.dump();
            return r;
        }
        if (path == "/v1/turn") {
            r.status = turn_status;
            r.body = turn_status == 200 ? turn_body
                                        : json{{"error", "turn_unavailable"}, {"message", "no"}, {"retry_after_s", 0}}.dump();
            return r;
        }
        const std::string pre = "/v1/s/";
        if (path.rfind(pre, 0) != 0) {
            r.status = 404;
            r.body = R"({"error":"not_found","message":"?","retry_after_s":0})";
            return r;
        }
        const std::string rest = path.substr(pre.size()); // sid/role
        const size_t slash = rest.find('/');
        const std::string sid = rest.substr(0, slash), role = rest.substr(slash + 1);
        if (sid.size() != 32 || (role != "host" && role != "join")) {
            r.status = 400;
            r.body = R"({"error":"bad_request","message":"?","retry_after_s":0})";
            return r;
        }
        if (!body.empty()) {
            const json j = json::parse(body, nullptr, false);
            if (!j.is_object() || !j.contains("cands") || !j["cands"].is_array()) {
                r.status = 400;
                r.body = R"({"error":"bad_request","message":"?","retry_after_s":0})";
                return r;
            }
            lists[sid + "/" + role] = j["cands"].dump();
        } else if (drop_sessions) {
            drop_sessions = false;
            lists.clear();
            r.status = 404;
            r.body = R"({"error":"not_found","message":"?","retry_after_s":0})";
            return r;
        }
        const auto other = lists.find(sid + "/" + (role == "host" ? "join" : "host"));
        if (other == lists.end())
            r.body = R"({"peer":null})";
        else
            r.body = R"({"peer":{"cands":)" + other->second + R"(,"age_s":1},"extra":"ignored"})";
        r.status = 200;
        return r;
    }

    std::vector<Req> Log() {
        std::lock_guard lk(mu);
        return log;
    }
};

class FakeHttp final : public HttpClient {
public:
    explicit FakeHttp(std::shared_ptr<FakeWorker> w) : w_(std::move(w)) {}
    HttpResponse Request(const std::string& url, const std::string& body, int timeout_ms) override {
        (void)timeout_ms;
        return w_->Handle(url, body);
    }

private:
    std::shared_ptr<FakeWorker> w_;
};

static WorkerSignalConfig Cfg(uint64_t nonce, bool joiner, const std::string& base = "https://worker.test/") {
    WorkerSignalConfig c;
    c.base_url = base;
    c.stun_server = "localhost:3478"; // never a real host name in tests
    c.nonce = nonce;
    c.joiner = joiner;
    return c;
}

// ------------------------------------------------------------------------------------------------ pure parts

static void TestSessionId() {
    // Independent vectors (Python: hmac.new(b"jstars-session-v1", struct.pack(">Q", n), hashlib.sha1).hexdigest()[:32])
    CHECK(SessionId(0x0123456789abcdefull) == "3602f7690d93ba17ddbe6048a61c1937", "sid vector 1: %s",
          SessionId(0x0123456789abcdefull).c_str());
    CHECK(SessionId(0) == "4c2c21aeb2b8f275fae61368f7037be4", "sid vector 0");
    CHECK(SessionId(~0ull) == "e434563d7ba7d94d70aca8f38df98678", "sid vector ff");
}

static void TestJson() {
    std::vector<Candidate> c;
    c.push_back({PathKind::Lan, NetAddress::V4(192, 168, 1, 20, 31400)});
    c.push_back({PathKind::Vpn, NetAddress::V4(100, 64, 0, 7, 31400)});
    c.push_back({PathKind::Ipv6, V6({0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}, 4000)});
    c.push_back({PathKind::Public, NetAddress::V4(203, 0, 113, 5, 1)});
    c.push_back({PathKind::Mapped, NetAddress::V4(203, 0, 113, 5, 65535)});
    c.push_back({PathKind::Reflexive, NetAddress::V4(198, 51, 100, 9, 50000)});
    c.push_back({PathKind::Relay, V6({0x26, 0x06, 0x47, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x0a, 0xbc, 0, 0x10}, 3478)});
    std::vector<Candidate> with_peer = c;
    with_peer.insert(with_peer.begin() + 2, Candidate{PathKind::Peer, NetAddress::V4(1, 2, 3, 4, 5)});

    const std::string js = CandidatesJson(with_peer);
    const json j = json::parse(js, nullptr, false);
    CHECK(j.is_object() && j["cands"].is_array() && j["cands"].size() == 7, "peer kind skipped: %s", js.c_str());
    if (j.is_object() && j["cands"].size() == 7) {
        CHECK(j["cands"][0]["k"] == "lan" && j["cands"][0]["ip"] == "192.168.1.20" && j["cands"][0]["port"] == 31400,
              "lan entry");
        CHECK(j["cands"][2]["k"] == "ipv6" && j["cands"][2]["ip"] == "2001:db8::1", "RFC 5952 text: %s",
              j["cands"][2]["ip"].dump().c_str());
        CHECK(j["cands"][4]["k"] == "router" && j["cands"][5]["k"] == "punch" && j["cands"][6]["k"] == "relay",
              "kind words");
        CHECK(j["cands"][6]["ip"] == "2606:4700::abc:10", "v6 text: %s", j["cands"][6]["ip"].dump().c_str());
    }
    bool has = false;
    std::vector<Candidate> back;
    CHECK(ParsePeerJson(R"({"peer":)" + js + "}", &has, &back) && has && SameCands(back, c), "round trip");
    // v4-mapped v6 is sent as IPv4
    {
        NetAddress m = V6({0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 10, 0, 0, 1}, 9);
        const std::string s = CandidatesJson({{PathKind::Lan, m}});
        CHECK(s.find("\"10.0.0.1\"") != std::string::npos, "v4-mapped as v4: %s", s.c_str());
        CHECK(CandidatesJson({{PathKind::Lan, NetAddress::V4(1, 2, 3, 4, 0)}}) == R"({"cands":[]})", "port 0 skipped");
    }
    {
        std::vector<Candidate> many(14, Candidate{PathKind::Lan, NetAddress::V4(10, 0, 0, 1, 1000)});
        const json m = json::parse(CandidatesJson(many), nullptr, false);
        CHECK(m["cands"].size() == 12, "at most 12 written");
    }
    has = true;
    CHECK(ParsePeerJson(R"({"peer":null})", &has, &back) && !has && back.empty(), "peer null");
    CHECK(ParsePeerJson(R"({"peer":{"cands":[],"age_s":3}})", &has, &back) && has && back.empty(), "empty list");
    CHECK(ParsePeerJson(R"({"peer":{"cands":[{"k":"lan","ip":"10.0.0.2","port":7,"x":1}],"age_s":3},"y":[]})", &has,
                        &back) &&
              back.size() == 1 && back[0].addr == NetAddress::V4(10, 0, 0, 2, 7),
          "unknown fields ignored");
    // rejects
    const char* bad[] = {
        R"({"peer":{"cands":[{"k":"lan","ip":"10.0.0.2","port":0}]}})",
        R"({"peer":{"cands":[{"k":"lan","ip":"10.0.0.2","port":65536}]}})",
        R"({"peer":{"cands":[{"k":"lan","ip":"10.0.0.2","port":-1}]}})",
        R"({"peer":{"cands":[{"k":"lan","ip":"10.0.0.2","port":"80"}]}})",
        R"({"peer":{"cands":[{"k":"lan","ip":"10.0.0.2","port":80.5}]}})",
        R"({"peer":{"cands":[{"k":"peer","ip":"10.0.0.2","port":80}]}})",
        R"({"peer":{"cands":[{"k":"LAN","ip":"10.0.0.2","port":80}]}})",
        R"({"peer":{"cands":[{"k":"lan","ip":"10.0.0.256","port":80}]}})",
        R"({"peer":{"cands":[{"k":"lan","ip":"2001:db8:::1","port":80}]}})",
        R"({"peer":{"cands":[{"k":"lan","ip":"host.example","port":80}]}})",
        R"({"peer":{"cands":[{"k":"lan","port":80}]}})",
        R"({"peer":{"cands":[7]}})",
        R"({"peer":{"cands":{}}})",
        R"({"peer":{}})",
        R"({"peer":5})",
        R"({"nopeer":null})",
        R"([1,2])",
        "{",
        "",
        "garbage \x01\xff",
    };
    for (const char* b : bad)
        CHECK(!ParsePeerJson(b, &has, &back), "rejected: %s", b);
    {
        std::string t = R"({"peer":{"cands":[)";
        for (int i = 0; i < 13; ++i)
            t += std::string(i ? "," : "") + R"({"k":"lan","ip":"10.0.0.1","port":1})";
        t += "]}}";
        CHECK(!ParsePeerJson(t, &has, &back), "13 candidates rejected");
    }

    // TURN answer as the Worker relays Cloudflare's iceServers.
    const std::string turn = R"({"username":"g0e8a1b2c3","credential":"c2VjcmV0","ttl_s":14400,"urls":[
        "stun:stun.cloudflare.com:3478",
        "turn:turn.cloudflare.com:3478?transport=udp",
        "turn:turn.cloudflare.com:3478?transport=tcp",
        "turns:turn.cloudflare.com:5349?transport=tcp",
        "turn:turn.cloudflare.com:53?transport=udp",
        "turn:turn.cloudflare.com:80?transport=tcp",
        "turns:turn.cloudflare.com:443?transport=tcp",
        42],"future":true})";
    std::string user, cred;
    std::vector<std::string> urls;
    CHECK(ParseTurnJson(turn, &user, &cred, &urls), "turn parse");
    CHECK(user == "g0e8a1b2c3" && cred == "c2VjcmV0", "turn creds");
    CHECK(urls.size() == 2 && urls[0] == "turn:turn.cloudflare.com:3478?transport=udp" &&
              urls[1] == "turn:turn.cloudflare.com:53?transport=udp",
          "udp urls only (%zu)", urls.size());
    CHECK(!ParseTurnJson(R"({"username":"a","urls":[]})", &user, &cred, &urls), "turn missing credential");
    CHECK(!ParseTurnJson(R"({"username":"a","credential":"b","urls":"turn:x"})", &user, &cred, &urls), "turn urls type");
    CHECK(!ParseTurnJson("<html>", &user, &cred, &urls), "turn garbage");
}

static void TestSplit() {
    std::string h;
    uint16_t p = 0;
    CHECK(SplitHostPort("[2001:db8::1]:3478", &h, &p, 1) && h == "2001:db8::1" && p == 3478, "bracket v6");
    CHECK(SplitHostPort("[2001:db8::1]", &h, &p, 19302) && h == "2001:db8::1" && p == 19302, "bracket v6 no port");
    CHECK(SplitHostPort("2001:db8::1", &h, &p, 7) && h == "2001:db8::1" && p == 7, "bare v6");
    CHECK(SplitHostPort("stun.example:19302", &h, &p, 3478) && h == "stun.example" && p == 19302, "host:port");
    CHECK(SplitHostPort("turn:turn.example.com:3478?transport=udp", &h, &p, 1) && h == "turn.example.com" && p == 3478,
          "turn url");
    CHECK(SplitHostPort("turn:[2001:db8::2]:5000?transport=udp", &h, &p, 1) && h == "2001:db8::2" && p == 5000,
          "turn url v6");
    CHECK(SplitHostPort("stun:stun.example", &h, &p, 3478) && h == "stun.example" && p == 3478, "stun url no port");
    CHECK(SplitHostPort("stun.example", &h, &p, 3478) && h == "stun.example" && p == 3478, "no port");
    CHECK(SplitHostPort("10.0.0.1:1", &h, &p, 3478) && h == "10.0.0.1" && p == 1, "v4 port 1");
    const char* bad[] = {"", ":3478", "host:", "host:0", "host:65536", "host:12a", "[2001:db8::1", "[2001:db8::1]x",
                         "[]:1", "a b:1", "host:999999"};
    for (const char* b : bad)
        CHECK(!SplitHostPort(b, &h, &p, 3478), "split rejects '%s'", b);
}

static void TestResolve() {
    const auto r = Resolve("localhost", 3478);
    CHECK(!r.empty(), "localhost resolves");
    bool seen_v6 = false, order_ok = true, loop_ok = true;
    for (const auto& a : r) {
        if (a.v6)
            seen_v6 = true;
        else if (seen_v6)
            order_ok = false;
        if (a.port != 3478)
            loop_ok = false;
    }
    CHECK(order_ok && loop_ok, "IPv4 first, port set");
    for (size_t i = 0; i < r.size(); ++i)
        for (size_t k = i + 1; k < r.size(); ++k)
            CHECK(!(r[i] == r[k]), "no duplicates");
    const auto lit = Resolve("127.0.0.1", 9);
    CHECK(lit.size() == 1 && lit[0] == NetAddress::Loopback4(9), "literal");
    CHECK(Resolve("", 1).empty(), "empty host");
}

// ------------------------------------------------------------------------------------------------ worker signal

static void TestExchange() {
    auto w = std::make_shared<FakeWorker>();
    const uint64_t nonce = 0x1122334455667788ull;
    auto host = Internal::MakeWorkerSignalScaled(Cfg(nonce, false), std::make_unique<FakeHttp>(w), 10);
    auto join = Internal::MakeWorkerSignalScaled(Cfg(nonce, true), std::make_unique<FakeHttp>(w), 10);
    std::vector<NetAddress> stun;
    CHECK(WaitFor([&] { return host->TakeStun(&stun) != 0; }, 2000) && host->TakeStun(&stun) == 1 && !stun.empty() &&
              stun[0].port == 3478,
          "stun resolved");

    const std::vector<Candidate> a = {{PathKind::Lan, NetAddress::V4(192, 168, 0, 2, 31400)},
                                      {PathKind::Ipv6, V6({0x20, 0x01, 0x0d, 0xb8, 1}, 31400)}};
    const std::vector<Candidate> b = {{PathKind::Reflexive, NetAddress::V4(198, 51, 100, 4, 60000)}};
    host->Publish(a);
    join->Publish(b);
    std::vector<Candidate> got;
    CHECK(WaitFor([&] { return join->TakePeer(&got); }, 1500) && SameCands(got, a), "join sees host list");
    CHECK(WaitFor([&] { return host->TakePeer(&got); }, 1500) && SameCands(got, b), "host sees join list");
    SleepMs(60);
    CHECK(!join->TakePeer(&got) && !host->TakePeer(&got), "no change -> nothing new");
    CHECK(host->State() == "ok" && join->State() == "ok", "state ok: %s / %s", host->State().c_str(),
          join->State().c_str());
    std::vector<Candidate> a2 = a;
    a2.push_back({PathKind::Mapped, NetAddress::V4(203, 0, 113, 1, 31400)});
    host->Publish(a2);
    CHECK(WaitFor([&] { return join->TakePeer(&got); }, 1500) && SameCands(got, a2), "join sees grown list");

    // paths
    const std::string sid = SessionId(nonce);
    bool host_post = false, join_get = false, other = false;
    for (const auto& r : w->Log()) {
        if (r.path == "/v1/s/" + sid + "/host" && r.post)
            host_post = true;
        else if (r.path == "/v1/s/" + sid + "/join" && !r.post)
            join_get = true;
        else if (r.path != "/v1/s/" + sid + "/host" && r.path != "/v1/s/" + sid + "/join")
            other = true;
    }
    CHECK(host_post && join_get && !other, "request paths (trailing slash of base_url dropped)");

    // Session expired on the Worker: the next GET 404s and the list is posted again.
    {
        std::lock_guard lk(w->mu);
        w->drop_sessions = true;
    }
    CHECK(WaitFor(
              [&] {
                  std::lock_guard lk(w->mu);
                  return w->lists.count(sid + "/host") && w->lists.count(sid + "/join");
              },
              1500),
          "re-published after 404");
}

static void TestCadence() {
    CHECK(Internal::PollIntervalMs(0) == 1000 && Internal::PollIntervalMs(59'999) == 1000, "cadence 1 s");
    CHECK(Internal::PollIntervalMs(60'000) == 3000 && Internal::PollIntervalMs(599'999) == 3000, "cadence 3 s");
    CHECK(Internal::PollIntervalMs(600'000) == 10'000 && Internal::PollIntervalMs(3'600'000) == 10'000, "cadence 10 s");

    // 10 ms per "second": 1 min = 600 ms; GETs every 10 ms, then every 30 ms.
    auto w = std::make_shared<FakeWorker>();
    const auto t0 = Clock::now();
    {
        std::lock_guard lk(w->mu);
        w->t0 = t0;
    }
    auto s = Internal::MakeWorkerSignalScaled(Cfg(5, false), std::make_unique<FakeHttp>(w), 10);
    SleepMs(100);
    CHECK(w->Log().empty(), "no request before the first Publish");
    s->Publish({{PathKind::Lan, NetAddress::V4(10, 0, 0, 1, 1)}});
    SleepMs(1200);
    s.reset();
    int early = 0, late = 0;
    int64_t post_t = -1, first_get = -1;
    for (const auto& r : w->Log()) {
        if (r.post) {
            if (post_t < 0)
                post_t = r.t_ms;
            continue;
        }
        if (first_get < 0)
            first_get = r.t_ms;
        if (r.t_ms >= 150 && r.t_ms < 550)
            ++early;
        if (r.t_ms >= 800 && r.t_ms < 1200)
            ++late;
    }
    CHECK(post_t >= 100, "post after publish");
    CHECK(first_get >= post_t + 8, "the POST answer counts as a poll (%lld -> %lld)", (long long)post_t,
          (long long)first_get);
    // expected ~40 (10 ms; ~25 with a 15.6 ms timer) and ~13
    CHECK(early >= 15 && early <= 45, "first minute: %d polls in 4 scaled s... (40 s)", early);
    CHECK(late >= 5 && late <= 18, "after a minute: %d polls in 40 scaled s", late);
    CHECK(early > late + late / 2, "slower after the first minute (%d vs %d)", early, late);
}

static void Test429() {
    auto w = std::make_shared<FakeWorker>();
    {
        std::lock_guard lk(w->mu);
        w->force_429 = 1;
        w->retry_after_s = 40; // 400 ms at 10 ms per second
    }
    auto s = Internal::MakeWorkerSignalScaled(Cfg(6, true), std::make_unique<FakeHttp>(w), 10);
    s->Publish({{PathKind::Lan, NetAddress::V4(10, 0, 0, 1, 1)}});
    CHECK(WaitFor([&] { return s->State() == "busy"; }, 1000), "busy after 429: %s", s->State().c_str());
    CHECK(WaitFor([&] { return s->State() == "ok"; }, 1500), "ok after the wait");
    const auto log = w->Log();
    CHECK(log.size() >= 2 && log[0].post && log[1].post, "the POST is retried");
    if (log.size() >= 2)
        CHECK(log[1].t_ms - log[0].t_ms >= 380, "retry_after_s honoured: %lld ms", (long long)(log[1].t_ms - log[0].t_ms));
}

static void TestTurn() {
    { // success, resolving "localhost"
        auto w = std::make_shared<FakeWorker>();
        w->turn_body = R"({"username":"u1","credential":"c1","ttl_s":14400,"urls":[
            "turn:localhost:3478?transport=udp","turn:localhost:3478?transport=tcp","turns:localhost:5349?transport=tcp",
            "turn:127.0.0.1:53?transport=udp","stun:localhost:3478"]})";
        auto s = Internal::MakeWorkerSignalScaled(Cfg(7, true), std::make_unique<FakeHttp>(w), 10);
        TurnCreds tc;
        CHECK(s->TakeTurn(&tc) == -1, "no request -> -1");
        s->RequestTurn();
        CHECK(WaitFor([&] { return s->TakeTurn(&tc) != 0; }, 2000) && s->TakeTurn(&tc) == 1, "turn ok");
        CHECK(tc.username == "u1" && tc.credential == "c1", "turn creds");
        CHECK(!tc.servers.empty() && tc.servers[0] == NetAddress::Loopback4(3478), "best first (localhost v4)");
        bool has53 = false, bad_port = false, order = true, seen6 = false;
        for (const auto& a : tc.servers) {
            has53 |= a == NetAddress::Loopback4(53);
            bad_port |= a.port == 5349;
            if (a.v6)
                seen6 = true;
            else if (seen6)
                order = false;
        }
        CHECK(has53 && !bad_port && order, "udp servers only, IPv4 first (%zu)", tc.servers.size());
        const auto log = w->Log();
        CHECK(log.size() == 1 && log[0].path == "/v1/turn", "one turn POST");
        if (!log.empty()) {
            const json j = json::parse(log[0].body, nullptr, false);
            CHECK(j.is_object() && j["sid"] == SessionId(7) && j["role"] == "join", "turn body: %s",
                  log[0].body.c_str());
        }
        s->RequestTurn(); // once only
        SleepMs(30);
        CHECK(w->Log().size() == 1, "asked once");
    }
    { // 503 turn_unavailable
        auto w = std::make_shared<FakeWorker>();
        w->turn_status = 503;
        auto s = Internal::MakeWorkerSignalScaled(Cfg(8, false), std::make_unique<FakeHttp>(w), 10);
        s->RequestTurn();
        TurnCreds tc;
        CHECK(WaitFor([&] { return s->TakeTurn(&tc) != 0; }, 2000) && s->TakeTurn(&tc) == -1, "turn 503 -> -1");
    }
}

static void TestNotSet() {
    auto w = std::make_shared<FakeWorker>();
    WorkerSignalConfig c = Cfg(9, false, "");
    const auto t0 = Clock::now();
    auto s = MakeWorkerSignal(c, std::make_unique<FakeHttp>(w));
    CHECK(s->State() == "not set", "state not set");
    std::vector<NetAddress> stun;
    CHECK(s->TakeStun(&stun) == -1, "stun -1");
    s->Publish({{PathKind::Lan, NetAddress::V4(10, 0, 0, 1, 1)}});
    s->RequestTurn();
    TurnCreds tc;
    CHECK(s->TakeTurn(&tc) == -1, "turn -1");
    std::vector<Candidate> got;
    CHECK(!s->TakePeer(&got), "no peer");
    s.reset();
    CHECK(w->Log().empty(), "no requests");
    CHECK(MsSince(t0) < 100, "immediate");
}

static void TestFastStop() {
    auto w = std::make_shared<FakeWorker>();
    auto s = MakeWorkerSignal(Cfg(10, false), std::make_unique<FakeHttp>(w)); // real cadence (1 s)
    s->Publish({{PathKind::Lan, NetAddress::V4(10, 0, 0, 1, 1)}});
    WaitFor([&] { return !w->Log().empty(); }, 1000);
    SleepMs(20);
    const auto t0 = Clock::now();
    s.reset();
    CHECK(MsSince(t0) < 150, "destructor is fast (%lld ms)", (long long)MsSince(t0));
}

// ------------------------------------------------------------------------------------------------ WinHTTP

#ifdef _WIN32
struct TinyServer {
    SOCKET ls = INVALID_SOCKET;
    uint16_t port = 0;
    std::atomic<bool> stop{false};
    std::thread th;
    std::vector<SOCKET> held; // connections never answered (/slow)
    std::string last_method, last_body, last_ctype;
    std::mutex mu;

    bool Start() {
        ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(ls, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || listen(ls, 8) != 0)
            return false;
        int len = sizeof(a);
        getsockname(ls, reinterpret_cast<sockaddr*>(&a), &len);
        port = ntohs(a.sin_port);
        th = std::thread([this] { Loop(); });
        return true;
    }
    void Stop() {
        stop = true;
        if (th.joinable())
            th.join();
        for (SOCKET s : held)
            closesocket(s);
        closesocket(ls);
    }
    void Loop() {
        while (!stop) {
            fd_set fs;
            FD_ZERO(&fs);
            FD_SET(ls, &fs);
            timeval tv{0, 20000};
            if (select(0, &fs, nullptr, nullptr, &tv) <= 0)
                continue;
            SOCKET c = accept(ls, nullptr, nullptr);
            if (c == INVALID_SOCKET)
                continue;
            Serve(c);
        }
    }
    void Serve(SOCKET c) {
        std::string req;
        char buf[4096];
        size_t hdr_end = std::string::npos;
        size_t want = 0;
        for (;;) {
            fd_set fs;
            FD_ZERO(&fs);
            FD_SET(c, &fs);
            timeval tv{2, 0};
            if (select(0, &fs, nullptr, nullptr, &tv) <= 0)
                break;
            const int n = recv(c, buf, sizeof(buf), 0);
            if (n <= 0)
                break;
            req.append(buf, size_t(n));
            if (hdr_end == std::string::npos) {
                hdr_end = req.find("\r\n\r\n");
                if (hdr_end != std::string::npos) {
                    std::string lower = req.substr(0, hdr_end);
                    for (char& ch : lower)
                        ch = char(tolower(static_cast<unsigned char>(ch)));
                    const size_t cl = lower.find("content-length:");
                    want = cl == std::string::npos ? 0 : size_t(std::atoi(lower.c_str() + cl + 15));
                    const size_t ct = lower.find("content-type:");
                    std::lock_guard lk(mu);
                    last_ctype = ct == std::string::npos ? "" : lower.substr(ct + 13, lower.find("\r\n", ct) - ct - 13);
                }
            }
            if (hdr_end != std::string::npos && req.size() >= hdr_end + 4 + want)
                break;
        }
        if (hdr_end == std::string::npos) {
            closesocket(c);
            return;
        }
        const std::string line = req.substr(0, req.find("\r\n"));
        const std::string method = line.substr(0, line.find(' '));
        const size_t p0 = line.find(' ') + 1;
        const std::string path = line.substr(p0, line.find(' ', p0) - p0);
        {
            std::lock_guard lk(mu);
            last_method = method;
            last_body = req.substr(hdr_end + 4);
        }
        int status = 200;
        std::string body;
        if (path == "/hello") {
            body = R"({"v":1})";
        } else if (path == "/echo") {
            status = 201;
            body = req.substr(hdr_end + 4);
        } else if (path == "/missing") {
            status = 404;
            body = R"({"error":"not_found"})";
        } else if (path == "/big") {
            body.assign(70000, 'x');
        } else {
            held.push_back(c); // never answered
            return;
        }
        const std::string head = "HTTP/1.1 " + std::to_string(status) + " X\r\nContent-Type: application/json\r\n" +
                                 "Content-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n";
        const std::string all = head + body;
        send(c, all.data(), int(all.size()), 0);
        shutdown(c, SD_SEND);
        closesocket(c);
    }
};

static void TestWinHttp() {
    TinyServer srv;
    CHECK(srv.Start(), "server up");
    auto http = MakeSystemHttpClient();
    CHECK(http != nullptr, "client");
    if (!http) {
        srv.Stop();
        return;
    }
    const std::string base = "http://127.0.0.1:" + std::to_string(srv.port);
    HttpResponse r = http->Request(base + "/hello", "", 2000);
    CHECK(r.status == 200 && r.body == R"({"v":1})", "GET: %d '%s' %s", r.status, r.body.c_str(), r.error.c_str());
    {
        std::lock_guard lk(srv.mu);
        CHECK(srv.last_method == "GET", "method GET");
    }
    r = http->Request(base + "/echo", R"({"a":1})", 2000);
    CHECK(r.status == 201 && r.body == R"({"a":1})", "POST: %d '%s' %s", r.status, r.body.c_str(), r.error.c_str());
    {
        std::lock_guard lk(srv.mu);
        CHECK(srv.last_method == "POST" && srv.last_body == R"({"a":1})", "server saw POST body");
        CHECK(srv.last_ctype.find("application/json") != std::string::npos, "content type: %s",
              srv.last_ctype.c_str());
    }
    // "localhost" may try ::1 first (the server is IPv4 only; Windows takes ~2 s to give up on a closed port).
    r = http->Request("http://localhost:" + std::to_string(srv.port) + "/missing", "", 5000);
    CHECK(r.status == 404 && r.body.find("not_found") != std::string::npos, "404 with body (localhost): %d %s",
          r.status, r.error.c_str());
    r = http->Request(base + "/big", "", 2000);
    CHECK(r.status == 0 && r.error == "answer too big", "64 KB cap: %d %s", r.status, r.error.c_str());
    auto t0 = Clock::now();
    r = http->Request(base + "/slow", "", 300);
    const int64_t took = MsSince(t0);
    CHECK(r.status == 0 && r.error == "timed out" && took >= 250 && took < 800, "timeout: %s after %lld ms", r.error.c_str(),
          (long long)took);
    // Plain http to anything but loopback is refused before any traffic.
    r = http->Request("http://worker.example/v1/hello", "", 1000);
    CHECK(r.status == 0 && r.error == "not https", "http refused: %s", r.error.c_str());
    r = http->Request("ftp://127.0.0.1/x", "", 1000);
    CHECK(r.status == 0 && !r.error.empty(), "other scheme refused");

    // A Worker signal blocked on a request that never answers stops fast (the request is cancelled).
    {
        WorkerSignalConfig c = Cfg(11, false, base + "/never");
        auto s = MakeWorkerSignal(c, MakeSystemHttpClient());
        s->Publish({{PathKind::Lan, NetAddress::V4(10, 0, 0, 1, 1)}});
        SleepMs(200);
        t0 = Clock::now();
        s.reset();
        CHECK(MsSince(t0) < 500, "cancel in-flight request: %lld ms", (long long)MsSince(t0));
    }
    srv.Stop();
}
#endif

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    TestSessionId();
    TestJson(); // before any WSAStartup: the IP text helpers must not need it
    TestSplit();
    TestResolve();
    TestExchange();
    TestCadence();
    Test429();
    TestTurn();
    TestNotSet();
    TestFastStop();
#ifdef _WIN32
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    TestWinHttp();
    WSACleanup();
#else
    CHECK(MakeSystemHttpClient() == nullptr, "no system client off Windows");
#endif
    return Check::Finish("traversal_signal_test");
}
