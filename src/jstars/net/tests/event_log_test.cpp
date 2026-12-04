// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// event_log_test.cpp -- the per-session event log (event_log.h): one valid JSON object per line with t_ms / f / ev
// first, string escaping, the size bound (rotation to events.1.jsonl, never more than two files), lines reaching the
// file without a close (a crash), the link meter (jitter, loss estimate) and the hitch meter.

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "jstars/net/event_log.h"
#include "jstars/netcore/tests/check.h"

using namespace JStars::Net;
namespace fs = std::filesystem;

namespace {
fs::path U8(const std::string& s) {
    return fs::path(std::u8string(s.begin(), s.end()));
}
std::string ReadAll(const std::string& p) {
    std::ifstream in(U8(p), std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}
// Minimal structural check: braces balance outside strings, quotes close, no raw control characters.
bool JsonLineOk(const std::string& l) {
    if (l.empty() || l.front() != '{' || l.back() != '}') {
        return false;
    }
    int depth = 0;
    bool in_str = false;
    for (size_t i = 0; i < l.size(); ++i) {
        const char c = l[i];
        if (static_cast<unsigned char>(c) < 0x20) {
            return false;
        }
        if (in_str) {
            if (c == '\\') {
                ++i;
            } else if (c == '"') {
                in_str = false;
            }
        } else if (c == '"') {
            in_str = true;
        } else if (c == '{') {
            ++depth;
        } else if (c == '}') {
            --depth;
        }
    }
    return !in_str && depth == 0;
}
} // namespace

int main(int argc, char** argv) {
    Check::Init(argc, argv);
    const std::string work = argc > 1 && argv[argc - 1][0] != '-' ? argv[argc - 1] : ".";

    // ---- lines
    {
        const std::string dir = work + "/ev1";
        Events::Log log;
        CHECK(log.Open(dir, Events::Options{}), "open");
        log.Write(0, -1, "session", Events::Json().Str("side", "host").Hex("session_id", 0x0123456789abcdefull), true);
        log.Write(5, 12, "handshake",
                  Events::Json().Str("verdict", "refused: \"other build\"\n\ttab\\").Int("delay", 2).Bool("ok", false));
        log.Write(1010, 30, "net", Events::Json().Num("ping_ms", 34.567, 1).Num("loss", 0.0123, 3).Num("nan", std::nan("")));
        log.Write(1020, 31, "empty", Events::Json());
        // no Close: what a crash leaves must already be in the file (flushed at once or within a second)
        const std::string text = ReadAll(dir + "/events.jsonl");
        int lines = 0;
        bool ok = true;
        size_t pos = 0;
        while (pos < text.size()) {
            const size_t nl = text.find('\n', pos);
            const std::string l = text.substr(pos, nl - pos);
            ok = ok && JsonLineOk(l) && l.rfind("{\"t_ms\":", 0) == 0;
            ++lines;
            pos = nl == std::string::npos ? text.size() : nl + 1;
        }
        CHECK(ok && lines == 3, "routine line within the second may wait; the rest on disk before close (%d)", lines);
        CHECK(text.find("\"ev\":\"handshake\"") != std::string::npos &&
                  text.find("refused: \\\"other build\\\"\\n\\ttab\\\\") != std::string::npos,
              "escaping");
        CHECK(text.find("\"ping_ms\":34.6") != std::string::npos && text.find("\"nan\":null") != std::string::npos &&
                  text.find("\"session_id\":\"0x0123456789abcdef\"") != std::string::npos,
              "numbers and hex");
        log.Close();
        CHECK(ReadAll(dir + "/events.jsonl").find("{\"t_ms\":1020,\"f\":31,\"ev\":\"empty\"}") != std::string::npos,
              "event without fields (on disk after close)");
        CHECK(log.Lines() == 4, "line count");
    }

    // ---- bound: rotation keeps at most two files of max_file_bytes
    {
        const std::string dir = work + "/ev2";
        Events::Log log;
        Events::Options o;
        o.max_file_bytes = 64 * 1024;
        CHECK(log.Open(dir, o), "open bounded");
        for (int i = 0; i < 20000; ++i) {
            log.Write(i * 33, i, "rewind",
                      Events::Json().Int("from", i).Int("to", i - 3).Int("depth", 4).Str("cause", "p2 buttons"));
        }
        log.Close();
        const auto a = fs::file_size(U8(dir + "/events.jsonl"));
        const auto b = fs::file_size(U8(dir + "/events.1.jsonl"));
        CHECK(a <= o.max_file_bytes && b <= o.max_file_bytes && log.Rotations() > 5, "bounded: %llu + %llu bytes, %u rotations",
              static_cast<unsigned long long>(a), static_cast<unsigned long long>(b), log.Rotations());
        int files = 0;
        for (const auto& e : fs::directory_iterator(U8(dir))) {
            (void)e;
            ++files;
        }
        CHECK(files == 2, "two files at most (%d)", files);
        const std::string tail = ReadAll(dir + "/events.jsonl");
        CHECK(tail.find("\"f\":19999,") != std::string::npos, "newest line kept");
        const auto nl = std::count(tail.begin(), tail.end(), '\n');
        RESULT("events_rewind_line_bytes", "%.1f", double(tail.size()) / double(nl > 0 ? nl : 1));
    }

    // ---- link meter and hitch meter
    {
        Events::LinkMeter m;
        for (int i = 0; i < 200; ++i) {
            m.AddRtt(40.0 + ((i & 1) ? 6.0 : -6.0));
        }
        CHECK(std::fabs(m.Jitter() - 12.0) < 0.5, "jitter of a +-6 ms alternation ~ 12 (%.2f)", m.Jitter());
        uint64_t ds = 0, dr = 0;
        CHECK(m.Window(1000, 1000, &ds, &dr) == 0.0 && ds == 0, "first window: no estimate");
        const double loss = m.Window(1100, 1090, &ds, &dr);
        CHECK(ds == 100 && dr == 90 && std::fabs(loss - 0.10) < 1e-9, "loss estimate %.3f", loss);
        CHECK(m.Window(1105, 1095, &ds, &dr) == 0.0, "too few datagrams: no estimate");
        m.AddRtt(-1);
        m.AddRtt(std::nan(""));
        CHECK(m.LastRtt() == 46.0 || m.LastRtt() == 34.0, "bad samples ignored");

        Events::HitchMeter h(100.0);
        CHECK(h.OnBoundary(0, 0) < 0, "first boundary");
        CHECK(h.OnBoundary(33'000, 0) < 0, "a normal frame");
        CHECK(h.OnBoundary(33'000 + 400'000, 350'000) < 0, "a long hold inside the boundary is not a hitch");
        const double ms = h.OnBoundary(33'000 + 400'000 + 180'000, 0);
        CHECK(std::fabs(ms - 180.0) < 0.01 && h.Hitches() == 1 && h.WorstMs() == ms, "hitch of 180 ms (%.1f)", ms);
    }
    return Check::Finish("event_log_test");
}
