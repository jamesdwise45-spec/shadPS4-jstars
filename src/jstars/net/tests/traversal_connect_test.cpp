// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// traversal_connect_test.cpp -- the ladder driver over real sockets on 127.0.0.1 only (no broadcast, no router, no
// Worker): a host and a joiner link through the written join code; Shutdown stops a waiting host; the status file
// and the events line; address classification; the status file format.

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

#include "jstars/netcore/tests/check.h"
#include "jstars/net/traversal/connect.h"
#include "jstars/net/traversal/ladder_code.h"
#include "jstars/net/traversal/status.h"
#include "jstars/net/traversal/sys_net.h"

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

#define EXPECT(c) CHECK(c, "  failed: %s (line %d)\n", #c, __LINE__)

namespace {

std::string ReadAll(const std::filesystem::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

NetAddress V6(std::initializer_list<int> b) {
    NetAddress a;
    a.v6 = true;
    size_t i = 0;
    for (int x : b) {
        a.ip[i++] = uint8_t(x);
    }
    return a;
}

void TestClassify() {
    PathKind k{};
    EXPECT(ClassifyAddress(NetAddress::V4(192, 168, 1, 20, 0), false, &k) && k == PathKind::Lan);
    EXPECT(ClassifyAddress(NetAddress::V4(10, 0, 0, 5, 0), false, &k) && k == PathKind::Lan);
    EXPECT(ClassifyAddress(NetAddress::V4(172, 20, 0, 5, 0), false, &k) && k == PathKind::Lan);
    EXPECT(ClassifyAddress(NetAddress::V4(172, 32, 0, 5, 0), false, &k) && k == PathKind::Public);
    EXPECT(ClassifyAddress(NetAddress::V4(100, 101, 2, 3, 0), false, &k) && k == PathKind::Vpn);
    EXPECT(ClassifyAddress(NetAddress::V4(26, 1, 2, 3, 0), true, &k) && k == PathKind::Vpn);
    EXPECT(ClassifyAddress(NetAddress::V4(203, 0, 113, 9, 0), false, &k) && k == PathKind::Public);
    EXPECT(!ClassifyAddress(NetAddress::V4(127, 0, 0, 1, 0), false, &k));
    EXPECT(!ClassifyAddress(NetAddress::V4(169, 254, 3, 3, 0), false, &k));
    EXPECT(!ClassifyAddress(NetAddress::V4(0, 0, 0, 0, 0), false, &k));
    EXPECT(!ClassifyAddress(NetAddress::V4(239, 255, 255, 250, 0), false, &k));
    EXPECT(ClassifyAddress(V6({0x24, 0x0e, 0x1, 0x2}), false, &k) && k == PathKind::Ipv6);
    EXPECT(!ClassifyAddress(V6({0xfe, 0x80}), false, &k));
    EXPECT(!ClassifyAddress(V6({0x20, 0x01, 0, 0, 1}), false, &k)); // Teredo
    EXPECT(!ClassifyAddress(V6({0x20, 0x02, 1}), false, &k));       // 6to4
    EXPECT(!ClassifyAddress(V6({0xfd, 0x12}), false, &k));
    EXPECT(ClassifyAddress(V6({0xfd, 0x7a, 0x11, 0x5c}), true, &k) && k == PathKind::Vpn);
    EXPECT(!ClassifyAddress(V6({0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}), false, &k));
    EXPECT(!ClassifyAddress(V6({0xff, 0x02}), false, &k));
    EXPECT(IsVpnAdapterName("Tailscale Tunnel") && IsVpnAdapterName("ZeroTier One [abc]") &&
          IsVpnAdapterName("Famatech Radmin VPN Ethernet Adapter") && !IsVpnAdapterName("Ethernet 2"));
}

void TestStatusFormat() {
    NetStatus s;
    s.state = "connected";
    s.path = "punch";
    s.rtt_ms = 41;
    s.peer_seen = true;
    s.code_ready = true;
    s.detail = "lan no answer; punch ok 41 ms";
    s.reason = "two\nlines";
    const NetStatus r = ParseNetStatus(FormatNetStatus(s));
    EXPECT(r.state == "connected" && r.path == "punch" && r.rtt_ms == 41 && r.peer_seen && r.code_ready);
    EXPECT(r.detail == s.detail && r.reason == "two lines");
    EXPECT(ParseNetStatus("state=failed\r\nunknown=1\r\nreason=No answer\r\n").reason == "No answer");
    EXPECT(ParseNetStatus("").state.empty());
    EXPECT(std::string(PathWords("relay")) == "relay server");
}

void TestEventJson() {
    const std::string ok = EventJson(true, true, "punch", 41, 2300, "\"lan\":\"no answer\",\"punch\":\"ok\"", true, "");
    EXPECT(ok == "{\"src\":\"net\",\"ev\":\"path\",\"role\":\"join\",\"ok\":true,\"path\":\"punch\",\"rtt_ms\":41,"
                "\"ms\":2300,\"tried\":{\"lan\":\"no answer\",\"punch\":\"ok\"},\"server\":true}");
    const std::string bad = EventJson(false, false, "", -1, 9000, "", false, "Say \"hi\"");
    EXPECT(bad == "{\"src\":\"net\",\"ev\":\"path\",\"role\":\"host\",\"ok\":false,\"ms\":9000,\"tried\":{},"
                 "\"server\":false,\"reason\":\"Say \\\"hi\\\"\"}");
}

// The relay proxy's game side: with the game's port known, only 127.0.0.1:<that port>.
void TestGameSide() {
    const NetAddress game = NetAddress::Loopback4(40001);
    NetAddress mapped; // ::ffff:127.0.0.1 (normalised to IPv4)
    mapped.v6 = true;
    mapped.ip[10] = 0xff;
    mapped.ip[11] = 0xff;
    mapped.ip[12] = 127;
    mapped.ip[15] = 1;
    mapped.port = 40001;
    EXPECT(AcceptGameSide(game, 40001, false, {}));
    EXPECT(AcceptGameSide(mapped, 40001, false, {}));
    EXPECT(!AcceptGameSide(NetAddress::Loopback4(40002), 40001, false, {})); // another local program first
    EXPECT(!AcceptGameSide(NetAddress::V4(127, 0, 0, 2, 40001), 40001, false, {}));
    EXPECT(!AcceptGameSide(NetAddress::V4(192, 168, 1, 5, 40001), 40001, false, {}));
    NetAddress v6loop;
    v6loop.v6 = true;
    v6loop.ip[15] = 1;
    v6loop.port = 40001;
    EXPECT(!AcceptGameSide(v6loop, 40001, false, {}));
    // port not known: the first loopback sender, then only that one
    EXPECT(AcceptGameSide(NetAddress::Loopback4(5), 0, false, {}));
    EXPECT(AcceptGameSide(NetAddress::Loopback4(5), 0, true, NetAddress::Loopback4(5)));
    EXPECT(!AcceptGameSide(NetAddress::Loopback4(6), 0, true, NetAddress::Loopback4(5)));
    EXPECT(RelayEndJson(3, 7) == "{\"src\":\"net\",\"ev\":\"relay_end\",\"dropped_relay\":3,\"dropped_local\":7}");
}

void TestLinkOverLoopback(const std::filesystem::path& dir) {
    std::filesystem::remove_all(dir);
    ConnectOptions h;
    h.nonce = 0x1122334455667788ull;
    h.port = 0;
    h.code_file = (dir / "join_code.txt").string();
    h.status_file = (dir / "host_status.txt").string();
    h.events_file = (dir / "events.jsonl").string();
    h.loopback_only = true;
    ConnectPlan hp;
    std::thread host([&] { hp = Connect(h); });

    // As the launcher does: wait for code_ready in the status file (written right after the code file), then read the
    // code. Reading the status as soon as the code file appears raced under the sanitizer build.
    bool ready = false;
    for (int i = 0; i < 300 && !ready; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        ready = ParseNetStatus(ReadAll(h.status_file)).code_ready;
    }
    EXPECT(ready);
    const std::string code = ReadAll(h.code_file);
    EXPECT(!code.empty());
    LadderCode lc;
    EXPECT(DecodeLadderCode(code, lc) == JoinCodeError::Ok);
    EXPECT(lc.nonce == h.nonce && lc.cands.size() == 1);

    ConnectOptions j;
    j.joiner = true;
    j.nonce = lc.nonce;
    j.remote = lc.cands;
    j.status_file = (dir / "join_status.txt").string();
    j.events_file = h.events_file;
    j.loopback_only = true;
    const ConnectPlan jp = Connect(j);
    host.join();
    EXPECT(jp.ok && hp.ok);
    EXPECT(jp.path == "lan" && hp.path == "lan");
    EXPECT(!jp.loopback && jp.peer == lc.cands[0].addr);
    EXPECT(hp.port == lc.cands[0].addr.port);
    EXPECT(jp.port != 0 && jp.rtt_ms >= 0);
    const NetStatus js = ParseNetStatus(ReadAll(j.status_file));
    EXPECT(js.state == "connected" && js.path == "lan");
    const std::string ev = ReadAll(h.events_file);
    EXPECT(ev.find("\"role\":\"join\",\"ok\":true,\"path\":\"lan\"") != std::string::npos);
    EXPECT(ev.find("\"role\":\"host\",\"ok\":true,\"path\":\"lan\"") != std::string::npos);
    EXPECT(ev.find("127.0.0.1") == std::string::npos); // no addresses
    // The ports are free again for the game's own socket.
    LadderSocket again;
    EXPECT(again.Open(hp.port, true, nullptr));
    Shutdown();
}

void TestShutdownStopsWaitingHost(const std::filesystem::path& dir) {
    ConnectOptions h;
    h.nonce = 7;
    h.code_file = (dir / "code2.txt").string();
    h.loopback_only = true;
    ConnectPlan hp;
    const auto t0 = std::chrono::steady_clock::now();
    std::thread host([&] { hp = Connect(h); });
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    Shutdown();
    host.join();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    EXPECT(!hp.ok && hp.reason == "The game was closed.");
    EXPECT(ms < 1500);
    Shutdown(); // twice is fine
}

void TestJoinerNoAnswer(const std::filesystem::path& dir) {
    // A code whose host is not running: the joiner gives up with plain words (no Worker set).
    LadderSocket hold;
    EXPECT(hold.Open(0, true, nullptr));
    ConnectOptions j;
    j.joiner = true;
    j.nonce = 9;
    j.remote = {{PathKind::Lan, NetAddress::Loopback4(hold.Port())}};
    j.status_file = (dir / "join2.txt").string();
    j.loopback_only = true;
    const auto t0 = std::chrono::steady_clock::now();
    const ConnectPlan jp = Connect(j);
    const auto s = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - t0).count();
    EXPECT(!jp.ok && !jp.reason.empty());
    EXPECT(s >= 10 && s <= 14);
    EXPECT(ParseNetStatus(ReadAll(j.status_file)).state == "failed");
    std::printf("  no answer: %s\n", jp.reason.c_str());
    Shutdown();
}

#ifdef _WIN32
// A meeting server on 127.0.0.1 that answers every request with one fixed status and JSON body.
struct FixedHttp {
    SOCKET ls = INVALID_SOCKET;
    uint16_t port = 0;
    std::atomic<bool> stop{false};
    std::atomic<int> requests{0};
    std::thread th;
    std::string answer;
    bool Start(int status, const std::string& body) {
        WSADATA wd{};
        WSAStartup(MAKEWORD(2, 2), &wd);
        answer = "HTTP/1.1 " + std::to_string(status) + " X\r\nContent-Type: application/json\r\nContent-Length: " +
                 std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
        ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(ls, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || listen(ls, 8) != 0) {
            return false;
        }
        int len = sizeof a;
        getsockname(ls, reinterpret_cast<sockaddr*>(&a), &len);
        port = ntohs(a.sin_port);
        th = std::thread([this] {
            while (!stop) {
                fd_set rs;
                FD_ZERO(&rs);
                FD_SET(ls, &rs);
                timeval tv{0, 50'000};
                if (select(0, &rs, nullptr, nullptr, &tv) <= 0) {
                    continue;
                }
                SOCKET c = accept(ls, nullptr, nullptr);
                if (c == INVALID_SOCKET) {
                    continue;
                }
                std::string req;
                char buf[4096];
                for (;;) { // headers, then Content-Length bytes of body
                    const int n = recv(c, buf, sizeof buf, 0);
                    if (n <= 0) {
                        break;
                    }
                    req.append(buf, size_t(n));
                    const size_t he = req.find("\r\n\r\n");
                    if (he == std::string::npos) {
                        continue;
                    }
                    size_t cl = 0;
                    if (const size_t k = req.find("Content-Length: "); k != std::string::npos) {
                        cl = size_t(std::strtoul(req.c_str() + k + 16, nullptr, 10));
                    }
                    if (req.size() >= he + 4 + cl) {
                        break;
                    }
                }
                ++requests;
                send(c, answer.data(), int(answer.size()), 0);
                shutdown(c, SD_SEND);
                closesocket(c);
            }
        });
        return true;
    }
    ~FixedHttp() {
        stop = true;
        if (th.joinable()) {
            th.join();
        }
        if (ls != INVALID_SOCKET) {
            closesocket(ls);
        }
    }
};

// The meeting server says closed for today / refuses the session: both PCs of a lobby session give up at once with
// the service's words (not after the 4-minute cap, not with firewall advice); a join-code joiner after its first
// direct seconds.
void TestServiceClosed(const std::filesystem::path& dir) {
    struct Kind {
        int status;
        const char* body;
        const char* word;
    };
    for (const Kind& k : {Kind{503, R"({"error":"closed_today","message":"x","retry_after_s":3600})", "closed for today"},
                          Kind{403, R"({"error":"bad_token","message":"x"})", "refused"}}) {
        FixedHttp srv;
        EXPECT(srv.Start(k.status, k.body));
        const std::string url = "http://127.0.0.1:" + std::to_string(srv.port);
        for (int role = 0; role < 3; ++role) {
            ConnectOptions o;
            o.joiner = role != 0;
            o.lobby = role != 2;
            o.nonce = 0x0123456789abcdefull;
            o.signal_url = url;
            o.stun_server = "127.0.0.1:9"; // never a real host name in tests
            o.loopback_only = true;
            o.status_file = (dir / ("svc_" + std::to_string(role) + ".txt")).string();
            o.code_file = (dir / "svc_code.txt").string();
            if (role == 2) {
                o.remote = {{PathKind::Lan, NetAddress::Loopback4(9)}}; // nobody there
            }
            const auto t0 = std::chrono::steady_clock::now();
            const ConnectPlan p = Connect(o);
            const auto ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
            const char* who = role == 0 ? "lobby host" : role == 1 ? "lobby joiner" : "join-code joiner";
            CHECK(!p.ok && p.reason.find(k.word) != std::string::npos && p.reason.find("Firewall") == std::string::npos,
                  "  %s, %d: plain service reason: %s\n", who, k.status, p.reason.c_str());
            CHECK(ms < 8000, "  %s, %d: fails fast (%lld ms)\n", who, k.status, (long long)ms);
            CHECK(ParseNetStatus(ReadAll(o.status_file)).reason == p.reason, "  %s: reason in the status file\n", who);
            Shutdown();
        }
        EXPECT(srv.requests > 0);
    }
}
#endif

} // namespace

int main(int argc, char** argv) {
    const std::filesystem::path dir =
        std::filesystem::path(argc > 1 && argv[argc - 1][0] != '-' ? argv[argc - 1] : ".") / "connect";
    TestClassify();
    TestStatusFormat();
    TestEventJson();
    TestGameSide();
    TestLinkOverLoopback(dir);
    TestShutdownStopsWaitingHost(dir);
    TestJoinerNoAnswer(dir);
#ifdef _WIN32
    TestServiceClosed(dir);
#endif
    return Check::Finish("traversal_connect_test");
}
