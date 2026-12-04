// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// traversal_stun_test.cpp -- STUN/TURN (stun.h): RFC 5769 sample vectors, Binding round trip, and the TURN client
// against a fake TURN server written here with its own small codec (401 challenge, stale nonce, Allocate,
// CreatePermission, ChannelBind, Send/Data indications, ChannelData, Refresh), driven by a fake clock -- no sockets,
// no sleeping.

#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include "jstars/net/traversal/crypto.h"
#include "jstars/net/traversal/signal.h"
#include "jstars/net/traversal/stun.h"
#include "jstars/netcore/tests/check.h"

using namespace JStars::Net;
using namespace JStars::Net::Traversal;

// Test hooks defined in stun.cpp (not in the public header).
namespace JStars::Net::Traversal::StunDetail {
bool VerifyIntegrity(const uint8_t* p, size_t n, const uint8_t* key, size_t key_len);
bool VerifyFingerprint(const uint8_t* p, size_t n);
Crypto::Md5Digest LongTermKey(std::string_view user, std::string_view realm, std::string_view pass);
} // namespace JStars::Net::Traversal::StunDetail

#include "jstars/net/tests/traversal_fake_turn.h"


template <size_t N>
static std::string Hex(const std::array<uint8_t, N>& d) {
    std::string s;
    char b[3];
    for (uint8_t c : d) {
        std::snprintf(b, sizeof(b), "%02x", c);
        s += b;
    }
    return s;
}


// ---- RFC 5769 sample messages ---------------------------------------------------------------------------------------
static const char* kReq21 = "00 01 00 58 21 12 a4 42 b7 e7 a7 01 bc 34 d6 86 fa 87 df ae"
                            "80 22 00 10 53 54 55 4e 20 74 65 73 74 20 63 6c 69 65 6e 74"
                            "00 24 00 04 6e 00 01 ff 80 29 00 08 93 2f f9 b1 51 26 3b 36"
                            "00 06 00 09 65 76 74 6a 3a 68 36 76 59 20 20 20"
                            "00 08 00 14 9a ea a7 0c bf d8 cb 56 78 1e f2 b5 b2 d3 f2 49 c1 b5 71 a2"
                            "80 28 00 04 e5 7a 3b cf";
static const char* kResp22 = "01 01 00 3c 21 12 a4 42 b7 e7 a7 01 bc 34 d6 86 fa 87 df ae"
                             "80 22 00 0b 74 65 73 74 20 76 65 63 74 6f 72 20"
                             "00 20 00 08 00 01 a1 47 e1 12 a6 43"
                             "00 08 00 14 2b 91 f5 99 fd 9e 90 c3 8c 74 89 f9 2a f9 ba 53 f0 6b e7 d7"
                             "80 28 00 04 c0 7d 4c 96";
static const char* kResp23 = "01 01 00 48 21 12 a4 42 b7 e7 a7 01 bc 34 d6 86 fa 87 df ae"
                             "80 22 00 0b 74 65 73 74 20 76 65 63 74 6f 72 20"
                             "00 20 00 14 00 02 a1 47 01 13 a9 fa a5 d3 f1 79 bc 25 f4 b5 be d2 b9 d9"
                             "00 08 00 14 a3 82 95 4e 4b e6 7b f1 17 84 c9 7c 82 92 c2 75 bf e3 ed 41"
                             "80 28 00 04 c8 fb 0b 4c";
static const char* kReq24 = "00 01 00 60 21 12 a4 42 78 ad 34 33 c6 ad 72 c0 29 da 41 2e"
                            "00 06 00 12 e3 83 9e e3 83 88 e3 83 aa e3 83 83 e3 82 af e3 82 b9 00 00"
                            "00 15 00 1c 66 2f 2f 34 39 39 6b 39 35 34 64 36 4f 4c 33 34 6f 4c 39 46"
                            "53 54 76 79 36 34 73 41"
                            "00 14 00 0b 65 78 61 6d 70 6c 65 2e 6f 72 67 00"
                            "00 08 00 14 f6 70 24 65 6d d6 4a 3e 02 b8 e0 71 2e 85 c9 a2 8c a8 96 66";

