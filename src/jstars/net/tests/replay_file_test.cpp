// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// replay_file_test.cpp -- the session replay format (replay_file.h): round trip of every record kind, the delta coding
// across block boundaries, the size of 10 minutes of 2P play, a crash (.part without an end), cut-short files at
// every byte position of a block, random byte damage (never a crash, never a wrong frame), a damaged header refused,
// the player's feed (gap stop, checksum compare and the first differing part), the recorded switches (no addresses,
// no paths; offline switches written off) and the environment plan the player applies.

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <vector>

#include "jstars/net/replay_file.h"
#include "jstars/netcore/tests/check.h"

using namespace JStars;
using namespace JStars::Net;
namespace fs = std::filesystem;
using Netcore::Frame;
using Netcore::Input8;

namespace {

fs::path U8(const std::string& s) {
    return fs::path(std::u8string(s.begin(), s.end()));
}

std::vector<uint8_t> ReadBytes(const std::string& p) {
    std::ifstream in(U8(p), std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

Replay::Header MakeHeader() {
    Replay::Header h;
    h.build_label = "tb1-1a2b3c4";
    h.build_id = 0x1122334455667788ull;
    h.mode = "enhanced";
    h.side = "host";
    h.session_id = 0x0123456789abcdefull;
    h.config_text = "mode=enhanced build=tb1-1a2b3c4 window=8 det_time=1";
    h.config_digest = 0xfeedfacecafebeefull;
    h.env = {{"JSTARS_MODE", "enhanced"}, {"JSTARS_NETPLAY_WINDOW", "8"}};
    h.epoch_us = 1764800000ull * 1000000ull;
    h.window = 8;
    h.created = "2026-12-04T10:00:00Z";
    h.fightstate = "builtin-v102-0badf00d";
    h.det = "det_time=1 load_sync=1";
    return h;
}

// A 2P match as the netplay layer sees it: one boundary per pad read (alternating pads), each player's input
// changing now and then (`change` = 1 in N boundaries), the local pad sampled with triggers.
struct Synth {
    std::mt19937_64 rng;
    int change;
    Netcore::InputFrame cur{};
    Replay::LocalRaw local{};
    explicit Synth(uint64_t seed, int change_every) : rng(seed), change(change_every) {
        cur[0].flags = cur[1].flags = Netcore::kInputFlagConnected;
    }
    Replay::FrameRec Next(Frame f) {
        static constexpr uint8_t kStick[] = {0, 64, 128, 128, 128, 192, 255};
        for (int p = 0; p < 2; ++p) {
            if (rng() % uint64_t(change) == 0) {
                Input8& in = cur[size_t(p)];
                in.buttons = uint16_t(rng() & 0x0FFF & (rng() & 0x0FFF));
                in.lx = kStick[rng() % 7];
                in.ly = kStick[rng() % 7];
                if (rng() % 50 == 0) {
                    in.aux = uint8_t(in.aux + 17); // a voice-line end
                }
            }
        }
        Replay::FrameRec r;
        r.frame = f;
        r.in = cur;
        r.reader = int8_t(f & 1);
        r.has_local = true;
        local.buttons = cur[0].buttons | (rng() % 400 == 0 ? 0x100000u : 0u);
        local.lx = cur[0].lx;
        local.ly = cur[0].ly;
        local.l2 = (cur[0].buttons & 0x100) ? 255 : 0;
        local.flags = 1;
        r.local = local;
        r.miss = rng() % 40 == 0;
        return r;
    }
};

// Writes `frames` frames (+ checksums every 60, rewinds, an event, a seed) and the end. Returns what was written.
std::vector<Replay::FrameRec> WriteSession(const std::string& dir, Frame frames, int change, bool finish,
                                          uint64_t* bytes = nullptr) {
    Replay::Writer w;
    std::string err;
    CHECK(w.Open(dir, MakeHeader(), Replay::WriterOptions{}, &err), "open: %s", err.c_str());
    Synth s(42, change);
    std::vector<Replay::FrameRec> all;
    for (Frame f = 0; f < frames; ++f) {
        const auto r = s.Next(f);
        w.AddFrame(r);
        w.AddFrame(r); // a repeat is ignored
        all.push_back(r);
        if (f % 60 == 0) {
            Replay::ChecksumRec c;
            c.frame = f;
            c.kind = uint8_t(Replay::CheckKind::Session);
            c.value = 0x5000 + uint64_t(f);
            for (int i = 0; i < 8; ++i) {
                c.parts.push_back(uint64_t(f) * 16 + uint64_t(i));
            }
            w.AddChecksum(c);
        }
        if (f % 15 == 7) {
            w.AddRewind({f, f - 3, 4, uint8_t(Replay::RewindCause::Misprediction), 1, Replay::kFieldButtons});
        }
    }
    w.AddEvent({frames / 2, uint8_t(Replay::EventKind::Voice), "ends seen 3 released 2"});
    w.AddSeed({5, 0, {1, 2, 3, 4}});
    if (finish) {
        CHECK(w.Finish({frames - 1, 3, "peer left", "The other player left the match"}, &err), "finish: %s",
              err.c_str());
    } else {
        w.Flush();
        w.Abandon();
    }
    if (bytes != nullptr) {
        *bytes = w.BytesWritten();
    }
    return all;
}

bool SameFrame(const Replay::FrameRec& a, const Replay::FrameRec& b) {
    return a.frame == b.frame && a.in[0] == b.in[0] && a.in[1] == b.in[1] && a.reader == b.reader &&
           a.has_local == b.has_local && (!a.has_local || a.local == b.local) && a.miss == b.miss;
}

} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    const std::string work = argc > 1 && argv[argc - 1][0] != '-' ? argv[argc - 1] : ".";

    // ---- varints and CRC
    {
        std::vector<uint8_t> b;
        const uint64_t vals[] = {0, 1, 127, 128, 300, 0xFFFFFFFFull, ~0ull};
        for (const uint64_t v : vals) {
            Replay::PutVaru(b, v);
        }
        const uint8_t* p = b.data();
        bool ok = true;
        for (const uint64_t v : vals) {
            uint64_t x = 0;
            ok = ok && Replay::GetVaru(p, b.data() + b.size(), x) && x == v;
        }
        CHECK(ok && p == b.data() + b.size(), "varu round trip");
        const uint8_t cut[] = {0x80, 0x80};
        const uint8_t* q = cut;
        uint64_t x = 0;
        CHECK(!Replay::GetVaru(q, cut + 2, x), "cut varu refused");
        const char* t = "123456789";
        CHECK(Replay::Crc32(reinterpret_cast<const uint8_t*>(t), 9) == 0xCBF43926u, "crc32 check value");
    }

    // ---- round trip (finished file)
    const std::string dir1 = work + "/s1";
    const Frame kFrames = 5000;
    const auto written = WriteSession(dir1, kFrames, 12, true);
    {
        CHECK(fs::exists(U8(dir1 + "/replay.jrp")) && !fs::exists(U8(dir1 + "/replay.jrp.part")),
              "finished file renamed from .part");
        Replay::Parsed p;
        std::string err;
        CHECK(Replay::ReadFile(dir1 + "/replay.jrp", p, &err), "read: %s", err.c_str());
        const Replay::Header h = MakeHeader();
        CHECK(p.header.build_label == h.build_label && p.header.build_id == h.build_id && p.header.mode == h.mode &&
                  p.header.side == h.side && p.header.session_id == h.session_id &&
                  p.header.config_text == h.config_text && p.header.config_digest == h.config_digest &&
                  p.header.env == h.env && p.header.epoch_us == h.epoch_us && p.header.window == 8 &&
                  p.header.title == "CUSA01593" && p.header.game_version == 102 && p.header.fightstate == h.fightstate &&
                  p.header.det == h.det && p.header.flush_frames == 60,
              "header round trip");
        CHECK(p.frames.size() == written.size(), "frames %zu of %zu", p.frames.size(), written.size());
        bool same = p.frames.size() == written.size();
        for (size_t i = 0; same && i < written.size(); ++i) {
            same = SameFrame(p.frames[i], written[i]);
        }
        CHECK(same, "every frame identical (inputs, aux, reader, local raw, miss mark)");
        CHECK(p.checksums.size() == size_t((kFrames + 59) / 60) && p.checksums[1].frame == 60 &&
                  p.checksums[1].value == 0x5000 + 60 && p.checksums[1].parts.size() == 8 &&
                  p.checksums[1].parts[7] == 60 * 16 + 7,
              "checksums round trip (%zu)", p.checksums.size());
        CHECK(!p.rewinds.empty() && p.rewinds[0].from == 7 && p.rewinds[0].to == 4 && p.rewinds[0].depth == 4 &&
                  p.rewinds[0].player == 1 && p.rewinds[0].fields == Replay::kFieldButtons,
              "rewinds round trip");
        CHECK(p.events.size() == 1 && p.events[0].text == "ends seen 3 released 2" &&
                  p.events[0].kind == uint8_t(Replay::EventKind::Voice),
              "event round trip");
        CHECK(p.seeds.size() == 1 && p.seeds[0].bytes == std::vector<uint8_t>({1, 2, 3, 4}), "seed round trip");
        CHECK(p.end && p.end->reason == "peer left" && p.end->code == 3 && p.end->frame == kFrames - 1, "end record");
        CHECK(p.blocks_bad == 0 && !p.truncated && p.seq_gaps == 0 && p.frame_gaps.empty(), "clean file");
        CHECK(p.Find(1234) != nullptr && p.Find(1234)->frame == 1234 && p.Find(kFrames) == nullptr, "Find");
        // no paths, no address-like text in the file
        const auto bytes = ReadBytes(dir1 + "/replay.jrp");
        const std::string text(bytes.begin(), bytes.end());
        CHECK(text.find(":\\") == std::string::npos && text.find("Users") == std::string::npos, "no paths in the file");
    }

    // ---- size: 10 minutes of 2P boundaries (30 fps x 2 reads = 36000 frames)
    {
        uint64_t calm = 0, busy = 0;
        WriteSession(work + "/size_calm", 36000, 16, true, &calm);
        WriteSession(work + "/size_busy", 36000, 4, true, &busy);
        RESULT("replay_bytes_10min_typical", "%llu", static_cast<unsigned long long>(calm));
        RESULT("replay_bytes_10min_busy", "%llu", static_cast<unsigned long long>(busy));
        RESULT("replay_bytes_per_frame_typical", "%.2f", double(calm) / 36000.0);
        CHECK(calm < 1'000'000, "10 minutes (typical input) under 1 MB: %llu", static_cast<unsigned long long>(calm));
        CHECK(busy < 1'600'000, "10 minutes (input every 4 boundaries) bounded: %llu",
              static_cast<unsigned long long>(busy));
    }

    // ---- crash: the .part reads back to its last whole block
    {
        const std::string dir = work + "/crash";
        Replay::Writer w;
        CHECK(w.Open(dir, MakeHeader(), Replay::WriterOptions{}), "open crash file");
        Synth s(7, 10);
        for (Frame f = 0; f < 1000; ++f) {
            w.AddFrame(s.Next(f));
        }
        w.Abandon(); // 1000 = 16 full blocks of 60 + 40 pending frames that never reach the file
        CHECK(fs::exists(U8(dir + "/replay.jrp.part")) && !fs::exists(U8(dir + "/replay.jrp")),
              "crash leaves the .part");
        Replay::Parsed p;
        CHECK(Replay::ReadFile(dir + "/replay.jrp.part", p), "crash .part readable");
        CHECK(p.frames.size() == 960 && !p.end && p.blocks_bad == 0, "crash: %zu frames up to the last block",
              p.frames.size());
    }

    // ---- cut short at every byte of the last two blocks and at random places
    {
        const auto full = ReadBytes(dir1 + "/replay.jrp");
        Replay::Parsed ref;
        Replay::Parse(full, ref);
        int bad = 0, cuts = 0, truncated = 0;
        std::mt19937 rng(3);
        std::vector<size_t> at;
        for (size_t c = full.size() > 3000 ? full.size() - 3000 : 0; c < full.size(); ++c) {
            at.push_back(c);
        }
        const size_t head = 16 + (size_t(full[8]) | (size_t(full[9]) << 8));
        for (int i = 0; i < 300; ++i) {
            at.push_back(head + rng() % (full.size() - head));
        }
        Replay::Parsed hp;
        CHECK(!Replay::Parse(std::span<const uint8_t>(full.data(), head - 1), hp), "cut inside the header refused");
        for (const size_t c : at) {
            Replay::Parsed p;
            std::string err;
            const bool ok = Replay::Parse(std::span<const uint8_t>(full.data(), c), p, &err);
            ++cuts;
            if (!ok) {
                ++bad;
                continue;
            }
            truncated += p.truncated ? 1 : 0;
            // a prefix of the frames, each identical
            bool prefix = p.frames.size() <= ref.frames.size();
            for (size_t i = 0; prefix && i < p.frames.size(); ++i) {
                prefix = SameFrame(p.frames[i], ref.frames[i]);
            }
            if (!prefix || p.blocks_bad != 0) {
                ++bad;
            }
        }
        CHECK(bad == 0, "every cut reads back a clean prefix (%d bad of %d)", bad, cuts);
        CHECK(truncated > cuts / 2, "cut files flagged truncated (%d of %d)", truncated, cuts);
        RESULT("replay_cut_positions_ok", "%d/%d", cuts - bad, cuts);
    }

    // ---- random damage: never a crash, never a wrong frame; the damaged blocks are counted
    {
        const auto full = ReadBytes(dir1 + "/replay.jrp");
        Replay::Parsed ref;
        Replay::Parse(full, ref);
        std::mt19937 rng(11);
        int wrong = 0, damaged_seen = 0, runs = 0;
        const uint32_t hlen = uint32_t(full[8]) | (uint32_t(full[9]) << 8);
        for (int i = 0; i < 2000; ++i) {
            auto d = full;
            const int flips = 1 + int(rng() % 4);
            for (int k = 0; k < flips; ++k) {
                const size_t at = 16 + hlen + rng() % (d.size() - 16 - hlen);
                d[at] ^= uint8_t(1 + rng() % 255);
            }
            Replay::Parsed p;
            if (!Replay::Parse(d, p)) {
                ++wrong; // the header was not touched: it must parse
                continue;
            }
            ++runs;
            damaged_seen += p.blocks_bad > 0 ? 1 : 0;
            for (const auto& fr : p.frames) {
                const Replay::FrameRec* r = ref.Find(fr.frame);
                if (r == nullptr || !SameFrame(*r, fr)) {
                    ++wrong;
                    break;
                }
            }
        }
        CHECK(wrong == 0, "damage never yields a wrong frame (%d)", wrong);
        CHECK(damaged_seen > 1900, "damaged blocks detected (%d of %d)", damaged_seen, runs);
        RESULT("replay_damage_detected", "%d/2000", damaged_seen);
        // header damage: refused with a reason
        auto d = full;
        d[14] ^= 0x40;
        Replay::Parsed p;
        std::string err;
        CHECK(!Replay::Parse(d, p, &err) && err.find("header") != std::string::npos, "damaged header refused: %s",
              err.c_str());
        auto m = full;
        m[0] = 'X';
        CHECK(!Replay::Parse(m, p, &err), "bad magic refused");
        auto v = full;
        v[4] = 9;
        CHECK(!Replay::Parse(v, p, &err) && err.find("version") != std::string::npos, "newer version refused");
        CHECK(!Replay::Parse(std::span<const uint8_t>(full.data(), 10), p, &err), "tiny file refused");
    }

    // ---- the player's feed
    {
        Replay::Parsed p;
        Replay::ReadFile(dir1 + "/replay.jrp", p);
        Replay::Feed feed(p, Replay::CheckKind::Session);
        CHECK(feed.Expected() == int(p.checksums.size()), "feed expects every session checksum");
        Frame f = -1;
        Netcore::InputFrame in{};
        int n = 0;
        bool order = true;
        while (feed.Next(f, in)) {
            order = order && f == n && in[0] == p.frames[size_t(n)].in[0];
            if (feed.Expects(f)) {
                std::vector<uint64_t> parts;
                for (int i = 0; i < 8; ++i) {
                    parts.push_back(uint64_t(f) * 16 + uint64_t(i));
                }
                uint64_t value = 0x5000 + uint64_t(f);
                if (f >= 1200) {
                    value ^= 1; // the replay drifts from frame 1200 on, in part 3
                    parts[3] ^= 1;
                }
                feed.Compare(f, value, parts);
            }
            ++n;
        }
        CHECK(order && n == kFrames && feed.Stopped() == Replay::Feed::Stop::End, "feed runs every frame in order");
        CHECK(feed.Compared() == feed.Expected() && feed.FirstMismatch() == 1200 && feed.FirstMismatchPart() == 3 &&
                  feed.Mismatches() == feed.Expected() - 20,
              "first mismatch frame %d part %d (%d mismatches)", feed.FirstMismatch(), feed.FirstMismatchPart(),
              feed.Mismatches());
        Replay::Feed fight(p, Replay::CheckKind::Fight);
        CHECK(fight.Expected() == 0, "other checksum kind not expected");
        // a gap stops the feed there
        Replay::Parsed g = p;
        g.frames.erase(g.frames.begin() + 100, g.frames.begin() + 160);
        Replay::Feed gf(g, Replay::CheckKind::Session);
        int m = 0;
        while (gf.Next(f, in)) {
            ++m;
        }
        CHECK(m == 100 && gf.Stopped() == Replay::Feed::Stop::Gap, "gap stops the replay at frame %d", m);
        Replay::ResultFacts rf;
        rf.file = "replay.jrp";
        rf.status = "mismatch";
        rf.frames_run = uint64_t(n);
        const std::string json = Replay::ResultJson(p, feed, rf);
        CHECK(json.find("\"first_mismatch_frame\": 1200") != std::string::npos &&
                  json.find("\"session_id\": \"0123456789abcdef\"") != std::string::npos,
              "result json");
    }

    // ---- recorded switches and the player's environment plan
    {
        const Replay::EnvList all = {
            {"JSTARS_NETPLAY", "join:ABCDEF"},
            {"JSTARS_NETPLAY_HOST_IP", "192.168.1.20"},
            {"JSTARS_NETPLAY_BIND_IP", "10.0.0.2"},
            {"JSTARS_NETPLAY_SESSION", "0123456789abcdef"},
            {"JSTARS_NETPLAY_CODE_FILE", "C:\\Users\\someone\\code.txt"},
            {"JSTARS_NETPLAY_TEST_LAG_MS", "60"},
            {"JSTARS_NETPLAY_WINDOW", "8"},
            {"JSTARS_NETPLAY_DET_TIME", "1"},
            {"JSTARS_NETPLAY_SEED_LIST", "D:/lists/seed.txt"},
            {"JSTARS_FIGHTSTATE", "builtin:v102"},
            {"JSTARS_MODE", "enhanced"},
            {"JSTARS_NETPLAY_PROFILE", "tester"},
            {"PATH", "C:\\Windows"},
            {"USERNAME", "someone"},
        };
        const auto rec = Replay::CaptureEnv(all, true);
        const auto has = [&](const Replay::EnvList& e, const std::string& k) {
            return std::find_if(e.begin(), e.end(), [&](const auto& kv) { return kv.first == k; }) != e.end();
        };
        const auto val = [&](const Replay::EnvList& e, const std::string& k) {
            const auto it = std::find_if(e.begin(), e.end(), [&](const auto& kv) { return kv.first == k; });
            return it == e.end() ? std::string("<unset>") : it->second;
        };
        CHECK(!has(rec, "JSTARS_NETPLAY") && !has(rec, "JSTARS_NETPLAY_HOST_IP") && !has(rec, "JSTARS_NETPLAY_BIND_IP") &&
                  !has(rec, "JSTARS_NETPLAY_SESSION") && !has(rec, "JSTARS_NETPLAY_CODE_FILE") &&
                  !has(rec, "JSTARS_NETPLAY_TEST_LAG_MS") && !has(rec, "PATH") && !has(rec, "USERNAME"),
              "no role/code, addresses, session, files, test impairment or unrelated variables recorded");
        CHECK(val(rec, "JSTARS_NETPLAY_WINDOW") == "8" && val(rec, "JSTARS_FIGHTSTATE") == "builtin:v102" &&
                  val(rec, "JSTARS_MODE") == "enhanced" && val(rec, "JSTARS_NETPLAY_SEED_LIST") == "<path>" &&
                  val(rec, "JSTARS_NETPLAY_PROFILE") == "tester",
              "switches recorded, path values hidden");
        const std::string text = Replay::EnvText(rec);
        CHECK(text.find("192.168") == std::string::npos && text.find("someone") == std::string::npos &&
                  Replay::ParseEnvText(text) == rec,
              "env text round trip, no personal data");
        const auto off = Replay::CaptureEnv({{"JSTARS_MODE", "base"}, {"JSTARS_NETPLAY_DET_TIME", "1"}}, false);
        CHECK(val(off, "JSTARS_NETPLAY_DET_TIME") == "0" && val(off, "JSTARS_NETPLAY_DET_WALL") == "0" &&
                  val(off, "JSTARS_NETPLAY_FIXED_LAYOUT") == "0" && val(off, "JSTARS_NETPLAY_DET_VOICE") == "0" &&
                  val(off, "JSTARS_NETPLAY_WINDOW") == "0" && val(off, "JSTARS_NETPLAY_LOAD_SYNC") == "0" &&
                  val(off, "JSTARS_MODE") == "base",
              "offline recording: netplay-only switches written off");
        Replay::Header h;
        h.env = rec;
        const Replay::EnvList current = {{"JSTARS_NETPLAY_WINDOW", "2"}, {"JSTARS_NETPLAY_DET_AUDIO", "1"},
                                         {"JSTARS_NETPLAY_TRACE", "1"}, {"JSTARS_NETPLAY_SEED_LIST", "x"}};
        const auto plan = Replay::PlanReplayEnv(h, current);
        CHECK(val(plan, "JSTARS_NETPLAY_DET_AUDIO").empty() && val(plan, "JSTARS_NETPLAY_WINDOW") == "8" &&
                  val(plan, "JSTARS_NETPLAY_TRACE") == "<unset>" && val(plan, "JSTARS_NETPLAY_SEED_LIST") == "<unset>" &&
                  plan.back().first == "JSTARS_NETPLAY" && plan.back().second == "replay",
              "plan: stray switch unset, recorded set, diagnostics and path values left alone, JSTARS_NETPLAY=replay");
        CHECK(Replay::SessionDir("", "C:/u/user/", 0xabcull, "join") == "C:/u/user/jstars/sessions/0000000000000abc-join" &&
                  Replay::SessionDir("D:/x", "C:/u", 1, "host") == "D:/x",
              "session folder");
        CHECK(Replay::DiffFields(Input8{}, Input8{}) == 0 && Replay::FieldNames(Replay::kFieldButtons | Replay::kFieldLx) ==
                                                                 "buttons+lx",
              "field names");
    }

    // ---- start conditions in the header (users, save data, frame flags); older files without them
    {
        Replay::Header h = MakeHeader();
        h.pad_users = 2;
        h.has_save = true;
        h.save_digest = 0x0123456789abcdefull;
        h.save_files = 3;
        h.frame_flags = Replay::kFrameFlagPredicting;
        const auto enc = Replay::EncodeHeader(h);
        Replay::Parsed p;
        CHECK(Replay::Parse(enc, p), "header with start conditions parses");
        CHECK(p.header.pad_users == 2 && p.header.has_save && p.header.save_digest == 0x0123456789abcdefull &&
                  p.header.save_files == 3 && p.header.frame_flags == Replay::kFrameFlagPredicting,
              "start conditions round trip");
        Replay::Header old = MakeHeader(); // as the first builds wrote it: none of the new keys
        Replay::Parsed po;
        CHECK(Replay::Parse(Replay::EncodeHeader(old), po) && po.header.pad_users == 0 && !po.header.has_save &&
                  po.header.frame_flags == 0,
              "older header: start conditions read as not recorded");
        Replay::Header none = MakeHeader();
        none.has_save = true; // recorded: no save data at all
        Replay::Parsed pn;
        CHECK(Replay::Parse(Replay::EncodeHeader(none), pn) && pn.header.has_save && pn.header.save_files == 0 &&
                  pn.header.save_digest == 0,
              "recorded empty save data stays 'recorded'");
    }

    // ---- the 2P pad-read pattern: a replay booted with one user reads pad 1 only and is caught at frame 2
    //      (session a30d5d17: one pad per frame in the replay, two in the recording; the fight checksums only told
    //      at frame 4380)
    {
        const std::string dir = work + "/readers";
        Replay::Writer w;
        Replay::Header h = MakeHeader();
        h.frame_flags = Replay::kFrameFlagPredicting;
        CHECK(w.Open(dir, h, Replay::WriterOptions{}), "open readers file");
        Synth s(9, 10);
        for (Frame f = 0; f < 400; ++f) {
            auto r = s.Next(f);
            r.reader = int8_t(f == 0 ? 0 : (f & 1) == 0 ? 1 : 0); // pad 1, pad 1, pad 2, pad 1, pad 2 ...
            r.predicting = f >= 120 && f < 300;
            w.AddFrame(r);
        }
        CHECK(w.Finish({399, 0, "", ""}), "finish readers file");
        Replay::Parsed p;
        CHECK(Replay::ReadFile(dir + "/replay.jrp", p), "read readers file");
        CHECK(Replay::PadUsersFor(p) == 2, "users inferred from the pad reads: %d", Replay::PadUsersFor(p));
        Replay::Parsed one = p;
        for (auto& fr : one.frames) {
            fr.reader = 0;
        }
        CHECK(Replay::PadUsersFor(one) == 1, "one pad read: one user");
        for (auto& fr : one.frames) {
            fr.reader = -1;
        }
        CHECK(Replay::PadUsersFor(one) == 0, "no pad reads recorded: unknown");
        Replay::Parsed set = one;
        set.header.pad_users = 3;
        CHECK(Replay::PadUsersFor(set) == 3, "the header's count wins");
        // the predicted frames round trip (frame mask bit 7) and drive PredictingAt
        bool pr = true;
        for (const auto& fr : p.frames) {
            pr = pr && fr.predicting == (fr.frame >= 120 && fr.frame < 300);
        }
        CHECK(pr, "predicted first runs round trip");
        // the replay with both users: every pad read matches
        Replay::Feed good(p, Replay::CheckKind::Session);
        Frame f = -1;
        Netcore::InputFrame in{};
        while (good.Next(f, in)) {
            good.CompareReader(f, f == 0 ? 0 : (f & 1) == 0 ? 1 : 0);
        }
        CHECK(good.ReadersCompared() == 400 && good.ReaderMismatches() == 0 &&
                  good.FirstReaderMismatch() == Netcore::kNoFrame,
              "same users: every pad read matches");
        CHECK(!good.PredictingAt(119) && good.PredictingAt(120) && good.PredictingAt(299) && !good.PredictingAt(300),
              "load gate skipped where the recording predicted");
        // the replay with one user: pad 1 at every boundary
        Replay::Feed bad(p, Replay::CheckKind::Session);
        while (bad.Next(f, in)) {
            bad.CompareReader(f, 0);
        }
        CHECK(bad.FirstReaderMismatch() == 2 && bad.FirstReaderExpected() == 1 && bad.FirstReaderActual() == 0 &&
                  bad.ReaderMismatches() == 199,
              "one user: first pad-read mismatch at frame %d (%d)", bad.FirstReaderMismatch(), bad.ReaderMismatches());
        Replay::ResultFacts rf;
        rf.status = "mismatch";
        rf.save_check = "different (recorded 0 files 0000000000000000, here 3 files 0123456789abcdef)";
        rf.users_check = "different (recorded 2, here 1)";
        const std::string json = Replay::ResultJson(p, bad, rf);
        CHECK(json.find("\"first_reader_mismatch_frame\": 2") != std::string::npos &&
                  json.find("\"reader_mismatches\": 199") != std::string::npos &&
                  json.find("\"pad_users_recorded\": 2") != std::string::npos &&
                  json.find("\"users_check\": \"different (recorded 2, here 1)\"") != std::string::npos &&
                  json.find("\"det_check\": \"not checked\"") != std::string::npos,
              "result json: pad reads and start checks");
        // unknown readers are not compared
        Replay::Feed unk(one, Replay::CheckKind::Session);
        while (unk.Next(f, in)) {
            unk.CompareReader(f, 1);
        }
        CHECK(unk.ReadersCompared() == 0 && unk.ReaderMismatches() == 0, "unknown readers not compared");
    }

    // ---- older files: the resim phases from the phase events
    {
        Replay::Parsed p;
        for (Frame f = 0; f < 40000; ++f) {
            Replay::FrameRec r;
            r.frame = f;
            p.frames.push_back(r);
        }
        p.events.push_back({0, uint8_t(Replay::EventKind::Handshake), "agreed; other PC build dev-x"});
        p.events.push_back({12133, uint8_t(Replay::EventKind::Phase), "prediction on (window 8)"});
        p.events.push_back({30216, uint8_t(Replay::EventKind::Phase), "prediction off: fight clock still for 85 frames"});
        p.events.push_back({30217, uint8_t(Replay::EventKind::Phase), "every frame confirmed; lockstep"});
        p.events.push_back({31000, uint8_t(Replay::EventKind::Voice), "prediction on (not a phase)"});
        Replay::Feed feed(p, Replay::CheckKind::Session);
        CHECK(!feed.PredictingAt(0) && !feed.PredictingAt(12133) && feed.PredictingAt(12134) &&
                  feed.PredictingAt(30216) && feed.PredictingAt(30217) && !feed.PredictingAt(30218) &&
                  !feed.PredictingAt(31001),
              "phase events: predicted from the frame after 'prediction on' through the drain to 'lockstep'");
        // a flagged file ignores the events
        p.header.frame_flags = Replay::kFrameFlagPredicting;
        Replay::Feed flagged(p, Replay::CheckKind::Session);
        CHECK(!flagged.PredictingAt(20000), "frame flag wins over the phase events");
    }

    // ---- save data digest
    {
        const std::string home = work + "/home";
        fs::remove_all(U8(home));
        const auto empty = Replay::DigestSaves(home);
        CHECK(empty.files == 0 && empty.digest == 0, "no home folder: no save data");
        fs::create_directories(U8(home + "/1000/savedata/CUSA01593/SYSTEM-DATA/sce_sys"));
        fs::create_directories(U8(home + "/1001/savedata"));
        fs::create_directories(U8(home + "/1000/savedata/CUSA99999"));
        const auto none = Replay::DigestSaves(home);
        CHECK(none.files == 0 && none.digest == 0, "empty title folder: no save data");
        const auto put = [&](const std::string& rel, const std::string& text) {
            std::ofstream o(U8(home + "/" + rel), std::ios::binary | std::ios::trunc);
            o << text;
        };
        put("1000/savedata/CUSA01593/SYSTEM-DATA/SAVE-DATA.DAT", std::string(70000, 'a') + "end");
        put("1000/savedata/CUSA01593/SYSTEM-DATA/sce_sys/param.sfo", "sfo");
        put("1000/savedata/CUSA99999/other.dat", "another game");
        const auto a = Replay::DigestSaves(home);
        const auto a2 = Replay::DigestSaves(home);
        const auto acap = Replay::DigestSaves(home, Replay::kTitleId, 10);
        CHECK(a.files == 2 && a.bytes == 70006 && a.digest != 0 && a.digest == a2.digest,
              "save digest: 2 files of this title, stable (%u files)", a.files);
        put("1000/savedata/CUSA99999/other.dat", "another game, changed");
        CHECK(Replay::DigestSaves(home).digest == a.digest, "other titles do not count");
        put("1000/savedata/CUSA01593/SYSTEM-DATA/SAVE-DATA.DAT", std::string(70000, 'a') + "enD");
        const auto b = Replay::DigestSaves(home);
        CHECK(b.files == 2 && b.digest != a.digest, "one byte changed: another digest");
        const auto bcap = Replay::DigestSaves(home, Replay::kTitleId, 10);
        CHECK(bcap.digest == acap.digest && bcap.files == 2 && bcap.bytes == 70006,
              "content past the cap counts by size only");
        put("1000/savedata/CUSA01593/SYSTEM-DATA/SAVE-DATA.DAT", std::string(70000, 'a') + "end");
        fs::create_directories(U8(home + "/1001/savedata/CUSA01593/SYSTEM-DATA"));
        put("1001/savedata/CUSA01593/SYSTEM-DATA/SAVE-DATA.DAT", "p2");
        const auto c = Replay::DigestSaves(home);
        CHECK(c.files == 3 && c.digest != a.digest, "a second user's save data counts too");
        fs::remove_all(U8(home + "/1001/savedata/CUSA01593"));
        CHECK(Replay::DigestSaves(home).digest == a.digest, "back to the first state: the first digest");
        // the file name is part of the digest
        fs::rename(U8(home + "/1000/savedata/CUSA01593/SYSTEM-DATA/sce_sys/param.sfo"),
                   U8(home + "/1000/savedata/CUSA01593/SYSTEM-DATA/sce_sys/param.sfX"));
        CHECK(Replay::DigestSaves(home).digest != a.digest, "renamed file: another digest");
    }

    // ---- users and player switches in the environment plan
    {
        Replay::Header h;
        h.env = {{"JSTARS_NETPLAY_WINDOW", "8"}, {"JSTARS_LATE_INPUT", "1"}, {"JSTARS_LOWLAT_EARLY", "1"}};
        const auto plan = Replay::PlanReplayEnv(h, {}, 2);
        const auto it = std::find_if(plan.begin(), plan.end(), [](const auto& kv) { return kv.first == "JSTARS_PAD_USERS"; });
        CHECK(it != plan.end() && it->second == "2" && plan.back().first == "JSTARS_NETPLAY",
              "plan: JSTARS_PAD_USERS from the recording, JSTARS_NETPLAY=replay last");
        Replay::Header bare;
        const auto keep = Replay::PlanReplayEnv(bare, {{"JSTARS_LATE_INPUT", "1"}, {"JSTARS_NETPLAY_DET_TIME", "1"}});
        CHECK(std::none_of(keep.begin(), keep.end(), [](const auto& kv) { return kv.first == "JSTARS_LATE_INPUT"; }) &&
                  std::any_of(keep.begin(), keep.end(),
                              [](const auto& kv) { return kv.first == "JSTARS_NETPLAY_DET_TIME" && kv.second.empty(); }),
              "player switches not named by an older file are left alone; stray netplay switches unset");
        const auto plan0 = Replay::PlanReplayEnv(h, {});
        CHECK(std::none_of(plan0.begin(), plan0.end(), [](const auto& kv) { return kv.first == "JSTARS_PAD_USERS"; }),
              "users unknown: JSTARS_PAD_USERS left alone");
        CHECK(Replay::RecordedKey("JSTARS_LATE_INPUT") && Replay::RecordedKey("JSTARS_LOWLAT_EARLY") &&
                  !Replay::RecordedKey("JSTARS_PAD_SCRIPT") && !Replay::RecordedKey("JSTARS_PAD_USERS"),
              "pad sampling / present timing recorded; the pad script and the users count are not switches");
        const auto rec = Replay::CaptureEnv({{"JSTARS_LATE_INPUT", "1"}, {"JSTARS_PAD_SCRIPT", "C:/x.txt"}}, true);
        CHECK(rec.size() == 1 && rec[0].first == "JSTARS_LATE_INPUT", "capture keeps the player switch only");
    }

    // ---- writer limits: cap and gaps
    {
        const std::string dir = work + "/cap";
        Replay::Writer w;
        Replay::WriterOptions o;
        o.max_bytes = 20000;
        CHECK(w.Open(dir, MakeHeader(), o), "open capped");
        Synth s(5, 2);
        for (Frame f = 0; f < 5000; ++f) {
            if (f == 300) {
                f = 400; // a gap in what the session confirmed
            }
            w.AddFrame(s.Next(f));
        }
        w.AddChecksum({4999, 0, 7, {}});
        CHECK(w.Finish({4999, 0, "", ""}), "finish capped");
        Replay::Parsed p;
        CHECK(Replay::ReadFile(dir + "/replay.jrp", p), "read capped");
        CHECK(fs::file_size(U8(dir + "/replay.jrp")) < 24000, "cap holds (%llu bytes)",
              static_cast<unsigned long long>(fs::file_size(U8(dir + "/replay.jrp"))));
        CHECK(!p.events.empty() && p.events.back().kind == uint8_t(Replay::EventKind::Cap) && p.end &&
                  !p.checksums.empty(),
              "cap event, later checksums and the end still recorded");
        CHECK(!p.frame_gaps.empty() && p.frame_gaps[0].first == 300 && p.frame_gaps[0].second == 399,
              "gap reported [%d, %d]", p.frame_gaps.empty() ? -1 : p.frame_gaps[0].first,
              p.frame_gaps.empty() ? -1 : p.frame_gaps[0].second);
    }

    return Check::Finish("replay_file_test");
}
