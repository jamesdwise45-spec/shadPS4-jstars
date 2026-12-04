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
        std::string proof; // the x-jstars-proof header ("" = none)
    };
    std::mutex mu;
    Clock::time_point t0 = Clock::now();
    std::map<std::string, std::string> lists; // "<sid>/<role>" -> cands JSON array text
    std::map<std::string, bool> byes;         // "<sid>/<role>" said bye
    std::map<std::string, bool> linked;       // "<sid>" linked
    std::vector<Req> log;
    int force_n = 0;        // the next N requests (-1: all) answer force_status / force_body
    int force_status = 0;
    std::string force_body;
    int age_s = 1;
    int turn_status = 200;
    std::string turn_body;
    int turn_busy_n = 0;        // the next N /v1/turn answer 503 busy, retry_after_s 5 (API v1.3)
    bool drop_sessions = false; // GET answers 404 (session expired) once, then clears

    void Force(int n, int status, std::string body) {
        std::lock_guard lk(mu);
        force_n = n;
        force_status = status;
        force_body = std::move(body);
    }

    HttpResponse Handle(const std::string& url, const std::string& body, const std::string& proof = {}) {
        std::lock_guard lk(mu);
        HttpResponse r;
        const std::string base = "https://worker.test";
        if (url.rfind(base, 0) != 0) {
            r.error = "unexpected host";
            return r;
        }
        const std::string path = url.substr(base.size());
        log.push_back({MsSince(t0), !body.empty(), path, body, proof});
        if (force_n != 0) {
            if (force_n > 0)
                --force_n;
            r.status = force_status;
            r.body = force_body;
            return r;
        }
        if (path == "/v1/turn") {
            if (turn_busy_n > 0) {
                --turn_busy_n;
                r.status = 503;
                r.body = R"({"error":"busy","message":"x","retry_after_s":5})";
                return r;
            }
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
        std::string rest = path.substr(pre.size()); // sid/role[/action]
        const size_t slash = rest.find('/');
        const std::string sid = rest.substr(0, slash);
        rest = slash == std::string::npos ? "" : rest.substr(slash + 1);
        const size_t slash2 = rest.find('/');
        const std::string role = rest.substr(0, slash2);
        const std::string action = slash2 == std::string::npos ? "" : rest.substr(slash2 + 1);
        if (sid.size() != 32 || (role != "host" && role != "join") ||
            (!action.empty() && action != "bye" && action != "linked") || (!action.empty() && body.empty())) {
            r.status = 400;
            r.body = R"({"error":"bad_request","message":"?","retry_after_s":0})";
            return r;
        }
        if (action == "bye") {
            byes[sid + "/" + role] = true;
            r.status = 200;
            r.body = "{}";
            return r;
        }
        if (action == "linked") {
            linked[sid] = true;
            r.status = 200;
            r.body = "{}";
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
        const std::string other_key = sid + "/" + (role == "host" ? "join" : "host");
        const auto other = lists.find(other_key);
        const bool bye = byes.count(other_key) != 0;
        const std::string lk_text = linked.count(sid) ? "true" : "false";
        if (other == lists.end() && !bye)
            r.body = R"({"peer":null,"linked":)" + lk_text + "}";
        else if (other == lists.end())
            r.body = R"({"peer":{"bye":true,"age_s":)" + std::to_string(age_s) + R"(},"linked":)" + lk_text + "}";
        else
            r.body = R"({"peer":{"bye":)" + std::string(bye ? "true" : "false") + R"(,"cands":)" + other->second +
                     R"(,"age_s":)" + std::to_string(age_s) + R"(},"linked":)" + lk_text + R"(,"extra":"ignored"})";
        r.status = 200;
        return r;
    }

    std::vector<Req> Log() {
        std::lock_guard lk(mu);
        return log;
    }
    size_t Count() {
        std::lock_guard lk(mu);
        return log.size();
    }
};

class FakeHttp final : public HttpClient {
public:
    explicit FakeHttp(std::shared_ptr<FakeWorker> w) : w_(std::move(w)) {}
    HttpResponse Request(const std::string& url, const std::string& body, int timeout_ms,
                         const std::string& proof) override {
        (void)timeout_ms;
        return w_->Handle(url, body, proof);
    }

private:
    std::shared_ptr<FakeWorker> w_;
};

static WorkerSignalConfig Cfg(uint64_t nonce, bool joiner, const std::string& base = "https://worker.test/",
                              const std::string& token = "") {
    WorkerSignalConfig c;
    c.token = token;
    c.lobby = !token.empty(); // member tokens exist only in lobby sessions
    c.base_url = base;
    c.stun_server = "localhost:3478"; // never a real host name in tests
    c.nonce = nonce;
    c.joiner = joiner;
    return c;
}

static WorkerSignalConfig LobbyCfg(uint64_t nonce, bool joiner, const std::string& key) {
    WorkerSignalConfig c = Cfg(nonce, joiner);
    c.lobby = true;
    c.key = key;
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
    // Always the same number of checks: a wrong shape fails these too instead of skipping them.
    const bool shape = j.is_object() && j["cands"].is_array() && j["cands"].size() == 7;
    const json none = json::object();
    const json& c0 = shape ? j["cands"][0] : none;
    const json& c2 = shape ? j["cands"][2] : none;
    const json& c4 = shape ? j["cands"][4] : none;
    const json& c5 = shape ? j["cands"][5] : none;
    const json& c6 = shape ? j["cands"][6] : none;
    CHECK(shape && c0["k"] == "lan" && c0["ip"] == "192.168.1.20" && c0["port"] == 31400, "lan entry");
    CHECK(shape && c2["k"] == "ipv6" && c2["ip"] == "2001:db8::1", "RFC 5952 text: %s", c2.dump().c_str());
    CHECK(shape && c4["k"] == "router" && c5["k"] == "punch" && c6["k"] == "relay", "kind words");
    CHECK(shape && c6["ip"] == "2606:4700::abc:10", "v6 text: %s", c6.dump().c_str());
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
    CHECK(ParsePeerJson(R"({"peer":{"bye":true,"age_s":3},"linked":false})", &has, &back) && has && back.empty(),
          "bye without a list");
    CHECK(!ParsePeerJson(R"({"peer":{"bye":false,"age_s":3}})", &has, &back), "no list and no bye rejected");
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
    bool unique = true;
    for (size_t i = 0; i < r.size(); ++i)
        for (size_t k = i + 1; k < r.size(); ++k)
            unique = unique && !(r[i] == r[k]);
    CHECK(unique, "no duplicates");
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
    // 400 ms at 10 ms per second
    w->Force(1, 429, R"({"error":"rate_limited","message":"slow down","retry_after_s":40})");
    auto s = Internal::MakeWorkerSignalScaled(Cfg(6, true), std::make_unique<FakeHttp>(w), 10);
    s->Publish({{PathKind::Lan, NetAddress::V4(10, 0, 0, 1, 1)}});
    CHECK(WaitFor([&] { return s->State() == "busy"; }, 1000), "busy after 429: %s", s->State().c_str());
    CHECK(WaitFor([&] { return s->State() == "ok"; }, 1500), "ok after the wait");
    const auto log = w->Log();
    CHECK(log.size() >= 2 && log[0].post && log[1].post, "the POST is retried");
    const long long gap = log.size() >= 2 ? (long long)(log[1].t_ms - log[0].t_ms) : -1;
    CHECK(gap >= 380, "retry_after_s honoured: %lld ms", gap);
}

static void TestTurn() {
    { // success, resolving "localhost"
        auto w = std::make_shared<FakeWorker>();
        w->turn_body = R"({"username":"u1","credential":"c1","ttl_s":14400,"urls":[
            "turn:localhost:3478?transport=udp","turn:localhost:3478?transport=tcp","turns:localhost:5349?transport=tcp",
            "turn:127.0.0.1:53?transport=udp","stun:localhost:3478"]})";
        auto s = Internal::MakeWorkerSignalScaled(LobbyCfg(7, true, "00112233445566778899aabbccddeeff"),
                                                  std::make_unique<FakeHttp>(w), 10);
        TurnCreds tc;
        CHECK(s->TakeTurn(&tc) == -1, "no request -> -1");
        s->RequestTurn();
        CHECK(WaitFor([&] { return s->TakeTurn(&tc) != 0; }, 2000) && s->TakeTurn(&tc) == 1, "turn ok");
        CHECK(tc.username == "u1" && tc.credential == "c1" && tc.ttl_s == 14400, "turn creds");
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
            // API v1.3: the role key, never the nonce; no empty token
            CHECK(j.is_object() && j["sid"] == SessionId(7) && j["role"] == "join" &&
                      j["key"] == "00112233445566778899aabbccddeeff" && !j.contains("token") && !j.contains("nonce"),
                  "turn body: %s", log[0].body.c_str());
        }
        s->RequestTurn(); // once only
        SleepMs(30);
        CHECK(w->Log().size() == 1, "asked once");
    }
    { // 503 turn_unavailable
        auto w = std::make_shared<FakeWorker>();
        w->turn_status = 503;
        auto s = Internal::MakeWorkerSignalScaled(LobbyCfg(8, false, "00112233445566778899aabbccddeeff"),
                                                  std::make_unique<FakeHttp>(w), 10);
        s->RequestTurn();
        TurnCreds tc;
        CHECK(WaitFor([&] { return s->TakeTurn(&tc) != 0; }, 2000) && s->TakeTurn(&tc) == -1, "turn 503 -> -1");
        CHECK(w->Log().size() == 1, "turn_unavailable is not retried");
        CHECK(s->State() != "unavailable", "turn_unavailable is not a server-wide state: %s", s->State().c_str());
    }
    { // API v1.3: a join-code session gets no relay; nothing is asked
        auto w = std::make_shared<FakeWorker>();
        w->turn_body = R"({"username":"u","credential":"c","ttl_s":1200,"urls":["turn:127.0.0.1:3478?transport=udp"]})";
        auto s = Internal::MakeWorkerSignalScaled(Cfg(10, true), std::make_unique<FakeHttp>(w), 10);
        s->RequestTurn();
        TurnCreds tc;
        CHECK(s->TakeTurn(&tc) == -1, "join code: turn -1 at once");
        s->RenewTurn();
        CHECK(s->TakeTurn(&tc) == -1, "join code: no renewal either");
        SleepMs(50);
        CHECK(w->Log().empty(), "join code: no /v1/turn request");
    }
    { // API v1.3: 503 busy (retry_after_s 5) is waited out, then asked again
        auto w = std::make_shared<FakeWorker>();
        w->turn_body = R"({"username":"u","credential":"c","ttl_s":1200,"urls":["turn:127.0.0.1:3478?transport=udp"]})";
        w->turn_busy_n = 1;
        auto s = Internal::MakeWorkerSignalScaled(LobbyCfg(13, true, "00112233445566778899aabbccddeeff"),
                                                  std::make_unique<FakeHttp>(w), 10);
        s->RequestTurn();
        TurnCreds tc;
        CHECK(WaitFor([&] { return s->TakeTurn(&tc) != 0; }, 2000) && s->TakeTurn(&tc) == 1 && tc.ttl_s == 1200,
              "turn after busy");
        const auto log = w->Log();
        CHECK(log.size() == 2 && log[1].t_ms - log[0].t_ms >= 45, "busy waited %d (%zu)",
              log.size() == 2 ? int(log[1].t_ms - log[0].t_ms) : -1, log.size());
    }
    { // API v1.3: renewal while linked (the relay path still in use), none after bye
        auto w = std::make_shared<FakeWorker>();
        w->turn_body = R"({"username":"u","credential":"c","ttl_s":1200,"urls":["turn:127.0.0.1:3478?transport=udp"]})";
        auto s = Internal::MakeWorkerSignalScaled(LobbyCfg(14, true, "00112233445566778899aabbccddeeff"),
                                                  std::make_unique<FakeHttp>(w), 10);
        s->Publish({{PathKind::Lan, NetAddress::V4(10, 0, 0, 1, 1)}});
        s->RequestTurn();
        TurnCreds tc;
        CHECK(WaitFor([&] { return s->TakeTurn(&tc) != 0; }, 2000) && s->TakeTurn(&tc) == 1, "first creds");
        s->Linked();
        CHECK(WaitFor([&] { return s->State() == "linked"; }, 1000), "linked");
        w->turn_body = R"({"username":"u2","credential":"c2","ttl_s":1200,"urls":["turn:127.0.0.1:3478?transport=udp"]})";
        s->RenewTurn();
        CHECK(s->TakeTurn(&tc) == 0 || tc.username == "u2", "renewal pending");
        CHECK(WaitFor([&] { return s->TakeTurn(&tc) == 1 && tc.username == "u2"; }, 2000), "renewed after linked");
        size_t turns = 0, others_after = 0;
        bool after_link = false;
        for (const auto& r : w->Log()) {
            if (r.path.find("/linked") != std::string::npos)
                after_link = true;
            else if (r.path == "/v1/turn")
                ++turns;
            else if (after_link)
                ++others_after;
        }
        CHECK(turns == 2 && others_after == 0, "two turn asks, no polling after linked (%zu, %zu)", turns, others_after);
        auto s2 = Internal::MakeWorkerSignalScaled(LobbyCfg(15, true, "00112233445566778899aabbccddeeff"),
                                                   std::make_unique<FakeHttp>(w), 10);
        s2->Bye();
        SleepMs(30);
        s2->RenewTurn();
        CHECK(s2->TakeTurn(&tc) == -1, "no renewal after bye");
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

// ------------------------------------------------------------------------------------------------ API v1.2

static void TestUrl() {
    std::string h, path;
    uint16_t port = 0;
    bool https = false;
    CHECK(ParseSignalUrl("https://jstars-meet.example.workers.dev", &h, &port, &https, &path) &&
              h == "jstars-meet.example.workers.dev" && port == 443 && https && path.empty(),
          "plain https");
    CHECK(ParseSignalUrl("https://[::1]:8787/path", &h, &port, &https, &path) && h == "::1" && port == 8787 && https &&
              path == "/path",
          "v6 literal with port and path");
    CHECK(ParseSignalUrl("HTTPS://Worker.Example.COM/", &h, &port, &https, &path) && h == "worker.example.com" &&
              port == 443 && path.empty(),
          "uppercase scheme and host accepted, lower-cased");
    CHECK(ParseSignalUrl("http://127.0.0.1:8787", &h, &port, &https, &path) && h == "127.0.0.1" && port == 8787 &&
              !https,
          "http loopback v4");
    CHECK(ParseSignalUrl("http://localhost", &h, &port, &https, &path) && h == "localhost" && port == 80, "http localhost");
    CHECK(ParseSignalUrl("HTTP://[::1]:1/a/b-c_d~e.f/", &h, &port, &https, &path) && h == "::1" && port == 1 &&
              path == "/a/b-c_d~e.f",
          "http [::1] with path, trailing slash dropped");
    const char* bad[] = {
        "http://127.0.0.1.evil.example", "https://user@host", "https://user:pw@host", "https://host?x", "https://host/?x",
        "https://host#f", "http://example.com", "http://localhost.", "http://127.0.0.1./", "http://[::2]/",
        "https://host.", "https://host./x", "https://.host", "https://a..b", "https://host_x", "https://", "https:///x",
        "https://:443", "https://host:", "https://host:0", "https://host:65536", "https://host:44a", "https://ho st",
        " https://host", "https://host ", "https://host\t", "ftp://host", "host.example", "//host", "https://[::1",
        "https://[1.2.3.4]", "https://[::1]x", "https://host/../x", "https://host/a//b", "https://host/a%2f",
        "https://host\\x", "https://h\xc3\xa9st", "",
    };
    for (const char* b : bad)
        CHECK(!ParseSignalUrl(b, &h, &port, &https, &path), "url rejected: '%s'", b);

    // An invalid URL behaves as not set.
    auto w = std::make_shared<FakeWorker>();
    auto s = MakeWorkerSignal(Cfg(20, false, "http://127.0.0.1.evil.example"), std::make_unique<FakeHttp>(w));
    CHECK(s->State() == "bad address", "state bad address: %s", s->State().c_str());
    std::vector<NetAddress> stun;
    CHECK(s->TakeStun(&stun) == -1, "bad address: stun -1");
    s->Publish({{PathKind::Lan, NetAddress::V4(10, 0, 0, 1, 1)}});
    s->RequestTurn();
    TurnCreds tc;
    CHECK(s->TakeTurn(&tc) == -1, "bad address: turn -1");
    s->Bye();
    s->Linked();
    s.reset();
    CHECK(w->Count() == 0, "bad address: no requests");
}

static bool HasReq(FakeWorker& w, const std::string& path, bool post, std::string* body = nullptr,
                   int64_t* t = nullptr) {
    for (const auto& r : w.Log())
        if (r.path == path && r.post == post) {
            if (body)
                *body = r.body;
            if (t)
                *t = r.t_ms;
            return true;
        }
    return false;
}
static size_t CountRole(FakeWorker& w, const std::string& sid, const std::string& role, int64_t after_ms) {
    size_t n = 0;
    for (const auto& r : w.Log())
        if (r.t_ms > after_ms && (r.path.rfind("/v1/s/" + sid + "/" + role, 0) == 0 || r.path == "/v1/turn"))
            ++n;
    return n;
}

static void TestByeLinked() {
    const std::string token = "0123456789abcdef0123456789abcdef";
    { // Bye: the request path and body, the peer sees it, nothing after it
        auto w = std::make_shared<FakeWorker>();
        const uint64_t nonce = 21;
        const std::string sid = SessionId(nonce);
        auto host = Internal::MakeWorkerSignalScaled(Cfg(nonce, false, "https://worker.test", token),
                                                     std::make_unique<FakeHttp>(w), 10);
        auto join = Internal::MakeWorkerSignalScaled(Cfg(nonce, true, "https://worker.test", token),
                                                     std::make_unique<FakeHttp>(w), 10);
        host->Publish({{PathKind::Lan, NetAddress::V4(10, 0, 0, 1, 1)}});
        join->Publish({{PathKind::Lan, NetAddress::V4(10, 0, 0, 2, 2)}});
        std::vector<Candidate> got;
        CHECK(WaitFor([&] { return host->TakePeer(&got); }, 1500), "exchange before bye");
        CHECK(!host->Peer().bye && host->Peer().known, "peer known, no bye yet");
        join->Bye();
        std::string body;
        int64_t t_bye = 0;
        CHECK(WaitFor([&] { return HasReq(*w, "/v1/s/" + sid + "/join/bye", true, &body, &t_bye); }, 1000),
              "bye POST path");
        const json j = json::parse(body, nullptr, false);
        CHECK(j.is_object() && j["token"] == token, "bye body carries the token: %s", body.c_str());
        CHECK(WaitFor([&] { return host->Peer().bye; }, 1000), "the peer's bye is surfaced");
        CHECK(WaitFor([&] { return join->State() == "bye"; }, 500), "state bye: %s", join->State().c_str());
        join->Publish({{PathKind::Lan, NetAddress::V4(10, 0, 0, 3, 3)}});
        join->RequestTurn();
        TurnCreds tc;
        CHECK(join->TakeTurn(&tc) == -1, "turn after bye -> -1");
        join->Linked(); // ignored after bye
        SleepMs(300);   // 30 scaled seconds: polls and a heartbeat would have run
        CHECK(CountRole(*w, sid, "join", t_bye) == 0, "no join request after bye");
    }
    { // Linked: request path, the peer sees it, polling and posting stop for good
        auto w = std::make_shared<FakeWorker>();
        const uint64_t nonce = 22;
        const std::string sid = SessionId(nonce);
        auto host = Internal::MakeWorkerSignalScaled(Cfg(nonce, false), std::make_unique<FakeHttp>(w), 10);
        auto join = Internal::MakeWorkerSignalScaled(Cfg(nonce, true), std::make_unique<FakeHttp>(w), 10);
        host->Publish({{PathKind::Lan, NetAddress::V4(10, 0, 0, 1, 1)}});
        join->Publish({{PathKind::Lan, NetAddress::V4(10, 0, 0, 2, 2)}});
        std::vector<Candidate> got;
        CHECK(WaitFor([&] { return join->TakePeer(&got); }, 1500), "exchange before linked");
        host->Linked();
        std::string body;
        int64_t t_link = 0;
        CHECK(WaitFor([&] { return HasReq(*w, "/v1/s/" + sid + "/host/linked", true, &body, &t_link); }, 1000),
              "linked POST path");
        CHECK(body == "{}", "linked body without token: %s", body.c_str());
        CHECK(WaitFor([&] { return join->Peer().linked; }, 1000), "linked surfaced to the peer");
        CHECK(WaitFor([&] { return host->State() == "linked"; }, 500), "state linked");
        host->Linked();
        host->Bye(); // ignored after linked
        host->Publish({{PathKind::Lan, NetAddress::V4(10, 0, 0, 9, 9)}});
        SleepMs(300);
        CHECK(CountRole(*w, sid, "host", t_link) == 0, "no host request after linked");
        size_t linked_posts = 0;
        for (const auto& r : w->Log())
            linked_posts += r.path == "/v1/s/" + sid + "/host/linked";
        CHECK(linked_posts == 1, "linked sent once");
    }
    { // Bye right before destruction still goes out; Bye on a not-set port is harmless
        auto w = std::make_shared<FakeWorker>();
        auto s = MakeWorkerSignal(Cfg(23, false), std::make_unique<FakeHttp>(w));
        s->Publish({{PathKind::Lan, NetAddress::V4(10, 0, 0, 1, 1)}});
        s->Bye();
        const auto t0 = Clock::now();
        s.reset();
        CHECK(HasReq(*w, "/v1/s/" + SessionId(23) + "/host/bye", true), "bye from the destructor path");
        CHECK(MsSince(t0) < 500, "destructor with bye: %lld ms", (long long)MsSince(t0));
        auto n = MakeWorkerSignal(Cfg(24, false, ""), std::make_unique<FakeHttp>(w));
        n->Bye();
        n->Linked();
        CHECK(n->Peer().age_s == -1 && !n->Peer().known, "not set: peer unknown");
    }
}

static void TestPeerAge() {
    auto w = std::make_shared<FakeWorker>();
    w->age_s = 50;
    auto host = Internal::MakeWorkerSignalScaled(Cfg(25, false), std::make_unique<FakeHttp>(w), 10);
    auto join = Internal::MakeWorkerSignalScaled(Cfg(25, true), std::make_unique<FakeHttp>(w), 10);
    CHECK(host->Peer().age_s == -1 && !host->Peer().known, "age unknown at first");
    host->Publish({{PathKind::Lan, NetAddress::V4(10, 0, 0, 1, 1)}});
    join->Publish({{PathKind::Lan, NetAddress::V4(10, 0, 0, 2, 2)}});
    CHECK(WaitFor([&] { return host->Peer().known; }, 1500), "peer known");
    const auto p = host->Peer();
    CHECK(p.age_s >= 50 && p.age_s < 60 && !p.bye && !p.linked, "age_s surfaced: %d", p.age_s);
    // The Worker stops answering: age_s keeps counting locally.
    w->Force(-1, 0, "");
    SleepMs(200); // 20 scaled seconds
    CHECK(host->Peer().age_s >= 65, "age_s grows without answers: %d", host->Peer().age_s);
    CHECK(host->State() == "no answer", "state no answer: %s", host->State().c_str());
}

static void TestHeartbeat() {
    auto w = std::make_shared<FakeWorker>();
    const auto t0 = Clock::now();
    {
        std::lock_guard lk(w->mu);
        w->t0 = t0;
    }
    auto s = Internal::MakeWorkerSignalScaled(Cfg(26, false), std::make_unique<FakeHttp>(w), 10);
    s->Publish({{PathKind::Lan, NetAddress::V4(10, 0, 0, 1, 1)}});
    SleepMs(1050); // 105 scaled seconds: the first POST plus ~10 heartbeats
    s.reset();
    std::vector<int64_t> posts;
    for (const auto& r : w->Log())
        if (r.post)
            posts.push_back(r.t_ms);
    CHECK(posts.size() >= 8 && posts.size() <= 12, "heartbeat posts: %zu", posts.size());
    int64_t min_gap = 1 << 30;
    for (size_t i = 1; i < posts.size(); ++i)
        min_gap = std::min(min_gap, posts[i] - posts[i - 1]);
    CHECK(min_gap >= 90, "heartbeat every 10 scaled s (min gap %lld ms)", (long long)min_gap);
    bool same = true;
    for (const auto& r : w->Log())
        if (r.post && r.body != w->Log()[0].body)
            same = false;
    CHECK(same, "heartbeat re-posts the same list");
}

static void TestClosedToday() {
    auto w = std::make_shared<FakeWorker>();
    w->Force(-1, 503, R"({"error":"closed_today","message":"The online lobby is closed for today.","retry_after_s":0})");
    auto s = Internal::MakeWorkerSignalScaled(Cfg(27, true), std::make_unique<FakeHttp>(w), 10);
    s->Publish({{PathKind::Lan, NetAddress::V4(10, 0, 0, 1, 1)}});
    s->RequestTurn();
    CHECK(WaitFor([&] { return s->State() == "closed today"; }, 1000), "state closed today: %s", s->State().c_str());
    TurnCreds tc;
    CHECK(s->TakeTurn(&tc) == -1, "closed today: turn -1");
    std::vector<NetAddress> stun;
    CHECK(s->TakeStun(&stun) == 1 && !stun.empty(), "STUN keeps working");
    const size_t n = w->Count();
    s->Publish({{PathKind::Lan, NetAddress::V4(10, 0, 0, 2, 1)}});
    s->Bye();
    SleepMs(300);
    CHECK(w->Count() == n && n == 1, "no Worker request after closed_today (%zu)", w->Count());
    s.reset();
    CHECK(w->Count() == 1, "no bye either");
    // closed_today on the TURN call
    auto w2 = std::make_shared<FakeWorker>();
    w2->Force(-1, 503, R"({"error":"closed_today","message":"x","retry_after_s":0})");
    auto s2 = Internal::MakeWorkerSignalScaled(LobbyCfg(28, true, "00112233445566778899aabbccddeeff"),
                                               std::make_unique<FakeHttp>(w2), 10);
    s2->RequestTurn();
    CHECK(WaitFor([&] { return s2->TakeTurn(&tc) == -1; }, 1000) && s2->State() == "closed today", "turn closed today");
}

static void TestUnavailable() {
    const char* html = "<!DOCTYPE html><html><head><title>Worker exceeded resource limits</title></head>"
                       "<body>Error 1027</body></html>";
    for (int status : {503, 429, 530, 1027}) {
        auto w = std::make_shared<FakeWorker>();
        w->Force(1, status, html);
        auto s = Internal::MakeWorkerSignalScaled(Cfg(29, false), std::make_unique<FakeHttp>(w), 10);
        s->Publish({{PathKind::Lan, NetAddress::V4(10, 0, 0, 1, 1)}});
        CHECK(WaitFor([&] { return s->State() == "unavailable"; }, 1000), "%d html -> unavailable: %s", status,
              s->State().c_str());
        if (status == 503) {
            SleepMs(450); // the back-off is 60 scaled s = 600 ms
            CHECK(w->Count() == 1, "backed off (%zu requests)", w->Count());
            CHECK(WaitFor([&] { return s->State() == "ok"; }, 1000), "retried after the back-off");
            const auto log = w->Log();
            const long long gap = log.size() >= 2 ? (long long)(log[1].t_ms - log[0].t_ms) : -1;
            CHECK(gap >= 580, "60 s back-off: %lld ms", gap);
        }
    }
    // A JSON 503 busy is not "unavailable".
    auto w = std::make_shared<FakeWorker>();
    w->Force(1, 503, R"({"error":"busy","message":"x","retry_after_s":2})");
    auto s = Internal::MakeWorkerSignalScaled(Cfg(30, false), std::make_unique<FakeHttp>(w), 10);
    s->Publish({{PathKind::Lan, NetAddress::V4(10, 0, 0, 1, 1)}});
    CHECK(WaitFor([&] { return s->State() == "busy"; }, 1000), "json 503 busy: %s", s->State().c_str());
}

// Only the Worker's own JSON refusals mean "refused". Any other 4xx (an edge HTML page such as a Cloudflare 403
// challenge, a 408, an unknown error word) counts as "unavailable" and is asked again at the normal pace.
static void TestOdd4xx() {
    const char* challenge = "<!DOCTYPE html><html><head><title>Just a moment...</title></head><body>403</body></html>";
    struct Case {
        int status;
        std::string body;
    };
    for (const Case& c : {Case{403, challenge}, Case{408, ""}, Case{499, R"({"error":"client_closed"})"}}) {
        auto w = std::make_shared<FakeWorker>();
        w->Force(-1, c.status, c.body);
        auto s = Internal::MakeWorkerSignalScaled(Cfg(40, false), std::make_unique<FakeHttp>(w), 10);
        s->Publish({{PathKind::Lan, NetAddress::V4(10, 0, 0, 1, 1)}});
        CHECK(WaitFor([&] { return s->State() == "unavailable"; }, 1000), "%d: unavailable, not refused: %s",
              c.status, s->State().c_str());
        // Asked again at the normal pace (the 60 s back-off would be 600 ms here), the list POST included.
        CHECK(WaitFor([&] { return w->Count() >= 3; }, 500), "%d: asked again soon (%zu requests)", c.status,
              w->Count());
        CHECK(s->State() == "unavailable", "%d: still unavailable, never refused: %s", c.status, s->State().c_str());
        w->Force(0, 0, {});
        CHECK(WaitFor([&] { return s->State() == "ok"; }, 1000), "%d: ok once the edge answers again", c.status);
        const auto log = w->Log();
        size_t posts = 0;
        for (const auto& r : log)
            posts += r.post ? 1 : 0;
        const bool reposted = posts >= 2;
        CHECK(reposted, "%d: the list POST is sent again", c.status);
    }
    // The Worker's own JSON refusal: refused, and not asked again.
    for (const char* word : {"bad_token", "bad_request"}) {
        auto w = std::make_shared<FakeWorker>();
        w->Force(-1, word == std::string("bad_token") ? 403 : 400,
                 std::string(R"({"error":")") + word + R"(","message":"x","retry_after_s":0})");
        auto s = Internal::MakeWorkerSignalScaled(Cfg(41, false), std::make_unique<FakeHttp>(w), 10);
        s->Publish({{PathKind::Lan, NetAddress::V4(10, 0, 0, 1, 1)}});
        CHECK(WaitFor([&] { return s->State() == "refused"; }, 1000), "%s: refused: %s", word, s->State().c_str());
    }
    // A 429 with a long retry_after_s: busy, the server's wait reported until it ends, then asked again.
    auto w = std::make_shared<FakeWorker>();
    w->Force(1, 429, R"({"error":"rate_limited","message":"x","retry_after_s":60})"); // 600 ms here
    auto s = Internal::MakeWorkerSignalScaled(Cfg(42, true), std::make_unique<FakeHttp>(w), 10);
    CHECK(!s->ServerWaiting(), "no wait before any answer");
    s->Publish({{PathKind::Lan, NetAddress::V4(10, 0, 0, 1, 1)}});
    CHECK(WaitFor([&] { return s->State() == "busy"; }, 1000) && s->ServerWaiting(), "429 60 s: busy, waiting: %s",
          s->State().c_str());
    SleepMs(300);
    CHECK(s->ServerWaiting() && w->Count() == 1, "still inside the server's wait (%zu requests)", w->Count());
    CHECK(WaitFor([&] { return s->State() == "ok"; }, 1500) && !s->ServerWaiting(), "asked again after the wait");
}

static void TestToken() {
    const std::string token = "fedcba9876543210fedcba9876543210";
    auto w = std::make_shared<FakeWorker>();
    w->turn_body = R"({"username":"u","credential":"c","ttl_s":3600,"urls":["turn:127.0.0.1:3478?transport=udp"]})";
    auto s = Internal::MakeWorkerSignalScaled(Cfg(31, false, "https://worker.test", token),
                                              std::make_unique<FakeHttp>(w), 10);
    s->Publish({{PathKind::Lan, NetAddress::V4(10, 0, 0, 1, 1)}});
    s->RequestTurn();
    TurnCreds tc;
    CHECK(WaitFor([&] { return s->TakeTurn(&tc) != 0; }, 1000) && s->TakeTurn(&tc) == 1, "turn with token");
    std::string post, turn;
    CHECK(HasReq(*w, "/v1/s/" + SessionId(31) + "/host", true, &post) && HasReq(*w, "/v1/turn", true, &turn),
          "requests made");
    const json jp = json::parse(post, nullptr, false), jt = json::parse(turn, nullptr, false);
    CHECK(jp.is_object() && jp["token"] == token && jp["cands"].size() == 1, "signal POST token: %s", post.c_str());
    CHECK(jt.is_object() && jt["token"] == token && jt["sid"] == SessionId(31) && jt["role"] == "host",
          "turn body token: %s", turn.c_str());
    // No token: no "token" key in the signalling POST.
    auto w2 = std::make_shared<FakeWorker>();
    auto s2 = Internal::MakeWorkerSignalScaled(Cfg(32, false), std::make_unique<FakeHttp>(w2), 10);
    s2->Publish({{PathKind::Lan, NetAddress::V4(10, 0, 0, 1, 1)}});
    CHECK(WaitFor([&] { return HasReq(*w2, "/v1/s/" + SessionId(32) + "/host", true, &post); }, 1000) &&
              post.find("token") == std::string::npos,
          "no token key for join codes: %s", post.c_str());

    // API v1.3: the linked relaunch has no token; the role key proves it in list POSTs, the relay ask and the GET
    // header; never the session nonce there. bye still works with the key.
    const std::string key = "0123456789abcdef0123456789abcdef";
    auto w3 = std::make_shared<FakeWorker>();
    w3->turn_body = w->turn_body;
    auto s3 = Internal::MakeWorkerSignalScaled(LobbyCfg(0x0123456789abcdefull, true, key), std::make_unique<FakeHttp>(w3),
                                               10);
    s3->Publish({{PathKind::Lan, NetAddress::V4(10, 0, 0, 1, 1)}});
    s3->RequestTurn();
    CHECK(WaitFor([&] { return s3->TakeTurn(&tc) != 0; }, 1000), "lobby turn answered");
    const std::string sid3 = SessionId(0x0123456789abcdefull);
    CHECK(WaitFor([&] { return HasReq(*w3, "/v1/s/" + sid3 + "/join", false); }, 1000), "lobby GET made");
    std::string post3, turn3;
    CHECK(HasReq(*w3, "/v1/s/" + sid3 + "/join", true, &post3) && HasReq(*w3, "/v1/turn", true, &turn3),
          "lobby requests made");
    const json jp3 = json::parse(post3, nullptr, false), jt3 = json::parse(turn3, nullptr, false);
    CHECK(jp3.is_object() && jp3["key"] == key && !jp3.contains("token") && !jp3.contains("nonce"), "lobby POST key: %s",
          post3.c_str());
    CHECK(jt3.is_object() && jt3["key"] == key && !jt3.contains("token") && !jt3.contains("nonce") && jt3["role"] == "join",
          "lobby turn key: %s", turn3.c_str());
    bool gets_ok = true, posts_plain = true;
    size_t gets = 0;
    for (const auto& r : w3->Log()) {
        if (r.post) {
            posts_plain = posts_plain && r.proof.empty();
        } else {
            ++gets;
            gets_ok = gets_ok && r.proof == key;
        }
    }
    CHECK(gets > 0 && gets_ok, "every lobby GET carries x-jstars-proof: the key (%zu)", gets);
    CHECK(posts_plain, "POSTs carry their proof in the body only");
    s3->Bye();
    std::string bye3;
    CHECK(WaitFor([&] { return HasReq(*w3, "/v1/s/" + sid3 + "/join/bye", true, &bye3); }, 1000) &&
              bye3.find("\"key\":\"" + key + "\"") != std::string::npos && bye3.find("nonce") == std::string::npos,
          "lobby bye key: %s", bye3.c_str());

    // The member token wins over the key (the in-lobby launcher has both), in the GET header too.
    auto w4 = std::make_shared<FakeWorker>();
    WorkerSignalConfig c4 = LobbyCfg(41, false, key);
    c4.token = token;
    auto s4 = Internal::MakeWorkerSignalScaled(c4, std::make_unique<FakeHttp>(w4), 10);
    s4->Publish({{PathKind::Lan, NetAddress::V4(10, 0, 0, 1, 1)}});
    CHECK(WaitFor([&] { return HasReq(*w4, "/v1/s/" + SessionId(41) + "/host", false); }, 1000), "token GET made");
    std::string post4;
    CHECK(HasReq(*w4, "/v1/s/" + SessionId(41) + "/host", true, &post4) && post4.find(token) != std::string::npos &&
              post4.find(key) == std::string::npos,
          "token in the POST: %s", post4.c_str());
    bool proof4 = true;
    for (const auto& r : w4->Log())
        if (!r.post)
            proof4 = proof4 && r.proof == token;
    CHECK(proof4, "token in the GET header");

    // A lobby session with neither: lists and relay carry nothing (the Worker refuses them), but bye and linked still
    // prove it with the session nonce.
    auto w5 = std::make_shared<FakeWorker>();
    auto s5 = Internal::MakeWorkerSignalScaled(LobbyCfg(0x0123456789abcdefull, false, ""), std::make_unique<FakeHttp>(w5),
                                               10);
    s5->Publish({{PathKind::Lan, NetAddress::V4(10, 0, 0, 1, 1)}});
    std::string post5;
    CHECK(WaitFor([&] { return HasReq(*w5, "/v1/s/" + sid3 + "/host", true, &post5); }, 1000) &&
              post5.find("nonce") == std::string::npos,
          "no nonce in a list POST: %s", post5.c_str());
    s5->Bye();
    std::string bye5;
    CHECK(WaitFor([&] { return HasReq(*w5, "/v1/s/" + sid3 + "/host/bye", true, &bye5); }, 1000) &&
              bye5.find("\"nonce\":\"0123456789abcdef\"") != std::string::npos,
          "bye with the nonce: %s", bye5.c_str());
    // Join codes: no proof header on GETs.
    bool no_proof = true;
    size_t gets2 = 0;
    for (const auto& r : w2->Log()) {
        no_proof = no_proof && r.proof.empty();
        gets2 += r.post ? 0 : 1;
    }
    CHECK(no_proof, "join code GETs without proof (%zu GETs)", gets2);
}

// ------------------------------------------------------------------------------------------------ WinHTTP

#ifdef _WIN32
struct TinyServer {
    SOCKET ls = INVALID_SOCKET;
    uint16_t port = 0;
    std::atomic<bool> stop{false};
    std::thread th;
    std::vector<SOCKET> held; // connections never answered (/slow)
    std::string last_method, last_body, last_ctype, last_proof;
    std::vector<std::string> paths;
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
                    const size_t pf = lower.find("x-jstars-proof:");
                    last_proof = pf == std::string::npos ? "" : lower.substr(pf + 15, lower.find("\r\n", pf) - pf - 15);
                    while (!last_proof.empty() && last_proof.front() == ' ')
                        last_proof.erase(0, 1);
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
            paths.push_back(path);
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
    HttpResponse r = http->Request(base + "/hello", "", 2000, {});
    CHECK(r.status == 200 && r.body == R"({"v":1})", "GET: %d '%s' %s", r.status, r.body.c_str(), r.error.c_str());
    {
        std::lock_guard lk(srv.mu);
        CHECK(srv.last_method == "GET" && srv.last_proof.empty(), "method GET, no proof header");
    }
    // API v1.3: the lobby GET proof goes in the x-jstars-proof header; anything but hex is refused before any traffic
    r = http->Request(base + "/hello", "", 2000, "00112233445566778899aabbccddeeff");
    {
        std::lock_guard lk(srv.mu);
        CHECK(r.status == 200 && srv.last_proof == "00112233445566778899aabbccddeeff", "proof header: '%s'",
              srv.last_proof.c_str());
    }
    r = http->Request(base + "/hello", "", 2000, "00\r\nx-evil: 1");
    CHECK(r.status == 0 && r.error == "bad proof", "proof with a line break refused: %s", r.error.c_str());
    r = http->Request(base + "/echo", R"({"a":1})", 2000, {});
    CHECK(r.status == 201 && r.body == R"({"a":1})", "POST: %d '%s' %s", r.status, r.body.c_str(), r.error.c_str());
    {
        std::lock_guard lk(srv.mu);
        CHECK(srv.last_method == "POST" && srv.last_body == R"({"a":1})", "server saw POST body");
        CHECK(srv.last_ctype.find("application/json") != std::string::npos, "content type: %s",
              srv.last_ctype.c_str());
    }
    // "localhost" may try ::1 first (the server is IPv4 only; Windows takes ~2 s to give up on a closed port).
    r = http->Request("http://localhost:" + std::to_string(srv.port) + "/missing", "", 5000, {});
    CHECK(r.status == 404 && r.body.find("not_found") != std::string::npos, "404 with body (localhost): %d %s",
          r.status, r.error.c_str());
    r = http->Request(base + "/big", "", 2000, {});
    CHECK(r.status == 0 && r.error == "answer too big", "64 KB cap: %d %s", r.status, r.error.c_str());
    auto t0 = Clock::now();
    r = http->Request(base + "/slow", "", 300, {});
    const int64_t took = MsSince(t0);
    CHECK(r.status == 0 && r.error == "timed out" && took >= 250 && took < 800, "timeout: %s after %lld ms", r.error.c_str(),
          (long long)took);
    // Plain http to anything but loopback is refused before any traffic.
    r = http->Request("http://worker.example/v1/hello", "", 1000, {});
    CHECK(r.status == 0 && r.error == "not https", "http refused: %s", r.error.c_str());
    r = http->Request("ftp://127.0.0.1/x", "", 1000, {});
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
    // Bye while a POST hangs: the POST is aborted, the bye goes out (and times out after 1.5 s here).
    {
        WorkerSignalConfig c = Cfg(12, true, base + "/never/");
        auto s = MakeWorkerSignal(c, MakeSystemHttpClient());
        s->Publish({{PathKind::Lan, NetAddress::V4(10, 0, 0, 1, 1)}});
        SleepMs(200);
        t0 = Clock::now();
        s->Bye();
        s.reset();
        const int64_t took_bye = MsSince(t0);
        bool saw_bye = false;
        {
            std::lock_guard lk(srv.mu);
            for (const auto& p : srv.paths)
                saw_bye |= p == "/never/v1/s/" + SessionId(12) + "/join/bye";
        }
        CHECK(saw_bye, "bye reached the server after aborting the hung POST");
        CHECK(took_bye >= 1300 && took_bye < 2300, "bye timeout 1.5 s, destructor bounded: %lld ms",
              (long long)took_bye);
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
    TestUrl();
    TestByeLinked();
    TestPeerAge();
    TestHeartbeat();
    TestClosedToday();
    TestUnavailable();
    TestOdd4xx();
    TestToken();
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
