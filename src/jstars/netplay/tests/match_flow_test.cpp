// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// match_flow_test.cpp -- host test of src/jstars/netplay/match_flow.h (several matches over one link) and session_header.h (the handshake
// header it reads): match session ids (match 0 = the plan's id, never 0, never the plan's id after it, distinct per match), the classes of a
// received datagram (current, beacon, newer within kMatchAhead, older, foreign), the host's beacon, two PCs whose match counters drift apart
// and meet again through the newer-wins rule, and the header's round trip and refusals. lobby_api.h is compiled here too (declarations only).
// Written for this fork. No game, no sockets.
#include "../lobby_api.h"
#include "../match_flow.h"
#include "../session_header.h"

#include <cstdio>
#include <cstring>
#include <random>
#include <set>
#include <vector>

static int fails = 0, checks = 0;
#define CHECK(c) do { checks++; if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)
using namespace JStars::Netplay;
using namespace JStars::Netplay::MatchFlow;
namespace SH = JStars::Netplay::SessionHeader;

static std::vector<uint8_t> datagram(SH::Msg m, uint64_t session, uint16_t payload)
{
    std::vector<uint8_t> b; SH::put_header(b, m, session, payload);
    for (uint16_t i = 0; i < payload; i++) b.push_back((uint8_t)(0xA0 + i));
    return b;
}

static void test_header()
{
    for (uint64_t s : { 0ull, 1ull, 0x0123456789ABCDEFull, ~0ull })
        for (uint16_t pl : { (uint16_t)0, (uint16_t)1, (uint16_t)37 })
            for (int m = 1; m <= 5; m++) {
                const std::vector<uint8_t> b = datagram((SH::Msg)m, s, pl);
                CHECK(b.size() == SH::kHeaderSize + pl);
                SH::Header h;
                CHECK(SH::decode_header(b.data(), b.size(), &h) == SH::Reason::None && h.session == s && h.payload == pl && h.msg == (SH::Msg)m);
            }
    std::vector<uint8_t> b = datagram(SH::Msg::Hello, 0x77, 4);
    SH::Header h; h.session = 99;
    CHECK(SH::decode_header(nullptr, 0, &h) == SH::Reason::Short && h.session == 99);
    CHECK(SH::decode_header(b.data(), SH::kHeaderSize - 1, &h) == SH::Reason::Short);
    CHECK(SH::decode_header(b.data(), b.size() - 1, &h) == SH::Reason::Length);                 // payload length does not match
    { std::vector<uint8_t> c = b; c.push_back(0); CHECK(SH::decode_header(c.data(), c.size(), &h) == SH::Reason::Length); }
    { std::vector<uint8_t> c = b; c[0] = 'X'; CHECK(SH::decode_header(c.data(), c.size(), &h) == SH::Reason::Magic); }
    { std::vector<uint8_t> c = b; c[1] = 'X'; CHECK(SH::decode_header(c.data(), c.size(), &h) == SH::Reason::Magic); }
    { std::vector<uint8_t> c = b; c[2] = 2; CHECK(SH::decode_header(c.data(), c.size(), &h) == SH::Reason::Version); }
    { std::vector<uint8_t> c = b; c[3] = 0; CHECK(SH::decode_header(c.data(), c.size(), &h) == SH::Reason::Type); }
    { std::vector<uint8_t> c = b; c[3] = 6; CHECK(SH::decode_header(c.data(), c.size(), &h) == SH::Reason::Type); }
    CHECK(h.session == 99);                                                                         // a refusal never writes the header
    CHECK(SH::decode_header(b.data(), b.size(), nullptr) == SH::Reason::None);
    // the session id is little-endian at bytes 4..11
    { const std::vector<uint8_t> c = datagram(SH::Msg::Start, 0x0807060504030201ull, 0);
      for (int i = 0; i < 8; i++) CHECK(c[4 + i] == i + 1); }
}

static void test_session_ids()
{
    std::mt19937_64 r(5);
    std::vector<uint64_t> bases = { 0, 1, 2, 0x9e3779b97f4a7c15ull, ~0ull, 0x6400 };
    for (int i = 0; i < 200; i++) bases.push_back(r());
    for (uint64_t base : bases) {
        CHECK(match_session_id(base, 0) == base);                         // the first match is the link's session
        std::set<uint64_t> seen = { base };
        for (uint32_t k = 1; k <= 64; k++) {
            const uint64_t id = match_session_id(base, k);
            CHECK(id != 0 && id != base);
            CHECK(seen.insert(id).second);                                 // different for every match of the link
            CHECK(id == match_session_id(base, k));                        // both PCs compute the same id
        }
    }
    // two links never share their next match's id in a sample (another plan, another series)
    std::set<uint64_t> next;
    for (uint64_t b = 1; b <= 2000; b++) next.insert(match_session_id(b, 1));
    CHECK(next.size() == 2000);
}