static void TestRfc5769() {
    const StunTxid tx = {0xb7, 0xe7, 0xa7, 0x01, 0xbc, 0x34, 0xd6, 0x86, 0xfa, 0x87, 0xdf, 0xae};
    const std::string pw = "VOkJxbRl1RmTxUk/WvJxBt";
    const uint8_t* key = reinterpret_cast<const uint8_t*>(pw.data());
    { // 2.1 request: short-term integrity + fingerprint
        const Bytes r = FromHex(kReq21);
        CHECK(r.size() == 108, "2.1 size %zu", r.size());
        CHECK(IsStun(r.data(), r.size()) && !IsChannelData(r.data(), r.size()), "2.1 is stun");
        CHECK(StunDetail::VerifyFingerprint(r.data(), r.size()), "2.1 fingerprint");
        CHECK(StunDetail::VerifyIntegrity(r.data(), r.size(), key, pw.size()), "2.1 integrity");
        CHECK(!StunDetail::VerifyIntegrity(r.data(), r.size(), key, pw.size() - 1), "2.1 wrong key rejected");
        T::Msg m;
        CHECK(T::Parse(r.data(), r.size(), &m) && T::MiOk(m, key, pw.size()) && T::FpOk(m), "2.1 test codec agrees");
        // Rebuild the same request with the test builder: identical bytes (pins MI/FP placement rules).
        T::Build b(0x0001, tx);
        b.S(0x8022, "STUN test client").A(0x0024, FromHex("6e0001ff")).A(0x8029, FromHex("932ff9b151263b36"));
        b.b.insert(b.b.end(), {0x00, 0x06, 0x00, 0x09, 'e', 'v', 't', 'j', ':', 'h', '6', 'v', 'Y', 0x20, 0x20, 0x20});
        b.Len(b.b.size() - 20);
        b.Mi(key, pw.size()).Fp();
        CHECK(b.b == r, "2.1 rebuilt bytes match");
        Bytes bad = r;
        bad[30] ^= 1; // inside SOFTWARE: integrity and fingerprint both break
        CHECK(!StunDetail::VerifyFingerprint(bad.data(), bad.size()), "2.1 corrupted fingerprint rejected");
        CHECK(!StunDetail::VerifyIntegrity(bad.data(), bad.size(), key, pw.size()), "2.1 corrupted integrity");
    }
    { // 2.2 IPv4 response
        const Bytes r = FromHex(kResp22);
        NetAddress a;
        CHECK(ParseBindingResponse(r.data(), r.size(), tx, &a), "2.2 parses");
        CHECK(a == NetAddress::V4(192, 0, 2, 1, 32853) && !a.v6, "2.2 mapped 192.0.2.1:32853");
        CHECK(StunDetail::VerifyIntegrity(r.data(), r.size(), key, pw.size()), "2.2 integrity");
        CHECK(StunDetail::VerifyFingerprint(r.data(), r.size()), "2.2 fingerprint");
        StunTxid other = tx;
        other[11] ^= 1;
        CHECK(!ParseBindingResponse(r.data(), r.size(), other, &a), "2.2 other txid rejected");
        Bytes bad = r;
        bad.back() ^= 0x80;
        CHECK(!ParseBindingResponse(bad.data(), bad.size(), tx, &a), "2.2 bad fingerprint rejected");
        CHECK(!ParseBindingResponse(r.data(), r.size() - 4, tx, &a), "2.2 truncated rejected");
    }
    { // 2.3 IPv6 response
        const Bytes r = FromHex(kResp23);
        NetAddress a;
        CHECK(ParseBindingResponse(r.data(), r.size(), tx, &a), "2.3 parses");
        NetAddress want;
        want.v6 = true;
        const Bytes ip = FromHex("20010db8123456780011223344556677");
        std::memcpy(want.ip.data(), ip.data(), 16);
        want.port = 32853;
        CHECK(a.v6 && a == want, "2.3 mapped 2001:db8:1234:5678:11:2233:4455:6677 port 32853");
        CHECK(StunDetail::VerifyIntegrity(r.data(), r.size(), key, pw.size()), "2.3 integrity");
    }
    { // 2.4 long-term credential (username and password after SASLprep, as the RFC gives them)
        const Bytes r = FromHex(kReq24);
        const std::string user = "\xe3\x83\x9e\xe3\x83\x88\xe3\x83\xaa\xe3\x83\x83\xe3\x82\xaf\xe3\x82\xb9";
        const Crypto::Md5Digest k = StunDetail::LongTermKey(user, "example.org", "TheMatrIX");
        CHECK(k == Crypto::Md5(user + ":example.org:TheMatrIX"), "2.4 key = MD5(user:realm:pass)");
        CHECK(StunDetail::VerifyIntegrity(r.data(), r.size(), k.data(), k.size()), "2.4 integrity (key %s)",
              Hex(k).c_str());
        const Crypto::Md5Digest wrong = StunDetail::LongTermKey(user, "example.org", "TheMatrix");
        CHECK(!StunDetail::VerifyIntegrity(r.data(), r.size(), wrong.data(), wrong.size()), "2.4 wrong password");
        CHECK(!StunDetail::VerifyFingerprint(r.data(), r.size()), "2.4 has no fingerprint");
    }
}

