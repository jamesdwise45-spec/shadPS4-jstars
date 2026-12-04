// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// handshake_test.cpp -- comparison and refusal texts (symmetric, plain language, no forbidden words), packet round trips
// and truncation, the state machine, and the CPU math digest.

#include <cctype>
#include <cstdio>
#include <cstring>
#include <string>

#include "jstars/net/handshake.h"
#include "jstars/netcore/rng.h"
#include "jstars/netcore/tests/check.h"
#include "jstars/netcore/types.h"

using namespace JStars::Net;

static HandshakeInfo Base(Role r) {
    HandshakeInfo i;
    i.role = r;
    i.core_protocol = JStars::Netcore::kProtocolVersion;
    i.build_id = 0x1111;
    i.build_label = "tb1-aaaa";
    i.game_version = 102;
    i.eboot_sha256.fill(0x5A);
    i.config_digest = 7;
    i.determinism_digest = 9;
    i.mxcsr = 0x1F80;
    i.input_delay = 2;
    i.session_nonce = 0xFEEDFACE;
    return i;
}

static std::string Lower(std::string s) {
    for (auto& c : s)
        c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

static void CheckText(const std::string& t) {
    const std::string l = Lower(t);
    CHECK(l.find(std::string("roll") + "back") == std::string::npos, "text names the netcode technique: %s", t.c_str());
    CHECK(l.find(":\\") == std::string::npos && l.find("/users/") == std::string::npos, "path in text: %s", t.c_str());
    CHECK(l.find(" ai ") == std::string::npos, "text: %s", t.c_str());
}

// Truncated recip: emulates a CPU with different approximation tables.
static void OtherCpuRecip(const float in[4], float rc[4], float rs[4]) {
    IntrinsicRecip(in, rc, rs);
    uint32_t u;
    std::memcpy(&u, &rc[1], 4);
    u ^= 1;
    std::memcpy(&rc[1], &u, 4);
}

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    const HandshakeInfo h = Base(Role::Host), j = Base(Role::Join);
    uint8_t buf0[512];

    CHECK(Compare(h, j).Ok() && Compare(j, h).Ok(), "equal infos accepted");
    CHECK(Compare(h, j).message.empty(), "no message when accepted");

    struct Case {
        const char* name;
        void (*mut)(HandshakeInfo&);
        Refusal want;
        const char* phrase;
    } cases[] = {
        {"core", [](HandshakeInfo& i) { i.core_protocol = 77; }, Refusal::CoreVersion, "different netplay version"},
        {"role", [](HandshakeInfo& i) { i.role = Role::Host; }, Refusal::BothHost, "Both players chose Host"},
        {"nonce", [](HandshakeInfo& i) { i.session_nonce = 1; }, Refusal::Session, "earlier session"},
        {"build", [](HandshakeInfo& i) { i.build_id = 2; i.build_label = "tb1-bbbb"; }, Refusal::Build,
         "The other player is on build"},
        {"gamever", [](HandshakeInfo& i) { i.game_version = 100; }, Refusal::GameVersion, "Game version differs"},
        {"eboot", [](HandshakeInfo& i) { i.eboot_sha256[31] = 0; }, Refusal::Eboot, "Game version differs"},
        {"config", [](HandshakeInfo& i) { i.config_digest = 8; }, Refusal::Config, "Match settings differ"},
        {"digest", [](HandshakeInfo& i) { i.determinism_digest = 10; }, Refusal::CpuMath,
         "These two PCs can't play each other yet. Please send a support bundle from both PCs."},
        {"mxcsr", [](HandshakeInfo& i) { i.mxcsr = 0x9FC0; }, Refusal::CpuMath, "can't play each other yet"},
        {"delay", [](HandshakeInfo& i) { i.input_delay = 4; }, Refusal::Delay, "Input delay setting differs"},
    };
    for (const Case& c : cases) {
        HandshakeInfo other = j;
        c.mut(other);
        const Verdict a = Compare(h, other), b = Compare(other, h);
        CHECK(a.reason == c.want, "%s: reason %d want %d", c.name, int(a.reason), int(c.want));
        CHECK(a.reason == b.reason, "%s: not symmetric", c.name);
        CHECK(a.message.find(c.phrase) != std::string::npos, "%s: '%s'", c.name, a.message.c_str());
        CheckText(a.message);
        CheckText(b.message);
    }
    {
        HandshakeInfo other = j;
        other.build_id = 2;
        other.build_label = "tb1-bbbb";
        const std::string m = Compare(h, other).message;
        CHECK(m.find("on build tb1-bbbb; you are on build tb1-aaaa") != std::string::npos, "build text: %s", m.c_str());
        std::printf("  example: %s\n", m.c_str());
        other.input_delay = 4;
        other.build_id = h.build_id;
        CHECK(Compare(h, other).message.find("theirs 4, yours 2") != std::string::npos, "delay text");
        HandshakeInfo bj = h;
        bj.role = Role::Join;
        CHECK(Compare(bj, j).reason == Refusal::BothJoin, "both join");
    }
    // eboot hash unknown (could not be computed) on one or both PCs: the check is skipped, not refused (N3a)
    {
        HandshakeInfo unk = j;
        unk.eboot_sha256 = kEbootUnknown;
        CHECK(!EbootKnown(unk.eboot_sha256) && EbootKnown(h.eboot_sha256), "unknown marker");
        CHECK(Compare(h, unk).Ok() && Compare(unk, h).Ok(), "one PC unknown: accepted both ways");
        HandshakeInfo hu = h;
        hu.eboot_sha256 = kEbootUnknown;
        CHECK(Compare(hu, unk).Ok(), "both unknown: accepted");
        // unknown does not hide the other checks
        unk.config_digest = 8;
        CHECK(Compare(h, unk).reason == Refusal::Config, "unknown eboot, other setting still compared");
        // unknown survives the wire as unknown
        const size_t n = EncodeHello(hu, false, buf0, sizeof buf0);
        HandshakeInfo back;
        bool hy = true;
        CHECK(n > 0 && DecodeHello({buf0, n}, back, hy) && !EbootKnown(back.eboot_sha256), "unknown round trip");
        // two real hashes that differ are still refused
        HandshakeInfo d = j;
        d.eboot_sha256[0] ^= 1;
        CHECK(Compare(h, d).reason == Refusal::Eboot, "known and different: refused");
    }
    for (int r = 0; r <= int(Refusal::Timeout); ++r) {
        const std::string t = RefusalText(Refusal(r), h, j);
        CHECK(r == 0 ? t.empty() : !t.empty(), "text for %d", r);
        CheckText(t);
    }
    CHECK(RefusalText(Refusal::NetVersion, uint8_t(3)).find("theirs 3") != std::string::npos, "net version text");

    // ---- packets
    uint8_t buf[256];
    {
        HandshakeInfo x = h;
        x.build_label = std::string("ok\x01label");
        const size_t n = EncodeHello(x, true, buf, sizeof buf);
        CHECK(n > 0, "hello encodes");
        HandshakeInfo back;
        bool hy = false;
        CHECK(DecodeHello({buf, n}, back, hy), "hello decodes");
        CHECK(hy, "have_yours");
        CHECK(back.build_label == "ok?label", "label sanitized: %s", back.build_label.c_str());
        CHECK(back.build_id == x.build_id && back.eboot_sha256 == x.eboot_sha256 && back.mxcsr == x.mxcsr &&
                  back.determinism_digest == x.determinism_digest && back.config_digest == x.config_digest &&
                  back.session_nonce == x.session_nonce && back.input_delay == x.input_delay && back.role == x.role &&
                  back.game_version == x.game_version && back.core_protocol == x.core_protocol,
              "hello round trip");
        for (size_t k = 0; k < n; ++k)
            CHECK(!DecodeHello({buf, k}, back, hy), "truncated hello %zu accepted", k);
        NetHeader nh;
        CHECK(DecodeNetHeader({buf, n}, nh) && nh.type == NetPacket::Hello && nh.nonce == x.session_nonce, "header");
        CHECK(IsNetPacket(buf, n), "magic");
        buf[2] = 9; // another layer version: header still readable, body refused
        CHECK(DecodeNetHeader({buf, n}, nh) && nh.version == 9 && !DecodeHello({buf, n}, back, hy), "version byte");
        // long label is cut
        x.build_label = std::string(80, 'x');
        const size_t n2 = EncodeHello(x, false, buf, sizeof buf);
        CHECK(n2 > 0 && DecodeHello({buf, n2}, back, hy) && back.build_label.size() == kMaxBuildLabel, "long label");
        // fuzz
        JStars::Netcore::Rng rng(5);
        int ok = 0;
        for (int k = 0; k < 100000; ++k) {
            uint8_t f[128];
            const size_t len = rng.Below(sizeof f);
            for (size_t q = 0; q < len; ++q)
                f[q] = uint8_t(rng.Next());
            if (k % 2 && len >= 4) {
                f[0] = 'J';
                f[1] = 'H';
                f[2] = kNetVersion;
                f[3] = uint8_t(1 + rng.Below(3));
            }
            EndCode ec;
            int32_t fr;
            ok += DecodeHello({f, len}, back, hy) ? 1 : 0;
            ok += DecodeEnd({f, len}, ec, fr) ? 1 : 0;
        }
        CHECK(true, "fuzz decoded %d", ok);
    }
    {
        const size_t n = EncodeEnd(42, EndCode::Desync, 777, buf, sizeof buf);
        EndCode c;
        int32_t f;
        CHECK(n && DecodeEnd({buf, n}, c, f) && c == EndCode::Desync && f == 777, "end round trip");
        CHECK(!DecodeEnd({buf, n - 1}, c, f), "truncated end");
        const size_t w = EncodeWrongSession(55, buf, sizeof buf);
        NetHeader nh;
        CHECK(w && DecodeNetHeader({buf, w}, nh) && nh.type == NetPacket::WrongSession && nh.nonce == 55, "wrong session");
    }

    // ---- state machine
    {
        Handshake a(h, 15000), b(j, 15000);
        a.Start(0);
        b.Start(0);
        int64_t t = 0;
        uint8_t pa[256], pb[256];
        for (int round = 0; round < 10 && (a.GetState() == Handshake::State::Pending ||
                                           b.GetState() == Handshake::State::Pending);
             ++round, t += 100'000) {
            a.Poll(t);
            b.Poll(t);
            const bool sa = a.WantSend(t), sb = b.WantSend(t);
            const size_t na = sa ? a.BuildHello(pa, sizeof pa) : 0;
            const size_t nb = sb ? b.BuildHello(pb, sizeof pb) : 0;
            HandshakeInfo x;
            bool hy;
            if (na && round != 0 && DecodeHello({pa, na}, x, hy)) // first Hello from a is lost
                b.OnHello(x, hy, t);
            if (nb && DecodeHello({pb, nb}, x, hy))
                a.OnHello(x, hy, t);
        }
        CHECK(a.GetState() == Handshake::State::Agreed && b.GetState() == Handshake::State::Agreed,
              "state machine agrees (%d, %d)", int(a.GetState()), int(b.GetState()));
        Handshake c(h, 1000);
        c.Start(0);
        c.Poll(500'000);
        CHECK(c.GetState() == Handshake::State::Pending, "not yet timed out");
        c.Poll(1'500'000);
        CHECK(c.GetState() == Handshake::State::TimedOut && c.GetVerdict().reason == Refusal::Timeout, "timeout");
        Handshake forever(h, 0);
        forever.Start(0);
        forever.Poll(int64_t(3600) * 1'000'000);
        CHECK(forever.GetState() == Handshake::State::Pending, "host waits forever");
        Handshake v(j, 1000);
        v.OnVersionMismatch(4);
        CHECK(v.GetState() == Handshake::State::Refused && v.GetVerdict().reason == Refusal::NetVersion, "version");
        Handshake s(j, 1000);
        s.OnWrongSession();
        CHECK(s.GetVerdict().reason == Refusal::Session &&
                  s.GetVerdict().message.find("Ask the host for the current code") != std::string::npos,
              "wrong session text");
    }

    // ---- long config text (> 255 bytes): extension field, older readers, the named key
    {
        // a text like the tester profile's, grown past the first field: 25 more words "keyNN=vvv..."
        std::string text = "mode=base build=tb1-aaaa";
        for (int k = 0; k < 25; ++k) {
            char w[48];
            std::snprintf(w, sizeof w, " key%02d=%s", k, k == 20 ? "late" : "vvvvvvvvvvvvvvvvvvvvvvv");
            text += w;
        }
        CHECK(text.size() > 600 && text.size() <= kMaxConfigText, "test text %zu bytes", text.size());
        HandshakeInfo x = Base(Role::Host);
        x.build_label = std::string(kMaxBuildLabel, 'b');
        x.config_text = text;
        uint8_t big[1500];
        size_t n = EncodeHello(x, true, big, sizeof big);
        HandshakeInfo back;
        bool hy = false;
        CHECK(n > 0 && DecodeHello({big, n}, back, hy), "long hello round trip");
        CHECK(back.config_text == text && !back.config_text_partial, "full text back (%zu)", back.config_text.size());
        // the largest Hello stays VPN-safe
        x.config_text = std::string(kMaxConfigText + 50, 'z');
        for (size_t k = 9; k < x.config_text.size(); k += 10)
            x.config_text[k] = ' ';
        n = EncodeHello(x, true, big, sizeof big);
        CHECK(n > 0 && n <= 1200, "largest hello %zu bytes <= 1200", n);
        CHECK(DecodeHello({big, n}, back, hy) && back.config_text.size() == kMaxConfigText, "cut at kMaxConfigText");
        // a 1200-byte buffer (host_loop tx_) holds it
        CHECK(EncodeHello(x, true, big, 1200) == n, "fits host_loop tx_");

        // first field: whole words only, so a reader of an earlier build sees complete key=value pairs
        x.config_text = text;
        n = EncodeHello(x, false, big, sizeof big);
        HandshakeInfo plain = x;
        plain.config_text.clear();
        const size_t fixed = EncodeHello(plain, false, big, sizeof big); // the fixed part alone
        uint8_t again[1500];
        n = EncodeHello(x, false, again, sizeof again);
        CHECK(n > fixed + 3, "has trailing fields");
        const uint8_t cl = again[fixed];
        CHECK(cl <= kLegacyConfigText && cl > 200, "first field %u bytes", cl);
        CHECK(text[cl] == ' ' && text[cl - 1] != ' ' && again[fixed + 1 + cl] == kConfigExtTag, "cut before a space");
        // truncations: only the cuts at a field end (or within 2 bytes of the extension tag) still decode
        for (size_t k = 0; k < n; ++k) {
            const bool field_end = k == fixed || (k >= fixed + 1 + cl && k <= fixed + 1 + cl + 2);
            CHECK(DecodeHello({again, k}, back, hy) == field_end, "truncation at %zu", k);
        }
        // an earlier build's reader: stops after the first field (simulate: drop the extension)
        HandshakeInfo old;
        CHECK(DecodeHello({again, fixed + 1 + cl}, old, hy) && old.config_text == text.substr(0, cl), "older-style hello");
        CHECK(!old.config_text_partial, "a short first field is complete");
        // an earlier build's writer: raw cut at 255, no extension -> partial
        uint8_t raw[1500];
        std::memcpy(raw, again, fixed);
        raw[fixed] = 255;
        std::memcpy(raw + fixed + 1, text.data(), 255);
        CHECK(DecodeHello({raw, fixed + 256}, old, hy) && old.config_text_partial && old.config_text.size() == 255,
              "raw 255 cut is partial");
        // a bad extension length is refused
        uint8_t bad[1500];
        std::memcpy(bad, again, n);
        bad[fixed + 1 + cl + 1] = 0xFF;
        bad[fixed + 1 + cl + 2] = 0xFF;
        CHECK(!DecodeHello({bad, n}, old, hy), "oversize extension refused");

        // the refusal names the key that differs, even past the first 255 bytes
        HandshakeInfo h1 = Base(Role::Host), j1 = Base(Role::Join);
        h1.config_text = text;
        std::string other = text;
        other.replace(other.find("key20=late"), 10, "key20=soon");
        j1.config_text = other;
        j1.config_digest = 8;
        uint8_t hb[1500];
        const size_t hn = EncodeHello(j1, false, hb, sizeof hb);
        HandshakeInfo jr;
        CHECK(DecodeHello({hb, hn}, jr, hy), "join hello decodes");
        const Verdict v = Compare(h1, jr);
        CHECK(v.reason == Refusal::Config &&
                  v.message == "Match settings differ between the two PCs: a different build. Both players need the same build.",
              "an internal key reads as a different build: %s", v.message.c_str());
        CHECK(v.message.find("key20") == std::string::npos, "the key itself is never shown");
        // the log words still name it, even past the first 255 bytes
        CHECK(ConfigDifferenceDetail(h1.config_text, jr.config_text, h1.config_text_partial, jr.config_text_partial) ==
                  "key20 differs (theirs soon, yours late)",
              "log names the key: %s",
              ConfigDifferenceDetail(h1.config_text, jr.config_text, h1.config_text_partial, jr.config_text_partial).c_str());
        CHECK(Compare(jr, h1).reason == Refusal::Config, "symmetric");
        // against a partial text, a key it never saw is not called "not set"
        HandshakeInfo cut = jr;
        cut.config_text = other.substr(0, 255);
        cut.config_text_partial = true;
        const Verdict vp = Compare(h1, cut);
        CHECK(vp.reason == Refusal::Config && vp.message.find("not set") == std::string::npos, "partial: %s",
              vp.message.c_str());
        // Base against Enhanced (the lobby refuses it first; this is the backstop): one plain sentence naming both modes
        HandshakeInfo hm = Base(Role::Host), jm = Base(Role::Join);
        hm.config_text = "mode=base build=tb1-aaaa window=8";
        jm.config_text = "mode=enhanced build=tb1-aaaa window=8";
        jm.config_digest = 8;
        const Verdict vm = Compare(hm, jm);
        CHECK(vm.reason == Refusal::Config && vm.message == "The other player is set to Enhanced mode and you are on Base. "
                                                            "Both players need the same mode: change Mode in the launcher.",
              "mode mismatch: %s", vm.message.c_str());
        const Verdict vm2 = Compare(jm, hm);
        CHECK(vm2.message.find("set to Base mode and you are on Enhanced") != std::string::npos, "mode mismatch, other side: %s",
              vm2.message.c_str());
    }

    // ---- CPU math digest
    {
        const uint64_t d1 = DeterminismDigest(), d2 = DeterminismDigest(IntrinsicRecip);
        CHECK(d1 == d2 && d1 != 0, "digest stable");
        CHECK(DeterminismDigest(OtherCpuRecip) != d1, "one-bit difference in one lane changes the digest");
        const uint32_t m = ReadMxcsr();
        CHECK((m & 0x3F) == 0, "sticky flags masked");
        RESULT("cpu_math_digest_intrinsics", "%016llx", (unsigned long long)d1);
        RESULT("mxcsr", "%04x", m);
#if defined(_M_X64) || defined(__x86_64__)
        CHECK(m == 0x1F80, "default MXCSR on the test thread is 0x1F80 (got %04x)", m);
#endif
    }
    return Check::Finish("handshake_test");
}
