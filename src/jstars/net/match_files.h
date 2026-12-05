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
//   fight_items.csv            ON A DESYNC ONLY, when SetItemRing() was given frames (tester profile:
//                              JSTARS_NETPLAY_DESYNC_ITEMS): the per-item fight-state hashes of the newest frames run
//                              ("frame,<item>,..."; a re-run frame overwrites its row), so the two PCs' files name the
//                              first item and frame that differ. Hashes of game memory only, never the memory itself.
//
// inputs.bin: "JSIN" | u16 version (1) | u8 players | u8 bytes per input (8) | u32 frames | frames x (i32 frame,
// players x 8 bytes Input8::ToBytes), little-endian. Under 1 MB (the bundle's cap for it).
//
// Never in these files: addresses (the peer is "the other PC"), the eboot hash (only "same"/"differs"), memory.
// Standard library only (host-testable); the recorder is fed from the netplay thread and written once at the end.
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "handshake.h"
#include "jstars/netcore/types.h"

namespace JStars::Net::MatchFiles {

inline constexpr size_t kMaxInputFrames = 40000; // 22 minutes at 30 fps; 800 KB for 2 players
inline constexpr size_t kMaxChecksums = 8000;    // about 1.3 MB of CSV
inline constexpr size_t kReportCommits = 120;    // match report: the newest checksums with their inputs
inline constexpr size_t kMaxItemFrames = 600;    // fight_items.csv: frames kept at most
inline constexpr size_t kMaxItems = 128;
inline constexpr size_t kMaxResims = 120;        // match report: the newest rewinds kept (the report's ring)         // fight_items.csv: items per frame at most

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
    uint64_t local_value = 0, remote_value = 0; // desync: the whole frame's checksums
    uint64_t local_part = 0, remote_part = 0;   // desync: the first differing part's own values (part >= 0)
    std::vector<std::string> item_names; // fight_items.csv header (item i = column i); "" = "item<i>"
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

    /// Keep the per-item fight-state hashes of the newest `frames` frames (0 = off, the default; at most
    /// kMaxItemFrames), written as fight_items.csv when the match ends in a desync.
    void SetItemRing(size_t frames);
    size_t ItemRingFrames() const { return item_cap_; }
    /// A run frame's per-item hashes (at most kMaxItems used). A frame run again (after a rewind) replaces its row;
    /// a frame older than the ring's oldest is ignored.
    void Items(Netcore::Frame frame, const uint64_t* hashes, size_t count);
    size_t ItemFrames() const { return items_.size(); }

    /// A rewind: the game was on frame `from` and runs again from `from - depth + 1` (the report's [resims], newest
    /// kMaxResims kept; the count covers them all).
    void Resim(Netcore::Frame from, uint32_t depth);
    uint64_t ResimCount() const { return resim_total_; }

    /// Handshake facts (remote null = no answer yet).
    void Handshake(const HandshakeInfo& local, const HandshakeInfo* remote, const std::string& verdict);
    void Note(const std::string& line);
    /// Extra totals for netplay.json / the report (name, value as written).
    void Total(const std::string& name, const std::string& value);

    /// Writes every file into `dir` (created if missing; the report is named after the local time). Once: later
    /// calls return true and do nothing. Files with nothing to say (no frames recorded) are left out. Each file is
    /// written as "<name>.part" and then renamed, so a process killed mid-write never leaves a cut-short file under
    /// the real name. netplay.json (small) goes first. Not thread-safe: the caller serialises (WriteGate).
    bool Write(const std::string& dir, const EndFacts& end, std::string* err = nullptr);
    bool Written() const { return written_; }
    std::vector<std::string> WrittenFiles() const { return files_; }

    // The file bodies (also for tests).
    std::string NetplayJson(const EndFacts& end) const;
    std::string ChecksumsCsv() const;
    std::vector<uint8_t> InputsBin() const;
    std::string HandshakeLog() const;
    std::string FightItemsCsv(const std::vector<std::string>& names) const;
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
    size_t item_cap_ = 0;
    std::deque<std::pair<Netcore::Frame, std::vector<uint64_t>>> items_;
    std::deque<std::pair<Netcore::Frame, uint32_t>> resims_;
    uint64_t resim_total_ = 0;
};

/// Who writes the session files (once per process) and how the exit path waits for that writer. The game thread
/// (match end) and the main thread (window closed) can both reach the end; the first to Claim() writes and then calls
/// Done(), the other one returns at once. Before the process exits, WaitDone() gives a writer already busy on another
/// thread a bounded time to finish.
class WriteGate {
public:
    /// True for the first caller only; that caller writes and then calls Done().
    bool Claim() {
        std::lock_guard lk(m_);
        if (claimed_) {
            return false;
        }
        claimed_ = true;
        return true;
    }
    void Done() {
        {
            std::lock_guard lk(m_);
            done_ = true;
        }
        cv_.notify_all();
    }
    bool Claimed() const {
        std::lock_guard lk(m_);
        return claimed_;
    }
    /// True when nobody claimed the gate or the writer has finished; false when the writer is still busy after
    /// `timeout`.
    bool WaitDone(std::chrono::milliseconds timeout) {
        std::unique_lock lk(m_);
        return cv_.wait_for(lk, timeout, [this] { return !claimed_ || done_; });
    }

private:
    mutable std::mutex m_;
    std::condition_variable cv_;
    bool claimed_ = false, done_ = false;
};

/// The session folder: JSTARS_SESSION_DIR when set (the launcher's folder for this game start), else
/// <user_dir>/jstars/sessions/<stamp>-<side> (the bundle script takes the newest folder by name).
std::string SessionDir(const char* env_session_dir, const std::string& user_dir, const std::string& stamp,
                       const std::string& side);

/// JSON string body escaping (quotes, backslash, control characters).
std::string JsonEscape(const std::string& s);

} // namespace JStars::Net::MatchFiles
