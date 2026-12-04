// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// match_files.h -- the per-side files a netplay match leaves in its session folder, for the support bundle
// (tools/bundle/New-SupportBundle.ps1 picks them up by name) and for pairing the two sides by session id:
//
//   netplay.json               session_id (16 hex, equal on both PCs), side, build, mode, config text, end, totals
//   jsp-match-report-*.txt     the plain-text match report (netplay/match_report.h; addresses/home folders/names
//                              replaced), with the last confirmed frames' checksums and inputs
//   checksums.csv              frame,checksum,r0..r7 of every finalized frame kept (newest kMaxChecksums)
//   inputs.bin                 the confirmed inputs of both players (newest kMaxInputFrames), format below
//   handshake.log              what this PC and the other PC sent in the handshake, and the verdict
//
// inputs.bin: "JSIN" | u16 version (1) | u8 players | u8 bytes per input (8) | u32 frames | frames x (i32 frame,
// players x 8 bytes Input8::ToBytes), little-endian. Under 1 MB (the bundle's cap for it).
//
// Never in these files: addresses (the peer is "the other PC"), the eboot hash (only "same"/"differs"), memory.
// Standard library only (host-testable); the recorder is fed from the netplay thread and written once at the end.
#pragma once

#include <cstdint>
#include <deque>
#include <string>
#include <utility>
#include <vector>

#include "handshake.h"
#include "jstars/netcore/types.h"

namespace JStars::Net::MatchFiles {

inline constexpr size_t kMaxInputFrames = 40000; // 22 minutes at 30 fps; 800 KB for 2 players
inline constexpr size_t kMaxChecksums = 8000;    // about 1.3 MB of CSV
inline constexpr size_t kReportCommits = 120;    // match report: the newest checksums with their inputs

struct Facts {
    std::string side;          // "host" / "join"
    uint64_t session_id = 0;   // the join code's session nonce (the same on both PCs)
    std::string build;         // build label
    std::string mode;          // "base" / "enhanced"
    std::string config_text;   // Profile::ConfigText
    int window = 0;
    int players = 2;
};

struct EndFacts {
    std::string kind;          // EndKindName: "desync", "peer left", ... ("" = still running at exit)
    std::string message;       // plain words, as shown to the player
    int64_t frame = -1;        // desync: first differing frame
    bool by_peer = false;
    int part = -1;             // desync: first differing checksum part
    std::string part_names;    // its fight-state items
    uint64_t local_value = 0, remote_value = 0;
};

class Recorder {
public:
    void Begin(const Facts& f);
    bool Begun() const { return begun_; }
    const Facts& GetFacts() const { return facts_; }

    /// A confirmed frame's inputs (frames in order; a repeat or an older frame is ignored).
    void Input(Netcore::Frame frame, const Netcore::InputFrame& in);
    /// A finalized frame's checksum (frames in order; repeats ignored). regions: up to Netcore::kMaxRegions.
    void Checksum(Netcore::Frame frame, uint64_t value, const uint64_t* regions, int count);
    Netcore::Frame LastInput() const { return last_input_; }
    Netcore::Frame LastChecksum() const { return last_cs_; }
    size_t InputCount() const { return inputs_.size(); }
    size_t ChecksumCount() const { return checks_.size(); }

    /// Handshake facts (remote null = no answer yet).
    void Handshake(const HandshakeInfo& local, const HandshakeInfo* remote, const std::string& verdict);
    void Note(const std::string& line);
    /// Extra totals for netplay.json / the report (name, value as written).
    void Total(const std::string& name, const std::string& value);

    /// Writes every file into `dir` (created if missing; the report is named after the local time). Once: later
    /// calls return true and do nothing. Files with nothing to say (no frames recorded) are left out.
    bool Write(const std::string& dir, const EndFacts& end, std::string* err = nullptr);
    bool Written() const { return written_; }
    std::vector<std::string> WrittenFiles() const { return files_; }

    // The file bodies (also for tests).
    std::string NetplayJson(const EndFacts& end) const;
    std::string ChecksumsCsv() const;
    std::vector<uint8_t> InputsBin() const;
    std::string HandshakeLog() const;
    std::string ReportText(const EndFacts& end, int year, int month, int day, int hour, int min, int sec) const;

private:
    struct Check {
        Netcore::Frame frame = Netcore::kNoFrame;
        uint64_t value = 0;
        int count = 0;
        uint64_t regions[Netcore::kMaxRegions] = {};
    };
    bool begun_ = false, written_ = false;
    Facts facts_;
    std::deque<std::pair<Netcore::Frame, Netcore::InputFrame>> inputs_;
    std::deque<Check> checks_;
    Netcore::Frame last_input_ = Netcore::kNoFrame, last_cs_ = Netcore::kNoFrame;
    std::vector<std::string> handshake_;
    std::vector<std::string> notes_;
    std::vector<std::pair<std::string, std::string>> totals_;
    std::vector<std::string> files_;
};

/// The session folder: JSTARS_SESSION_DIR when set (the launcher's folder for this game start), else
/// <user_dir>/jstars/sessions/<stamp>-<side> (the bundle script takes the newest folder by name).
std::string SessionDir(const char* env_session_dir, const std::string& user_dir, const std::string& stamp,
                       const std::string& side);

/// JSON string body escaping (quotes, backslash, control characters).
std::string JsonEscape(const std::string& s);

} // namespace JStars::Net::MatchFiles
