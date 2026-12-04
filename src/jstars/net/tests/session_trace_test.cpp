// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// session_trace_test.cpp -- the session trace (session_trace.h) as the resim glue drives it: frames run with a
// predicted remote input, a rewind when the real input arrives, the confirmed frames written with the local raw pad
// and the prediction-miss marks, checksums kept every N frames, net / voice / audio / hitch lines, the end (replay
// renamed, events closed) and the folder holding exactly replay.jrp + events.jsonl.

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "jstars/net/session_trace.h"
#include "jstars/netcore/tests/check.h"

using namespace JStars;
using namespace JStars::Net;
namespace fs = std::filesystem;
using Netcore::Frame;

namespace {
fs::path U8(const std::string& s) {
    return fs::path(std::u8string(s.begin(), s.end()));
}
std::string ReadAll(const std::string& p) {
    std::ifstream in(U8(p), std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}
} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    const std::string work = argc > 1 && argv[argc - 1][0] != '-' ? argv[argc - 1] : ".";

    Trace::Config c;
    c.dir = Replay::SessionDir("", work, 0xfeed0000beef0001ull, "host");
    c.header.side = "host";
    c.header.session_id = 0xfeed0000beef0001ull;
    c.header.local_player = 0;
    c.header.window = 8;
    c.check_every = 30;
    Trace::Session t;
    int64_t now = 1'000'000;
    std::string err;
    CHECK(t.Open(c, now, &err), "open: %s", err.c_str());