static void TestBinding() {
    const StunTxid tx = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    const Bytes req = BuildBindingRequest(tx);
    T::Msg m;
    CHECK(T::Parse(req.data(), req.size(), &m), "binding request parses");
    CHECK(m.type == 0x0001 && m.tx == tx && req.size() == 28, "binding request type/txid/size %zu", req.size());
    CHECK(T::FpOk(m), "binding request fingerprint");
    CHECK(IsStun(req.data(), req.size()), "binding request is stun");

    const NetAddress v4 = NetAddress::V4(198, 51, 100, 23, 61000);
    NetAddress v6;
    v6.v6 = true;
    v6.ip = {0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0xde, 0xad, 0xbe, 0xef};
    v6.port = 443;
    for (const NetAddress& want : {v4, v6}) {
        T::Build b(0x0101, tx);
        b.X(0x0020, want).Fp();
        NetAddress got;
        CHECK(ParseBindingResponse(b.b.data(), b.b.size(), tx, &got) && got == want, "binding round trip v6=%d",
              int(want.v6));
    }
    { // MAPPED-ADDRESS fallback (old servers)
        T::Build b(0x0101, tx);
        b.A(0x0001, Bytes{0, 1, 0x1F, 0x90, 10, 0, 0, 9});
        NetAddress got;
        CHECK(ParseBindingResponse(b.b.data(), b.b.size(), tx, &got) && got == NetAddress::V4(10, 0, 0, 9, 8080),
              "binding MAPPED-ADDRESS fallback");
    }
    { // error response is not a mapping
        T::Build b(0x0111, tx);
        b.Error(400, "Bad").Fp();
        NetAddress got;
        CHECK(!ParseBindingResponse(b.b.data(), b.b.size(), tx, &got), "binding error not accepted");
    }
}

// ---- fake TURN server -----------------------------------------------------------------------------------------------

struct Rig {
    FakeTurn srv;
    std::deque<Bytes> to_server, to_client;
    std::vector<int64_t> client_send_times;
    std::vector<Bytes> client_sent;
    int64_t now = 0;
    std::vector<std::pair<NetAddress, Bytes>> received;
    bool bad_dest = false;
    std::unique_ptr<TurnClient> c;

    explicit Rig(const std::string& pass = "secret-pass", uint32_t lifetime = 600) {
        srv.to_client = &to_client;
        TurnClient::Config cfg;
        cfg.server = kServer;
        cfg.username = "u-123";
        cfg.password = pass;
        cfg.lifetime_s = lifetime;
        c = std::make_unique<TurnClient>(cfg, [this](const NetAddress& to, const uint8_t* p, size_t n) {
            if (!(to == kServer))
                bad_dest = true;
            to_server.push_back(Bytes(p, p + n));
            client_sent.push_back(Bytes(p, p + n));
            client_send_times.push_back(now);
        });
    }
    void Pump() {
        for (int guard = 0; guard < 1000 && (!to_server.empty() || !to_client.empty()); ++guard) {
            while (!to_server.empty()) {
                Bytes b = std::move(to_server.front());
                to_server.pop_front();
                srv.FromClient(b, now);
            }
            while (!to_client.empty()) {
                Bytes b = std::move(to_client.front());
                to_client.pop_front();
                NetAddress from;
                Bytes payload;
                bool has = false;
                const bool consumed = c->OnDatagram(b.data(), b.size(), now, &from, &payload, &has);
                CHECK(consumed, "server traffic consumed");
                if (has)
                    received.push_back({from, payload});
            }
        }
    }
    void Advance(int64_t us) {
        now += us;
        c->Tick(now);
        Pump();
    }
};

static Bytes B(const char* s) {
    return Bytes(s, s + std::strlen(s));
}

static bool PlainError(const std::string& e) {
    if (e.empty())
        return false;
    for (char ch : e)
        if ((ch >= '0' && ch <= '9') || ch == '.' || ch == ':')
            return false;
    return true;
}

