// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// match_files_test.cpp -- the session files a netplay match leaves for the support bundle: names the bundle script
// looks for, netplay.json fields it reads (session_id, side), the match report's session_id/side lines, the
// inputs.bin layout and size cap, checksums.csv, handshake.log (no eboot hash, no address), write-once, the session
// folder choice, whole-file writes (.part + rename), the one-writer gate and the bounded exit wait, the eboot check
// skipped when a hash is unknown.

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include "jstars/net/match_files.h"
#include "jstars/netcore/tests/check.h"

using namespace JStars;
using namespace JStars::Net;
namespace fs = std::filesystem;

static std::string ReadAll(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    const std::string work = argc > 1 && argv[argc - 1][0] != '-' ? argv[argc - 1] : ".";

    MatchFiles::Recorder r;
    MatchFiles::Facts f;
    f.side = "join";
    f.session_id = 0x0123456789abcdefull;
    f.build = "tb1-1a2b3c4";
    f.mode = "enhanced";
    f.config_text = "mode=enhanced build=tb1-1a2b3c4 window=8";
    f.window = 8;
    r.Begin(f);
    for (Netcore::Frame fr = 0; fr < 600; ++fr) {
        Netcore::InputFrame in{};
        in[0].buttons = uint16_t(fr);
        in[1].buttons = uint16_t(fr * 3);
        in[1].lx = uint8_t(fr);
        r.Input(fr, in);
        r.Input(fr, in); // repeat ignored
        uint64_t regs[3] = {uint64_t(fr), uint64_t(fr) << 8, 7};
        if (fr % 2 == 0)
            r.Checksum(fr, 0xabc0000ull + uint64_t(fr), regs, 3);
    }
    r.Input(10, Netcore::InputFrame{}); // older: ignored
    CHECK(r.InputCount() == 600 && r.LastInput() == 599, "inputs %zu", r.InputCount());
    CHECK(r.ChecksumCount() == 300 && r.LastChecksum() == 598, "checksums %zu", r.ChecksumCount());

    HandshakeInfo local, remote;
    local.role = Role::Join;
    local.build_label = "tb1-1a2b3c4";
    local.game_version = 102;
    local.eboot_sha256.fill(0xAB);
    local.config_text = f.config_text;
    remote = local;
    remote.role = Role::Host;
    remote.eboot_sha256.fill(0xCD);
    r.Handshake(local, &remote, "");
    r.Note("peer at 192.168.1.20:31415 said hello"); // must be scrubbed in the report
    r.Total("largest_datagram_bytes", "312");
    // rewinds: more than the report keeps (tester match 7a7c769: 220 resims, the report said 0)
    r.Resim(-1, 3);  // ignored
    r.Resim(100, 0); // ignored
    for (int k = 0; k < 130; ++k)
        r.Resim(200 + k, uint32_t(1 + k % 4));
    CHECK(r.ResimCount() == 130, "130 rewinds counted (%llu)", (unsigned long long)r.ResimCount());

    MatchFiles::EndFacts e;
    e.kind = "desync";
    e.message = "The two games went out of sync at frame 412.";
    e.frame = 412;
    e.part = 2;
    e.part_names = "timer";
    e.local_value = 1;
    e.remote_value = 2;
    e.local_part = 0x53259f468cca323dull;
    e.remote_part = 0x1111222233334444ull;

    const std::string dir = work + "/sessions/20261204-120000";
    std::string err;
    CHECK(r.Write(dir, e, &err), "write: %s", err.c_str());
    CHECK(r.Write(dir, e, &err) && r.WrittenFiles().size() == 5, "second write is a no-op (%zu files)",
          r.WrittenFiles().size());
    for (const char* n : {"netplay.json", "handshake.log", "checksums.csv", "inputs.bin"})
        CHECK(fs::exists(fs::path(dir) / n), "%s written", n);
    int reports = 0;
    std::string report;
    for (const auto& de : fs::directory_iterator(dir)) {
        const std::string n = de.path().filename().string();
        if (n.rfind("jsp-match-report-", 0) == 0 && n.size() > 4 && n.substr(n.size() - 4) == ".txt") {
            ++reports;
            report = ReadAll(de.path());
        }
    }
    CHECK(reports == 1, "one match report (%d)", reports);

    // netplay.json: what Get-BundleSessionInfo reads
    const std::string nj = ReadAll(fs::path(dir) / "netplay.json");
    CHECK(nj.find("\"session_id\": \"0123456789abcdef\"") != std::string::npos, "session id");
    CHECK(nj.find("\"side\": \"join\"") != std::string::npos, "side");
    CHECK(nj.find("\"kind\": \"desync\"") != std::string::npos && nj.find("\"frame\": 412") != std::string::npos,
          "end");
    CHECK(nj.find("\"largest_datagram_bytes\": \"312\"") != std::string::npos, "totals");

    // the report: the regexes '^session_id:\s*([0-9A-Fa-f]{8,})' and '^side:\s*(host|join)'
    CHECK(report.find("\nsession_id: 0123456789abcdef\n") != std::string::npos, "report session_id line");
    CHECK(report.find("\nside: join\n") != std::string::npos, "report side line");
    CHECK(report.find("192.168.1.20") == std::string::npos && report.find("<ip>") != std::string::npos,
          "address scrubbed in the report");
    CHECK(report.find("first differing frame 412") != std::string::npos, "end reason");
    CHECK(report.find("598 000000000abc0256") != std::string::npos, "newest checksum line with its frame");
    // [resims]: the newest kMaxResims listed, the full count in a note
    CHECK(report.find("[resims]\ncount: 120  max_depth: 4") != std::string::npos, "resims section filled");
    CHECK(report.find("\n329 2\n") != std::string::npos && report.find("\n209 2\n") == std::string::npos,
          "newest rewind listed (from frame, depth), oldest dropped");
    CHECK(report.find("resims in all: 130 (the newest 120 listed)") != std::string::npos, "full rewind count");
    // the differing part: its own values here and on the other PC, the whole frame's beside them
    CHECK(report.find("first differing part: 2 (timer), here 53259f468cca323d, other PC 1111222233334444 (whole "
                      "frame: here 0000000000000001, other PC 0000000000000002)") != std::string::npos,
          "part values in the report");
    CHECK(nj.find("\"remote_part_value\": \"1111222233334444\"") != std::string::npos, "part value in netplay.json");

    // handshake.log: no eboot hash, says they differ
    const std::string hl = ReadAll(fs::path(dir) / "handshake.log");
    CHECK(hl.find("abababab") == std::string::npos && hl.find("cdcdcdcd") == std::string::npos, "no eboot hash");
    CHECK(hl.find("game files differ") != std::string::npos, "eboot verdict");
    CHECK(hl.find("verdict: agreed") != std::string::npos && hl.find("other PC config: mode=enhanced") != std::string::npos,
          "handshake lines");

    // checksums.csv
    const std::string cs = ReadAll(fs::path(dir) / "checksums.csv");
    CHECK(cs.rfind("frame,checksum,r0,r1,r2,r3,r4,r5,r6,r7\n", 0) == 0, "csv header");
    CHECK(cs.find("\n2,000000000abc0002,0000000000000002,0000000000000200,0000000000000007,,,,,\n") !=
              std::string::npos,
          "csv row");

    // inputs.bin
    const std::string ib = ReadAll(fs::path(dir) / "inputs.bin");
    CHECK(ib.size() == 12 + 600 * (4 + 16), "inputs.bin size %zu", ib.size());
    CHECK(ib.compare(0, 4, "JSIN") == 0 && uint8_t(ib[4]) == 1 && uint8_t(ib[6]) == 2 && uint8_t(ib[7]) == 8,
          "inputs.bin header");
    {
        const size_t rec = 12 + 5 * 20; // frame 5
        uint32_t frame = 0;
        std::memcpy(&frame, ib.data() + rec, 4);
        uint8_t p1[8], want[8];
        std::memcpy(p1, ib.data() + rec + 12, 8);
        Netcore::Input8 w{};
        w.buttons = 15;
        w.lx = 5;
        w.ToBytes(want);
        CHECK(frame == 5 && std::memcmp(p1, want, 8) == 0, "inputs.bin frame 5 player 2");
    }

    // size caps
    {
        MatchFiles::Recorder big;
        big.Begin(f);
        for (Netcore::Frame fr = 0; fr < Netcore::Frame(MatchFiles::kMaxInputFrames + 500); ++fr) {
            big.Input(fr, Netcore::InputFrame{});
            big.Checksum(fr, 1, nullptr, 0);
        }
        CHECK(big.InputCount() == MatchFiles::kMaxInputFrames && big.ChecksumCount() == MatchFiles::kMaxChecksums,
              "rings capped");
        const auto bin = big.InputsBin();
        CHECK(bin.size() < 1024 * 1024, "inputs.bin under the bundle's 1 MB (%zu)", bin.size());
        CHECK(big.ChecksumsCsv().size() < 2 * 1024 * 1024, "checksums.csv under the bundle's 2 MB");
        RESULT("match_files_inputs_bin_max_bytes", "%zu", bin.size());
    }

    // nothing recorded, no handshake answer (refused or never connected)
    {
        MatchFiles::Recorder none;
        none.Begin(f);
        none.Handshake(local, nullptr, "Could not reach the other player.");
        MatchFiles::EndFacts te;
        te.kind = "timeout";
        te.message = "Could not reach the other player.";
        const std::string d2 = work + "/sessions/none";
        CHECK(none.Write(d2, te, &err), "write without frames");
        CHECK(!fs::exists(fs::path(d2) / "inputs.bin") && !fs::exists(fs::path(d2) / "checksums.csv") &&
                  fs::exists(fs::path(d2) / "handshake.log"),
              "only what exists");
        CHECK(ReadAll(fs::path(d2) / "handshake.log").find("other PC: no answer") != std::string::npos, "no answer");
    }

    // files go in whole: no ".part" left over; a stale .part and an older, longer file are replaced
    {
        bool part_left = false;
        for (const auto& de : fs::directory_iterator(dir))
            part_left = part_left || de.path().extension() == ".part";
        CHECK(!part_left, "no .part file left after a write");
        const std::string d3 = work + "/sessions/replace";
        fs::create_directories(d3);
        std::ofstream(fs::path(d3) / "netplay.json.part", std::ios::binary) << "{\"cut short";
        std::ofstream(fs::path(d3) / "netplay.json", std::ios::binary) << std::string(100000, 'x');
        MatchFiles::Recorder again;
        again.Begin(f);
        again.Input(0, Netcore::InputFrame{});
        CHECK(again.Write(d3, e, &err), "write over old files: %s", err.c_str());
        CHECK(ReadAll(fs::path(d3) / "netplay.json") == again.NetplayJson(e), "old netplay.json replaced whole");
        CHECK(!fs::exists(fs::path(d3) / "netplay.json.part"), "stale .part replaced");
    }

    // eboot hash unknown on one PC: the log says the check was skipped, not that the files differ
    {
        MatchFiles::Recorder u;
        u.Begin(f);
        HandshakeInfo unknown = remote;
        unknown.eboot_sha256 = kEbootUnknown;
        u.Handshake(local, &unknown, "");
        const std::string hlu = u.HandshakeLog();
        CHECK(hlu.find("check skipped") != std::string::npos && hlu.find("game files differ") == std::string::npos &&
                  hlu.find("other PC eboot hash: unknown") != std::string::npos,
              "unknown eboot hash logged as skipped");
    }

    // exit path (N1): the game thread and the main thread both reach the end; only one writes, and the main thread
    // waits (bounded) for that writer before the process exits, so the files are complete.
    {
        MatchFiles::WriteGate idle;
        CHECK(idle.WaitDone(std::chrono::milliseconds(0)), "nobody claimed: no wait");

        MatchFiles::WriteGate g;
        std::atomic<int> winners{0};
        std::vector<std::thread> ts;
        for (int i = 0; i < 8; ++i)
            ts.emplace_back([&] { winners += g.Claim() ? 1 : 0; });
        for (auto& t : ts)
            t.join();
        CHECK(winners.load() == 1 && g.Claimed(), "exactly one writer claims (%d)", winners.load());
        CHECK(!g.WaitDone(std::chrono::milliseconds(30)), "busy writer: the wait times out (bounded)");
        g.Done();
        CHECK(g.WaitDone(std::chrono::milliseconds(0)), "done: no wait");

        // a big match written on a "game thread" while the "main thread" closes the window
        MatchFiles::Recorder big;
        big.Begin(f);
        for (Netcore::Frame fr = 0; fr < Netcore::Frame(MatchFiles::kMaxInputFrames); ++fr) {
            big.Input(fr, Netcore::InputFrame{});
            big.Checksum(fr, uint64_t(fr) * 0x9e3779b97f4a7c15ull, nullptr, 0);
        }
        MatchFiles::WriteGate gate;
        const std::string d4 = work + "/sessions/exit";
        std::atomic<bool> started{false};
        bool wrote = false;
        std::thread game([&] {
            if (gate.Claim()) {
                started = true;
                wrote = big.Write(d4, e, nullptr);
                gate.Done();
            }
        });
        while (!started.load())
            std::this_thread::yield();
        const bool main_claimed = gate.Claim(); // OnExit's EndMatchFiles: the game thread already writes
        const bool finished = gate.WaitDone(std::chrono::milliseconds(2000));
        // what the process sees right after the wait (quick_exit would follow here)
        const auto bin = big.InputsBin();
        std::error_code fec;
        const bool inputs_whole = fs::exists(fs::path(d4) / "inputs.bin", fec) &&
                                  fs::file_size(fs::path(d4) / "inputs.bin", fec) == bin.size();
        const bool csv_whole = ReadAll(fs::path(d4) / "checksums.csv") == big.ChecksumsCsv();
        game.join();
        CHECK(!main_claimed, "main thread does not write a second time");
        CHECK(finished && wrote, "main thread waited for the writer");
        CHECK(inputs_whole && csv_whole, "files complete when the wait returns (inputs.bin %zu bytes)", bin.size());
        RESULT("match_files_exit_wait_inputs_bytes", "%zu", bin.size());
    }

    // fight_items.csv: the desync item ring (off by default, written on a desync only, re-runs replace rows)
    {
        MatchFiles::Facts fi;
        fi.side = "host";
        fi.session_id = 0x1122334455667788ull;
        MatchFiles::Recorder off;
        off.Begin(fi);
        const uint64_t h3[3] = {1, 2, 3};
        off.Items(10, h3, 3);
        CHECK(off.ItemFrames() == 0, "ring off by default");

        MatchFiles::Recorder ir;
        ir.Begin(fi);
        ir.SetItemRing(4);
        for (int fr = 0; fr < 10; ++fr) {
            const uint64_t h[3] = {uint64_t(fr), uint64_t(fr) * 16, 0xabcull};
            ir.Items(fr, h, 3);
        }
        CHECK(ir.ItemFrames() == 4, "ring keeps the newest 4 (%zu)", ir.ItemFrames());
        const uint64_t rerun[3] = {0x77, 0x88, 0x99};
        ir.Items(7, rerun, 3);  // a re-run after a rewind replaces frame 7
        ir.Items(2, rerun, 3);  // older than the ring: ignored
        CHECK(ir.ItemFrames() == 4, "re-run and old frames add nothing");
        const std::string csv = ir.FightItemsCsv({"timer", "hp,1"});
        CHECK(csv.rfind("frame,timer,hp_1,item2\n", 0) == 0, "header with names, commas replaced: %s", csv.c_str());
        CHECK(csv.find("\n6,0000000000000006,0000000000000060,0000000000000abc\n") != std::string::npos,
              "frame 6 row");
        CHECK(csv.find("\n7,0000000000000077,0000000000000088,0000000000000099\n") != std::string::npos,
              "frame 7 replaced by its re-run");
        CHECK(csv.find("\n5,") == std::string::npos, "frame 5 dropped");
        std::vector<uint64_t> wide(MatchFiles::kMaxItems + 20, 5);
        ir.Items(10, wide.data(), wide.size());
        CHECK(ir.FightItemsCsv({}).find(",item" + std::to_string(MatchFiles::kMaxItems) + ",") == std::string::npos,
              "items capped at kMaxItems");

        const std::string d5 = work + "/items_quit", d6 = work + "/items_desync";
        MatchFiles::EndFacts quit;
        quit.kind = "peer left";
        ir.Write(d5, quit);
        CHECK(!fs::exists(fs::path(d5) / "fight_items.csv"), "no fight_items.csv without a desync");
        MatchFiles::Recorder ir2;
        ir2.Begin(fi);
        ir2.SetItemRing(8);
        ir2.Items(1, h3, 3);
        MatchFiles::EndFacts ds;
        ds.kind = "desync";
        ds.frame = 1;
        ds.item_names = {"a", "b", "c"};
        CHECK(ir2.Write(d6, ds), "desync write");
        const std::string fic = ReadAll(fs::path(d6) / "fight_items.csv");
        CHECK(fic == "frame,a,b,c\n1,0000000000000001,0000000000000002,0000000000000003\n", "fight_items.csv: %s",
              fic.c_str());
        MatchFiles::Recorder big;
        big.SetItemRing(100000);
        CHECK(big.ItemRingFrames() == MatchFiles::kMaxItemFrames, "ring size capped");
    }

    // folder choice and JSON escaping
    CHECK(MatchFiles::SessionDir("C:/s/x", "user", "20261204-101500", "host") == "C:/s/x", "launcher folder wins");
    CHECK(MatchFiles::SessionDir(nullptr, "user", "20261204-101500", "host") ==
              "user/jstars/sessions/20261204-101500-host",
          "own folder");
    CHECK(MatchFiles::SessionDir("", "u\\", "s", "join") == "u\\jstars/sessions/s-join", "empty env");
    CHECK(MatchFiles::JsonEscape("a\"b\\c\nd\x01") == "a\\\"b\\\\c\\nd\\u0001", "escape");
    return Check::Finish("match_files_test");
}