    // The remote player (p2) presses CROSS on frames 100..140; this PC predicts "same as before", so frame 100 first
    // runs with the old input and is re-run once the real one arrives 3 frames later.
    const auto real = [](Frame f) {
        Netcore::InputFrame in{};
        in[0].buttons = uint16_t((f / 10) & 0xF);
        in[1].buttons = (f >= 100 && f < 140) ? 0x4000 : 0;
        in[0].flags = in[1].flags = Netcore::kInputFlagConnected;
        return in;
    };
    Frame confirmed = -1;
    for (Frame f = 0; f < 300; ++f) {
        now += 33'333;
        Netcore::InputFrame pred = real(f);
        if (f >= 100 && f < 103) {
            pred[1].buttons = 0; // predicted wrong
        }
        Replay::LocalRaw raw;
        raw.buttons = pred[0].buttons | 0x100000u; // touch pad click: never sent
        raw.l2 = 200;
        // The resim phase runs frames 60..199 (first runs); re-runs never change what the first run recorded.
        t.Ran(f, pred, false, &raw, int(f & 1), f >= 60 && f < 200);
        if (f == 103) {
            t.Rewind(now, 103, 100, real(100));
            for (Frame g = 100; g <= 103; ++g) {
                t.Ran(g, real(g), true, nullptr, int(g & 1), false);
            }
        }
        // confirmation lags 3 frames
        while (confirmed + 3 < f) {
            ++confirmed;
            t.Confirmed(confirmed, real(confirmed));
            t.Checksum(confirmed, Replay::CheckKind::Session, 0x1000 + uint64_t(confirmed), {});
        }
        t.Boundary(now, f, 0);
        Trace::NetSample s;
        s.rtt_ms = 40 + (f % 3);
        s.sent = uint64_t(f) * 2;
        s.received = uint64_t(f) * 2 - uint64_t(f / 50);
        s.held_frames = uint64_t(f / 20);
        s.resims = f >= 103 ? 1 : 0;
        s.confirmed = confirmed;
        s.current = f;
        t.Net(now, f, s);
        if (f == 150) {
            t.Voice(now, f, {1, 1, 0, 0}, 0x21, 0x21);
            t.Audio(now, f, {1, 0, 0, 250'000});
        }
    }
    now += 450'000; // a stall of the main thread
    t.Boundary(now, 300, 0);
    Trace::Session::EndInfo e;
    e.frame = confirmed;
    e.code = 3;
    e.reason = "desync";
    e.message = "Match stopped: the two games went out of sync";
    e.part = 2;
    e.part_names = "fighter0.st";
    t.End(now, e);
    t.End(now, e); // once
    CHECK(t.Ended() && t.Misses() == 3 && t.Rewinds() == 1, "misses %llu rewinds %llu",
          static_cast<unsigned long long>(t.Misses()), static_cast<unsigned long long>(t.Rewinds()));

    Replay::Parsed p;
    CHECK(Replay::ReadFile(c.dir + "/replay.jrp", p, &err), "replay readable: %s", err.c_str());
    CHECK(p.frames.size() == 297 && p.frames[100].miss && p.frames[102].miss && !p.frames[103].miss &&
              !p.frames[99].miss,
          "confirmed frames with miss marks on the mispredicted frames");
    CHECK(p.frames[100].in[1].buttons == 0x4000 && p.frames[100].has_local && p.frames[100].local.l2 == 200 &&
              (p.frames[100].local.buttons & 0x100000u) != 0 && p.frames[101].reader == 1,
          "confirmed (not predicted) inputs, local raw pad with unsent fields, reader");
    CHECK((p.header.frame_flags & Replay::kFrameFlagPredicting) != 0 && !p.frames[59].predicting &&
              p.frames[60].predicting && p.frames[101].predicting && p.frames[199].predicting &&
              !p.frames[200].predicting,
          "resim phase of every first run recorded (frame flag), re-runs leave it alone");
    {
        Replay::Feed feed(p, Replay::CheckKind::Session);
        CHECK(!feed.PredictingAt(59) && feed.PredictingAt(60) && feed.PredictingAt(199) && !feed.PredictingAt(200),
              "the replay skips the load gate on the same frames");
    }
    CHECK(p.checksums.size() == 10 && p.checksums[1].frame == 30, "checksums every 30 frames (%zu)", p.checksums.size());
    CHECK(p.rewinds.size() == 1 && p.rewinds[0].from == 103 && p.rewinds[0].to == 100 && p.rewinds[0].depth == 4 &&
              p.rewinds[0].player == 1 && p.rewinds[0].fields == Replay::kFieldButtons &&
              p.rewinds[0].cause == uint8_t(Replay::RewindCause::Misprediction) && p.rewinds[0].wrong == 100,
          "rewind with cause (player 2, buttons)");
    CHECK(p.end && p.end->reason == "desync" && p.header.check_every == 30, "end record");
    bool desync_ev = false, voice_ev = false;
    for (const auto& ev : p.events) {
        desync_ev |= ev.kind == uint8_t(Replay::EventKind::Desync) && ev.text.find("fighter0.st") != std::string::npos;
        voice_ev |= ev.kind == uint8_t(Replay::EventKind::Voice);
    }
    CHECK(desync_ev && voice_ev, "desync and voice events in the replay");

    const std::string ev = ReadAll(c.dir + "/events.jsonl");
    for (const char* name : {"\"ev\":\"session\"", "\"ev\":\"settings\"", "\"ev\":\"rewind\"", "\"ev\":\"net\"",
                             "\"ev\":\"voice\"", "\"ev\":\"audio\"", "\"ev\":\"hitch\"", "\"ev\":\"desync\"",
                             "\"ev\":\"end\"", "\"cause\":\"misprediction\"", "\"buttons\":\"0x0000->0x4000\"",
                             "\"jitter_ms\":", "\"loss_est\":", "\"held_frames\":", "\"rate\":"}) {
        CHECK(ev.find(name) != std::string::npos, "event log has %s", name);
    }
    int files = 0;
    for (const auto& de : fs::directory_iterator(U8(c.dir))) {
        const std::string n = de.path().filename().string();
        CHECK(n == "replay.jrp" || n == "events.jsonl", "only the two files: %s", n.c_str());
        ++files;
    }
    CHECK(files == 2, "replay.jrp + events.jsonl (%d)", files);
    CHECK(c.dir.find("/jstars/sessions/feed0000beef0001-host") != std::string::npos, "folder name %s", c.dir.c_str());
    return Check::Finish("session_trace_test");
}
