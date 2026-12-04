// SPDX-FileCopyrightText: Copyright 2026 J-Stars Victory VS+ PC contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// replay.h -- replay files: a setup header plus the confirmed input stream (and, optionally, the confirmed checksum log).
// The same data is the spectator stream, the synctest reference and the offline determinism check.
//
// File layout (little endian):
//   "JSNR" | u16 file_version | u64 manifest hash | u32 game_version | u64 build_id | u64 region_list_hash |
//   u64 settings_hash | u8 num_players | u16 checksum_interval | varu setup_len | setup bytes
//   then chunks: u8 tag | u32 len | payload
//     tag 1 inputs:    varu start | u16 count | per player: run-coded inputs (protocol input coding)
//     tag 2 checksums: varu count | per entry: varu frame delta | u64 checksum
//     tag 0xFF end:    varu total frames
#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "types.h"

namespace JStars::Netcore {

class Session;

struct ReplayHeader {
    Manifest manifest{};
    int num_players = 2;
    int checksum_interval = 1;
    std::vector<uint8_t> setup; // opaque match setup from the host (characters, stage, seed ...)
};

class ReplayWriter {
public:
    explicit ReplayWriter(const ReplayHeader& h);
    // Frames must come in order 0, 1, 2 ...
    void AddFrame(Frame f, const InputFrame& in);
    void AddChecksum(Frame f, uint64_t cs);
    // Pull every newly confirmed frame and finalized checksum out of a session (call once per tick or more).
    void Capture(const Session& s);
    Frame Frames() const { return Frame(frames_.size()); }
    const std::vector<InputFrame>& Inputs() const { return frames_; }
    std::vector<uint8_t> Serialize() const;
    bool WriteFile(const std::string& path) const;

private:
    ReplayHeader h_;
    std::vector<InputFrame> frames_;
    std::vector<std::pair<Frame, uint64_t>> checks_;
    Frame next_check_ = 0;
};

class ReplayReader {
public:
    static constexpr Frame kMaxFrames = 2'000'000; // ~18 h at 30 Hz; bounds the allocation on a hostile file
    bool Parse(std::span<const uint8_t> data);
    bool ReadFile(const std::string& path);
    const ReplayHeader& Header() const { return h_; }
    Frame Frames() const { return Frame(frames_.size()); }
    const InputFrame& Inputs(Frame f) const { return frames_[size_t(f)]; }
    bool Checksum(Frame f, uint64_t& out) const;
    const std::vector<std::pair<Frame, uint64_t>>& Checksums() const { return checks_; }
    const std::string& Error() const { return error_; }

private:
    bool Fail(const char* why) {
        error_ = why;
        return false;
    }
    ReplayHeader h_;
    std::vector<InputFrame> frames_;
    std::vector<std::pair<Frame, uint64_t>> checks_;
    std::string error_;
};

// Plays a replay through the host: Advance (+ Checksum) per frame; SetChecksum compares with the recorded log.
class ReplayPlayer {
public:
    explicit ReplayPlayer(const ReplayReader& r) : r_(r) {}
    bool Done() const { return cur_ >= r_.Frames(); }
    void Next(std::vector<Request>& out);
    void SetChecksum(Frame f, uint64_t value);
    Frame FirstMismatch() const { return first_mismatch_; }
    int Compared() const { return compared_; }
    Frame CurrentFrame() const { return cur_; }

private:
    const ReplayReader& r_;
    Frame cur_ = 0;
    Frame first_mismatch_ = kNoFrame;
    int compared_ = 0;
};

} // namespace JStars::Netcore