static void TestFlow() {
    Rig r;
    const NetAddress peer = NetAddress::V4(192, 0, 2, 44, 6000);
    NetAddress peer6;
    peer6.v6 = true;
    peer6.ip = {0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 5};
    peer6.port = 7000;
    const NetAddress peer_nochan = NetAddress::V4(192, 0, 2, 99, 7);

    CHECK(!r.c->SendTo(peer, B("x").data(), 1, 0), "SendTo before allocation is false");
    r.c->Permit(peer, 0); // before Start: remembered
    r.c->Start(0);
    CHECK(!r.c->Allocated() && !r.c->Failed(), "allocating");
    r.Pump();
    CHECK(r.c->Allocated(), "allocated after 401 + 438 (error '%s')", r.c->Error().c_str());
    CHECK(r.srv.challenges == 1 && r.srv.unauth_requests == 1, "one 401 challenge (%d)", r.srv.challenges);
    CHECK(r.srv.stale_sent == 1, "one stale nonce answered");
    CHECK(r.srv.allocs == 1, "one allocation (%d)", r.srv.allocs);
    CHECK(r.c->Relayed() == kRelay, "relayed address");
    CHECK(r.c->Mapped() == kClientPublic, "mapped address");
    CHECK(r.srv.perm_reqs == 1 && r.srv.chan_reqs == 1, "Permit before Start ran after allocation (%d %d)",
          r.srv.perm_reqs, r.srv.chan_reqs);
    CHECK(!r.bad_dest, "everything goes to the server");

    // A new peer: data goes out as a Send indication until its ChannelBind succeeds.
    r.c->Permit(peer6, r.now);
    CHECK(r.c->SendTo(peer6, B("hello6").data(), 6, r.now), "send before bound");
    r.Pump(); // CreatePermission is processed before the Send indication, so it is delivered
    CHECK(r.srv.send_inds == 1 && r.srv.chan_data == 0, "first packet as Send indication (%d/%d)", r.srv.send_inds,
          r.srv.chan_data);
    CHECK(!r.srv.to_peer.empty() && r.srv.to_peer.back().first == peer6 && r.srv.to_peer.back().second == B("hello6"),
          "v6 peer got the Send indication payload");
    CHECK(r.c->SendTo(peer6, B("again").data(), 5, r.now), "send after bound");
    r.Pump();
    CHECK(r.srv.chan_data == 1 && r.srv.send_inds == 1, "then ChannelData (%d/%d)", r.srv.send_inds, r.srv.chan_data);
    CHECK(r.srv.to_peer.back().second == B("again"), "ChannelData payload");
    CHECK(r.srv.padded_chan_data == 1, "client pads ChannelData (5 bytes -> 8)");
    CHECK(r.c->SendTo(peer, B("1234").data(), 4, r.now), "v4 peer send");
    r.Pump();
    CHECK(r.srv.chan_data == 2 && r.srv.to_peer.back().first == peer, "v4 ChannelData");

    // Peer -> client over ChannelData (unpadded from the server) and over a Data indication.
    r.srv.FromPeer(peer, B("from-peer"), r.now);
    r.Pump();
    CHECK(r.received.size() == 1 && r.received[0].first == peer && r.received[0].second == B("from-peer"),
          "ChannelData from peer delivered");
    r.srv.refuse_channel_port7 = true;
    r.c->Permit(peer_nochan, r.now);
    r.Pump();
    r.srv.FromPeer(peer_nochan, B("via-data-ind"), r.now);
    r.Pump();
    CHECK(r.received.size() == 2 && r.received[1].first == peer_nochan && r.received[1].second == B("via-data-ind"),
          "Data indication delivered");
    const int si = r.srv.send_inds;
    CHECK(r.c->SendTo(peer_nochan, B("ind").data(), 3, r.now), "refused channel still sends");
    r.Pump();
    CHECK(r.srv.send_inds == si + 1, "refused channel stays on Send indications");

    // Not TURN traffic: not consumed.
    const Bytes junk = B("\x01garbage that is not stun");
    bool has = true;
    CHECK(!r.c->OnDatagram(junk.data(), junk.size(), r.now, nullptr, nullptr, &has) && !has, "non-TURN not consumed");

    // 30 simulated minutes in 1 s steps: refreshes before every expiry; nonce rotates at minute 12.
    r.srv.rotate_nonce_at = 12 * 60'000'000LL;
    const int64_t t0 = r.now;
    int expired = 0;
    for (int s = 0; s < 30 * 60; ++s) {
        r.Advance(1'000'000);
        if (r.srv.alloc_expiry <= r.now)
            ++expired;
        for (auto& p : r.srv.perms)
            if (p.second <= r.now)
                ++expired;
        for (auto& ch : r.srv.chans)
            if (!(ch.second.first.port == 7) && ch.second.second <= r.now)
                ++expired;
    }
    CHECK(r.c->Allocated(), "still allocated after 30 min ('%s')", r.c->Error().c_str());
    CHECK(expired == 0 && r.srv.lapses == 0, "nothing expired (%d, lapses %d)", expired, r.srv.lapses);
    CHECK(r.srv.refreshes == 3, "allocation refreshed 3 times in 30 min (%d)", r.srv.refreshes);
    CHECK(!r.srv.refresh_times.empty() && r.srv.refresh_times[0] - t0 >= 535'000'000 &&
              r.srv.refresh_times[0] - t0 <= 545'000'000,
          "first refresh near lifetime-60 s (%lld s)",
          (long long)(r.srv.refresh_times.empty() ? 0 : (r.srv.refresh_times[0] - t0) / 1'000'000));
    // 3 IPs: each refreshes every 4 min -> 7 times in 30 min; plus the 3 initial requests.
    CHECK(r.srv.perm_reqs == 3 + 3 * 7, "permission refreshes (%d)", r.srv.perm_reqs);
    // 2 bound channels refresh every 8 min -> 3 times; plus 2 initial (the refused one is not retried).
    CHECK(r.srv.chan_reqs == 2 + 2 * 3, "channel refreshes (%d)", r.srv.chan_reqs);
    CHECK(r.srv.stale_sent >= 2 && r.srv.stale_sent <= 6, "rotated nonce answered with 438 and recovered (%d)", r.srv.stale_sent);
    CHECK(r.c->SendTo(peer, B("late").data(), 4, r.now), "late send");
    r.Pump();
    CHECK(r.srv.to_peer.back().second == B("late") && r.srv.to_peer.back().first == peer, "late data via channel");
    r.srv.FromPeer(peer6, B("late6"), r.now);
    r.Pump();
    CHECK(r.received.back().first == peer6 && r.received.back().second == B("late6"), "late v6 data received");

    // Close: Refresh with LIFETIME 0.
    r.c->Close(r.now);
    CHECK(!r.c->Allocated() && !r.c->Failed(), "closed");
    r.Pump();
    CHECK(r.srv.close_seen == 1 && !r.srv.allocated, "server saw LIFETIME 0");
    CHECK(!r.c->SendTo(peer, B("x").data(), 1, r.now), "no send after close");
    const size_t sent = r.client_sent.size();
    r.Advance(60'000'000);
    CHECK(r.client_sent.size() == sent, "nothing more after close");
}

