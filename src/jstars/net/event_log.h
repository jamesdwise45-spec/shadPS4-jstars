// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// event_log.h -- the per-session event log (events.jsonl next to replay.jrp, replay_file.h): one JSON object per line,
// machine-readable, bounded. The human log lines (LOG_*) stay as they are; this file is for tools (Analyze-Pair,
// the support bundle, Replay-Session.ps1).
//
// Every line: {"t_ms": <ms since the log opened>, "f": <session frame or -1>, "ev": "<name>", ...}. Events (glue in
// game_link.cpp / resim_link.cpp): session, settings, handshake, connected, net (once a second: ping, jitter, loss
// estimate, datagrams, frames held, time-sync rate, resims), rewind, voice, audio, hitch, desync, end, replay_*.
//
// Size: the file rotates at `max_file_bytes` (events.jsonl -> events.1.jsonl, the older one dropped), so the log of
// one session never exceeds 2 x max_file_bytes. Lines are written to the OS at once for important events and at
// least once a second otherwise (a crash loses at most the last second of routine lines).
//
// Never in the log: addresses, paths, the join code, names. Standard library only (host-tested).
#pragma once

#include <cstdint>
#include <fstream>
#include <mutex>
#include <string>

namespace JStars::Net::Events {

inline constexpr const char* kFileName = "events.jsonl";
inline constexpr const char* kRotatedName = "events.1.jsonl";

/// One JSON object, built field by field (keys are plain identifiers; string values are escaped).
class Json {
public:
    Json& Str(const char* k, const std::string& v);
    Json& Int(const char* k, long long v);
    Json& Num(const char* k, double v, int decimals = 2);
    Json& Bool(const char* k, bool v);
    Json& Hex(const char* k, unsigned long long v); // "0x..." as a string (64-bit values stay exact)
    std::string Done() const { return s_ + "}"; }

private:
    void Key(const char* k);
    std::string s_ = "{";
    bool first_ = true;
};

struct Options {
    uint64_t max_file_bytes = 2ull << 20; // 2 MB per file, two files at most
};

class Log {
public:
    /// Opens <dir>/events.jsonl (created; an existing file of the same folder is appended to). False if it can't.
    bool Open(const std::string& dir, const Options& o, std::string* err = nullptr);
    bool IsOpen() const;
    /// A line: `ev` plus the fields of `j` (built without t_ms / f / ev). `now_ms` = ms since Open (the glue's clock).
    void Write(int64_t now_ms, int32_t frame, const char* ev, const Json& j, bool flush = false);
    void Flush();
    void Close();
    uint64_t Bytes() const;     // written to the current file
    uint64_t Lines() const;
    uint32_t Rotations() const;
    std::string Path() const;

private:
    void Rotate();
    mutable std::mutex m_;
    std::ofstream out_;
    Options opt_{};
    std::string dir_, path_;
    uint64_t bytes_ = 0, lines_ = 0;
    uint32_t rotations_ = 0;
    int64_t last_flush_ms_ = 0;
};

/// Link quality over one-second windows: smoothed jitter of the round-trip samples (RFC 3550 style: J += (|D| - J) /
/// 16 over consecutive samples) and a loss estimate from datagram counts (both PCs send at the same cadence, so the
/// share of the other PC's datagrams that did not arrive ~ 1 - received / sent over a window).
class LinkMeter {
public:
    void AddRtt(double ms);
    double Jitter() const { return jitter_; }
    double LastRtt() const { return last_; }
    /// Datagram totals now; returns the loss estimate (0..1) since the previous call (0 with too few datagrams).
    double Window(uint64_t sent_total, uint64_t received_total, uint64_t* sent_delta, uint64_t* received_delta);

private:
    double last_ = -1, jitter_ = 0;
    uint64_t sent_ = 0, recv_ = 0;
    bool have_ = false;
};

/// Hitch detector: the main thread's time between two frame boundaries minus the time held inside the boundary
/// (network / load waits). Returns the main-thread ms when it is above the threshold, else a negative value.
class HitchMeter {
public:
    explicit HitchMeter(double threshold_ms = 100.0) : threshold_ms_(threshold_ms) {}
    /// At each boundary: `now_us` monotonic, `held_us` = time this boundary's predecessor spent waiting inside the hook.
    double OnBoundary(int64_t now_us, int64_t held_us);
    double LastGapMs() const { return last_gap_ms_; }
    uint64_t Hitches() const { return hitches_; }
    double WorstMs() const { return worst_ms_; }

private:
    double threshold_ms_;
    int64_t last_us_ = -1;
    double last_gap_ms_ = 0, worst_ms_ = 0;
    uint64_t hitches_ = 0;
};

} // namespace JStars::Net::Events