static void test_peek()
{
    const uint64_t base = 0x0123456789ABCDEFull;
    for (uint32_t cur : { 0u, 1u, 5u, 40u }) {
        uint32_t to = 777;
        // current match: a message, or the host's beacon (header only)
        { auto b = datagram(SH::Msg::Hello, match_session_id(base, cur), 9); CHECK(match_peek(base, cur, b.data(), b.size(), &to) == MatchMsg::Current && to == 777); }
        { auto b = match_beacon(base, cur); CHECK(b.size() == SH::kHeaderSize && match_peek(base, cur, b.data(), b.size(), &to) == MatchMsg::Beacon && to == 777); }
        // a newer match, up to kMatchAhead ahead: re-arm there (a message or a beacon)
        for (uint32_t d = 1; d <= kMatchAhead; d++) {
            auto b = datagram(SH::Msg::Start, match_session_id(base, cur + d), 3); to = 0;
            CHECK(match_peek(base, cur, b.data(), b.size(), &to) == MatchMsg::Newer && to == cur + d);
            auto bb = match_beacon(base, cur + d); to = 0;
            CHECK(match_peek(base, cur, bb.data(), bb.size(), &to) == MatchMsg::Newer && to == cur + d);
        }
        CHECK(match_peek(base, cur, datagram(SH::Msg::Start, match_session_id(base, cur + 1), 3).data(), SH::kHeaderSize + 3, nullptr) == MatchMsg::Newer);
        // further ahead than kMatchAhead: not taken as a newer match
        { auto b = datagram(SH::Msg::Start, match_session_id(base, cur + kMatchAhead + 1), 3); CHECK(match_peek(base, cur, b.data(), b.size(), &to) == MatchMsg::Foreign); }
        // an earlier match of this link: dropped
        for (uint32_t k = 0; k < cur; k++) { auto b = datagram(SH::Msg::Cancel, match_session_id(base, k), 1); CHECK(match_peek(base, cur, b.data(), b.size(), &to) == MatchMsg::Older); }
        // another link's session, a malformed datagram: for the handshake objects
        { auto b = datagram(SH::Msg::Hello, match_session_id(base + 1, cur), 2); CHECK(match_peek(base, cur, b.data(), b.size(), &to) == MatchMsg::Foreign); }
        { auto b = datagram(SH::Msg::Hello, match_session_id(base, cur), 2); b[0] = 0; CHECK(match_peek(base, cur, b.data(), b.size(), &to) == MatchMsg::Foreign); }
        { auto b = datagram(SH::Msg::Hello, match_session_id(base, cur), 2); CHECK(match_peek(base, cur, b.data(), b.size() - 1, &to) == MatchMsg::Foreign); }
        CHECK(match_peek(base, cur, nullptr, 0, &to) == MatchMsg::Foreign);
    }
    // the beacon is a KeepAlive header with no payload under the match's session id
    { const auto b = match_beacon(base, 3); SH::Header h;
      CHECK(SH::decode_header(b.data(), b.size(), &h) == SH::Reason::None && h.msg == SH::Msg::KeepAlive && h.payload == 0 && h.session == match_session_id(base, 3)); }
}

// Two PCs keep their own match counters; each ended match makes a PC arm k + 1, but some ends are seen by one PC only (it arms twice). Every
// datagram goes through match_peek: Newer re-arms, Older is dropped. Both PCs must meet on the same match, the newer one, and never go back.
static void test_drift()
{
    std::mt19937 r(11);
    const uint64_t base = 0xFEEDu;
    int met = 0;
    for (int run = 0; run < 500; run++) {
        uint32_t k[2] = { 0, 0 };
        const int extra = (int)(r() % 4);
        const int who = (int)(r() % 2);
        for (int e = 0; e < extra; e++) k[who]++;                         // one PC armed extra matches the other never saw end
        const uint32_t want = k[who];
        bool back = false;
        for (int step = 0; step < 20 && k[0] != k[1]; step++) {
            const int from = (int)(r() % 2), to = 1 - from;
            const std::vector<uint8_t> b = r() % 2 ? match_beacon(base, k[from]) : datagram(SH::Msg::Hello, match_session_id(base, k[from]), 4);
            uint32_t nk = 0;
            const MatchMsg c = match_peek(base, k[to], b.data(), b.size(), &nk);
            if (c == MatchMsg::Newer) { if (nk < k[to]) back = true; k[to] = nk; }
            else CHECK(c == MatchMsg::Older || c == MatchMsg::Current || c == MatchMsg::Beacon);
        }
        CHECK(!back && k[0] == k[1] && k[0] == want);
        met += k[0] == k[1];
    }
    CHECK(met == 500);
}

// lobby_api.h: the phase texts and a minimal implementation of the interface (it must stay implementable as declared)
struct NoLink : Lobby::Api {
    bool open(const Lobby::Config&) override { return false; }
    void close() override {}
    std::string reason() const override { return "no link in this test"; }
    Lobby::Phase phase() const override { return Lobby::Phase::Off; }
    bool match_begin() override { return false; }
    void match_end() override {}
    uint32_t match_index() const override { return 0; }
};
static void test_lobby_api()
{
    CHECK(!std::strcmp(Lobby::phase_text(Lobby::Phase::Off), "off") && !std::strcmp(Lobby::phase_text(Lobby::Phase::Handshake), "handshake"));
    CHECK(!std::strcmp(Lobby::phase_text(Lobby::Phase::Armed), "armed") && !std::strcmp(Lobby::phase_text(Lobby::Phase::Running), "running"));
    CHECK(!std::strcmp(Lobby::phase_text(Lobby::Phase::Ended), "ended") && !std::strcmp(Lobby::phase_text((Lobby::Phase)9), "?"));
    NoLink n; Lobby::Api& a = n; Lobby::Config c; c.role = Lobby::Role::Join; c.join = "127.0.0.1:7000";
    CHECK(!a.open(c) && !a.reason().empty() && a.phase() == Lobby::Phase::Off && !a.match_begin() && a.match_index() == 0);
    a.match_end(); a.close();
}

int main()
{
    test_header();
    test_session_ids();
    test_peek();
    test_drift();
    test_lobby_api();
    std::printf("match_flow_test: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