static void TestRetransmitAndGiveUp() {
    Rig r;
    r.srv.silent = true;
    r.c->Start(0);
    for (int i = 0; i < 600 && !r.c->Failed(); ++i)
        r.Advance(100'000);
    CHECK(r.c->Failed(), "fails when the server never answers");
    CHECK(r.c->Error() == "relay server did not answer", "error '%s'", r.c->Error().c_str());
    CHECK(PlainError(r.c->Error()), "plain words");
    CHECK(r.client_sent.size() == 7, "7 sends (%zu)", r.client_sent.size());
    const int64_t want[7] = {0, 500'000, 1'500'000, 3'500'000, 7'500'000, 15'500'000, 31'500'000};
    bool timing = r.client_send_times.size() == 7;
    for (size_t i = 0; timing && i < 7; ++i)
        timing = r.client_send_times[i] >= want[i] && r.client_send_times[i] <= want[i] + 100'000;
    CHECK(timing, "RFC timing 0, .5, 1.5, 3.5, 7.5, 15.5, 31.5 s");
    bool same = true;
    for (const Bytes& b : r.client_sent)
        same &= b == r.client_sent[0];
    CHECK(same, "retransmissions are identical");
    CHECK(r.now >= 39'500'000 && r.now <= 39'600'000, "gave up at 39.5 s (%lld ms)", (long long)(r.now / 1000));

    // Lost packets are recovered by retransmission.
    Rig q;
    q.srv.drop_first = 2;
    q.c->Start(0);
    for (int i = 0; i < 100 && !q.c->Allocated(); ++i)
        q.Advance(100'000);
    CHECK(q.c->Allocated(), "allocated despite 2 lost packets");
}

// API v1.3: relay credentials last 20 minutes. SetCredentials swaps them in on a live allocation; a server that keeps
// the allocation's own username gets the previous ones back, and the allocation lives on.
static void TestRenewCredentials() {
    { // the server takes the new credentials
        Rig r;
        const NetAddress peer = NetAddress::V4(192, 0, 2, 44, 6000);
        r.c->Start(0);
        r.Pump();
        r.c->Permit(peer, r.now);
        r.Pump();
        CHECK(r.c->Allocated(), "allocated");
        const int refreshes = r.srv.refreshes;
        r.srv.user = "u-456";
        r.srv.pass = "new-pass";
        r.c->SetCredentials("u-456", "new-pass", r.now);
        r.Pump();
        CHECK(r.srv.refreshes == refreshes + 1, "a Refresh checks the new credentials at once (%d)", r.srv.refreshes);
        CHECK(r.c->Allocated() && !r.c->Failed() && !r.c->RenewRefused(), "renewed ('%s')", r.c->Error().c_str());
        // the old ones are gone on the server: everything after this must use the new ones
        for (int i = 0; i < 30 * 60; ++i)
            r.Advance(1'000'000);
        CHECK(r.c->Allocated() && !r.c->Failed(), "30 min on the new credentials ('%s')", r.c->Error().c_str());
        CHECK(r.c->SendTo(peer, B("x").data(), 1, r.now), "send after renewal");
    }
    { // the server insists on the allocation's username: back to the old credentials, nothing breaks
        Rig r;
        r.c->Start(0);
        r.Pump();
        CHECK(r.c->Allocated(), "allocated (2)");
        r.c->SetCredentials("u-456", "new-pass", r.now);
        r.Pump();
        CHECK(r.c->RenewRefused() && r.c->Allocated() && !r.c->Failed(), "refused renewal falls back ('%s')",
              r.c->Error().c_str());
        for (int i = 0; i < 20 * 60; ++i)
            r.Advance(1'000'000);
        CHECK(r.c->Allocated() && !r.c->Failed(), "20 min on the old credentials ('%s')", r.c->Error().c_str());
    }
    { // the same credentials again change nothing
        Rig r;
        r.c->Start(0);
        r.Pump();
        const size_t sent = r.client_sent.size();
        r.c->SetCredentials("u-123", "secret-pass", r.now);
        CHECK(r.client_sent.size() == sent && !r.c->RenewRefused(), "no-op for the same credentials");
    }
}

// A signal port that answers relay renewals from a script.
class RenewSignal final : public SignalPort {
public:
    void Publish(const std::vector<Candidate>&) override {}
    bool TakePeer(std::vector<Candidate>*) override { return false; }
    void RequestTurn() override {}
    void RenewTurn() override {
        ++asks;
        pending = true;
    }
    int TakeTurn(TurnCreds* out) override {
        if (!pending)
            return -1;
        if (wait_takes > 0) {
            --wait_takes;
            return 0;
        }
        pending = false;
        if (fail)
            return -1;
        out->username = "u-" + std::to_string(100 + asks);
        out->credential = "p";
        out->ttl_s = 1200;
        return 1;
    }
    int TakeStun(std::vector<NetAddress>*) override { return -1; }
    std::string State() const override { return "linked"; }
    void Bye() override {}
    void Linked() override {}
    PeerInfo Peer() const override { return {}; }
    int asks = 0, wait_takes = 0;
    bool pending = false, fail = false;
};

static void TestRelayRenewer() {
    CHECK(RelayRenewer::DelayUs(1200) == 1080'000'000LL && RelayRenewer::DelayUs(0) == 1080'000'000LL &&
              RelayRenewer::DelayUs(100) == 50'000'000LL,
          "renew 2 minutes before the end (at least half the ttl)");
    Rig r;
    r.c->Start(0);
    r.Pump();
    RenewSignal sig;
    RelayRenewer rn(&sig, 0, 1200);
    rn.Tick(1079'000'000LL, r.c.get());
    CHECK(sig.asks == 0, "not before 18 minutes");
    sig.wait_takes = 2;
    rn.Tick(1080'000'000LL, r.c.get());
    rn.Tick(1080'100'000LL, r.c.get());
    CHECK(sig.asks == 1 && rn.Renewed() == 0, "asked once, waiting");
    rn.Tick(1080'200'000LL, r.c.get());
    CHECK(rn.Renewed() == 1 && rn.NextUs() == 1080'200'000LL + 1080'000'000LL, "renewed, next in 18 minutes");
    sig.fail = true;
    for (int i = 0; i < 10; ++i)
        rn.Tick(rn.NextUs(), r.c.get());
    CHECK(rn.Failed() == 5 && rn.NextUs() == INT64_MAX && sig.asks == 6, "5 failed asks in a row, then no more (%d, %d)",
          rn.Failed(), sig.asks);
    RelayRenewer off(nullptr, 0, 1200);
    off.Tick(INT64_MAX - 1, r.c.get());
    CHECK(off.NextUs() == INT64_MAX, "no signal port: never");
}

static void TestBadCredentials() {
    Rig r("wrong-pass");
    r.srv.stale_once = false;
    r.c->Start(0);
    r.Pump();
    CHECK(r.c->Failed(), "bad credentials fail");
    CHECK(r.c->Error() == "relay refused the credentials", "error '%s'", r.c->Error().c_str());
    CHECK(r.srv.challenges == 2, "one challenge + one refusal (%d)", r.srv.challenges);
    r.Advance(60'000'000);
    CHECK(r.client_sent.size() == 2, "no more requests after failing (%zu)", r.client_sent.size());
}

static void TestForged() {
    // Inject forgeries before the genuine answer to the authenticated Allocate.
    Rig f;
    f.srv.stale_once = false;
    f.c->Start(0);
    f.srv.FromClient(f.to_server.front(), 0); // 401
    f.to_server.pop_front();
    const Bytes challenge = f.to_client.front();
    f.to_client.pop_front();
    bool has = false;
    f.c->OnDatagram(challenge.data(), challenge.size(), 0, nullptr, nullptr, &has);
    CHECK(f.to_server.size() == 1, "authenticated Allocate sent");
    const Bytes auth_req = f.to_server.front();
    f.to_server.pop_front();
    T::Msg req;
    CHECK(T::Parse(auth_req.data(), auth_req.size(), &req), "auth request parses");
    CHECK(req.a.count(0x0006) && req.a.count(0x0014) && req.a.count(0x0015) && req.mi_off && T::FpOk(req),
          "auth request has USERNAME, REALM, NONCE, MESSAGE-INTEGRITY, FINGERPRINT");
    const NetAddress evil = NetAddress::V4(6, 6, 6, 6, 666);
    { // success without MESSAGE-INTEGRITY
        T::Build b(0x0103, req.tx);
        b.X(0x0016, evil).U32(0x000D, 600).Fp();
        f.c->OnDatagram(b.b.data(), b.b.size(), 0, nullptr, nullptr, &has);
        CHECK(!f.c->Allocated(), "unprotected success ignored");
    }
    { // success with the wrong key
        T::Build b(0x0103, req.tx);
        b.X(0x0016, evil).U32(0x000D, 600);
        const auto k = Crypto::Md5("u-123:cloudflare.example:guess");
        b.Mi(k.data(), k.size()).Fp();
        f.c->OnDatagram(b.b.data(), b.b.size(), 0, nullptr, nullptr, &has);
        CHECK(!f.c->Allocated(), "wrong-integrity success ignored");
    }
    { // error with a wrong integrity does not fail us either
        T::Build b(0x0113, req.tx);
        b.Error(486, "Quota");
        const auto k = Crypto::Md5("x:y:z");
        b.Mi(k.data(), k.size()).Fp();
        f.c->OnDatagram(b.b.data(), b.b.size(), 0, nullptr, nullptr, &has);
        CHECK(!f.c->Failed(), "wrong-integrity error ignored");
    }
    { // genuine answer with another txid is ignored
        T::Build b(0x0103, StunTxid{9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9});
        b.X(0x0016, evil).U32(0x000D, 600);
        const auto k = f.srv.Key();
        b.Mi(k.data(), k.size()).Fp();
        f.c->OnDatagram(b.b.data(), b.b.size(), 0, nullptr, nullptr, &has);
        CHECK(!f.c->Allocated(), "unknown txid ignored");
    }
    { // genuine answer with a broken fingerprint
        f.srv.FromClient(auth_req, 0);
        Bytes g = f.to_client.front();
        f.to_client.pop_front();
        Bytes bad = g;
        bad.back() ^= 1;
        f.c->OnDatagram(bad.data(), bad.size(), 0, nullptr, nullptr, &has);
        CHECK(!f.c->Allocated(), "bad fingerprint ignored");
        f.c->OnDatagram(g.data(), g.size(), 0, nullptr, nullptr, &has);
        CHECK(f.c->Allocated() && f.c->Relayed() == kRelay, "genuine answer accepted");
    }
}

static void TestServerErrors() {
    { // the server forgets the allocation: the next Refresh gets 437
        Rig r;
        r.srv.stale_once = false;
        r.c->Start(0);
        r.Pump();
        CHECK(r.c->Allocated(), "allocated");
        r.srv.allocated = false;
        r.Advance(541'000'000);
        CHECK(r.c->Failed() && r.c->Error() == "relay session expired", "437 on refresh -> '%s'",
              r.c->Error().c_str());
        CHECK(PlainError(r.c->Error()), "plain words");
    }
    { // Allocate refused: quota (protected 486) -> plain error, no retry
        Rig r;
        r.srv.stale_once = false;
        r.srv.alloc_error = 486;
        r.c->Start(0);
        r.Pump();
        CHECK(r.c->Failed() && r.c->Error() == "relay is full", "486 -> '%s'", r.c->Error().c_str());
    }
    { // CreatePermission refused: the client stays up, SendTo to that peer is false, other peers still work
        Rig r;
        r.srv.stale_once = false;
        r.srv.refuse_perm_ip_last = 66;
        r.c->Start(0);
        r.Pump();
        const NetAddress bad = NetAddress::V4(192, 0, 2, 66, 1000), good = NetAddress::V4(192, 0, 2, 67, 1000);
        r.c->Permit(bad, r.now);
        r.c->Permit(good, r.now);
        r.Pump();
        CHECK(r.c->Allocated(), "still allocated after 403");
        CHECK(!r.c->SendTo(bad, B("x").data(), 1, r.now), "refused peer: SendTo false");
        CHECK(r.c->SendTo(good, B("y").data(), 1, r.now), "other peer fine");
    }
    { // short lifetime: refresh at lifetime/2
        Rig r("secret-pass", 60);
        r.c->Start(0);
        r.Pump();
        CHECK(r.c->Allocated(), "allocated (60 s)");
        for (int i = 0; i < 31; ++i)
            r.Advance(1'000'000);
        CHECK(r.srv.refreshes == 1, "refresh at 30 s for a 60 s lifetime (%d)", r.srv.refreshes);
    }
    { // Close while allocating: nothing on the wire
        Rig r;
        r.c->Start(0);
        r.c->Close(0);
        const size_t n = r.client_sent.size();
        r.Advance(10'000'000);
        CHECK(r.client_sent.size() == n && !r.c->Allocated() && !r.c->Failed(), "close before allocation");
    }
}

// The relay proxy's socket takes datagrams from anyone: only the TURN server's (address and port) are parsed; a forged
// ChannelData from another sender is dropped and counted, never handed on as the other PC's data.
static void TestForeignSender() {
    Rig r;
    const NetAddress peer = NetAddress::V4(192, 0, 2, 1, 4000);
    r.c->Start(0);
    r.Pump();
    r.c->Permit(peer, r.now);
    r.Pump();
    CHECK(r.c->Allocated() && r.c->Server() == kServer, "allocated, server known");
    r.srv.FromPeer(peer, B("real"), r.now);
    CHECK(r.to_client.size() == 1, "one datagram from the server");
    const Bytes real = r.to_client.front();
    r.to_client.clear();
    NetAddress from;
    Bytes payload;
    bool has = false;
    CHECK(r.c->OnDatagramFrom(kServer, real.data(), real.size(), r.now, &from, &payload, &has) && has &&
              from == peer && payload == B("real"),
          "the server's datagram is delivered");
    // the same bytes (a ChannelData naming the bound channel) from someone else
    const Bytes forged = real;
    NetAddress other_port = kServer;
    other_port.port = uint16_t(kServer.port + 1);
    const NetAddress lan = NetAddress::V4(192, 168, 1, 66, kServer.port);
    for (const NetAddress& who : {lan, other_port, peer}) {
        has = true;
        payload.clear();
        CHECK(!r.c->OnDatagramFrom(who, forged.data(), forged.size(), r.now, &from, &payload, &has) && !has &&
                  payload.empty(),
              "forged ChannelData from another sender dropped");
    }
    CHECK(r.c->DroppedForeign() == 3, "drops counted (%llu)", (unsigned long long)r.c->DroppedForeign());
    // the server as an IPv4-mapped IPv6 address is the same server
    NetAddress mapped;
    mapped.v6 = true;
    mapped.ip[10] = 0xFF;
    mapped.ip[11] = 0xFF;
    for (int i = 0; i < 4; ++i)
        mapped.ip[size_t(12 + i)] = kServer.ip[size_t(i)];
    mapped.port = kServer.port;
    CHECK(r.c->OnDatagramFrom(mapped, real.data(), real.size(), r.now, &from, &payload, &has) && has,
          "v4-mapped server address accepted");
    CHECK(r.c->DroppedForeign() == 3, "no extra drop");
}

static void TestFuzz() {
    Rig r;
    r.c->Start(0);
    r.Pump();
    r.c->Permit(NetAddress::V4(192, 0, 2, 1, 1), 0);
    r.Pump();
    std::mt19937 rng(1234);
    // Mutated copies of real server traffic plus random bytes: nothing crashes (run under ASan/UBSan).
    std::vector<Bytes> seeds = {r.srv.last_response, FromHex(kResp22), FromHex(kResp23), FromHex(kReq24)};
    {
        Bytes cd{0x40, 0x00, 0x00, 0x08, 1, 2, 3};
        seeds.push_back(cd);
    }
    int consumed = 0;
    bool bounded = true;
    for (int i = 0; i < 20000; ++i) {
        Bytes b = seeds[size_t(rng()) % seeds.size()];
        const int muts = 1 + int(rng() % 4);
        for (int k = 0; k < muts && !b.empty(); ++k) {
            switch (rng() % 3) {
            case 0: b[rng() % b.size()] = uint8_t(rng()); break;
            case 1: b.resize(rng() % (b.size() + 1)); break;
            default: b.push_back(uint8_t(rng())); break;
            }
        }
        NetAddress from;
        Bytes payload;
        bool has = false;
        consumed += r.c->OnDatagram(b.data(), b.size(), 0, &from, &payload, &has) ? 1 : 0;
        bounded &= !has || payload.size() <= b.size();
    }
    CHECK(bounded, "fuzz payloads bounded by the datagram");
    CHECK(consumed > 0, "fuzz ran (%d consumed)", consumed);
    NetAddress a;
    for (int i = 0; i < 2000; ++i) {
        Bytes b(rng() % 64);
        for (auto& x : b)
            x = uint8_t(rng());
        if (b.size() >= 8) {
            b[0] &= 0x3F;
            b[4] = 0x21, b[5] = 0x12, b[6] = 0xA4, b[7] = 0x42;
        }
        (void)ParseBindingResponse(b.data(), b.size(), StunTxid{}, &a);
    }
    CHECK(true, "binding parser survived random input");
}

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    TestRfc5769();
    TestBinding();
    TestFlow();
    TestRetransmitAndGiveUp();
    TestBadCredentials();
    TestRenewCredentials();
    TestRelayRenewer();
    TestForged();
    TestServerErrors();
    TestForeignSender();
    TestFuzz();
    return Check::Finish("traversal_stun_test");
}
